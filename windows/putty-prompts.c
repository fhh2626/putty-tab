#include "putty.h"
#include "storage.h"
#include "putty-rc.h"
#include "putty-app.h"
#include "win-gui-seat.h"

typedef enum PromptKind {
    PROMPT_HOST,
    PROMPT_WEAK,
    PROMPT_LOG,
    PROMPT_NOTICE,
    PROMPT_INFO
} PromptKind;

struct PendingPrompt {
    uint64_t serial;
    uint64_t tab_id;
    uint64_t generation;
    PromptKind kind;
    void *cbctx;
    void (*ssh_cb)(void *ctx, SeatPromptResult result);
    void (*log_cb)(void *ctx, int result);
    bool cancelled;
    bool answered;
    bool holds_frame;
    bool owns_ui_token;
    WinUiParentIdentity parent;
    WinInfoViewKind info_view;
    WinInfoViewKind pending_info_view;
    bool has_pending_view_switch;
    uint64_t view_generation;
    UINT codepage;
    HWND hwnd;
    char *host, *keytype, *keystr, *message, *title;
    char *b1, *b2, *b3;
    int id1, id2, id3;
    int port;
    SeatDialogText *text;
    WinApp *app;
    WinGuiSeat *wgs;
};

static struct PendingPrompt **prompts;
static size_t nprompts, promptcap;
static uint64_t next_serial = 1;
static int open_prompts;
#define PROMPT_PRESENT_FAILED (-1)

static SeatDialogText *copy_dialog_text(SeatDialogText *text)
{
    SeatDialogText *out = seat_dialog_text_new();
    if (!text)
        return out;
    for (size_t i = 0; i < text->nitems; i++) {
        const char *item = text->items[i].text ? text->items[i].text : "";
        seat_dialog_text_append(out, text->items[i].type, "%s", item);
    }
    return out;
}

static void build_message(SeatDialogText *text, char **message, char **title)
{
    strbuf *sb = strbuf_new();
    const char *heading = "PuTTY";
    if (text) {
        for (size_t i = 0; i < text->nitems; i++) {
            const char *item = text->items[i].text ? text->items[i].text : "";
            if (text->items[i].type == SDT_TITLE && item[0])
                heading = item;
            else if (item[0])
                put_fmt(sb, "%s\r\n", item);
        }
    }
    *title = dupstr(heading);
    *message = dupstr(sb->s);
    strbuf_free(sb);
}

static void free_prompt(struct PendingPrompt *p)
{
    if (!p)
        return;
    sfree(p->host);
    sfree(p->keytype);
    sfree(p->keystr);
    sfree(p->message);
    sfree(p->title);
    sfree(p->b1);
    sfree(p->b2);
    sfree(p->b3);
    if (p->text)
        seat_dialog_text_free(p->text);
    sfree(p);
}

static struct PendingPrompt *prompt_by_serial(uint64_t serial)
{
    for (size_t i = 0; i < nprompts; i++)
        if (prompts[i] && prompts[i]->serial == serial)
            return prompts[i];
    return NULL;
}

static void forget_prompt(struct PendingPrompt *p)
{
    for (size_t i = 0; i < nprompts; i++) {
        if (prompts[i] == p) {
            memmove(prompts + i, prompts + i + 1,
                    (nprompts - i - 1) * sizeof(*prompts));
            nprompts--;
            break;
        }
    }
    free_prompt(p);
}

typedef enum PromptActionKind {
    PROMPT_ACT_NONE,
    PROMPT_ACT_SWITCH_INFO,
    PROMPT_ACT_PRESENT_NEW,
    PROMPT_ACT_RETIRE_STALE
} PromptActionKind;

typedef struct PromptSelection {
    PromptActionKind action;
    struct PendingPrompt *prompt;
} PromptSelection;

