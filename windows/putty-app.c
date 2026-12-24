#include <stdio.h>
#include <string.h>

#include "putty.h"
#include "storage.h"
#include "putty-rc.h"
#include "win-gui-seat.h"

#include <commctrl.h>
#include "putty-app.h"
#include "putty-instance.h"
#include "putty-admission.h"
#include "putty-tab-end.h"
#include "putty-clipboard.h"
#include "terminal.h"

#define WM_PUTTY_LAUNCH (WM_APP + 70)
#define APP_MENU_NEW    0x0020
#define APP_MENU_DUP    0x0030
#define APP_MENU_RESTART 0x0040
#define APP_MENU_RECONF 0x0050
#define APP_MENU_LOG    0x0010
#define APP_MENU_EXIT   0x0061
#define APP_MENU_CLOSE  0x0071

typedef enum AppOpKind {
    APP_OP_LAUNCH,
    APP_OP_CLOSE,
    APP_OP_END,
    APP_OP_EXIT,
    APP_OP_NEW,
    APP_OP_DUP,
    APP_OP_RESTART,
    APP_OP_SAVED,
    APP_OP_PASTE,
    APP_OP_CONFIG,
    APP_OP_PROMPT,
    APP_OP_PRESENT,
    APP_OP_RECONF,
    APP_OP_RECONF_APPLY,
    APP_OP_FINISH,
    APP_OP_CONFIRM,
    APP_OP_CONFIRM_COMMIT,
    APP_OP_CA,
    APP_OP_ACTIVATE,
    APP_OP_CYCLE,
    APP_OP_MOVE_TAB,
    APP_OP_CONFIG_ADVANCE,
    APP_OP_EFFECT,
    APP_OP_GEOMETRY,
    APP_OP_FULLSCREEN,
    APP_OP_COMMAND,
    APP_OP_FRAME,
    APP_OP_UI_VIEW_RESULT,
    APP_OP_DPI,
    APP_OP_SYSCOLORCHANGE
} AppOpKind;

struct AppOp {
    AppOpKind kind;
    WinLaunchRequest *req;
    uint64_t tab_id;
    uint64_t generation;
    uint64_t epoch;
    WinClipItem *paste;
    char *name;
    Conf *conf;
    bool confirmed;
    int cols, rows;
    RECT rect;
    uint64_t prompt_serial;
    int prompt_result;
    void (*continuation)(void *);
    void *continuation_ctx;
    void (*continuation_discard)(void *);
};

/* One coordinator retains the user-modal token until its own root commit. */
typedef struct WinUiTransaction {
    WinUiTransactionKind active;
    uint64_t token;
    uint64_t epoch;
    uint64_t child_serial;
    size_t pending;
    bool committing_confirm;
    bool confirm_is_exit;
    uint64_t confirm_tab_id;
    HWND confirm_hwnd;
} WinUiTransaction;

typedef enum WinDraftState {
    DRAFT_IDLE, DRAFT_OPEN, DRAFT_FINISH_PENDING, DRAFT_COMMIT_PENDING
} WinDraftState;

typedef struct WinDemoJob {
    struct WinDemoJob *next;
    WinApp *app;
    uint64_t tab_id, generation;
    bool fired, cancelled;
    Filename *output;
} WinDemoJob;

struct WinApp {
    HINSTANCE inst;
    HWND hwnd;
    HWND tabs;
    HWND close_btn;
    HMENU menu;
    HMENU saved_menu;
    WinGuiSeat **seats;
    size_t nseats, seatcap;
    WinGuiSeat *active;
    HWND config_hwnd;
    WinLaunchRequest **config_queue;
    size_t config_count, config_cap;
    WinLaunchRequest *draft_req;
    WinDraftState draft_state;
    bool exit_pending;
    bool quitting;
    int modal_depth;
    struct AppOp *ops;
    size_t nop, opcap;
    struct AppOp *completions;
    size_t ncomp, compcap;
    CRITICAL_SECTION op_lock;
    bool op_ready;
    int hover_tab;
    WNDPROC tab_orig;
    bool confirm_open;
    bool reconfig_open;
    bool in_executor;
    int dispatch_depth;
    WinUiTransaction ui;
    WinAppEffects effects;
    uint64_t pressed_close_id;
    uint64_t drag_tab_id;      /* tab under a held left button, or 0 */
    int drag_start_x;
    bool dragging;             /* moved past the system drag threshold */
    HWND reconfig_hwnd;
    uint64_t reconfig_tab;
    uint64_t reconfig_gen;
    bool reconfig_finishing;
    HWND ca_hwnd;
    bool ca_finishing;
    int ui_dpi;
    HFONT tab_font;
    int tab_font_dpi;
    int tab_item_w, tab_item_h;
    bool in_layout;
    bool fullscreen;
    bool dispatching_command;
    WINDOWPLACEMENT fullscreen_restore;
    WinClipMailbox *clipboard;
    WinDemoJob *demo_jobs;
    uint64_t draft_generation;
    uint64_t app_instance;
    int pending_dpi_ops;
};

static uint64_t next_app_instance = 1;
static WinApp *the_app;
static bool barrier_up(WinApp *app);
static void refresh_enabled(WinApp *app);
static void open_confirm(WinApp *app, bool is_exit, uint64_t id, const char *text);

static WinGuiSeat *seat_by_id(WinApp *app, uint64_t id)
{
    if (!app || id == 0)
        return NULL;
    for (size_t i = 0; i < app->nseats; i++)
        if (app->seats[i] && win_tab_id(app->seats[i]) == id &&
            !app->seats[i]->destroying)
            return app->seats[i];
    return NULL;
}

static void free_op(struct AppOp *op)
{
    if (!op)
        return;
    if (op->req)
        win_launch_request_free(op->req);
    if (op->conf)
        conf_free(op->conf);
    win_clip_free(op->paste);
    sfree(op->name);
    if (op->continuation_discard)
        op->continuation_discard(op->continuation_ctx);
    memset(op, 0, sizeof(*op));
}

static bool completion_kind(AppOpKind kind)
{
    /* Prompt delivery only. Creating a session is never a completion. */
    return kind == APP_OP_PROMPT || kind == APP_OP_FINISH ||
        kind == APP_OP_CONFIRM || kind == APP_OP_UI_VIEW_RESULT;
}

static void enqueue_op(WinApp *app, struct AppOp op)
{
    if (!app || !app->op_ready) {
        free_op(&op);
        return;
    }
    EnterCriticalSection(&app->op_lock);
    if (op.kind == APP_OP_RECONF || op.kind == APP_OP_CA)
        app->ui.pending++;
    if (completion_kind(op.kind)) {
        if (app->ncomp >= app->compcap) {
            size_t n = app->compcap ? app->compcap * 2 : 8;
            app->completions = sresize(app->completions, n, struct AppOp);
            app->compcap = n;
        }
        app->completions[app->ncomp++] = op;
    } else {
        if (app->nop >= app->opcap) {
            size_t n = app->opcap ? app->opcap * 2 : 8;
            app->ops = sresize(app->ops, n, struct AppOp);
            app->opcap = n;
        }
        app->ops[app->nop++] = op;
    }
    LeaveCriticalSection(&app->op_lock);
    if (op.kind == APP_OP_RECONF || op.kind == APP_OP_CA)
        refresh_enabled(app);
}

static void enqueue_continuation(WinApp *app, AppOpKind kind,
                                  void (*fn)(void *), void *ctx,
                                  void (*discard)(void *))
{
    if (!fn) {
        if (discard) discard(ctx);
        return;
    }
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = kind;
    op.continuation = fn;
    op.continuation_ctx = ctx;
    op.continuation_discard = discard;
    enqueue_op(app, op);
}

void win_app_enqueue_completion(WinApp *app, void (*fn)(void *), void *ctx,
                                void (*discard)(void *))
{
    enqueue_continuation(app, APP_OP_FINISH, fn, ctx, discard);
}

void win_app_enqueue_effect(WinApp *app, void (*fn)(void *), void *ctx,
                            void (*discard)(void *))
{
    enqueue_continuation(app, APP_OP_EFFECT, fn, ctx, discard);
}

void win_app_post_completion(WinApp *app, uint64_t serial, int result)
{
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_PROMPT;
    op.prompt_serial = serial;
    op.prompt_result = result;
    enqueue_op(app, op);
}

void win_app_post_ui_view_result(WinApp *app, uint64_t serial, uint64_t view_gen, int action)
{
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_UI_VIEW_RESULT;
    op.prompt_serial = serial;
    op.generation = view_gen;
    op.prompt_result = action;
    enqueue_op(app, op);
}

void win_app_post_lifecycle_present(WinApp *app)
{
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_PRESENT;
    enqueue_op(app, op);
}

static void app_notify_window_state(WinApp *app)
{
    if (!app || !app->hwnd || !IsWindow(app->hwnd))
        return;
    bool minimised = IsIconic(app->hwnd) != FALSE;
    RECT r;
    bool got_rect = GetWindowRect(app->hwnd, &r) != FALSE;
    int w = got_rect ? (r.right - r.left) : 0;
    int h = got_rect ? (r.bottom - r.top) : 0;

    for (size_t i = 0; i < app->nseats; i++) {
        WinGuiSeat *wgs = app->seats[i];
        if (wgs && wgs->term) {
            term_notify_minimised(wgs->term, minimised);
            if (w > 0 && h > 0)
                term_notify_window_size_pixels(wgs->term, w, h);
        }
    }
}

static void app_unify_tab_widths(WinApp *app, int strip_width);

static void app_layout(WinApp *app)
{
    if (!app->hwnd || app->in_layout)
        return;
    if (IsIconic(app->hwnd)) {
        app_notify_window_state(app);
        return;
    }
    app->in_layout = true;
    RECT rc;
    GetClientRect(app->hwnd, &rc);
    int dpi = 96;
    if (app->hwnd) {
        typedef UINT (WINAPI *GetDpiFn)(HWND);
        GetDpiFn get_dpi = (GetDpiFn)GetProcAddress(
            GetModuleHandleA("user32.dll"), "GetDpiForWindow");
        if (get_dpi) {
            UINT got = get_dpi(app->hwnd);
            if (got >= 96)
                dpi = (int)got;
        }
    }
    app->ui_dpi = dpi;
    if (app->tabs && app->tab_font_dpi != dpi) {
        NONCLIENTMETRICSW metrics = {sizeof(metrics)};
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
            HDC dc = GetDC(NULL);
            int system_dpi = dc ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
            if (dc) ReleaseDC(NULL, dc);
            metrics.lfMenuFont.lfHeight = MulDiv(metrics.lfMenuFont.lfHeight, dpi, system_dpi);
            HFONT font = CreateFontIndirectW(&metrics.lfMenuFont);
            if (font) {
                SendMessageW(app->tabs, WM_SETFONT, (WPARAM)font, FALSE);
                if (app->tab_font) DeleteObject(app->tab_font);
                app->tab_font = font;
                app->tab_font_dpi = dpi;
            }
        }
    }
    int tab_h = 0;
    if (app->tabs) {
        app_unify_tab_widths(app, rc.right);
        RECT display = {0, 0, rc.right, rc.bottom};
        TabCtrl_AdjustRect(app->tabs, FALSE, &display);
        tab_h = display.top;
        SetWindowPos(app->tabs, NULL, 0, 0, rc.right, tab_h, SWP_NOZORDER);
    }
    int x = 0, y = tab_h, w = rc.right, h = rc.bottom - tab_h;
    if (h < 0)
        h = 0;
    for (size_t i = 0; i < app->nseats; i++)
        win_tab_fit(app->seats[i], x, y, w, h);
    app->in_layout = false;
    app_notify_window_state(app);
}

bool win_app_dispatching_command(WinApp *app)
{
    return app && app->in_executor && app->dispatching_command;
}

void win_app_request_command(WinApp *app, WinGuiSeat *wgs, unsigned command)
{
    struct AppOp op = {0};
    op.kind = APP_OP_COMMAND;
    op.tab_id = win_tab_id(wgs);
    op.generation = win_tab_generation(wgs);
    op.cols = command;
    enqueue_op(app, op);
}

bool win_app_is_fullscreen(WinApp *app) { return app && app->fullscreen; }

void win_app_request_frame(WinApp *app, WinGuiSeat *wgs,
                           WinFrameAction action, int x, int y)
{
    struct AppOp op = {0};
    op.kind = APP_OP_FRAME;
    op.tab_id = win_tab_id(wgs);
    op.generation = win_tab_generation(wgs);
    op.epoch = action;
    op.cols = x;
    op.rows = y;
    enqueue_op(app, op);
}

void win_app_request_fullscreen(WinApp *app, WinGuiSeat *wgs)
{
    struct AppOp op = {0};
    op.kind = APP_OP_FULLSCREEN;
    op.tab_id = win_tab_id(wgs);
    op.generation = win_tab_generation(wgs);
    enqueue_op(app, op);
}

void win_app_request_geometry(WinApp *app, WinGuiSeat *wgs, int cols, int rows)
{
    struct AppOp op = {0};
    op.kind = APP_OP_GEOMETRY;
    op.tab_id = win_tab_id(wgs);
    op.generation = win_tab_generation(wgs);
    op.cols = cols;
    op.rows = rows;
    enqueue_op(app, op);
}