static PromptSelection select_prompt_action(WinApp *app)
{
    PromptSelection sel = { PROMPT_ACT_NONE, NULL };
    if (!app)
        return sel;

    /* 1. Stale-owner cleanup that can make forward progress on queued prompts. */
    for (size_t i = 0; i < nprompts; i++) {
        struct PendingPrompt *p = prompts[i];
        if (p && p->app == app && p->parent.kind != WIN_UI_PARENT_NONE &&
            !p->cancelled && !p->answered && !p->hwnd) {
            if (!win_app_ui_parent_alive(app, &p->parent)) {
                sel.action = PROMPT_ACT_RETIRE_STALE;
                sel.prompt = p;
                return sel;
            }
        }
    }

    /* 2. An active info prompt's pending view switch: runnable despite open_prompts > 0
     * if its existing slot ownership is still intact. */
    for (size_t i = 0; i < nprompts; i++) {
        struct PendingPrompt *p = prompts[i];
        if (p && p->app == app && p->kind == PROMPT_INFO &&
            p->has_pending_view_switch && !p->cancelled && !p->answered) {
            if (win_app_ui_owns_slot(app, p->owns_ui_token, &p->parent, p->serial)) {
                sel.action = PROMPT_ACT_SWITCH_INFO;
                sel.prompt = p;
                return sel;
            }
        }
    }

    /* 3. If an open prompt already occupies the display slot, no second prompt can display. */
    if (open_prompts > 0)
        return sel;

    /* 4. Find the first eligible unshown prompt in FIFO order. */
    for (size_t i = 0; i < nprompts; i++) {
        struct PendingPrompt *cand = prompts[i];
        if (!cand || cand->app != app || cand->hwnd || cand->answered ||
            cand->cancelled || cand->holds_frame)
            continue;

        if (cand->parent.kind != WIN_UI_PARENT_NONE) {
            if (win_app_ui_can_attach(app, &cand->parent, cand->serial)) {
                sel.action = PROMPT_ACT_PRESENT_NEW;
                sel.prompt = cand;
                return sel;
            }
        } else {
            if (win_app_ui_can_acquire_prompt(app)) {
                sel.action = PROMPT_ACT_PRESENT_NEW;
                sel.prompt = cand;
                return sel;
            }
        }
    }

    return sel;
}

int win_prompt_blocks(void)
{
    /* Pending requests are barriers too, not just currently displayed UI. */
    return (int)nprompts;
}

bool win_prompt_has_runnable(WinApp *app)
{
    PromptSelection sel = select_prompt_action(app);
    return sel.action != PROMPT_ACT_NONE;
}

static void frame_for_prompts(WinApp *app, int delta)
{
    if (!app)
        return;
    open_prompts += delta;
    if (open_prompts < 0)
        open_prompts = 0;
    win_app_refresh_enabled(app);
}

static void destroy_prompt_hwnd(struct PendingPrompt *p)
{
    if (!p || !p->hwnd)
        return;
    HWND hwnd = p->hwnd;
    p->hwnd = NULL;
    if (p->kind == PROMPT_INFO) {
        win_info_dialog_close(hwnd);
    } else {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        DestroyWindow(hwnd);
    }
}

static void choose_prompt(struct PendingPrompt *p, int result)
{
    if (!p || p->answered || p->cancelled)
        return;
    p->answered = true;
    if (p->hwnd)
        EnableWindow(p->hwnd, FALSE);
    win_app_enqueue_prompt(p->app, p->serial, result);
}

static LRESULT CALLBACK prompt_proc_w(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    struct PendingPrompt *p =
        (struct PendingPrompt *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
      case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        p = (struct PendingPrompt *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)p);
        if (p)
            p->hwnd = hwnd;
        return 0;
      }
      case WM_CTLCOLORSTATIC:
      case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wp;
        SetBkColor(hdc, GetSysColor(COLOR_BTNFACE));
        SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
      }
      case WM_COMMAND:
        if (!p)
            return 0;
        if (LOWORD(wp) == IDC_HK_ACCEPT || LOWORD(wp) == IDC_HK_ONCE ||
            LOWORD(wp) == IDYES || LOWORD(wp) == IDNO ||
            LOWORD(wp) == IDCANCEL || LOWORD(wp) == IDOK) {
            choose_prompt(p, (int)LOWORD(wp));
            return 0;
        }
        break;
      case WM_CLOSE:
        if (p)
            choose_prompt(p, IDCANCEL);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void show_prompt(struct PendingPrompt *p, const char *b1,
                        int id1, const char *b2, int id2,
                        const char *b3, int id3)
{
    /* Seat callbacks only queue the request. The root executor shows it. */
    sfree(p->b1);
    sfree(p->b2);
    sfree(p->b3);
    p->b1 = b1 ? dupstr(b1) : NULL;
    p->b2 = b2 ? dupstr(b2) : NULL;
    p->b3 = b3 ? dupstr(b3) : NULL;
    p->id1 = id1;
    p->id2 = id2;
    p->id3 = id3;
    win_app_post_lifecycle_present(p->app);
}

bool win_prompt_filter(MSG *msg)
{
    for (size_t i = 0; i < nprompts; i++) {
        HWND hwnd = prompts[i]->hwnd;
        if (hwnd && (msg->hwnd == hwnd || IsChild(hwnd, msg->hwnd))) {
            if (prompts[i]->kind == PROMPT_INFO)
                return win_info_dialog_filter(hwnd, msg);
            return IsDialogMessageW(hwnd, msg) != FALSE;
        }
    }
    return false;
}

static void info_action_callback(void *ctx, uint64_t serial, uint64_t view_gen,
                                 WinInfoAction act)
{
    WinApp *app = (WinApp *)ctx;
    win_app_post_ui_view_result(app, serial, view_gen, (int)act);
}

void win_prompt_deliver_view_result(WinApp *app, uint64_t serial, uint64_t view_gen, int action)
{
    struct PendingPrompt *p = prompt_by_serial(serial);
    if (!p || p->app != app || p->kind != PROMPT_INFO || p->cancelled || p->answered)
        return;
    if (p->view_generation != view_gen || p->has_pending_view_switch)
        return;
    if (!win_app_ui_owns_slot(app, p->owns_ui_token, &p->parent, p->serial))
        return;
    if (action == WIN_INFO_ACT_VISIT_WEB) {
        if (p->hwnd && IsWindow(p->hwnd))
            ShellExecute(p->hwnd, "open",
                         "https://www.chiark.greenend.org.uk/~sgtatham/putty/",
                         0, 0, SW_SHOWDEFAULT);
        return;
    }
    if (action == WIN_INFO_ACT_CLOSE) {
        choose_prompt(p, IDOK);
        return;
    }
    if (action == WIN_INFO_ACT_SWITCH_LICENCE) {
        p->pending_info_view = WIN_INFO_VIEW_LICENCE;
        p->has_pending_view_switch = true;
        win_app_post_lifecycle_present(app);
        return;
    }
    if (action == WIN_INFO_ACT_SWITCH_ABOUT) {
        p->pending_info_view = WIN_INFO_VIEW_ABOUT;
        p->has_pending_view_switch = true;
        win_app_post_lifecycle_present(app);
        return;
    }
}