/* Non-protocol path: the originating request was acknowledged at enqueue. */
void win_app_apply_geometry_origin(WinApp *app, WinGuiSeat *wgs, int cols, int rows, WinGeometryOrigin origin)
{
    if (!app || !app->hwnd || !wgs || !wgs->term_hwnd || cols < 1 || rows < 1)
        return;
    int action = conf_get_int(wgs->conf, CONF_resize_action);
    if (origin == WIN_GEOM_REMOTE && action == RESIZE_DISABLED)
        return;

    MONITORINFO mi = {sizeof(mi)};
    if (GetMonitorInfo(MonitorFromWindow(app->hwnd, MONITOR_DEFAULTTONEAREST), &mi) &&
        (cols > (mi.rcMonitor.right - mi.rcMonitor.left) / 4 ||
         rows > (mi.rcMonitor.bottom - mi.rcMonitor.top) / 6))
        return;

    cols = max(15, cols);
    bool zoomed_or_full = app->fullscreen || IsZoomed(app->hwnd);

    if (action == RESIZE_FONT || (action == RESIZE_EITHER && zoomed_or_full) || zoomed_or_full) {
        if (wgs->term)
            term_size(wgs->term, rows, cols, conf_get_int(wgs->conf, CONF_savelines));
        win_tab_fit_grid(wgs);
        return;
    }

    RECT frame, child;
    GetWindowRect(app->hwnd, &frame);
    GetClientRect(wgs->term_hwnd, &child);
    int border = conf_get_int(wgs->conf, CONF_window_border);
    int width = frame.right - frame.left - child.right +
        cols * wgs->font_width + 2 * border;
    int height = frame.bottom - frame.top - child.bottom +
        rows * wgs->font_height + 2 * border;

    if (!zoomed_or_full)
        SetWindowPos(app->hwnd, NULL, 0, 0, width, height,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    app_layout(app);
}

void win_app_apply_geometry(WinApp *app, WinGuiSeat *wgs, int cols, int rows)
{
    win_app_apply_geometry_origin(app, wgs, cols, rows, WIN_GEOM_REMOTE);
}

static void demo_free(void *ctx)
{
    WinDemoJob *job = ctx;
    WinDemoJob **p = &job->app->demo_jobs;
    while (*p && *p != job) p = &(*p)->next;
    if (*p) *p = job->next;
    expire_timer_context(job);
    filename_free(job->output);
    sfree(job);
}

static void demo_capture(void *ctx)
{
    WinDemoJob *job = ctx;
    WinApp *app = job->app;
    HWND target = NULL;
    WinGuiSeat *target_wgs = NULL;
    if (!job->cancelled && job->tab_id) {
        WinGuiSeat *wgs = seat_by_id(app, job->tab_id);
        if (wgs && win_tab_generation(wgs) == job->generation) {
            target = wgs->term_hwnd;
            target_wgs = wgs;
        }
    } else if (!job->cancelled && app->draft_generation == job->generation &&
               app->draft_state == DRAFT_OPEN) {
        target = app->config_hwnd;
    }
    if (target) {
        char *err = NULL;
        if (app->effects.screenshot) {
            err = app->effects.screenshot(target, filename_to_wstr(job->output));
        } else if (target_wgs) {
            err = win_tab_render_client(target_wgs, job->output);
        } else {
            err = win_capture_dialog(target, job->output);
        }
        if (err) {
            win_app_notice(app, "Demo screenshot failure", err);
            sfree(err);
        }
    }
    demo_free(job);
}

static void demo_timer(void *ctx, unsigned long now)
{
    WinDemoJob *job = ctx;
    (void)now;
    job->fired = true;
    win_app_enqueue_effect(job->app, demo_capture, job, demo_free);
}

void win_app_schedule_demo(WinApp *app, WinGuiSeat *wgs,
                           const wchar_t *path, const WinLaunchContext *ctx)
{
    if (!app || !path || !*path) return;
    wchar_t *absolute = win_launch_absolutise(ctx, path);
    if (!absolute) {
        win_app_notice(app, "Demo screenshot failure", "Invalid output path");
        return;
    }
    WinDemoJob *job = snew(WinDemoJob);
    memset(job, 0, sizeof(*job));
    job->app = app;
    job->tab_id = win_tab_id(wgs);
    job->generation = wgs ? win_tab_generation(wgs) : app->draft_generation;
    job->output = filename_from_wstr(absolute);
    sfree(absolute);
    job->next = app->demo_jobs;
    app->demo_jobs = job;
    schedule_timer(TICKSPERSEC, demo_timer, job);
}

static void demo_cancel(WinApp *app, uint64_t id)
{
    WinDemoJob *job = app->demo_jobs;
    while (job) {
        WinDemoJob *next = job->next;
        if (job->tab_id == id) {
            job->cancelled = true;
            expire_timer_context(job);
            if (!job->fired) demo_free(job);
        }
        job = next;
    }
}

static int tab_index_of(WinApp *app, WinGuiSeat *wgs)
{
    for (size_t i = 0; i < app->nseats; i++)
        if (app->seats[i] == wgs)
            return (int)i;
    return -1;
}

static void app_retitle(WinApp *app)
{
    const wchar_t *title = app->active ? win_tab_title(app->active) : NULL;
    if (title && title[0])
        SetWindowTextW(app->hwnd, title);
    else
        SetWindowTextW(app->hwnd, L"PuTTY");
}

/* Sizes shared by the width calculation, the close cross and its hit
 * target. close_pad is the gap between the cross and the tab edge; the tab
 * border is drawn inside the item, so this has to be wider than the border.
 * slack stops DrawText from ellipsizing a title that measured equal to the
 * text rectangle. */
struct TabStripMetrics {
    int pad_left, gap, close_w, close_pad, vpad;
    int min_w, max_w, height, slack;
};

static struct TabStripMetrics tab_strip_metrics(const WinApp *app)
{
    int dpi = app && app->ui_dpi >= 96 ? app->ui_dpi : 96;
    struct TabStripMetrics m;
    m.pad_left = MulDiv(8, dpi, 96);
    m.gap = MulDiv(4, dpi, 96);
    m.close_w = MulDiv(16, dpi, 96);
    m.close_pad = MulDiv(8, dpi, 96);
    m.vpad = MulDiv(5, dpi, 96);
    m.min_w = MulDiv(72, dpi, 96);
    m.max_w = MulDiv(220, dpi, 96);
    m.height = MulDiv(26, dpi, 96);
    m.slack = 2;
    return m;
}

/* Width of the widest title in the strip, measured with the tab font. */
static int app_tab_title_extent(WinApp *app)
{
    if (!app->tabs)
        return 0;
    HDC dc = GetDC(app->tabs);
    if (!dc)
        return 0;
    HGDIOBJ old = app->tab_font ? SelectObject(dc, app->tab_font) : NULL;
    int widest = 0;
    for (size_t i = 0; i < app->nseats; i++) {
        const wchar_t *title = win_tab_title(app->seats[i]);
        wchar_t buf[160];
        _snwprintf(buf, lenof(buf), L"%s%s",
                   app->seats[i]->attention ? L"! " : L"",
                   title ? title : L"Terminal");
        buf[lenof(buf) - 1] = 0;
        SIZE sz;
        if (GetTextExtentPoint32W(dc, buf, (int)wcslen(buf), &sz) &&
            sz.cx > widest)
            widest = sz.cx;
    }
    if (old)
        SelectObject(dc, old);
    ReleaseDC(app->tabs, dc);
    return widest;
}

/* Titles have different lengths. Without a shared item size the tab control
 * sizes each tab to its text, so the strip looks uneven. Give every tab the
 * same width, wide enough for the longest title but not wider, so two or
 * three tabs do not stretch across the whole strip. A crowded strip falls
 * back to an equal share and scrolls rather than shrinking to nothing. */
static void app_unify_tab_widths(WinApp *app, int strip_width)
{
    if (!app->tabs || app->nseats == 0 || strip_width <= 0)
        return;
    struct TabStripMetrics m = tab_strip_metrics(app);
    int width = app_tab_title_extent(app) + m.pad_left + m.gap +
        m.close_w + m.close_pad + m.slack;
    if (width < m.min_w)
        width = m.min_w;
    if (width > m.max_w)
        width = m.max_w;
    if ((long)width * (long)app->nseats > strip_width) {
        int share = strip_width / (int)app->nseats;
        width = share < m.min_w ? m.min_w : share;
    }
    int height = m.height;
    if (width == app->tab_item_w && height == app->tab_item_h)
        return;
    SendMessageW(app->tabs, TCM_SETITEMSIZE, 0, MAKELPARAM(width, height));
    app->tab_item_w = width;
    app->tab_item_h = height;
}

/* Insert or overwrite one strip item from the seat at the same index. */
static void app_put_tab_item(WinApp *app, size_t i, UINT msg)
{
    TCITEMW item;
    memset(&item, 0, sizeof(item));
    item.mask = TCIF_TEXT | TCIF_PARAM;
    const wchar_t *title = win_tab_title(app->seats[i]);
    wchar_t buf[160];
    _snwprintf(buf, lenof(buf), L"%s%s",
               app->seats[i]->attention ? L"! " : L"",
               title ? title : L"Terminal");
    buf[lenof(buf) - 1] = 0;
    item.pszText = buf;
    item.lParam = (LPARAM)win_tab_id(app->seats[i]);
    SendMessageW(app->tabs, msg, (WPARAM)i, (LPARAM)&item);
}

static void app_refresh_tabs(WinApp *app)
{
    if (!app->tabs)
        return;
    TabCtrl_DeleteAllItems(app->tabs);
    app->tab_item_w = app->tab_item_h = 0;
    for (size_t i = 0; i < app->nseats; i++) {
        app_put_tab_item(app, i, TCM_INSERTITEMW);
        if (app->seats[i] == app->active)
            TabCtrl_SetCurSel(app->tabs, (int)i);
    }
    RECT frame;
    if (app->hwnd && GetClientRect(app->hwnd, &frame))
        app_unify_tab_widths(app, frame.right);
}

static void app_policy(WinApp *app, WinGuiSeat *wgs)
{
    if (!wgs || !wgs->conf || !app->hwnd)
        return;
    LONG_PTR style = GetWindowLongPtr(app->hwnd, GWL_STYLE);
    bool resizable = conf_get_int(wgs->conf, CONF_resize_action) != RESIZE_DISABLED;
    /* Never reintroduce furniture into the existing fullscreen frame. */
    if ((style & WS_CAPTION) == WS_CAPTION) {
        if (resizable) style |= WS_THICKFRAME | WS_MAXIMIZEBOX;
        else style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
        SetWindowLongPtr(app->hwnd, GWL_STYLE, style);
    }
    EnableMenuItem(GetSystemMenu(app->hwnd, FALSE), SC_SIZE,
                   MF_BYCOMMAND | (resizable ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(GetSystemMenu(app->hwnd, FALSE), SC_MAXIMIZE,
                   MF_BYCOMMAND | (resizable && !app->fullscreen ? MF_ENABLED : MF_GRAYED));
    for (size_t i = 0; i < app->nseats; i++) {
        for (size_t j = 0; j < lenof(app->seats[i]->popup_menus); j++) {
            HMENU menu = app->seats[i]->popup_menus[j].menu;
            if (!menu) continue;
            CheckMenuItem(menu, 0x0180, MF_BYCOMMAND |
                          (app->fullscreen ? MF_CHECKED : MF_UNCHECKED));
            EnableMenuItem(menu, 0x0180, MF_BYCOMMAND |
                           (conf_get_int(app->seats[i]->conf, CONF_resize_action) != RESIZE_DISABLED ||
                            app->fullscreen ? MF_ENABLED : MF_GRAYED));
        }
    }
    SetWindowPos(app->hwnd,
                 conf_get_bool(wgs->conf, CONF_alwaysontop) ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (wgs->term_hwnd) {
        LONG_PTR child = GetWindowLongPtr(wgs->term_hwnd, GWL_STYLE);
        if (conf_get_bool(wgs->conf, app->fullscreen ?
                          CONF_scrollbar_in_fullscreen : CONF_scrollbar)) child |= WS_VSCROLL;
        else child &= ~WS_VSCROLL;
        SetWindowLongPtr(wgs->term_hwnd, GWL_STYLE, child);
        LONG_PTR edge = GetWindowLongPtr(wgs->term_hwnd, GWL_EXSTYLE);
        if (conf_get_bool(wgs->conf, CONF_sunken_edge)) edge |= WS_EX_CLIENTEDGE;
        else edge &= ~WS_EX_CLIENTEDGE;
        SetWindowLongPtr(wgs->term_hwnd, GWL_EXSTYLE, edge);
        SetWindowPos(wgs->term_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    app_layout(app);
}

static void app_activate(WinApp *app, WinGuiSeat *wgs)
{
    app->active = wgs;
    app_policy(app, wgs);
    if (wgs && wgs->has_pending_resize) {
        int cols = wgs->pending_cols;
        int rows = wgs->pending_rows;
        bool is_reconfig = wgs->pending_resize_is_reconfig;
        wgs->has_pending_resize = false;
        wgs->pending_resize_is_reconfig = false;
        wgs->pending_cols = wgs->pending_rows = 0;
        win_app_apply_geometry_origin(app, wgs, cols, rows,
                                      is_reconfig ? WIN_GEOM_RECONFIG : WIN_GEOM_REMOTE);
        if (wgs->term)
            term_size(wgs->term, rows, cols, conf_get_int(wgs->conf, CONF_savelines));
        wgs->preserve_accepted_grid = false;
        win_tab_reconcile(wgs);
    } else if (wgs) {
        wgs->preserve_accepted_grid = false;
    }
    for (size_t i = 0; i < app->nseats; i++)
        win_tab_activate(app->seats[i], app->seats[i] == wgs);
    int idx = tab_index_of(app, wgs);
    if (idx >= 0 && app->tabs)
        TabCtrl_SetCurSel(app->tabs, idx);
    app_retitle(app);
    if (wgs && wgs->term_hwnd)
        SetFocus(wgs->term_hwnd);
}

/* Select the next (step 1) or previous (step -1) tab, wrapping round. */
static void app_cycle_tab(WinApp *app, int step)
{
    int n = (int)app->nseats;
    int idx = tab_index_of(app, app->active);
    if (idx < 0 || n < 2)
        return;
    app_activate(app, app->seats[(idx + step + n) % n]);
}

/* Reorder in place. Rebuilding the strip would reset its scroll position
 * and move the tabs under a pointer that is still dragging. */
static void app_move_tab(WinApp *app, WinGuiSeat *wgs, int to)
{
    int from = tab_index_of(app, wgs);
    if (from < 0)
        return;
    to = max(0, min(to, (int)app->nseats - 1));
    if (from == to)
        return;
    int step = to > from ? 1 : -1;
    for (int i = from; i != to; i += step)
        app->seats[i] = app->seats[i + step];
    app->seats[to] = wgs;
    if (!app->tabs)
        return;
    for (int i = min(from, to); i <= max(from, to); i++)
        app_put_tab_item(app, (size_t)i, TCM_SETITEMW);
    int active = tab_index_of(app, app->active);
    if (active >= 0)
        TabCtrl_SetCurSel(app->tabs, active);
    InvalidateRect(app->tabs, NULL, TRUE);
}

/* Size the shared frame from this session's configured rows and columns.
 * Only the sole tab does this: the frame is created at a fixed 900x600 before
 * any Conf exists, but a later tab must not snap that frame or refit the
 * sessions already in it. The caller holds the geometry guard across the
 * first fit so the configured font and grid survive long enough to measure. */
static void app_size_frame_to_conf(WinApp *app, WinGuiSeat *wgs)
{
    if (!app || !app->hwnd || !wgs || !wgs->conf || !wgs->term_hwnd)
        return;
    if (app->fullscreen || IsZoomed(app->hwnd) || IsIconic(app->hwnd))
        return;
    if (wgs->font_width < 1 || wgs->font_height < 1)
        return;

    int cols = conf_get_int(wgs->conf, CONF_width);
    int rows = conf_get_int(wgs->conf, CONF_height);
    if (cols < 1 || rows < 1)
        return;
    int border = conf_get_int(wgs->conf, CONF_window_border);
    if (border < 0)
        border = 0;

    RECT frame, child;
    if (!GetWindowRect(app->hwnd, &frame) || !GetClientRect(wgs->term_hwnd, &child))
        return;
    int child_w = child.right - child.left;
    int child_h = child.bottom - child.top;
    int width = (frame.right - frame.left) - child_w +
        cols * wgs->font_width + 2 * border;
    int height = (frame.bottom - frame.top) - child_h +
        rows * wgs->font_height + 2 * border;
    if (width < 1)
        width = 1;
    if (height < 1)
        height = 1;

    bool have_limit = false;
    int max_w = 0, max_h = 0;
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfo(MonitorFromWindow(app->hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        max_w = mi.rcWork.right - mi.rcWork.left;
        max_h = mi.rcWork.bottom - mi.rcWork.top;
        if (max_w > 0 && max_h > 0) {
            have_limit = true;
            if (width > max_w)
                width = max_w;
            if (height > max_h)
                height = max_h;
        }
    }

    SetWindowPos(app->hwnd, NULL, 0, 0, width, height,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    /* The tab strip can change height after the frame width changes, so a
     * single measurement can still be one cell short. Each pass grows the
     * short axis only, and a clamped axis does not block the other. */
    for (int pass = 0; pass < 3; pass++) {
        if (!GetWindowRect(app->hwnd, &frame) || !GetClientRect(wgs->term_hwnd, &child))
            return;
        int have_w = (child.right - child.left) - 2 * border;
        int have_h = (child.bottom - child.top) - 2 * border;
        int fit_cols = have_w > 0 ? have_w / wgs->font_width : 0;
        int fit_rows = have_h > 0 ? have_h / wgs->font_height : 0;
        int grow_w = fit_cols < cols ? (cols - fit_cols) * wgs->font_width : 0;
        int grow_h = fit_rows < rows ? (rows - fit_rows) * wgs->font_height : 0;
        int cur_w = frame.right - frame.left;
        int cur_h = frame.bottom - frame.top;
        int new_w = cur_w;
        int new_h = cur_h;
        if (grow_w && (!have_limit || cur_w + grow_w <= max_w))
            new_w = cur_w + grow_w;
        if (grow_h && (!have_limit || cur_h + grow_h <= max_h))
            new_h = cur_h + grow_h;
        if (new_w == cur_w && new_h == cur_h)
            break;
        SetWindowPos(app->hwnd, NULL, 0, 0, new_w, new_h,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

/* RESIZE_DISABLED does not refit the grid during reconcile. If the work area
 * clamped the frame, shrink the grid to the visible client instead of
 * leaving columns past the edge. A client that can hold the configured grid
 * is left alone. */
static void app_fit_locked_grid(WinGuiSeat *wgs)
{
    if (!wgs || !wgs->term || !wgs->term_hwnd || !wgs->conf)
        return;
    if (conf_get_int(wgs->conf, CONF_resize_action) != RESIZE_DISABLED)
        return;
    if (wgs->font_width < 1 || wgs->font_height < 1)
        return;
    RECT child;
    if (!GetClientRect(wgs->term_hwnd, &child))
        return;
    int border = conf_get_int(wgs->conf, CONF_window_border);
    if (border < 0)
        border = 0;
    int cols = (child.right - child.left - 2 * border) / wgs->font_width;
    int rows = (child.bottom - child.top - 2 * border) / wgs->font_height;
    if (cols < 1)
        cols = 1;
    if (rows < 1)
        rows = 1;
    if (cols < wgs->term->cols || rows < wgs->term->rows)
        term_size(wgs->term, rows, cols,
                  conf_get_int(wgs->conf, CONF_savelines));
    /* Recompute the padding around the smaller grid. RESIZE_DISABLED will
     * not change the size again. */
    win_tab_reconcile(wgs);
}

static void app_add_tab(WinApp *app, WinGuiSeat *wgs)
{
    if (app->nseats >= app->seatcap) {
        size_t ncap = app->seatcap ? app->seatcap * 2 : 8;
        app->seats = sresize(app->seats, ncap, WinGuiSeat *);
        app->seatcap = ncap;
    }
    app->seats[app->nseats++] = wgs;
    app_refresh_tabs(app);
    /* The first tab establishes the frame. Further tabs keep it. */
    bool establish = app->nseats == 1 && wgs->term_hwnd &&
        !app->fullscreen && !IsZoomed(app->hwnd) && !IsIconic(app->hwnd);
    if (establish)
        wgs->geometry_commit_in_progress = true;
    app_activate(app, wgs);
    if (establish)
        app_size_frame_to_conf(app, wgs);
    wgs->geometry_commit_in_progress = false;
    app_layout(app);
    if (establish)
        app_fit_locked_grid(wgs);
    app_notify_window_state(app);
}

static void app_remove_tab(WinApp *app, WinGuiSeat *wgs)
{
    int idx = tab_index_of(app, wgs);
    if (idx < 0)
        return;
    bool was_active = app->active == wgs;
    memmove(app->seats + idx, app->seats + idx + 1,
            (app->nseats - idx - 1) * sizeof(*app->seats));
    app->nseats--;
    if (was_active)
        app->active = app->nseats ? app->seats[idx < (int)app->nseats ? idx : (int)app->nseats - 1] : NULL;
    demo_cancel(app, win_tab_id(wgs));
    app->effects.destroy(wgs);
    app_refresh_tabs(app);
    if (app->active)
        app_activate(app, app->active);
    app_layout(app);
    app_retitle(app);
    if (!app->active && app->fullscreen && !app->quitting)
        win_app_request_fullscreen(app, NULL);
}

static bool any_live(WinApp *app)
{
    for (size_t i = 0; i < app->nseats; i++)
        if (app->effects.is_live(app->seats[i]))
            return true;
    return false;
}

static void app_open_conf(WinApp *app, Conf *conf, WinLaunchContext *ctx,
                          char *password, const char *demo_in,
                          const wchar_t *demo_out)
{
    assert(app && app->in_executor);
    assert(!toplevel_callback_running());
    char *err = NULL;
    WinGuiSeat *wgs = app->effects.create(app, app->hwnd, conf, ctx, password,
                                     demo_in, demo_out, &err);
    if (!wgs) {
        if (err) {
            win_app_notice(app, "PuTTY", err);
            sfree(err);
        }
        return;
    }
    app_add_tab(app, wgs);
}

static void config_done(void *vapp, bool accepted, Conf *conf);

static void dispatch_finish(HWND hwnd, void (*fn)(void *), void *ctx)
{
    if (the_app) {
        if (hwnd == the_app->config_hwnd) {
            the_app->draft_state = DRAFT_FINISH_PENDING;
        } else if (hwnd == the_app->reconfig_hwnd) {
            the_app->reconfig_finishing = true;
        } else if (hwnd == the_app->ca_hwnd) {
            the_app->ca_finishing = true;
        }
        refresh_enabled(the_app);
    }
    if (hwnd && IsWindow(hwnd))
        EnableWindow(hwnd, FALSE); /* non-draft duplicate submit guard */

    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_FINISH;
    op.continuation = fn;
    op.continuation_ctx = ctx;
    enqueue_op(the_app, op);
}

static void dispatch_notice(const char *title, const char *message)
{
    win_app_notice(the_app, title, message);
}

static void dispatch_dialog_notice(HWND owner, const char *title, const char *message)
{
    win_app_dialog_notice(the_app, owner, title, message);
}

static void dispatch_about(HWND owner)
{
    win_app_request_about(the_app, owner);
}

static void dispatch_ca(void)
{
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_CA;
    enqueue_op(the_app, op);
}

static void ca_done(void *ctx, bool accepted, Conf *conf)
{
    (void)accepted;
    if (conf) conf_free(conf);
    WinApp *app = ctx;
    WinUiParentIdentity parent;
    memset(&parent, 0, sizeof(parent));
    parent.kind = WIN_UI_PARENT_CA;
    parent.hwnd = app->ca_hwnd;
    parent.epoch = app->ui.epoch;
    win_prompt_cancel_owner(app, &parent);

    app->ca_hwnd = NULL;
    app->ca_finishing = false;
    win_app_ui_release(app, WIN_UI_CA, 0);
    win_app_post_lifecycle_present(app);
}

static bool prepare_finish(HWND hwnd, Conf *candidate)
{
    WinApp *app = the_app;
    assert(app && app->in_executor);
    if (hwnd != app->config_hwnd)
        return true;
    char *err = NULL;
    if (win_launch_prepare_draft(app->draft_req, candidate, &err))
        return true;
    /* Preserve this dialog and its live Conf while the copied error notice
     * goes through the same modal transaction coordinator. */
    app->draft_state = DRAFT_OPEN;
    win_app_notice(app, "PuTTY configuration", err ? err : "Unable to admit configuration");
    sfree(err);
    return false;
}

static void before_destroy_hook(HWND hwnd)
{
    WinApp *app = the_app;
    if (!app || !hwnd)
        return;
    WinUiParentIdentity id = win_app_ui_snapshot_parent(app, hwnd);
    if (id.kind != WIN_UI_PARENT_NONE)
        win_prompt_cancel_owner(app, &id);
}

static void show_next_config(WinApp *app)
{
    if (!app || app->config_hwnd)
        return;
    if (app->config_count == 0) {
        app->draft_state = DRAFT_IDLE;
        return;
    }
    WinLaunchRequest *next = app->config_queue[0];
    memmove(app->config_queue, app->config_queue + 1,
            (app->config_count - 1) * sizeof(*app->config_queue));
    app->config_count--;
    app->draft_req = next;
    Conf *initial = conf_new();
    do_defaults(NULL, initial);
    char *load_err = NULL;
    if (!win_launch_request_load_conf(next, &initial, &load_err)) {
        win_app_notice(app, "PuTTY", load_err ? load_err : "Invalid queued configuration");
        sfree(load_err);
        conf_free(initial);
        config_done(app, false, NULL);
        return;
    }
    app->config_hwnd = win_new_config_open(
        app->hwnd, initial, true, false, config_done, app);
    conf_free(initial);
    if (!app->config_hwnd) {
        win_app_notice(app, "PuTTY", "Unable to create the configuration window");
        config_done(app, false, NULL);
    } else {
        app->draft_state = DRAFT_OPEN;
        app->draft_generation++;
        if (app->draft_req && app->draft_req->action == WIN_LAUNCH_DEMO_CONFIG)
            win_app_schedule_demo(app, NULL, app->draft_req->demo_output,
                                  app->draft_req->ctx);
    }
}

static void config_done(void *vapp, bool accepted, Conf *conf)
{
    WinApp *app = (WinApp *)vapp;
    demo_cancel(app, 0);
    WinUiParentIdentity parent;
    memset(&parent, 0, sizeof(parent));
    parent.kind = WIN_UI_PARENT_DRAFT;
    parent.hwnd = app->config_hwnd;
    parent.generation = app->draft_generation;
    win_prompt_cancel_owner(app, &parent);

    app->draft_generation++;
    app->draft_state = DRAFT_COMMIT_PENDING;
    app->config_hwnd = NULL;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_CONFIG;
    op.confirmed = accepted;
    op.req = app->draft_req;
    app->draft_req = NULL;
    /* Admission and snapshot swap happened before destroying the editor. */
    if (accepted)
        op.conf = conf;
    else if (conf)
        conf_free(conf);
    enqueue_op(app, op);
}

static void app_show_config(WinApp *app, Conf *initial, bool queue_request,
                            WinLaunchRequest *req)
{
    if (app->draft_state != DRAFT_IDLE ||
        (app->config_hwnd && IsWindow(app->config_hwnd))) {
        if (queue_request && req) {
            if (app->config_count >= app->config_cap) {
                size_t n = app->config_cap ? app->config_cap * 2 : 4;
                app->config_queue = sresize(app->config_queue, n, WinLaunchRequest *);
                app->config_cap = n;
            }
            app->config_queue[app->config_count++] = req;
        }
        ShowWindow(app->config_hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(app->config_hwnd);
        return;
    }
    if (queue_request)
        app->draft_req = req;
    if (!initial) {
        initial = conf_new();
        do_defaults(NULL, initial);
        app->config_hwnd = win_new_config_open(
            app->hwnd, initial, true, false, config_done, app);
        conf_free(initial);
    } else {
        app->config_hwnd = win_new_config_open(
            app->hwnd, initial, true, false, config_done, app);
    }
    if (!app->config_hwnd) {
        win_app_notice(app, "PuTTY", "Unable to create the configuration window");
        config_done(app, false, NULL);
    } else {
        app->draft_state = DRAFT_OPEN;
        app->draft_generation++;
        if (app->draft_req && app->draft_req->action == WIN_LAUNCH_DEMO_CONFIG)
            win_app_schedule_demo(app, NULL, app->draft_req->demo_output,
                                  app->draft_req->ctx);
    }
}

static void handle_request(WinApp *app, WinLaunchRequest *req)
{
    if (req->ctx && req->ctx->restrict_acl)
        restrict_process_acl();
    switch (req->action) {
      case WIN_LAUNCH_ERROR:
        win_app_notice(app, "PuTTY", req->error ? req->error : "Invalid launch request");
        win_launch_request_free(req);
        break;
      case WIN_LAUNCH_SHOW_NEW_CONFIG: {
        Conf *conf = conf_new();
        do_defaults(NULL, conf);
        if (app->draft_state != DRAFT_IDLE ||
            (app->config_hwnd && IsWindow(app->config_hwnd))) {
            ShowWindow(app->config_hwnd, SW_SHOWNORMAL);
            SetForegroundWindow(app->config_hwnd);
            win_launch_request_free(req);
        } else {
            app_show_config(app, conf, true, req);
        }
        conf_free(conf);
        break;
      }
      case WIN_LAUNCH_SHOW_PREFILLED_CONFIG:
      case WIN_LAUNCH_DEMO_CONFIG: {
        Conf *conf = conf_new();
        do_defaults(NULL, conf);
        char *load_err = NULL;
        if (!win_launch_request_load_conf(req, &conf, &load_err)) {
            win_app_notice(app, "PuTTY", load_err ? load_err : "Invalid launch configuration");
            sfree(load_err);
            conf_free(conf);
            win_launch_request_free(req);
            break;
        }
        app_show_config(app, conf, true, req);
        conf_free(conf);
        break;
      }
      case WIN_LAUNCH_OPEN_SESSION:
      case WIN_LAUNCH_DEMO_TERMINAL: {
        if (req->action == WIN_LAUNCH_DEMO_TERMINAL && !req->demo_input_utf8) {
            win_app_notice(app, "PuTTY", "Demo terminal launch request missing input data");
            win_launch_request_free(req);
            break;
        }
        Conf *conf = conf_new();
        do_defaults(NULL, conf);
        char *load_err = NULL;
        if (!win_launch_request_load_conf(req, &conf, &load_err)) {
            sfree(load_err);
            win_app_notice(app, "PuTTY", "The launch request did not contain a session");
            conf_free(conf);
            win_launch_request_free(req);
            break;
        }
        char *password = req->password;
        req->password = NULL;
        WinLaunchContext *ctx = req->ctx;
        req->ctx = NULL;
        const char *demo = req->demo_input_utf8;
        req->demo_input_utf8 = NULL;
        wchar_t *shot = req->demo_output;
        req->demo_output = NULL;
        app_open_conf(app, conf, ctx, password, demo, shot);
        win_launch_context_free(ctx);
        sfree((void *)demo);
        sfree(shot);
        conf_free(conf);
        win_launch_request_free(req);
        break;
      }
      case WIN_LAUNCH_CLEANUP:
        win_launch_request_free(req);
        if (any_live(app)) {
            win_app_notice(app, "PuTTY", "PuTTY will not clean up session data while a session is live.");
        } else {
            open_confirm(app, false, UINT64_MAX,
                         "This will remove saved sessions and random seed data.\n"
                         "Are you sure you want to continue?");
        }
        break;
      case WIN_LAUNCH_SHOW_PGP_FINGERPRINTS:
        win_app_notice(app, "PGP fingerprints",
            "PuTTY Master Key as of " PGP_MASTER_KEY_YEAR " (" PGP_MASTER_KEY_DETAILS "):\n"
            PGP_MASTER_KEY_FP "\n\nPrevious Master Key (" PGP_PREV_MASTER_KEY_YEAR
            ", " PGP_PREV_MASTER_KEY_DETAILS "):\n" PGP_PREV_MASTER_KEY_FP);
        win_launch_request_free(req);
        break;
      case WIN_LAUNCH_SHOW_HOST_CA:
        win_launch_request_free(req);
        if (has_ca_config_box)
            dispatch_ca();
        else
            win_app_notice(app, "PuTTY", "Host CA configuration is not available.");
        break;
      default:
        win_launch_request_free(req);
        break;
    }
}

static void drain_cb(WinLaunchRequest *req, void *ctx)
{
    WinApp *app = (WinApp *)ctx;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_LAUNCH;
    op.req = req;
    enqueue_op(app, op);
}

static void open_confirm(WinApp *app, bool is_exit, uint64_t id, const char *text);

static void app_request_exit(WinApp *app, bool confirmed)
{
    if (app->quitting)
        return;
    if (any_live(app) && !confirmed) {
        if (app->exit_pending)
            return;
        open_confirm(app, true, 0,
                     "Are you sure you want to close all live sessions?");
        return;
    }
    app->exit_pending = false;
    app->quitting = true;
    while (app->nseats)
        app_remove_tab(app, app->seats[0]);
    DestroyWindow(app->hwnd);
}

static int tab_hit(WinApp *app, POINT pt)
{
    if (!app || !app->tabs)
        return -1;
    TCHITTESTINFO hit;
    hit.pt = pt;
    hit.flags = 0;
    return (int)SendMessageW(app->tabs, TCM_HITTEST, 0, (LPARAM)&hit);
}

/* Where the close cross is drawn, and therefore where it is clickable. */
static RECT tab_close_rect(WinApp *app, RECT item)
{
    struct TabStripMetrics m = tab_strip_metrics(app);
    RECT r = item;
    r.right -= m.close_pad;
    r.left = r.right - m.close_w;
    r.top += m.vpad;
    r.bottom -= m.vpad;
    if (r.left < item.left)
        r.left = item.left;
    if (r.top > r.bottom)
        r.top = r.bottom;
    return r;
}

static bool point_on_close(WinApp *app, HWND tabs, int index, POINT pt)
{
    RECT rc;
    if (index < 0 || !TabCtrl_GetItemRect(tabs, index, &rc))
        return false;
    RECT close_rc = tab_close_rect(app, rc);
    return PtInRect(&close_rc, pt) != 0;
}

/* Ask for the held tab to take the place of whichever tab the pointer is
 * over. Only the horizontal position counts, so the pointer may wander off
 * the strip. Tabs share one width, so a moved tab ends up under the pointer
 * and does not bounce back. */
static void tab_drag_move(WinApp *app, HWND tabs, POINT pt)
{
    WinGuiSeat *wgs = seat_by_id(app, app->drag_tab_id);
    int from = wgs ? tab_index_of(app, wgs) : -1;
    if (from < 0)
        return;
    if (!app->dragging &&
        abs(pt.x - app->drag_start_x) <= GetSystemMetrics(SM_CXDRAG))
        return;
    app->dragging = true;

    RECT client, item;
    int last = (int)app->nseats - 1;
    if (!GetClientRect(tabs, &client) ||
        !TabCtrl_GetItemRect(tabs, from, &item))
        return;
    pt.x = max(client.left, min(pt.x, client.right - 1));
    pt.y = (item.top + item.bottom) / 2;
    int to = tab_hit(app, pt);
    if (to < 0 && TabCtrl_GetItemRect(tabs, last, &item) &&
        pt.x >= item.right)
        to = last;
    if (to < 0)
        return;

    /* Queue this even if the tab is already there: an earlier move may still
     * be waiting, and this one has to undo it. An idle move does nothing. */
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_MOVE_TAB;
    op.tab_id = app->drag_tab_id;
    op.cols = to;
    enqueue_op(app, op);
}

static LRESULT CALLBACK tab_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    WinApp *app = the_app;
    if (app && app->tab_orig) {
        if (msg == WM_MOUSEMOVE) {
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            int hit = tab_hit(app, pt);
            if (hit != app->hover_tab) {
                app->hover_tab = hit;
                InvalidateRect(hwnd, NULL, TRUE);
            }
            TRACKMOUSEEVENT track;
            memset(&track, 0, sizeof(track));
            track.cbSize = sizeof(track);
            track.dwFlags = TME_LEAVE;
            track.hwndTrack = hwnd;
            TrackMouseEvent(&track);
            if (app->drag_tab_id) {
                if ((wp & MK_LBUTTON) && IsWindowEnabled(app->hwnd))
                    tab_drag_move(app, hwnd, pt);
                else
                    ReleaseCapture(); /* WM_CAPTURECHANGED ends the drag */
            }
        } else if (msg == WM_MOUSELEAVE) {
            app->hover_tab = -1;
            InvalidateRect(hwnd, NULL, TRUE);
        } else if (msg == WM_LBUTTONDOWN) {
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            int hit = tab_hit(app, pt);
            if (hit >= 0 && (size_t)hit < app->nseats &&
                point_on_close(app, hwnd, hit, pt) && app->seats[hit]) {
                app->pressed_close_id = win_tab_id(app->seats[hit]);
                SetCapture(hwnd);
                return 0;
            }
            app->pressed_close_id = 0;
        } else if (msg == WM_LBUTTONUP) {
            if (app->pressed_close_id) {
                POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
                uint64_t id = app->pressed_close_id;
                app->pressed_close_id = 0;
                ReleaseCapture();
                WinGuiSeat *wgs = seat_by_id(app, id);
                int index = wgs ? tab_index_of(app, wgs) : -1;
                if (wgs && point_on_close(app, hwnd, index, pt))
                    win_app_request_close_tab(app, wgs);
                return 0;
            }
            if (app->drag_tab_id)
                ReleaseCapture();
        } else if (msg == WM_CAPTURECHANGED) {
            app->pressed_close_id = 0;
            app->drag_tab_id = 0;
            app->dragging = false;
        }
        /* A quick second press arrives as a double click. */
        bool press = msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK;
        POINT press_pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        int press_hit = press ? tab_hit(app, press_pt) : -1;
        LRESULT result = CallWindowProcW(app->tab_orig, hwnd, msg, wp, lp);
        if (press) {
            /* The control has selected the tab. Hold the mouse in case
             * this press turns into a drag. Selecting a clipped tab scrolls
             * the strip and can leave another tab under the pointer; do not
             * start a drag from there. */
            int hit = tab_hit(app, press_pt);
            if (hit >= 0 && hit == press_hit && (size_t)hit < app->nseats) {
                SetCapture(hwnd);
                app->drag_tab_id = win_tab_id(app->seats[hit]);
                app->drag_start_x = press_pt.x;
                app->dragging = false;
            }
        }
        /* Clicking the tab that is already selected does not send
         * TCN_SELCHANGE, so the tab control keeps the keyboard and
         * typed characters never reach the terminal. */
        if (msg == WM_LBUTTONUP && !app->pressed_close_id) {
            int sel = TabCtrl_GetCurSel(hwnd);
            if (sel >= 0 && (size_t)sel < app->nseats &&
                app->seats[sel] && app->seats[sel]->term_hwnd &&
                IsWindowVisible(app->seats[sel]->term_hwnd))
                SetFocus(app->seats[sel]->term_hwnd);
        }
        return result;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void win_app_apply_dpi_change(WinApp *app, int xdpi, int ydpi, const RECT *suggested)
{
    if (!app || !suggested)
        return;

    /* Enqueue DPI operation to execute strictly in root executor.
     * Mark seats' dpi_geometry_suppressed to suppress reconcile during the window
     * between receiving WM_DPICHANGED and the root operation draining.
     * Do NOT clear other operations' geometry_commit_in_progress guards. */
    app->pending_dpi_ops++;
    for (size_t i = 0; i < app->nseats; i++) {
        if (app->seats[i])
            app->seats[i]->dpi_geometry_suppressed = true;
    }

    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_DPI;
    op.cols = xdpi;
    op.rows = ydpi;
    op.rect = *suggested;
    enqueue_op(app, op);
}

/* Keyboard input is delivered only to the focused child. Dialogs and
 * security prompts disable the frame, and re-enabling it leaves focus on
 * the frame itself, which does not handle keys. */
static void focus_active_terminal(WinApp *app)
{
    if (!app || !app->hwnd || !IsWindowEnabled(app->hwnd))
        return;
    HWND term = app->active ? app->active->term_hwnd : NULL;
    if (!term || !IsWindow(term) || !IsWindowVisible(term))
        return;
    if (GetFocus() != term)
        SetFocus(term);
}

static LRESULT CALLBACK frame_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    WinApp *app = the_app;
    switch (msg) {
      case WM_SETFOCUS:
        focus_active_terminal(app);
        return 0;
      case WM_INITMENUPOPUP:
        if (app && (HMENU)wp == app->saved_menu)
            win_tab_fill_saved_menu(app->saved_menu);
        break;
      case WM_SIZE:
        if (app && app->active && app->active->fullscr_on_max)
            win_tab_frame_sized(app->active);
        app_layout(app);
        return 0;
      case WM_NOTIFY:
        if (app && app->tabs && ((LPNMHDR)lp)->hwndFrom == app->tabs &&
            ((LPNMHDR)lp)->code == TCN_SELCHANGE) {
            int sel = TabCtrl_GetCurSel(app->tabs);
            if (sel >= 0 && (size_t)sel < app->nseats) {
                struct AppOp op;
                memset(&op, 0, sizeof(op));
                op.kind = APP_OP_ACTIVATE;
                op.tab_id = win_tab_id(app->seats[sel]);
                op.generation = win_tab_generation(app->seats[sel]);
                enqueue_op(app, op);
            }
        }
        break;
      case WM_COMMAND:
        if (!app)
            break;
        switch (LOWORD(wp)) {
          case APP_MENU_NEW:
            win_app_show_new_config(app);
            return 0;
          case APP_MENU_EXIT:
            {
                struct AppOp op;
                memset(&op, 0, sizeof(op));
                op.kind = APP_OP_EXIT;
                enqueue_op(app, op);
            }
            return 0;
          case APP_MENU_CLOSE:
            if (app->active)
                win_app_request_close_tab(app, app->active);
            return 0;
          case APP_MENU_DUP:
            if (app->active)
                win_app_duplicate_tab(app, app->active);
            return 0;
          case APP_MENU_RESTART:
            if (app->active)
                win_app_request_restart(app, app->active);
            return 0;
          case APP_MENU_RECONF:
          case APP_MENU_LOG:
            if (app->active && app->active->term_hwnd)
                SendMessage(app->active->term_hwnd, WM_COMMAND, LOWORD(wp), 0);
            return 0;
          default:
            if (LOWORD(wp) >= 0x1000 && LOWORD(wp) < 0x5000) {
                const char *saved = win_tab_saved_session_at(LOWORD(wp));
                if (saved)
                    win_app_open_saved(app, saved);
                else if (app->active && app->active->term_hwnd)
                    SendMessage(app->active->term_hwnd, WM_COMMAND, LOWORD(wp), 0);
            }
            break;
        }
        break;
      case WM_PUTTY_LAUNCH:
        if (app)
            win_instance_drain(drain_cb, app);
        return 0;
      case WM_NETEVENT:
      case WM_DONE_WITH_SOCKET:
        winselgui_response(msg, wp, lp);
        return 0;
      case WM_DRAWITEM:
        if (app && app->tabs && ((DRAWITEMSTRUCT *)lp)->hwndItem == app->tabs) {
            DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT *)lp;
            int index = (int)di->itemID;
            RECT rc = di->rcItem;
            FillRect(di->hDC, &rc, (HBRUSH)(COLOR_BTNFACE + 1));
            if (index >= 0 && (size_t)index < app->nseats) {
                int saved = SaveDC(di->hDC);
                if (saved && app->tab_font)
                    SelectObject(di->hDC, app->tab_font);
                const wchar_t *title = win_tab_title(app->seats[index]);
                wchar_t buf[160];
                _snwprintf(buf, lenof(buf), L"%s%s",
                           app->seats[index]->attention ? L"! " : L"",
                           title ? title : L"Terminal");
                buf[lenof(buf) - 1] = 0;
                SetBkMode(di->hDC, TRANSPARENT);
                struct TabStripMetrics m = tab_strip_metrics(app);
                RECT close_rc = tab_close_rect(app, rc);
                RECT text = rc;
                text.left += m.pad_left;
                text.right = close_rc.left - m.gap;
                if (text.right < text.left)
                    text.right = text.left;
                DrawTextW(di->hDC, buf, -1, &text,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                          DT_END_ELLIPSIS | DT_NOPREFIX);
                if (index == app->hover_tab)
                    DrawTextW(di->hDC, L"\u00D7", -1, &close_rc,
                              DT_CENTER | DT_VCENTER | DT_SINGLELINE |
                              DT_NOPREFIX);
                if (saved)
                    RestoreDC(di->hDC, saved);
            }
            return TRUE;
        }
        break;
      case WM_DPICHANGED:
        if (app && lp) {
            RECT *suggested = (RECT *)lp;
            win_app_apply_dpi_change(app, LOWORD(wp), HIWORD(wp), suggested);
        }
        return 0;
      case WM_SYSCOLORCHANGE:
        if (app) {
            struct AppOp op;
            memset(&op, 0, sizeof(op));
            op.kind = APP_OP_SYSCOLORCHANGE;
            enqueue_op(app, op);
        }
        break;
      case WM_SYSCOMMAND:
        if (app && app->fullscreen && (wp & 0xFFF0) == SC_RESTORE) {
            win_app_request_fullscreen(app, app->active);
            return 0;
        }
        break;
      case WM_CLOSE:
        if (app) {
            struct AppOp op;
            memset(&op, 0, sizeof(op));
            op.kind = APP_OP_EXIT;
            enqueue_op(app, op);
        }
        return 0;
      case WM_DESTROY:
        if (app && app->quitting)
            PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void register_frame(HINSTANCE inst)
{
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = frame_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_APPWORKSPACE + 1);
    wc.lpszClassName = L"PuTTYTabFrame";
    wc.hIcon = LoadIcon(inst, MAKEINTRESOURCE(IDI_MAINICON));
    RegisterClassW(&wc);
}

#ifdef PUTTY_INSTANCE_TEST
static int test_fail_creation;
void win_app_test_fail_creation(int stage) { test_fail_creation = stage; }
#endif

WinApp *win_app_new(HINSTANCE inst)
{
    return win_app_new_with_effects(inst, NULL);
}

WinApp *win_app_new_with_effects(HINSTANCE inst, const WinAppEffects *effects)
{
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_TAB_CLASSES;
    InitCommonControlsEx(&icc);
    register_frame(inst);
    WinApp *app = snew(WinApp);
    memset(app, 0, sizeof(*app));
    app->app_instance = next_app_instance++;
    if (effects) app->effects = *effects;
    if (!app->effects.create) app->effects.create = win_tab_create;
    if (!app->effects.destroy) app->effects.destroy = win_tab_destroy;
    if (!app->effects.restart) app->effects.restart = win_tab_restart;
    if (!app->effects.apply_reconfig) app->effects.apply_reconfig = win_tab_apply_reconfig;
    if (!app->effects.stop) app->effects.stop = win_tab_stop_connection;
    if (!app->effects.is_live) app->effects.is_live = win_tab_is_live;
    the_app = app;
    win_modeless_finish_dispatch = dispatch_finish;
    win_modeless_prepare_finish = prepare_finish;
    win_modeless_before_destroy = before_destroy_hook;
    win_ca_config_dispatch = dispatch_ca;
    win_modeless_notice_dispatch = dispatch_notice;
    win_modeless_dialog_notice_dispatch = dispatch_dialog_notice;
    win_modeless_about_dispatch = dispatch_about;
    InitializeCriticalSection(&app->op_lock);
    app->op_ready = true;
    app->inst = inst;
    app->menu = CreateMenu();
    HMENU session = CreatePopupMenu();
    AppendMenuA(session, MF_ENABLED, APP_MENU_NEW, "Ne&w Connection...");
    app->saved_menu = CreatePopupMenu();
    AppendMenuA(session, MF_POPUP, (UINT_PTR)app->saved_menu, "Sa&ved Sessions");
    AppendMenuA(session, MF_ENABLED, APP_MENU_DUP, "&Duplicate Session");
    AppendMenuA(session, MF_ENABLED, APP_MENU_RESTART, "&Restart Session");
    AppendMenuA(session, MF_ENABLED, APP_MENU_RECONF, "Chan&ge Settings...");
    AppendMenuA(session, MF_ENABLED, APP_MENU_CLOSE, "&Close Tab");
    AppendMenuA(session, MF_SEPARATOR, 0, NULL);
    AppendMenuA(session, MF_ENABLED, APP_MENU_EXIT, "E&xit");
    AppendMenuA(app->menu, MF_POPUP, (UINT_PTR)session, "&Session");
    AppendMenuA(app->menu, MF_ENABLED, APP_MENU_LOG, "&Event Log");
#ifdef PUTTY_INSTANCE_TEST
    if (test_fail_creation == 1) goto create_failed;
#endif
    app->hwnd = CreateWindowExW(
        0, L"PuTTYTabFrame", L"PuTTY",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 900, 600,
        NULL, app->menu, inst, NULL);
    if (!app->hwnd) goto create_failed;
    app->clipboard = win_clip_new(app->hwnd);
    app->hover_tab = -1;
#ifdef PUTTY_INSTANCE_TEST
    if (test_fail_creation == 2) goto create_failed;
#endif
    app->tabs = CreateWindowExW(
        0, WC_TABCONTROLW, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | TCS_OWNERDRAWFIXED |
        TCS_FIXEDWIDTH | TCS_HOTTRACK,
        0, 0, 100, 100, app->hwnd, NULL, inst, NULL);
    if (!app->tabs) goto create_failed;
    SetLastError(0);
    app->tab_orig = (WNDPROC)SetWindowLongPtrW(
        app->tabs, GWLP_WNDPROC, (LONG_PTR)tab_proc);
    if (!app->tab_orig && GetLastError()) goto create_failed;
    ShowWindow(app->hwnd, SW_SHOWNORMAL);
    winselgui_set_hwnd(app->hwnd);
    win_instance_set_hwnd(app->hwnd);
    return app;

  create_failed:
    /* The frame owns its menu only after successful creation. No partially
     * constructed app may escape to the root loop or leave dispatch hooks. */
    win_clip_close(app->clipboard);
    if (app->hwnd) DestroyWindow(app->hwnd);
    else if (app->menu) DestroyMenu(app->menu);
    DeleteCriticalSection(&app->op_lock);
    sfree(app);
    the_app = NULL;
    win_modeless_finish_dispatch = NULL;
    win_modeless_prepare_finish = NULL;
    win_modeless_before_destroy = NULL;
    win_ca_config_dispatch = NULL;
    win_modeless_notice_dispatch = NULL;
    win_modeless_dialog_notice_dispatch = NULL;
    win_modeless_about_dispatch = NULL;
    return NULL;
}

HWND win_app_hwnd(WinApp *app) { return app ? app->hwnd : NULL; }

HWND win_app_config_hwnd(WinApp *app)
{
    return app ? app->config_hwnd : NULL;
}

wchar_t *win_app_picker_initial(HWND dialog, const wchar_t *path)
{
    const WinLaunchContext *ctx = NULL;
    WinApp *app = the_app;
    if (app && dialog == app->config_hwnd && app->draft_req) {
        ctx = app->draft_req->ctx;
    } else if (app && dialog == app->reconfig_hwnd) {
        WinGuiSeat *wgs = seat_by_id(app, app->reconfig_tab);
        if (wgs && win_tab_generation(wgs) == app->reconfig_gen)
            ctx = wgs->launch_ctx;
    }
    return win_launch_absolutise(ctx, path);
}

WinGuiSeat *win_app_seat(WinApp *app, uint64_t tab_id)
{
    return seat_by_id(app, tab_id);
}

void win_app_note_title(WinApp *app, WinGuiSeat *wgs)
{
    if (!app)
        return;
    if (app->tabs) {
        RECT frame;
        if (app->hwnd && GetClientRect(app->hwnd, &frame))
            app_unify_tab_widths(app, frame.right);
        InvalidateRect(app->tabs, NULL, TRUE);
    }
    if (wgs && app->active == wgs)
        app_retitle(app);
}

void win_app_enqueue_prompt(WinApp *app, uint64_t serial, int result)
{
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_PROMPT;
    op.prompt_serial = serial;
    op.prompt_result = result;
    enqueue_op(app, op);
}

static void refresh_enabled(WinApp *app);

WinUiParentIdentity win_app_ui_snapshot_parent(WinApp *app, HWND caller_hwnd)
{
    WinUiParentIdentity id;
    memset(&id, 0, sizeof(id));
    if (!app)
        return id;
    if (caller_hwnd && app->reconfig_hwnd &&
        (caller_hwnd == app->reconfig_hwnd || IsChild(app->reconfig_hwnd, caller_hwnd))) {
        id.kind = WIN_UI_PARENT_RECONFIG;
        id.hwnd = app->reconfig_hwnd;
        id.token = app->reconfig_tab;
        id.epoch = app->ui.epoch;
        id.generation = app->reconfig_gen;
        return id;
    }
    if (caller_hwnd && app->ca_hwnd &&
        (caller_hwnd == app->ca_hwnd || IsChild(app->ca_hwnd, caller_hwnd))) {
        id.kind = WIN_UI_PARENT_CA;
        id.hwnd = app->ca_hwnd;
        id.token = 0;
        id.epoch = app->ui.epoch;
        id.generation = 0;
        return id;
    }
    if (caller_hwnd && app->config_hwnd &&
        (caller_hwnd == app->config_hwnd || IsChild(app->config_hwnd, caller_hwnd))) {
        id.kind = WIN_UI_PARENT_DRAFT;
        id.hwnd = app->config_hwnd;
        id.generation = app->draft_generation;
        return id;
    }
    return id;
}

bool win_app_ui_parent_alive(WinApp *app, const WinUiParentIdentity *parent)
{
    if (!app || !parent || parent->kind == WIN_UI_PARENT_NONE)
        return false;
    if (parent->kind == WIN_UI_PARENT_RECONFIG) {
        return app->reconfig_open && !app->reconfig_finishing &&
            app->ui.active == WIN_UI_RECONFIG &&
            app->ui.token == parent->token &&
            app->ui.epoch == parent->epoch &&
            app->reconfig_gen == parent->generation &&
            app->reconfig_hwnd && IsWindow(app->reconfig_hwnd) &&
            app->reconfig_hwnd == parent->hwnd;
    }
    if (parent->kind == WIN_UI_PARENT_CA) {
        return !app->ca_finishing &&
            app->ui.active == WIN_UI_CA &&
            app->ui.epoch == parent->epoch &&
            app->ca_hwnd && IsWindow(app->ca_hwnd) &&
            app->ca_hwnd == parent->hwnd;
    }
    if (parent->kind == WIN_UI_PARENT_DRAFT) {
        return app->draft_state == DRAFT_OPEN &&
            app->draft_generation == parent->generation &&
            app->config_hwnd && IsWindow(app->config_hwnd) &&
            app->config_hwnd == parent->hwnd;
    }
    return false;
}

bool win_app_ui_can_acquire_prompt(WinApp *app)
{
    if (!app)
        return false;
    if (app->ui.active != WIN_UI_NONE)
        return false;
    if (app->confirm_open || app->reconfig_open || app->modal_depth > 0)
        return false;
    return true;
}

bool win_app_ui_can_attach(WinApp *app, const WinUiParentIdentity *parent, uint64_t child_serial)
{
    if (!app || !parent)
        return false;
    if (!win_app_ui_parent_alive(app, parent))
        return false;
    if (app->confirm_open || app->modal_depth > 0)
        return false;
    if (parent->kind == WIN_UI_PARENT_DRAFT) {
        /* A draft child requires the ordinary prompt transaction slot to be available,
         * so it cannot displace or coexist with an active transaction or another child. */
        if (app->ui.active != WIN_UI_NONE)
            return false;
    }
    if (app->ui.child_serial != 0 && app->ui.child_serial != child_serial)
        return false;
    return true;
}

bool win_app_ui_owns_slot(WinApp *app, bool owns_token, const WinUiParentIdentity *parent, uint64_t child_serial)
{
    if (!app)
        return false;
    if (parent && parent->kind != WIN_UI_PARENT_NONE) {
        if (!win_app_ui_parent_alive(app, parent))
            return false;
        return app->ui.child_serial == child_serial;
    }
    if (owns_token)
        return app->ui.active == WIN_UI_PROMPT && app->ui.token == child_serial;
    return false;
}

bool win_app_ui_attach(WinApp *app, const WinUiParentIdentity *parent, uint64_t child_serial)
{
    assert(app && app->in_executor);
    if (!win_app_ui_parent_alive(app, parent))
        return false;
    if (app->ui.child_serial != 0 && app->ui.child_serial != child_serial)
        return false;
    app->ui.child_serial = child_serial;
    refresh_enabled(app);
    return true;
}

void win_app_ui_detach(WinApp *app, uint64_t child_serial)
{
    assert(app && (app->in_executor || app->quitting));
    if (app->ui.child_serial == child_serial) {
        app->ui.child_serial = 0;
        refresh_enabled(app);
    }
}

bool win_app_ui_acquire(WinApp *app, WinUiTransactionKind kind, uint64_t token)
{
    assert(app && app->in_executor);
    if (app->ui.active != WIN_UI_NONE)
        return false;
    app->ui.active = kind;
    app->ui.token = token;
    app->ui.epoch++;
    if (app->ui.epoch == 0)
        app->ui.epoch = 1;
    app->ui.child_serial = 0;
    refresh_enabled(app);
    return true;
}

void win_app_ui_release(WinApp *app, WinUiTransactionKind kind, uint64_t token)
{
    assert(app && (app->in_executor || app->quitting));
    if (app->ui.active != kind || app->ui.token != token)
        return;
    app->ui.active = WIN_UI_NONE;
    app->ui.token = 0;
    app->ui.child_serial = 0;
    refresh_enabled(app);
}


static void reconfig_done(void *vapp, bool accepted, Conf *conf)
{
    WinApp *app = (WinApp *)vapp;
    WinUiParentIdentity parent;
    memset(&parent, 0, sizeof(parent));
    parent.kind = WIN_UI_PARENT_RECONFIG;
    parent.hwnd = app->reconfig_hwnd;
    parent.token = app->reconfig_tab;
    parent.epoch = app->ui.epoch;
    parent.generation = app->reconfig_gen;
    win_prompt_cancel_owner(app, &parent);

    app->reconfig_hwnd = NULL;
    app->reconfig_finishing = false;
    if (!accepted && conf) {
        conf_free(conf);
        conf = NULL;
    }
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_RECONF_APPLY;
    op.tab_id = app->reconfig_tab;
    op.generation = app->reconfig_gen;
    op.conf = conf;
    enqueue_op(app, op);
}

void win_app_request_reconfig(WinApp *app, WinGuiSeat *wgs)
{
    if (!app || !wgs)
        return;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_RECONF;
    op.tab_id = win_tab_id(wgs);
    op.generation = win_tab_generation(wgs);
    enqueue_op(app, op);
}

void win_app_submit(WinApp *app, WinLaunchRequest *req)
{
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_LAUNCH;
    op.req = req;
    enqueue_op(app, op);
}

/* Ctrl+Tab and Ctrl+Shift+Tab, typed in the terminal or the tab strip.
 * Alt is excluded because AltGr is reported as Ctrl+Alt. */
static bool filter_tab_switch(WinApp *app, MSG *msg)
{
    if (msg->message != WM_KEYDOWN || msg->wParam != VK_TAB ||
        GetKeyState(VK_CONTROL) >= 0 || GetKeyState(VK_MENU) < 0)
        return false;
    if (msg->hwnd != app->tabs &&
        !(app->active && msg->hwnd == app->active->term_hwnd))
        return false;
    if (IsWindowEnabled(app->hwnd)) {
        struct AppOp op;
        memset(&op, 0, sizeof(op));
        op.kind = APP_OP_CYCLE;
        op.cols = GetKeyState(VK_SHIFT) < 0 ? -1 : 1;
        enqueue_op(app, op);
    }
    return true;
}

static bool filter_message(WinApp *app, MSG *msg)
{
    if (app && filter_tab_switch(app, msg))
        return true;
    if (app && app->config_hwnd &&
        win_new_config_filter(app->config_hwnd, msg))
        return true;
    if (app && app->reconfig_hwnd &&
        win_reconfig_filter(app->reconfig_hwnd, msg))
        return true;
    if (app && win_ca_config_filter(msg))
        return true;
    if (app && win_prompt_filter(msg))
        return true;
    if (app && app->ui.confirm_hwnd &&
        (msg->hwnd == app->ui.confirm_hwnd || IsChild(app->ui.confirm_hwnd, msg->hwnd)) &&
        IsDialogMessageW(app->ui.confirm_hwnd, msg))
        return true;
    if (app && app->tabs && msg->hwnd == app->tabs)
        return IsDialogMessage(app->hwnd, msg) ? true : false;
    return false;
}

bool win_app_filter_message(WinApp *app, MSG *msg)
{
    if (!app) return false;
    app->dispatch_depth++;
    bool handled = filter_message(app, msg);
    app->dispatch_depth--;
    return handled;
}

void win_app_dispatch_message(WinApp *app, MSG *msg)
{
    app->dispatch_depth++;
    DispatchMessageW(msg);
    app->dispatch_depth--;
}

void win_app_shutdown(WinApp *app)
{
    if (!app)
        return;
    app->quitting = true;
    win_modeless_shutdown();
    app->op_ready = false;
    win_picker_shutdown();
    win_clip_close(app->clipboard);
    app->clipboard = NULL;
    win_instance_shutdown();
    EnterCriticalSection(&app->op_lock);
    struct AppOp *ops = app->ops, *completions = app->completions;
    size_t nop = app->nop, ncomp = app->ncomp;
    app->ops = NULL;
    app->completions = NULL;
    app->nop = app->ncomp = 0;
    LeaveCriticalSection(&app->op_lock);
    for (size_t i = 0; i < nop; i++) free_op(&ops[i]);
    for (size_t i = 0; i < ncomp; i++) free_op(&completions[i]);
    sfree(ops);
    sfree(completions);
    while (app->demo_jobs) demo_free(app->demo_jobs);
    DeleteCriticalSection(&app->op_lock);
    while (app->nseats)
        app_remove_tab(app, app->seats[0]);
    win_prompt_shutdown(app);
    if (app->ui.confirm_hwnd && IsWindow(app->ui.confirm_hwnd))
        DestroyWindow(app->ui.confirm_hwnd);
    if (app->hwnd && IsWindow(app->hwnd))
        DestroyWindow(app->hwnd);
    if (app->tab_font) DeleteObject(app->tab_font);
    if (app->draft_req)
        win_launch_request_free(app->draft_req);
    for (size_t i = 0; i < app->config_count; i++)
        win_launch_request_free(app->config_queue[i]);
    sfree(app->config_queue);
    sfree(app->ops);
    sfree(app->seats);
    sfree(app);
    the_app = NULL;
    win_modeless_finish_dispatch = NULL;
    win_modeless_prepare_finish = NULL;
    win_modeless_before_destroy = NULL;
    win_ca_config_dispatch = NULL;
    win_modeless_notice_dispatch = NULL;
    win_modeless_dialog_notice_dispatch = NULL;
    win_modeless_about_dispatch = NULL;
}

void win_app_request_restart(WinApp *app, WinGuiSeat *wgs)
{
    if (!app || !wgs || wgs->destroying) return;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_RESTART;
    op.tab_id = win_tab_id(wgs);
    op.generation = win_tab_generation(wgs);
    enqueue_op(app, op);
}

void win_app_request_close_tab(WinApp *app, WinGuiSeat *wgs)
{
    if (!app || !wgs || wgs->destroying)
        return;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_CLOSE;
    op.tab_id = win_tab_id(wgs);
    enqueue_op(app, op);
}

void win_app_on_remote_exit(WinApp *app, WinGuiSeat *wgs)
{
    if (!app || !wgs || wgs->destroying || wgs->decision_pending)
        return;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_END;
    op.tab_id = win_tab_id(wgs);
    op.generation = win_tab_generation(wgs);
    enqueue_op(app, op);
}

void win_app_show_new_config(WinApp *app)
{
    if (!app)
        return;
    WinLaunchRequest *req = win_launch_request_new(WIN_LAUNCH_SHOW_NEW_CONFIG);
    char *err = NULL;
    bool prepared = win_launch_context_capture(&req->ctx, false, false, &err) &&
        win_launch_request_assign_id(req, &err);
    if (!prepared || win_instance_admit_local(req) != WIN_LAUNCH_ACK_ACCEPTED) {
        win_app_notice(app, "PuTTY", err ? err : "PuTTY: launch admission is full");
        win_launch_request_free(req);
    }
    sfree(err);
}

void win_app_duplicate_tab(WinApp *app, WinGuiSeat *wgs)
{
    if (!app || !wgs)
        return;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_DUP;
    op.tab_id = win_tab_id(wgs);
    enqueue_op(app, op);
}

void win_app_open_saved(WinApp *app, const char *name)
{
    if (!app || !name)
        return;
    struct AppOp op;
    memset(&op, 0, sizeof(op));
    op.kind = APP_OP_SAVED;
    op.name = dupstr(name);
    enqueue_op(app, op);
}

void win_app_begin_modal(WinApp *app)
{
    if (!app)
        return;
    app->modal_depth++;
    refresh_enabled(app);
}

void win_app_end_modal(WinApp *app)
{
    if (!app || app->modal_depth == 0)
        return;
    app->modal_depth--;
    refresh_enabled(app);
}

bool win_app_is_active(WinApp *app, WinGuiSeat *wgs)
{
    return app && app->active == wgs;
}

int win_app_modal_depth(WinApp *app)
{
    return app ? app->modal_depth : 0;
}

static bool lifecycle_runnable(WinApp *app, AppOpKind kind)
{
    if (!barrier_up(app))
        return true;
    /* The active reconfig transaction may commit while it holds the barrier. */
    if (kind == APP_OP_RECONF_APPLY && app->reconfig_open)
        return true;
    if (kind == APP_OP_CONFIRM_COMMIT && app->ui.committing_confirm)
        return true;
    if ((kind == APP_OP_RECONF || kind == APP_OP_CA) &&
        app->ui.active == WIN_UI_NONE && app->modal_depth == 0 &&
        win_prompt_blocks() == 0)
        return true;
    if (kind == APP_OP_PRESENT) {
        return win_prompt_has_runnable(app);
    }
    return false;
}

bool win_app_has_runnable_work(WinApp *app)
{
    if (!app || !app->op_ready)
        return false;
    EnterCriticalSection(&app->op_lock);
    bool busy = app->ncomp > 0;
    if (!busy) {
        for (size_t i = 0; i < app->nop; i++) {
            if (lifecycle_runnable(app, app->ops[i].kind)) {
                busy = true;
                break;
            }
        }
    }
    LeaveCriticalSection(&app->op_lock);
    return busy;
}

bool win_app_busy(WinApp *app)
{
    return win_app_has_runnable_work(app);
}

void win_app_refresh_enabled(WinApp *app)
{
    refresh_enabled(app);
}

void win_app_relayout(WinApp *app)
{
    if (app)
        app_layout(app);
}

bool win_app_request_paste(WinApp *app, uint64_t tab_id, uint64_t generation,
                            uint64_t activation_epoch)
{
    if (!app || app->quitting) return false;
    refresh_enabled(app); /* synchronize the unified pending/active barrier */
    return win_clip_start(app->clipboard, tab_id, generation, activation_epoch);
}

WinClipMailbox *win_app_clipboard(WinApp *app)
{
    return app ? app->clipboard : NULL;
}

static void perform_end(WinApp *app, uint64_t id, uint64_t generation)
{
    WinGuiSeat *wgs = seat_by_id(app, id);
    if (!wgs || win_tab_generation(wgs) != generation || wgs->decision_pending)
        return;
    TabEndState state;
    memset(&state, 0, sizeof(state));
    state.destroying = wgs->destroying;
    state.initialising = wgs->initialising_backend;
    state.fatal_seen = wgs->fatal_seen;
    state.user_cancelled = wgs->user_cancelled;
    state.have_backend = wgs->backend != NULL;
    state.exitcode = win_tab_exitcode(wgs);
    TabEndAction action = tab_end_decide(&state);
    if (action == TAB_END_CLOSE) {
        wgs->decision_pending = true;
        app_remove_tab(app, wgs);
    } else if (action == TAB_END_ERROR_KEEP) {
        app->effects.stop(wgs);
        wgs->pinned = true;
        if (wgs->fatal_message && !wgs->error_shown) {
            wgs->error_shown = true;
            win_app_notice(app, "PuTTY Error", wgs->fatal_message);
        }
        app_refresh_tabs(app);
    }
}

static LRESULT CALLBACK confirm_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
      case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            WinApp *app = the_app;
            if (app && !app->ui.committing_confirm) {
                struct AppOp op;
                memset(&op, 0, sizeof(op));
                op.kind = APP_OP_CONFIRM;
                op.confirmed = LOWORD(wp) == IDOK;
                app->ui.committing_confirm = true;
                EnableWindow(hwnd, FALSE);
                enqueue_op(app, op);
            }
            return 0;
        }
        break;
      case WM_CLOSE:
        SendMessage(hwnd, WM_COMMAND, IDCANCEL, 0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void open_confirm(WinApp *app, bool is_exit, uint64_t id, const char *text)
{
    if (!app)
        return;
    if (app->ui.confirm_hwnd && IsWindow(app->ui.confirm_hwnd)) {
        SetForegroundWindow(app->ui.confirm_hwnd);
        return;
    }
    static bool registered;
    if (!registered) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = confirm_proc;
        wc.hInstance = app->inst;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"PuTTYTabConfirm";
        RegisterClassW(&wc);
        registered = true;
    }
    if (!win_app_ui_acquire(app, WIN_UI_CONFIRM, id))
        return;
    app->ui.confirm_is_exit = is_exit;
    app->ui.confirm_tab_id = id;
    app->confirm_open = true;
    if (is_exit)
        app->exit_pending = true;
    app->ui.confirm_hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"PuTTYTabConfirm", L"PuTTY",
        WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, 420, 140,
        NULL, NULL, app->inst, NULL);
    if (!app->ui.confirm_hwnd) {
        win_app_ui_release(app, WIN_UI_CONFIRM, id);
        app->confirm_open = false;
        app->exit_pending = false;
        refresh_enabled(app);
        win_app_notice(app, "PuTTY", "Unable to create the confirmation window");
        return;
    }
    wchar_t *wide = dup_mb_to_wc(CP_ACP, text);
    HWND label = CreateWindowExW(
        0, L"STATIC", wide, WS_CHILD | WS_VISIBLE,
        12, 12, 390, 48, app->ui.confirm_hwnd, NULL, app->inst, NULL);
    sfree(wide);
    (void)label;
    CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                    220, 70, 80, 24, app->ui.confirm_hwnd, (HMENU)IDOK, app->inst, NULL);
    CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                    310, 70, 80, 24, app->ui.confirm_hwnd, (HMENU)IDCANCEL, app->inst, NULL);
    refresh_enabled(app);
}

static void perform_close(WinApp *app, uint64_t id, bool confirmed)
{
    WinGuiSeat *wgs = seat_by_id(app, id);
    if (!wgs)
        return;
    if (app->effects.is_live(wgs) && !confirmed) {
        open_confirm(app, false, id, "Are you sure you want to close this session?");
        return;
    }
    refresh_enabled(app);
    app_remove_tab(app, wgs);
}

static void perform_op(WinApp *app, struct AppOp *op)
{
    switch (op->kind) {
      case APP_OP_FINISH:
      case APP_OP_EFFECT: {
        void (*fn)(void *) = op->continuation;
        void *ctx = op->continuation_ctx;
        op->continuation = NULL;
        op->continuation_ctx = NULL;
        op->continuation_discard = NULL;
        if (fn) fn(ctx);
        break;
      }
      case APP_OP_CONFIRM: {
        if (app->ui.confirm_hwnd)
            DestroyWindow(app->ui.confirm_hwnd);
        app->ui.confirm_hwnd = NULL;
        struct AppOp commit;
        memset(&commit, 0, sizeof(commit));
        commit.kind = APP_OP_CONFIRM_COMMIT;
        commit.confirmed = op->confirmed;
        enqueue_op(app, commit);
        break;
      }
      case APP_OP_CONFIRM_COMMIT: {
        bool is_exit = app->ui.confirm_is_exit;
        uint64_t id = app->ui.confirm_tab_id;
        /* Coalesce queued copies of this exact destructive target. Cancel
         * removes them too, without touching any session. */
        EnterCriticalSection(&app->op_lock);
        for (size_t i = 0; i < app->nop; ) {
            struct AppOp *queued = &app->ops[i];
            if ((is_exit && queued->kind == APP_OP_EXIT) ||
                (!is_exit && queued->kind == APP_OP_CLOSE && queued->tab_id == id)) {
                free_op(queued);
                memmove(queued, queued + 1, (--app->nop - i) * sizeof(*queued));
            } else {
                i++;
            }
        }
        LeaveCriticalSection(&app->op_lock);
        if (op->confirmed) {
            if (is_exit)
                app_request_exit(app, true);
            else if (id == UINT64_MAX)
                cleanup_all();
            else
                perform_close(app, id, true);
        }
        app->confirm_open = false;
        app->exit_pending = false;
        app->ui.committing_confirm = false;
        win_app_ui_release(app, WIN_UI_CONFIRM, id);
        refresh_enabled(app);
        win_app_post_lifecycle_present(app);
        break;
      }
      case APP_OP_CA:
        assert(app->ui.pending > 0);
        app->ui.pending--;
        if (win_app_ui_acquire(app, WIN_UI_CA, 0)) {
            app->ca_finishing = false;
            app->ca_hwnd = win_ca_config_open(ca_done, app);
            if (!app->ca_hwnd) {
                win_app_ui_release(app, WIN_UI_CA, 0);
                win_app_notice(app, "PuTTY", "Unable to create Host CA configuration window");
            }
        }
        break;
      case APP_OP_LAUNCH:
        if (op->req) {
            WinLaunchRequest *req = op->req;
            op->req = NULL;
            handle_request(app, req);
        }
        break;
      case APP_OP_CLOSE:
        perform_close(app, op->tab_id, op->confirmed);
        break;
      case APP_OP_END:
        perform_end(app, op->tab_id, op->generation);
        break;
      case APP_OP_EXIT:
        app_request_exit(app, op->confirmed);
        break;
      case APP_OP_CONFIG: {
        if (op->confirmed && op->conf) {
            char *password = NULL;
            WinLaunchContext *ctx = NULL;
            if (op->req) {
                password = op->req->password;
                op->req->password = NULL;
                ctx = op->req->ctx;
                op->req->ctx = NULL;
            }
            /* win_tab_create consumes password on every return. */
            app_open_conf(app, op->conf, ctx, password, NULL, NULL);
            password = NULL;
            win_launch_context_free(ctx);
            conf_free(op->conf);
            op->conf = NULL;
        }
        struct AppOp advance;
        memset(&advance, 0, sizeof(advance));
        advance.kind = APP_OP_CONFIG_ADVANCE;
        enqueue_op(app, advance);
        break;
      }
      case APP_OP_CONFIG_ADVANCE:
        show_next_config(app);
        break;
      case APP_OP_NEW:
        win_app_show_new_config(app);
        break;
      case APP_OP_DUP: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        Conf *copy = wgs ? win_tab_copy_source(wgs) : NULL;
        if (copy) {
            WinLaunchContext *ctx = win_launch_context_dup(wgs->launch_ctx);
            app_open_conf(app, copy, ctx, NULL, NULL, NULL);
            win_launch_context_free(ctx);
            conf_free(copy);
        }
        break;
      }
      case APP_OP_FRAME: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (!wgs || wgs != app->active || win_tab_generation(wgs) != op->generation)
            break;
        switch ((WinFrameAction)op->epoch) {
          case WIN_FRAME_MOVE:
            if (!app->fullscreen && !IsZoomed(app->hwnd) &&
                conf_get_int(wgs->conf, CONF_resize_action) != RESIZE_DISABLED &&
                conf_get_int(wgs->conf, CONF_resize_action) != RESIZE_FONT)
                SetWindowPos(app->hwnd, NULL, op->cols, op->rows, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            break;
          case WIN_FRAME_MINIMISE:
            ShowWindow(app->hwnd, op->cols ? SW_MINIMIZE : SW_RESTORE);
            break;
          case WIN_FRAME_MAXIMISE:
            if (!app->fullscreen &&
                conf_get_int(wgs->conf, CONF_resize_action) != RESIZE_DISABLED)
                ShowWindow(app->hwnd, op->cols ? SW_MAXIMIZE : SW_RESTORE);
            break;
          case WIN_FRAME_ZORDER:
            if (!conf_get_bool(wgs->conf, CONF_alwaysontop))
                SetWindowPos(app->hwnd, op->cols ? HWND_TOP : HWND_BOTTOM,
                             0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            break;
        }
        break;
      }
      case APP_OP_COMMAND: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (wgs && win_tab_generation(wgs) == op->generation && wgs->term_hwnd) {
            app->dispatching_command = true;
            SendMessageW(wgs->term_hwnd, WM_COMMAND, op->cols, 0);
            app->dispatching_command = false;
        }
        break;
      }
      case APP_OP_FULLSCREEN: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (op->tab_id ? (!wgs || app->active != wgs ||
                          win_tab_generation(wgs) != op->generation) :
                         (!app->fullscreen || app->active != NULL))
            break;
        if (!app->fullscreen) {
            app->fullscreen_restore.length = sizeof(WINDOWPLACEMENT);
            GetWindowPlacement(app->hwnd, &app->fullscreen_restore);
            MONITORINFO mi = {sizeof(mi)};
            if (!GetMonitorInfo(MonitorFromWindow(app->hwnd, MONITOR_DEFAULTTONEAREST), &mi))
                break;
            app->fullscreen = true;
            LONG_PTR style = GetWindowLongPtr(app->hwnd, GWL_STYLE);
            SetWindowLongPtr(app->hwnd, GWL_STYLE,
                             style & ~(WS_CAPTION | WS_BORDER | WS_THICKFRAME));
            SetWindowPos(app->hwnd, NULL, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOZORDER | SWP_FRAMECHANGED);
        } else {
            app->fullscreen = false;
            LONG_PTR style = GetWindowLongPtr(app->hwnd, GWL_STYLE);
            SetWindowLongPtr(app->hwnd, GWL_STYLE,
                             style | WS_CAPTION | WS_BORDER | WS_THICKFRAME | WS_MAXIMIZEBOX);
            SetWindowPlacement(app->hwnd, &app->fullscreen_restore);
        }
        app_policy(app, app->active);
        break;
      }
      case APP_OP_GEOMETRY: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (wgs && win_tab_generation(wgs) == op->generation) {
            if (app->active == wgs)
                win_app_apply_geometry(app, wgs, op->cols, op->rows);
            else {
                wgs->pending_cols = op->cols;
                wgs->pending_rows = op->rows;
                wgs->has_pending_resize = true;
                wgs->pending_resize_is_reconfig = false;
            }
        }
        break;
      }
      case APP_OP_ACTIVATE: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (wgs && win_tab_generation(wgs) == op->generation)
            app_activate(app, wgs);
        break;
      }
      case APP_OP_CYCLE:
        app_cycle_tab(app, op->cols);
        break;
      case APP_OP_MOVE_TAB:
        app_move_tab(app, seat_by_id(app, op->tab_id), op->cols);
        break;
      case APP_OP_RESTART: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (wgs && win_tab_generation(wgs) == op->generation)
            app->effects.restart(wgs);
        break;
      }
      case APP_OP_SAVED:
        if (op->name) {
            Conf *conf = conf_new();
            do_defaults(NULL, conf);
            if (load_settings(op->name, conf)) {
                app_open_conf(app, conf, NULL, NULL, NULL, NULL);
            } else {
                char *message = dupprintf("Unable to load saved session '%s'.", op->name);
                win_app_notice(app, "PuTTY", message);
                sfree(message);
            }
            conf_free(conf);
        }
        break;
      case APP_OP_PASTE: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (wgs && op->paste && win_clip_valid(op->paste) &&
            (wgs->term || app->effects.paste) &&
            win_tab_generation(wgs) == op->generation &&
            win_tab_activation_epoch(wgs) == op->epoch &&
            app->active == wgs) {
            if (app->effects.paste)
                app->effects.paste(wgs, op->paste->text, op->paste->len);
            else
                term_do_paste(wgs->term, op->paste->text, op->paste->len);
        }
        break;
      }
      case APP_OP_UI_VIEW_RESULT:
        win_prompt_deliver_view_result(app, op->prompt_serial, op->generation, op->prompt_result);
        break;
      case APP_OP_PRESENT:
        win_prompt_show_head(app);
        break;
      case APP_OP_PROMPT:
        win_app_deliver_prompt(app, op->prompt_serial, op->prompt_result);
        win_app_post_lifecycle_present(app);
        break;
      case APP_OP_RECONF: {
        assert(app->ui.pending > 0);
        app->ui.pending--;
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (!wgs || win_tab_generation(wgs) != op->generation)
            break;
        if (app->reconfig_open)
            break;
        Conf *initial = win_tab_copy_source(wgs);
        if (!initial)
            break;
        int info = wgs->backend ? backend_cfg_info(wgs->backend) : 0;
        if (!win_app_ui_acquire(app, WIN_UI_RECONFIG, op->tab_id)) {
            conf_free(initial);
            break;
        }
        app->reconfig_tab = op->tab_id;
        app->reconfig_gen = op->generation;
        app->reconfig_open = true;
        wgs->pin_count++;
        refresh_enabled(app);
        app->reconfig_hwnd = win_reconfig_open(
            NULL, initial, info, reconfig_done, app);
        conf_free(initial);
        if (!app->reconfig_hwnd) {
            win_app_ui_release(app, WIN_UI_RECONFIG, op->tab_id);
            app->reconfig_open = false;
            if (wgs->pin_count > 0)
                wgs->pin_count--;
            refresh_enabled(app);
        } else {
            refresh_enabled(app);
        }
        break;
      }
      case APP_OP_RECONF_APPLY: {
        WinGuiSeat *wgs = seat_by_id(app, op->tab_id);
        if (wgs && op->conf && win_tab_generation(wgs) == op->generation) {
            int old_rows = wgs->term ? wgs->term->rows : 24;
            int old_cols = wgs->term ? wgs->term->cols : 80;
            int old_src_w = wgs->source_conf ? conf_get_int(wgs->source_conf, CONF_width) : old_cols;
            int old_src_h = wgs->source_conf ? conf_get_int(wgs->source_conf, CONF_height) : old_rows;
            int new_w = conf_get_int(op->conf, CONF_width);
            int new_h = conf_get_int(op->conf, CONF_height);
            int new_savelines = conf_get_int(op->conf, CONF_savelines);
            int new_action = conf_get_int(op->conf, CONF_resize_action);

            int target_cols = old_cols;
            int target_rows = old_rows;
            if (new_w != old_src_w || new_h != old_src_h ||
                new_action == RESIZE_FONT || new_action == RESIZE_DISABLED) {
                target_cols = new_w;
                target_rows = new_h;
            }

            wgs->geometry_commit_in_progress = true;
            app->effects.apply_reconfig(wgs, op->conf);
            if (app->active == wgs) {
                app_policy(app, wgs);
                win_app_apply_geometry_origin(app, wgs, target_cols, target_rows, WIN_GEOM_RECONFIG);
                if (wgs->term)
                    term_size(wgs->term, target_rows, target_cols, new_savelines);
                wgs->geometry_commit_in_progress = false;
                win_tab_reconcile(wgs);
            } else {
                wgs->pending_cols = target_cols;
                wgs->pending_rows = target_rows;
                wgs->has_pending_resize = true;
                wgs->pending_resize_is_reconfig = true;
                wgs->preserve_accepted_grid = true;
                if (wgs->term)
                    term_size(wgs->term, target_rows, target_cols, new_savelines);
                wgs->geometry_commit_in_progress = false;
            }
        }
        if (wgs && wgs->pin_count > 0)
            wgs->pin_count--;
        app->reconfig_open = false;
        win_app_ui_release(app, WIN_UI_RECONFIG, op->tab_id);
        refresh_enabled(app);
        win_app_post_lifecycle_present(app);
        break;
      }
      case APP_OP_DPI: {
        int xdpi = op->cols;
        int ydpi = op->rows;
        RECT suggested = op->rect;

        if (app->pending_dpi_ops > 0)
            app->pending_dpi_ops--;

        /* 1. Apply suggested frame rect once */
        if (app->hwnd && IsWindow(app->hwnd)) {
            SetWindowPos(app->hwnd, NULL, suggested.left, suggested.top,
                         suggested.right - suggested.left,
                         suggested.bottom - suggested.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }

        /* 2. Rebuild fonts for every surviving tab */
        for (size_t i = 0; i < app->nseats; i++) {
            if (app->seats[i])
                win_tab_reinit_dpi(app->seats[i], xdpi, ydpi);
        }

        /* 3. Update frame layout */
        app_layout(app);

        /* 4. Release DPI suppression only when all pending DPI operations are drained.
         * Explicitly preserve any active geometry_commit_in_progress guards. */
        if (app->pending_dpi_ops == 0) {
            for (size_t i = 0; i < app->nseats; i++) {
                if (app->seats[i])
                    app->seats[i]->dpi_geometry_suppressed = false;
            }
        }

        /* 5. Reconcile each tab once */
        if (!app->hwnd || !IsIconic(app->hwnd)) {
            for (size_t i = 0; i < app->nseats; i++) {
                if (app->seats[i])
                    win_tab_reconcile(app->seats[i]);
            }
        }

        /* 6. Publish final outer pixel dimensions */
        app_notify_window_state(app);
        break;
      }
      case APP_OP_SYSCOLORCHANGE: {
        for (size_t i = 0; i < app->nseats; i++) {
            if (app->seats[i])
                win_tab_refresh_system_palette(app->seats[i]);
        }
        if (app->tabs)
            InvalidateRect(app->tabs, NULL, TRUE);
        break;
      }
    }
}

int win_prompt_blocks(void);

static void refresh_enabled(WinApp *app)
{
    if (!app)
        return;
    bool block = app->ui.pending > 0 || app->ui.active != WIN_UI_NONE || app->confirm_open || app->reconfig_open ||
        app->modal_depth > 0 || win_prompt_blocks() > 0;
    win_clip_barrier(app->clipboard, block);
    bool was_enabled = app->hwnd && IsWindow(app->hwnd) &&
        IsWindowEnabled(app->hwnd);
    if (app->hwnd && IsWindow(app->hwnd))
        EnableWindow(app->hwnd, block ? FALSE : TRUE);
    /* Only when a prompt or dialog has just released the frame. Calling
     * this on every refresh would pull focus out of the tab strip. */
    if (!block && !was_enabled)
        focus_active_terminal(app);
    if (app->config_hwnd && IsWindow(app->config_hwnd))
        win_new_config_enable(app->config_hwnd,
                              !block && app->draft_state == DRAFT_OPEN);
    if (app->reconfig_hwnd && IsWindow(app->reconfig_hwnd)) {
        bool disable_reconf = app->reconfig_finishing || (app->ui.child_serial != 0);
        EnableWindow(app->reconfig_hwnd, disable_reconf ? FALSE : TRUE);
    }
    if (app->ca_hwnd && IsWindow(app->ca_hwnd)) {
        bool disable_ca = app->ca_finishing || (app->ui.child_serial != 0);
        EnableWindow(app->ca_hwnd, disable_ca ? FALSE : TRUE);
    }
}

static bool barrier_up(WinApp *app)
{
    return app->ui.pending > 0 || app->ui.active != WIN_UI_NONE || app->confirm_open || app->reconfig_open || app->modal_depth > 0 ||
        win_prompt_blocks() > 0;
}

static void run_queue(WinApp *app, bool completion)
{
    for (int n = 0; n < 32; n++) {
        struct AppOp op;
        memset(&op, 0, sizeof(op));
        EnterCriticalSection(&app->op_lock);
        int found = -1;
        if (completion) {
            if (app->ncomp > 0)
                found = 0;
        } else {
            for (size_t i = 0; i < app->nop; i++) {
                if (lifecycle_runnable(app, app->ops[i].kind)) {
                    found = (int)i;
                    break;
                }
            }
        }
        if (found < 0) {
            LeaveCriticalSection(&app->op_lock);
            break;
        }
        if (completion) {
            op = app->completions[0];
            memmove(app->completions, app->completions + 1,
                    (app->ncomp - 1) * sizeof(*app->completions));
            app->ncomp--;
        } else {
            op = app->ops[found];
            memmove(app->ops + found, app->ops + found + 1,
                    (app->nop - found - 1) * sizeof(*app->ops));
            app->nop--;
        }
        LeaveCriticalSection(&app->op_lock);
        perform_op(app, &op);
        free_op(&op);
        if (app->quitting)
            break;
    }
}

void win_app_drain(WinApp *app)
{
    if (!app || app->quitting)
        return;
    assert(!app->in_executor);
    assert(!toplevel_callback_running());
    assert(app->dispatch_depth == 0);
    app->in_executor = true;
    run_queue(app, true);
    if (!app->quitting)
        run_queue(app, false);
    app->in_executor = false;
    refresh_enabled(app);
}

void win_app_collect_clipboard(WinApp *app)
{
    if (!app || !app->clipboard) return;
    refresh_enabled(app);
    WinClipItem *item;
    while ((item = win_clip_collect(app->clipboard)) != NULL) {
        if (!win_clip_valid(item)) { win_clip_free(item); continue; }
        struct AppOp op;
        memset(&op, 0, sizeof(op));
        op.kind = APP_OP_PASTE;
        op.tab_id = item->tab_id;
        op.generation = item->generation;
        op.epoch = item->activation_epoch;
        op.paste = item;
        enqueue_op(app, op);
    }
}

#ifdef PUTTY_INSTANCE_TEST
bool win_app_test_snapshot(WinApp *app, WinAppTestSnapshot *out)
{
    if (!app || !out)
        return false;
    memset(out, 0, sizeof(*out));
    out->hwnd = app->hwnd;
    out->config_hwnd = app->config_hwnd;
    out->reconfig_hwnd = app->reconfig_hwnd;
    out->ca_hwnd = app->ca_hwnd;
    out->confirm_hwnd = app->ui.confirm_hwnd;
    out->active_ui = app->ui.active;
    out->ui_token = app->ui.token;
    out->ui_epoch = app->ui.epoch;
    out->ui_child_serial = app->ui.child_serial;
    out->reconfig_tab = app->reconfig_tab;
    out->reconfig_gen = app->reconfig_gen;
    out->confirm_open = app->confirm_open;
    out->reconfig_open = app->reconfig_open;
    out->modal_depth = app->modal_depth > 0;
    out->draft_generation = app->draft_generation;
    out->draft_state = (int)app->draft_state;
    out->app_instance = app->app_instance;
    return true;
}
#endif