void win_prompt_show_head(WinApp *app)
{
    PromptSelection sel = select_prompt_action(app);
    if (sel.action == PROMPT_ACT_NONE || !sel.prompt)
        return;

    if (sel.action == PROMPT_ACT_RETIRE_STALE) {
        struct PendingPrompt *stale = sel.prompt;
        destroy_prompt_hwnd(stale);
        if (stale->holds_frame) {
            stale->holds_frame = false;
            frame_for_prompts(app, -1);
        }
        if (stale->owns_ui_token)
            win_app_ui_release(app, WIN_UI_PROMPT, stale->serial);
        else
            win_app_ui_detach(app, stale->serial);
        choose_prompt(stale, PROMPT_PRESENT_FAILED);
        return;
    }

    if (sel.action == PROMPT_ACT_SWITCH_INFO) {
        struct PendingPrompt *p = sel.prompt;
        p->has_pending_view_switch = false;
        destroy_prompt_hwnd(p);
        p->view_generation++;
        p->info_view = p->pending_info_view;
        HWND parent_hwnd = (p->parent.kind != WIN_UI_PARENT_NONE &&
                            win_app_ui_parent_alive(p->app, &p->parent))
            ? p->parent.hwnd : NULL;
        p->hwnd = win_info_dialog_open(parent_hwnd, p->info_view,
                                       p->serial, p->view_generation,
                                       info_action_callback, p->app);
        if (!p->hwnd) {
            choose_prompt(p, PROMPT_PRESENT_FAILED);
        }
        return;
    }

    struct PendingPrompt *p = sel.prompt;
    bool attached = false;
    if (p->parent.kind != WIN_UI_PARENT_NONE) {
        if (!win_app_ui_attach(p->app, &p->parent, p->serial))
            return;
        attached = true;
        p->owns_ui_token = false;
    } else {
        if (!win_app_ui_acquire(p->app, WIN_UI_PROMPT, p->serial))
            return;
        p->owns_ui_token = true;
    }

    if (p->kind == PROMPT_INFO) {
        p->view_generation = 1;
        HWND parent_hwnd = attached ? p->parent.hwnd : NULL;
        p->hwnd = win_info_dialog_open(parent_hwnd, p->info_view,
                                       p->serial, p->view_generation,
                                       info_action_callback, p->app);
        if (!p->hwnd) {
            if (p->owns_ui_token)
                win_app_ui_release(p->app, WIN_UI_PROMPT, p->serial);
            else
                win_app_ui_detach(p->app, p->serial);
            choose_prompt(p, PROMPT_PRESENT_FAILED);
            return;
        }
        p->holds_frame = true;
        frame_for_prompts(p->app, +1);
        return;
    }

    static bool registered;
    if (!registered) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = prompt_proc_w;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"PuTTYTabPrompt";
        RegisterClassW(&wc);
        registered = true;
    }

    UINT cp = p->codepage ? p->codepage : CP_ACP;
    wchar_t *wtitle = dup_mb_to_wc(cp, p->title ? p->title : "PuTTY");
    wchar_t *wmessage = dup_mb_to_wc(cp, p->message ? p->message : "");

    HWND parent_hwnd = attached ? p->parent.hwnd : NULL;
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"PuTTYTabPrompt",
        wtitle ? wtitle : L"PuTTY",
        WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, 520, 260,
        parent_hwnd, NULL, GetModuleHandleW(NULL), p);
    sfree(wtitle);
    if (!hwnd) {
        sfree(wmessage);
        if (p->owns_ui_token)
            win_app_ui_release(p->app, WIN_UI_PROMPT, p->serial);
        else
            win_app_ui_detach(p->app, p->serial);
        choose_prompt(p, PROMPT_PRESENT_FAILED);
        return;
    }
    p->hwnd = hwnd;
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HWND edit = CreateWindowExW(
        0, L"EDIT", wmessage ? wmessage : L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP |
        ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
        12, 12, 480, 150, hwnd, NULL, GetModuleHandleW(NULL), NULL);
    sfree(wmessage);
    if (font && edit)
        SendMessageW(edit, WM_SETFONT, (WPARAM)font, FALSE);

    if (p->b1) {
        wchar_t *wb1 = dup_mb_to_wc(CP_ACP, p->b1);
        HWND b = CreateWindowExW(
            0, L"BUTTON", wb1 ? wb1 : L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            12, 180, 140, 26, hwnd, (HMENU)(INT_PTR)p->id1,
            GetModuleHandleW(NULL), NULL);
        sfree(wb1);
        if (b && font)
            SendMessageW(b, WM_SETFONT, (WPARAM)font, FALSE);
    }
    if (p->b2) {
        wchar_t *wb2 = dup_mb_to_wc(CP_ACP, p->b2);
        HWND b = CreateWindowExW(
            0, L"BUTTON", wb2 ? wb2 : L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            170, 180, 140, 26, hwnd, (HMENU)(INT_PTR)p->id2,
            GetModuleHandleW(NULL), NULL);
        sfree(wb2);
        if (b && font)
            SendMessageW(b, WM_SETFONT, (WPARAM)font, FALSE);
    }
    if (p->b3) {
        wchar_t *wb3 = dup_mb_to_wc(CP_ACP, p->b3);
        HWND b = CreateWindowExW(
            0, L"BUTTON", wb3 ? wb3 : L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            330, 180, 140, 26, hwnd, (HMENU)(INT_PTR)p->id3,
            GetModuleHandleW(NULL), NULL);
        sfree(wb3);
        if (b && font)
            SendMessageW(b, WM_SETFONT, (WPARAM)font, FALSE);
    }
    p->holds_frame = true;
    frame_for_prompts(p->app, +1);
}

static struct PendingPrompt *new_prompt(WinGuiSeat *wgs, PromptKind kind,
                                        SeatDialogText *text)
{
    struct PendingPrompt *p = snew(struct PendingPrompt);
    memset(p, 0, sizeof(*p));
    p->serial = next_serial++;
    if (next_serial == 0)
        next_serial = 1;
    p->tab_id = wgs->tab_id;
    p->generation = wgs->attempt_generation;
    p->kind = kind;
    p->app = wgs->app;
    p->wgs = wgs;
    p->codepage = CP_ACP;
    p->text = copy_dialog_text(text);
    build_message(p->text, &p->message, &p->title);
    if (nprompts >= promptcap) {
        size_t n = promptcap ? promptcap * 2 : 4;
        prompts = sresize(prompts, n, struct PendingPrompt *);
        promptcap = n;
    }
    prompts[nprompts++] = p;
    win_app_refresh_enabled(p->app);
    return p;
}

void win_app_notice(WinApp *app, const char *title, const char *message)
{
    win_app_dialog_notice(app, NULL, title, message);
}

void win_app_dialog_notice(WinApp *app, HWND owner, const char *title, const char *message)
{
    WinUiParentIdentity parent = win_app_ui_snapshot_parent(app, owner);

    /* Coalesce identical consecutive/duplicate pending notices for the same owner */
    for (size_t i = 0; i < nprompts; i++) {
        struct PendingPrompt *cand = prompts[i];
        if (cand && !cand->answered && !cand->cancelled &&
            cand->kind == PROMPT_NOTICE && cand->app == app &&
            cand->parent.kind == parent.kind && cand->parent.hwnd == parent.hwnd &&
            cand->parent.epoch == parent.epoch &&
            strcmp(cand->title ? cand->title : "", title ? title : "PuTTY") == 0 &&
            strcmp(cand->message ? cand->message : "", message ? message : "") == 0) {
            return;
        }
    }

    struct PendingPrompt *p = snew(struct PendingPrompt);
    memset(p, 0, sizeof(*p));
    p->serial = next_serial++;
    if (next_serial == 0)
        next_serial = 1;
    p->app = app;
    p->kind = PROMPT_NOTICE;
    p->parent = parent;
    p->codepage = CP_ACP;
    p->title = dupstr(title ? title : "PuTTY");
    p->message = dupstr(message ? message : "");
    if (nprompts >= promptcap) {
        size_t n = promptcap ? promptcap * 2 : 4;
        prompts = sresize(prompts, n, struct PendingPrompt *);
        promptcap = n;
    }
    prompts[nprompts++] = p;
    win_app_refresh_enabled(app);
    show_prompt(p, "OK", IDOK, NULL, 0, NULL, 0);
}

void win_app_request_about(WinApp *app, HWND owner)
{
    if (!app)
        return;
    WinUiParentIdentity parent = win_app_ui_snapshot_parent(app, owner);

    /* Check if an about dialog is already queued or displayed for this owner */
    for (size_t i = 0; i < nprompts; i++) {
        struct PendingPrompt *cand = prompts[i];
        bool match = false;
        if (cand && !cand->answered && !cand->cancelled &&
            cand->kind == PROMPT_INFO && cand->app == app &&
            cand->parent.kind == parent.kind && cand->parent.hwnd == parent.hwnd) {
            if (parent.kind == WIN_UI_PARENT_DRAFT) {
                match = (cand->parent.generation == parent.generation);
            } else if (parent.kind == WIN_UI_PARENT_RECONFIG) {
                match = (cand->parent.token == parent.token &&
                         cand->parent.epoch == parent.epoch &&
                         cand->parent.generation == parent.generation);
            } else if (parent.kind == WIN_UI_PARENT_CA) {
                match = (cand->parent.epoch == parent.epoch);
            } else if (parent.kind == WIN_UI_PARENT_NONE) {
                match = true;
            }
        }
        if (match) {
            if (cand->hwnd)
                SetForegroundWindow(cand->hwnd);
            return;
        }
    }

    struct PendingPrompt *p = snew(struct PendingPrompt);
    memset(p, 0, sizeof(*p));
    p->serial = next_serial++;
    if (next_serial == 0)
        next_serial = 1;
    p->app = app;
    p->kind = PROMPT_INFO;
    p->parent = parent;
    p->info_view = WIN_INFO_VIEW_ABOUT;
    p->view_generation = 1;
    if (nprompts >= promptcap) {
        size_t n = promptcap ? promptcap * 2 : 4;
        prompts = sresize(prompts, n, struct PendingPrompt *);
        promptcap = n;
    }
    prompts[nprompts++] = p;
    win_app_refresh_enabled(app);
    win_app_post_lifecycle_present(app);
}

void win_prompt_cancel_owner(WinApp *app, const WinUiParentIdentity *parent)
{
    if (!app || !parent || parent->kind == WIN_UI_PARENT_NONE)
        return;
    for (size_t i = 0; i < nprompts; ) {
        struct PendingPrompt *p = prompts[i];
        bool match = false;
        if (p && p->app == app && p->parent.kind == parent->kind && p->parent.hwnd == parent->hwnd) {
            if (parent->kind == WIN_UI_PARENT_DRAFT) {
                match = (p->parent.generation == parent->generation);
            } else if (parent->kind == WIN_UI_PARENT_RECONFIG) {
                match = (p->parent.token == parent->token &&
                         p->parent.epoch == parent->epoch &&
                         p->parent.generation == parent->generation);
            } else if (parent->kind == WIN_UI_PARENT_CA) {
                match = (p->parent.epoch == parent->epoch);
            }
        }
        if (match) {
            p->ssh_cb = NULL;
            p->log_cb = NULL;
            p->cbctx = NULL;
            destroy_prompt_hwnd(p);
            if (p->holds_frame) {
                p->holds_frame = false;
                frame_for_prompts(app, -1);
            }
            if (p->owns_ui_token)
                win_app_ui_release(app, WIN_UI_PROMPT, p->serial);
            else
                win_app_ui_detach(app, p->serial);
            forget_prompt(p);
            continue;
        }
        i++;
    }
}

/* Called at final root shutdown, after consumers are detached. */
void win_prompt_shutdown(WinApp *app)
{
    for (size_t i = 0; i < nprompts; ) {
        struct PendingPrompt *p = prompts[i];
        if (p->app != app) { i++; continue; }
        p->ssh_cb = NULL;
        p->log_cb = NULL;
        destroy_prompt_hwnd(p);
        if (p->holds_frame) open_prompts--;
        if (p->owns_ui_token)
            win_app_ui_release(app, WIN_UI_PROMPT, p->serial);
        else
            win_app_ui_detach(app, p->serial);
        forget_prompt(p);
    }
    if (!nprompts) {
        sfree(prompts);
        prompts = NULL;
        promptcap = 0;
    }
}

static void prompt_hostkey(
    WinGuiSeat *wgs, const char *host, int port, const char *keytype,
    const char *keystr, SeatDialogText *text, const char *help,
    void (*callback)(void *ctx, SeatPromptResult result), void *cbctx)
{
    (void)help;
    struct PendingPrompt *p = new_prompt(wgs, PROMPT_HOST, text);
    p->host = dupstr(host ? host : "");
    p->keytype = dupstr(keytype ? keytype : "");
    p->keystr = dupstr(keystr ? keystr : "");
    p->port = port;
    p->ssh_cb = callback;
    p->cbctx = cbctx;
    show_prompt(p, "Accept", IDC_HK_ACCEPT, "Connect Once", IDC_HK_ONCE,
                "Cancel", IDCANCEL);
}

static void prompt_weak(
    WinGuiSeat *wgs, SeatDialogText *text, bool cached,
    void (*callback)(void *ctx, SeatPromptResult result), void *cbctx)
{
    (void)cached;
    struct PendingPrompt *p = new_prompt(wgs, PROMPT_WEAK, text);
    p->ssh_cb = callback;
    p->cbctx = cbctx;
    show_prompt(p, "Yes", IDYES, "No", IDNO, NULL, 0);
}

static void prompt_log(
    WinGuiSeat *wgs, Filename *filename,
    void (*callback)(void *ctx, int result), void *cbctx)
{
    struct PendingPrompt *p = new_prompt(wgs, PROMPT_LOG, NULL);
    p->log_cb = callback;
    p->cbctx = cbctx;
    p->codepage = CP_UTF8;
    sfree(p->message);
    p->message = filename
        ? dupprintf("The session log file \"%s\" already exists.\r\n"
                    "Yes wipes it, No appends, Cancel disables logging.",
                    filename->utf8path ? filename->utf8path : "")
        : dupstr("The session log file already exists.");
    show_prompt(p, "Yes", IDYES, "No", IDNO, "Cancel", IDCANCEL);
}

static void prompt_cancel(WinGuiSeat *wgs, void *cbctx)
{
    for (size_t i = 0; i < nprompts; ) {
        struct PendingPrompt *p = prompts[i];
        if (!p || p->cbctx != cbctx || (wgs && p->wgs != wgs)) {
            i++;
            continue;
        }
        /* Teardown invalidates the consumer synchronously; only root retires
         * the owned UI. Also queue answered-before-cancel: serial lookup makes
         * duplicate retirement harmless. */
        if (!p->cancelled) {
            p->cancelled = true;
            p->ssh_cb = NULL;
            p->log_cb = NULL;
            p->cbctx = NULL;
            win_app_enqueue_prompt(p->app, p->serial, IDCANCEL);
        }
        i++;
    }
}

static const struct WinGuiPromptFns tab_prompt_fns = {
    .hostkey = prompt_hostkey,
    .weak = prompt_weak,
    .logappend = prompt_log,
    .cancel = prompt_cancel,
};

const struct WinGuiPromptFns *win_tab_prompt_fns(void)
{
    return &tab_prompt_fns;
}

void win_app_cancel_prompts(WinApp *app, void *cbctx)
{
    (void)app;
    prompt_cancel(NULL, cbctx);
}

void win_app_deliver_prompt(WinApp *app, uint64_t serial, int result)
{
    struct PendingPrompt *p = prompt_by_serial(serial);
    if (!p)
        return;
    destroy_prompt_hwnd(p);
    bool cancelled = p->cancelled;
    uint64_t tab_id = p->tab_id;
    uint64_t generation = p->generation;
    WinGuiSeat *wgs = win_app_seat(app, tab_id);
    bool live = wgs && !wgs->destroying &&
        wgs->attempt_generation == generation;
    if (p->holds_frame) {
        p->holds_frame = false;
        frame_for_prompts(p->app, -1);
    }
    if (p->owns_ui_token)
        win_app_ui_release(app, WIN_UI_PROMPT, p->serial);
    else
        win_app_ui_detach(app, p->serial);

    void (*ssh_cb)(void *, SeatPromptResult) = p->ssh_cb;
    void (*log_cb)(void *, int) = p->log_cb;
    void *cbctx = p->cbctx;
    PromptKind kind = p->kind;
    char *host = p->host, *keytype = p->keytype, *keystr = p->keystr;
    int port = p->port;
    p->host = p->keytype = p->keystr = NULL;
    p->ssh_cb = NULL;
    p->log_cb = NULL;
    forget_prompt(p);
    win_app_refresh_enabled(app);
    if (cancelled || !live) {
        sfree(host);
        sfree(keytype);
        sfree(keystr);
        return;
    }
    if (kind == PROMPT_LOG) {
        int mapped = 0;
        if (result == IDYES)
            mapped = 2;
        else if (result == IDNO)
            mapped = 1;
        if (log_cb)
            log_cb(cbctx, mapped);
    } else if (ssh_cb) {
        if (result == PROMPT_PRESENT_FAILED) {
            ssh_cb(cbctx, SPR_SW_ABORT("Unable to create the security prompt"));
            sfree(host);
            sfree(keytype);
            sfree(keystr);
            return;
        }
        if (kind == PROMPT_HOST && result == IDC_HK_ACCEPT)
            store_host_key(&wgs->seat, host, port, keytype, keystr);
        if (result == IDC_HK_ACCEPT || result == IDC_HK_ONCE || result == IDYES)
            ssh_cb(cbctx, SPR_OK);
        else {
            wgs->user_cancelled = true;
            ssh_cb(cbctx, SPR_USER_ABORT);
        }
    }
    sfree(host);
    sfree(keytype);
    sfree(keystr);
}

#ifdef PUTTY_INSTANCE_TEST
bool win_prompt_test_snapshot(WinApp *app, uint64_t serial, WinPromptTestSnapshot *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    struct PendingPrompt *p = prompt_by_serial(serial);
    if (!p || (app && p->app != app))
        return false;
    out->serial = p->serial;
    out->tab_id = p->tab_id;
    out->generation = p->generation;
    out->kind = (int)p->kind;
    out->hwnd = p->hwnd;
    out->holds_frame = p->holds_frame;
    out->owns_ui_token = p->owns_ui_token;
    out->parent = p->parent;
    out->info_view = (int)p->info_view;
    out->view_generation = p->view_generation;
    out->has_pending_view_switch = p->has_pending_view_switch;
    return true;
}

bool win_prompt_test_snapshot_by_hwnd(WinApp *app, HWND hwnd, WinPromptTestSnapshot *out)
{
    if (!hwnd || !out)
        return false;
    memset(out, 0, sizeof(*out));
    for (size_t i = 0; i < nprompts; i++) {
        struct PendingPrompt *p = prompts[i];
        if (p && p->hwnd == hwnd && (!app || p->app == app))
            return win_prompt_test_snapshot(app, p->serial, out);
    }
    return false;
}
#endif
