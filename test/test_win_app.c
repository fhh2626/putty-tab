/* Drives the production WinApp, dialog and prompt queues. Only final backend
 * effects are replaced. No broker claim and no network endpoint is used. */
#include <stdio.h>
#include <string.h>
#include "putty.h"
#include "storage.h"
#include "ssh.h"
#include "putty-rc.h"
#include "putty-app.h"
#include "putty-admission.h"
#include "putty-instance.h"
#include "win-gui-seat.h"

static int failures, created, destroyed, callbacks;
static SeatPromptResultKind last_result;
static uint64_t next_id = 1;
static WinAdmitBudget *budget;
static Conf *defaults;
static char last_created_host[160];
static int applies;
static bool apply_under_token;
static int created_at_apply;
static bool last_create_had_context;
static bool fail_next_create;
static int completion_runs, effect_runs, discarded;
static int loop_handle_runs, loop_effect_runs;
static void loop_handle(void *ctx) { (void)ctx; loop_handle_runs++; }
static void loop_effect(void *ctx) { (void)ctx; loop_effect_runs++; }
static void watchdog_handle(void *ctx) { (void)ctx; }
static void count_completion(void *ctx) { completion_runs++; sfree(ctx); }
static void count_effect(void *ctx) { effect_runs++; sfree(ctx); }
static void discard_payload(void *ctx) { discarded++; sfree(ctx); }
#define CHECK(x, name) do { if (!(x)) { fprintf(stderr, "FAIL: %s\n", name); failures++; } } while (0)

static WinGuiSeat *fake_create(WinApp *app, HWND parent, Conf *conf,
    WinLaunchContext *ctx, char *password, const char *demo,
    const wchar_t *output, char **err)
{
    (void)parent; (void)demo; (void)output; (void)err;
    last_create_had_context = ctx && ctx->cwd && ctx->app_directory && ctx->environment;
    sfree(password);
    if (fail_next_create) {
        fail_next_create = false;
        *err = dupstr("injected final window creation failure");
        return NULL;
    }
    WinGuiSeat *seat = snew(WinGuiSeat);
    memset(seat, 0, sizeof(*seat));
    seat->app = app;
    seat->tab_id = next_id++;
    seat->attempt_generation = 1;
    seat->conf = conf_copy(conf);
    seat->source_conf = conf_copy(conf);
    snprintf(last_created_host, sizeof(last_created_host), "%s", conf_get_str(conf, CONF_host));
    created++;
    return seat;
}
static void fake_destroy(WinGuiSeat *seat)
{
    win_app_cancel_prompts(seat->app, seat);
    conf_free(seat->conf);
    conf_free(seat->source_conf);
    sfree(seat->fatal_message);
    sfree(seat->cmdline_password_local);
    sfree(seat);
    destroyed++;
}
static bool fake_live(WinGuiSeat *seat) { return seat->initialising_backend; }
static void fake_apply(WinGuiSeat *seat, Conf *conf)
{
    (void)conf;
    applies++;
    apply_under_token = seat->pin_count == 1 && !IsWindowEnabled(win_app_hwnd(seat->app));
    created_at_apply = created;
}
static void answer(void *ctx, SeatPromptResult result)
{
    (void)ctx;
    callbacks++;
    last_result = result.kind;
}
static WinLaunchRequest *request(WinLaunchAction action)
{
    WinLaunchRequest *req = win_launch_request_new(action);
    char *err = NULL;
    CHECK(win_launch_request_assign_id(req, &err), "generate request ID");
    sfree(err);
    win_launch_request_set_conf(req, defaults);
    size_t charge = win_launch_request_charge(req, &err);
    CHECK(charge != 0, "measure request");
    sfree(err);
    CHECK(win_admit_try_reserve_id(budget, charge, req->request_id,
                                  &req->ticket) == 1, "reserve request");
    win_admit_ticket_publish(req->ticket);
    return req;
}
static BOOL CALLBACK find_open(HWND hwnd, LPARAM lp)
{
    wchar_t text[100], cls[30];
    GetWindowTextW(hwnd, text, lenof(text));
    GetClassNameW(hwnd, cls, lenof(cls));
    if (!_wcsicmp(cls, L"Button") &&
        (!wcscmp(text, L"Open") || !wcscmp(text, L"&Open") ||
         !wcscmp(text, L"Apply") || !wcscmp(text, L"&Apply"))) {
        *(HWND *)lp = hwnd;
        return FALSE;
    }
    return TRUE;
}

static BOOL CALLBACK edit_host(HWND hwnd, LPARAM lp)
{
    wchar_t text[160], cls[30];
    GetWindowTextW(hwnd, text, lenof(text));
    GetClassNameW(hwnd, cls, lenof(cls));
    if (!_wcsicmp(cls, L"Edit") && !wcscmp(text, L"local-test.invalid")) {
        SetWindowTextW(hwnd, L"edited-draft.invalid");
        *(bool *)lp = true;
        return FALSE;
    }
    return TRUE;
}

static void submit_from_broker(WinLaunchRequest *req, void *app)
{
    win_app_submit(app, req);
}
static BOOL CALLBACK fill_empty_host(HWND hwnd, LPARAM lp)
{
    wchar_t text[160], cls[30];
    GetWindowTextW(hwnd, text, lenof(text));
    GetClassNameW(hwnd, cls, lenof(cls));
    if (!_wcsicmp(cls, L"Edit") && !text[0]) {
        SetWindowTextW(hwnd, L"local-new.invalid");
        *(bool *)lp = true;
        return FALSE;
    }
    return TRUE;
}

static bool dummy_setup_draw_ctx(TermWin *win) { return false; }
static void dummy_draw_text(TermWin *win, int x, int y, wchar_t *text, int len,
                            unsigned long attrs, int lattrs, truecolour tc) {}
static void dummy_draw_cursor(TermWin *win, int x, int y, wchar_t *text,
                              int len, unsigned long attrs, int lattrs,
                              truecolour tc) {}
static void dummy_set_raw_mouse_mode(TermWin *win, bool enable) {}
static void dummy_set_raw_mouse_mode_pointer(TermWin *win, bool enable) {}
static void dummy_palette_set(TermWin *win, unsigned start, unsigned ncolours,
                              const rgb *colours) {}
static void dummy_palette_get_overrides(TermWin *tw, Terminal *term) {}
static void dummy_set_title(TermWin *win, const char *title, int codepage) {}
static void dummy_set_icon_title(TermWin *win, const char *title, int cp) {}

static const TermWinVtable dummy_termwin_vt = {
    .setup_draw_ctx = dummy_setup_draw_ctx,
    .draw_text = dummy_draw_text,
    .draw_cursor = dummy_draw_cursor,
    .set_title = dummy_set_title,
    .set_icon_title = dummy_set_icon_title,
    .set_raw_mouse_mode = dummy_set_raw_mouse_mode,
    .set_raw_mouse_mode_pointer = dummy_set_raw_mouse_mode_pointer,
    .palette_set = dummy_palette_set,
    .palette_get_overrides = dummy_palette_get_overrides,
};

static void dummy_prompt_callback(void *ctx)
{
    (void)ctx;
}

static void test_charset_prompt_abort(void)
{
    Conf *tconf = conf_new();
    do_defaults(NULL, tconf);
    struct unicode_data ucs[1];
    memset(ucs, 0, sizeof(ucs));
    init_ucs_generic(tconf, ucs);
    ucs->line_codepage = CP_ISO8859_1;
    TermWin tw;
    memset(&tw, 0, sizeof(tw));
    tw.vt = &dummy_termwin_vt;
    Terminal *term = term_init(tconf, ucs, &tw);
    term_size(term, 24, 80, 0);
    static const SeatVtable test_seat_vt = {
        .output = nullseat_output,
        .eof = nullseat_eof,
        .sent = nullseat_sent,
        .banner = nullseat_banner,
        .get_userpass_input = nullseat_get_userpass_input,
        .notify_session_started = nullseat_notify_session_started,
        .notify_remote_exit = nullseat_notify_remote_exit,
        .notify_remote_disconnect = nullseat_notify_remote_disconnect,
        .connection_fatal = nullseat_connection_fatal,
        .nonfatal = nullseat_nonfatal,
        .update_specials_menu = nullseat_update_specials_menu,
        .get_ttymode = nullseat_get_ttymode,
        .set_busy_status = nullseat_set_busy_status,
        .confirm_ssh_host_key = nullseat_confirm_ssh_host_key,
        .confirm_weak_crypto_primitive = nullseat_confirm_weak_crypto_primitive,
        .confirm_weak_cached_hostkey = nullseat_confirm_weak_cached_hostkey,
        .is_utf8 = nullseat_is_never_utf8,
        .echoedit_update = nullseat_echoedit_update,
        .get_display = nullseat_get_display,
        .get_windowid = nullseat_get_windowid,
        .get_window_pixel_size = nullseat_get_window_pixel_size,
        .stripctrl_new = nullseat_stripctrl_new,
        .set_trust_status = nullseat_set_trust_status,
        .can_set_trust_status = nullseat_can_set_trust_status_yes,
        .has_mixed_input_stream = nullseat_has_mixed_input_stream_yes,
        .verbose = nullseat_verbose_no,
        .interactive = nullseat_interactive_yes,
        .get_cursor_position = nullseat_get_cursor_position,
        .prompt_descriptions = nullseat_prompt_descriptions,
    };
    Seat null_seat = { &test_seat_vt };
    Backend *backend = NULL;
    char *realhost = NULL;
    backend_init(&null_backend, &null_seat, &backend, NULL, tconf, "127.0.0.1", 0, &realhost, false, false);
    sfree(realhost);
    Ldisc *ldisc = ldisc_create(tconf, term, backend, &null_seat);

    prompts_t *p = new_prompts();
    p->callback = dummy_prompt_callback;
    p->callback_ctx = term;
    p->to_server = true;
    p->from_server = false;
    p->name = dupstr("test user");
    p->name_reqd = false;
    add_prompt(p, dupstr("Password: "), false);

    /* Test SPRK_INCOMPLETE then Ctrl-C (SS_IP) */
    SeatPromptResult spr = term_get_userpass_input(term, p);
    CHECK(spr.kind == SPRK_INCOMPLETE, "userpass initially incomplete");
    ldisc_send(ldisc, "\003", 1, true);
    run_toplevel_callbacks();
    spr = term_get_userpass_input(term, p);
    CHECK(spr.kind == SPRK_USER_ABORT, "Ctrl-C produces SPRK_USER_ABORT");

    free_prompts(p);

    /* Test Ctrl-D (SS_EOF) */
    p = new_prompts();
    p->callback = dummy_prompt_callback;
    p->callback_ctx = term;
    p->to_server = true;
    p->from_server = false;
    add_prompt(p, dupstr("Password: "), false);
    spr = term_get_userpass_input(term, p);
    CHECK(spr.kind == SPRK_INCOMPLETE, "userpass incomplete 2");
    ldisc_send(ldisc, "\004", 1, true);
    run_toplevel_callbacks();
    spr = term_get_userpass_input(term, p);
    CHECK(spr.kind == SPRK_USER_ABORT, "Ctrl-D produces SPRK_USER_ABORT");
    free_prompts(p);

    /* Test charset override matrix */
    struct {
        bool global_legacy;
        int override_mode;
        bool expected_utf8;
    } cases[] = {
        { true, 0, false },
        { true, 1, true },
        { true, 2, false },
        { false, 0, true },
        { false, 1, true },
        { false, 2, false },
    };
    for (size_t i = 0; i < lenof(cases); i++) {
        set_legacy_charset_handling(cases[i].global_legacy);
        term_set_userpass_charset(term, cases[i].override_mode);
        p = new_prompts();
        p->callback = dummy_prompt_callback;
        p->callback_ctx = term;
        p->to_server = true;
        p->utf8 = true;
        add_prompt(p, dupstr("P: "), false);
        spr = term_get_userpass_input(term, p);
        CHECK(term_get_userpass_utf8_override(term) == cases[i].expected_utf8, "term charset matrix matches plan");
        /* Complete the prompt to free the userpass state */
        ldisc_send(ldisc, "\003", 1, true);
        run_toplevel_callbacks();
        term_get_userpass_input(term, p);
        free_prompts(p);
    }
    /* Restore global legacy setting to UTF-8 default */
    set_legacy_charset_handling(false);

    ldisc_free(ldisc);
    backend_free(backend);
    term_free(term);
    conf_free(tconf);
}

typedef enum TestWindowRole {
    TEST_ROLE_FRAME,
    TEST_ROLE_DRAFT,
    TEST_ROLE_RECONFIG,
    TEST_ROLE_CA,
    TEST_ROLE_CONFIRM,
    TEST_ROLE_BACKEND_PROMPT,
    TEST_ROLE_NOTICE,
    TEST_ROLE_INFO_ABOUT,
    TEST_ROLE_INFO_LICENCE
} TestWindowRole;

typedef struct RequireWindowParam {
    DWORD pid;
    HWND owner;
    bool require_owner;
    TestWindowRole role;
    WinApp *app;
    HWND found;
    int count;
} RequireWindowParam;

static BOOL CALLBACK enum_require_window(HWND hwnd, LPARAM lp)
{
    RequireWindowParam *p = (RequireWindowParam *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != p->pid)
        return TRUE;
    if (p->require_owner && GetWindow(hwnd, GW_OWNER) != p->owner)
        return TRUE;

    char clsA[100] = {0};
    wchar_t clsW[100] = {0};
    GetClassNameA(hwnd, clsA, sizeof(clsA));
    GetClassNameW(hwnd, clsW, lenof(clsW));

    bool match = false;
    switch (p->role) {
      case TEST_ROLE_FRAME:
        match = !wcscmp(clsW, L"PuTTYTabFrame") && p->app && win_app_hwnd(p->app) == hwnd;
        break;
      case TEST_ROLE_DRAFT:
        match = !strcmp(clsA, "PuTTYConfigBox") && p->app && win_app_config_hwnd(p->app) == hwnd;
        break;
      case TEST_ROLE_RECONFIG:
        if (!strcmp(clsA, "PuTTYConfigBox")) {
            WinAppTestSnapshot snap = {0};
            if (p->app && win_app_test_snapshot(p->app, &snap))
                match = snap.reconfig_hwnd == hwnd;
        }
        break;
      case TEST_ROLE_CA:
        if (!strcmp(clsA, "PuTTYConfigBox")) {
            WinAppTestSnapshot snap = {0};
            if (p->app && win_app_test_snapshot(p->app, &snap))
                match = snap.ca_hwnd == hwnd;
        }
        break;
      case TEST_ROLE_CONFIRM:
        if (!wcscmp(clsW, L"PuTTYTabConfirm")) {
            WinAppTestSnapshot snap = {0};
            if (p->app && win_app_test_snapshot(p->app, &snap))
                match = snap.confirm_hwnd == hwnd;
        }
        break;
      case TEST_ROLE_BACKEND_PROMPT:
      case TEST_ROLE_NOTICE:
        if (!wcscmp(clsW, L"PuTTYTabPrompt")) {
            WinPromptTestSnapshot psnap = {0};
            if (p->app && win_prompt_test_snapshot_by_hwnd(p->app, hwnd, &psnap)) {
                if (p->role == TEST_ROLE_NOTICE)
                    match = (psnap.kind == 3 /* PROMPT_NOTICE */);
                else
                    match = (psnap.kind != 3 && psnap.kind != 4 /* PROMPT_INFO */);
            }
        }
        break;
      case TEST_ROLE_INFO_ABOUT:
      case TEST_ROLE_INFO_LICENCE:
        if (!strcmp(clsA, "#32770")) {
            WinInfoViewKind view = WIN_INFO_VIEW_ABOUT;
            uint64_t serial = 0, view_gen = 0;
            if (win_info_dialog_get_identity(hwnd, &view, &serial, &view_gen)) {
                WinPromptTestSnapshot psnap = {0};
                if (p->app && win_prompt_test_snapshot(p->app, serial, &psnap) &&
                    psnap.hwnd == hwnd && psnap.kind == 4 /* PROMPT_INFO */ &&
                    psnap.view_generation == view_gen && psnap.info_view == (int)view &&
                    (psnap.parent.kind == WIN_UI_PARENT_NONE ||
                     win_app_ui_parent_alive(p->app, &psnap.parent))) {
                    if (p->role == TEST_ROLE_INFO_ABOUT && view == WIN_INFO_VIEW_ABOUT)
                        match = true;
                    else if (p->role == TEST_ROLE_INFO_LICENCE && view == WIN_INFO_VIEW_LICENCE)
                        match = true;
                }
            }
        }
        break;
    }

    if (match) {
        if (p->role == TEST_ROLE_RECONFIG || p->role == TEST_ROLE_CA ||
            p->role == TEST_ROLE_BACKEND_PROMPT)
            CHECK(!win_info_dialog_get_identity(hwnd, NULL, NULL, NULL),
                  "live Reconfig/CA/backend prompt rejects INFO identity");
        p->found = hwnd;
        p->count++;
    }
    return TRUE;
}

static HWND require_window_owner_scoped(WinApp *app, TestWindowRole role, HWND owner, bool require_owner)
{
    RequireWindowParam param;
    memset(&param, 0, sizeof(param));
    param.pid = GetCurrentProcessId();
    param.owner = owner;
    param.require_owner = require_owner;
    param.role = role;
    param.app = app;
    EnumWindows(enum_require_window, (LPARAM)&param);
    return (param.count == 1) ? param.found : NULL;
}

static HWND require_window(WinApp *app, TestWindowRole role, HWND owner)
{
    return require_window_owner_scoped(app, role, owner, true);
}

/* Call after shutting down an app, so that its WM_QUIT does not end the next
 * test's main loop. Windows only reports WM_QUIT once no posted messages are
 * left, so peeking for WM_QUIT alone misses it if anything else is queued. */
static void drain_messages(void)
{
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message != WM_QUIT)
            DispatchMessageW(&msg);
    }
}

static void check_rect_inside(HWND outer, HWND inner, const char *what)
{
    RECT o, i;
    GetClientRect(outer, &o);
    MapWindowPoints(outer, NULL, (POINT *)&o, 2);
    GetWindowRect(inner, &i);
    CHECK(i.left >= o.left && i.right <= o.right &&
          i.top >= o.top && i.bottom <= o.bottom, what);
}

static void test_message_layout(WinApp *app)
{
    strbuf *many = strbuf_new();
    for (int i = 0; i < 400; i++)
        put_fmt(many, "Line %d\n", i);
    const char *messages[] = {
        "Short",
        "First line\nsecond line\r\nthird line\n",
        "Network error: a much longer message that has to be wrapped, because "
        "it goes on for a good deal more than a single line of the window, and "
        "then names C:\\a\\path\\without\\any\\spaces\\that\\is\\far\\too\\long\\to"
        "\\fit\\on\\one\\line\\of\\its\\own\\even\\in\\the\\widest\\window\\allowed.ppk",
        many->s,
    };
    HWND frame = win_app_hwnd(app);
    ShowWindow(frame, SW_SHOWNOACTIVATE);
    SetWindowPos(frame, NULL, 120, 90, 700, 480, SWP_NOZORDER | SWP_NOACTIVATE);
    for (size_t m = 0; m < lenof(messages); m++) {
        bool scrolls = messages[m] == many->s;
        win_app_notice(app, "PuTTY Error", messages[m]);
        win_app_drain(app);
        HWND box = require_window(app, TEST_ROLE_NOTICE, NULL);
        CHECK(box != NULL, "layout notice shown");
        if (!box)
            continue;
        HWND edit = FindWindowExW(box, NULL, L"EDIT", NULL);
        HWND ok = GetDlgItem(box, IDOK);
        check_rect_inside(box, edit, "message text lies inside its window");
        check_rect_inside(box, ok, "button lies inside its window");
        RECT er, br, wr, fr;
        GetWindowRect(edit, &er);
        GetWindowRect(ok, &br);
        CHECK(er.bottom <= br.top, "message text does not overlap the button");

        int lines = (int)SendMessageW(edit, EM_GETLINECOUNT, 0, 0);
        HDC dc = GetDC(edit);
        HGDIOBJ old = SelectObject(
            dc, (HFONT)SendMessageW(edit, WM_GETFONT, 0, 0));
        TEXTMETRICW tm;
        GetTextMetricsW(dc, &tm);
        SelectObject(dc, old);
        ReleaseDC(edit, dc);
        bool bar = (GetWindowLongW(edit, GWL_STYLE) & WS_VSCROLL) != 0;
        CHECK(bar == scrolls, "scroll bar appears only for huge messages");
        if (!scrolls)
            CHECK(er.bottom - er.top == lines * tm.tmHeight,
                  "message text is exactly as tall as its lines");
        if (m == 0)
            CHECK(lines == 1, "short message stays on one line");
        if (m == 1)
            CHECK(lines == 3, "bare newlines break lines");
        if (m == 2)
            CHECK(lines >= 3, "long message is wrapped");

        MONITORINFO mi = {sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(frame, MONITOR_DEFAULTTONEAREST), &mi);
        GetWindowRect(box, &wr);
        GetWindowRect(frame, &fr);
        CHECK(wr.left >= mi.rcWork.left && wr.right <= mi.rcWork.right &&
              wr.top >= mi.rcWork.top && wr.bottom <= mi.rcWork.bottom,
              "message window is on screen");
        if (m < 2)
            CHECK(abs((wr.left + wr.right) - (fr.left + fr.right)) <= 2 &&
                  abs((wr.top + wr.bottom) - (fr.top + fr.bottom)) <= 2,
                  "message window is centred on the frame");
        CHECK(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) == 0,
              "message starts at its first line");

        /* As sent when the window is dragged to another monitor */
        SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
        CHECK((SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) > 0) == scrolls,
              "only a huge message can be scrolled");
        RECT to = {wr.left + 10, wr.top + 10, wr.right + 10, wr.bottom + 10};
        SendMessageW(box, WM_DPICHANGED, MAKEWPARAM(96, 96), (LPARAM)&to);
        CHECK(IsWindow(box), "message window survives a DPI change");
        check_rect_inside(box, edit, "text inside window after DPI change");
        check_rect_inside(box, ok, "button inside window after DPI change");
        CHECK(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) == 0,
              "message is back at its first line after a DPI change");
        SendMessageW(box, WM_COMMAND, IDOK, 0);
        win_app_drain(app);
        CHECK(!IsWindow(box), "layout notice dismissed");
    }
    strbuf_free(many);
}

static int key_result;
static void key_answer(void *ctx, SeatPromptResult result)
{
    key_result = result.kind;
}

static void press_key(WinApp *app, WPARAM key)
{
    MSG msg;
    memset(&msg, 0, sizeof(msg));
    msg.hwnd = GetFocus();
    msg.message = WM_KEYDOWN;
    msg.wParam = key;
    msg.lParam = 1;
    if (!win_app_filter_message(app, &msg))
        DispatchMessageW(&msg);
}

/* Enter must never accept a security prompt by default, and the keyboard
 * must be able to reach every control, including out of the text. */
static void test_message_keys(WinApp *app, WinGuiSeat *seat)
{
    const struct WinGuiPromptFns *fns = win_tab_prompt_fns();
    SeatDialogText *text = seat_dialog_text_new();
    seat_dialog_text_append(text, SDT_TITLE, "Local test");
    seat_dialog_text_append(text, SDT_PARA, "No connection is made");
    seat_dialog_text_append(text, SDT_BATCH_ABORT, "Connection abandoned.");
    for (int round = 0; round < 4; round++) {
        key_result = -1;
        fns->weak(seat, text, false, key_answer, seat);
        win_app_drain(app);
        HWND box = require_window(app, TEST_ROLE_BACKEND_PROMPT, NULL);
        CHECK(box != NULL, "keyboard test prompt shown");
        if (!box)
            break;
        HWND edit = FindWindowExW(box, NULL, L"EDIT", NULL);
        HWND yes = GetDlgItem(box, IDYES), no = GetDlgItem(box, IDNO);
        wchar_t shown[200];
        GetWindowTextW(edit, shown, lenof(shown));
        CHECK(!wcscmp(shown, L"No connection is made"),
              "text for non-interactive tools is left out");
        CHECK(GetFocus() == no, "focus starts on the safe button");
        if (round == 1) {
            SetFocus(edit);            /* Enter from the text */
        } else if (round == 2) {
            press_key(app, VK_TAB);
            CHECK(GetFocus() == edit, "Tab reaches the text");
            press_key(app, VK_TAB);
            CHECK(GetFocus() == yes, "Tab leaves the text");
        } else if (round == 3) {
            SetFocus(edit);
        }
        press_key(app, round == 3 ? VK_ESCAPE : VK_RETURN);
        win_app_drain(app);
        CHECK(!IsWindow(box), "key answers the prompt");
        CHECK(key_result == (round == 2 ? SPRK_OK : SPRK_USER_ABORT),
              "key gives the expected answer");
        if (IsWindow(box)) {
            SendMessageW(box, WM_COMMAND, IDNO, 0);
            win_app_drain(app);
        }
    }
    seat_dialog_text_free(text);
}

static void test_wm_quit_loop_step_failure(WinApp *app)
{
    PostQuitMessage(42);
    MSG msg;
    DWORD cursor = 0;
    bool ok = win_tab_main_loop_step(app, &msg, &cursor);
    CHECK(!ok && msg.message == WM_QUIT && (int)msg.wParam == 42,
          "WM_QUIT causes win_tab_main_loop_step to return false with exact exit code");
}

static void run_standalone_regression_tests(Conf *conf_template, const WinAppEffects *effects)
{
    WinApp *app = win_app_new_with_effects(hinst, effects);
    CHECK(app != NULL, "standalone tests: create app");

    WinApp *wrong_app = win_app_new_with_effects(hinst, effects);
    unsigned contexts = win_info_test_contexts();
    unsigned info_windows = win_info_test_windows();
    win_info_test_fail_next_registration();
    HWND failed_info = win_info_dialog_open(NULL, WIN_INFO_VIEW_ABOUT, 111, 1, NULL, NULL);
    CHECK(failed_info == NULL, "registration failure returns NULL");
    CHECK(win_info_test_windows() == info_windows, "registration failure destroys dialog window");
    CHECK(win_info_test_contexts() == contexts, "registration failure frees caller context exactly once");
    HWND direct_info = win_info_dialog_open(NULL, WIN_INFO_VIEW_ABOUT, 112, 1, NULL, NULL);
    CHECK(direct_info && win_info_test_contexts() == contexts + 1, "normal INFO owns one context");
    win_info_dialog_close(direct_info);
    CHECK(win_info_test_contexts() == contexts, "NCDESTROY frees window context exactly once");
    CHECK(win_info_test_windows() == info_windows, "normal INFO window destroyed once");

    /* 1. Modeless About / Licence: test exact sequence About -> Licence -> About -> Close */
    win_app_request_about(app, NULL);
    win_app_drain(app);
    HWND about_hwnd = require_window(app, TEST_ROLE_INFO_ABOUT, NULL);
    CHECK(about_hwnd != NULL, "modeless about dialog presented");
    if (about_hwnd) {
        wchar_t title[128];
        GetWindowTextW(about_hwnd, title, lenof(title));
        CHECK(wcsstr(title, L"About") != NULL, "about window title confirmed");
        HWND text_ctrl = GetDlgItem(about_hwnd, IDA_TEXT);
        CHECK(text_ctrl != NULL, "about text control found");
        HWND lic_btn = GetDlgItem(about_hwnd, IDA_LICENCE);
        CHECK(lic_btn != NULL, "about licence button found");

        WinPromptTestSnapshot psnap = {0};
        CHECK(win_prompt_test_snapshot_by_hwnd(app, about_hwnd, &psnap), "prompt snapshot for about dialog");
        WinInfoViewKind aview = WIN_INFO_VIEW_ABOUT;
        uint64_t aserial = 0, aview_gen = 0;
        bool a_ok = win_info_dialog_get_identity(about_hwnd, &aview, &aserial, &aview_gen);
        CHECK(a_ok && aview == WIN_INFO_VIEW_ABOUT, "about matches INFO identity");
        CHECK(aserial == psnap.serial && aview_gen == psnap.view_generation &&
              (int)aview == psnap.info_view, "about identity matches prompt snapshot");
        CHECK(require_window(wrong_app, TEST_ROLE_INFO_ABOUT, NULL) == NULL,
              "live INFO rejected for wrong app");
        win_prompt_deliver_view_result(app, aserial, aview_gen + 1, WIN_INFO_ACT_CLOSE);
        win_app_drain(app);
        CHECK(require_window(app, TEST_ROLE_INFO_ABOUT, NULL) == about_hwnd,
              "stale view generation cannot close live INFO");

        /* Drive loop with an explicit 50ms periodic wake timer to ensure bounded execution */
        HANDLE watchdog = CreateWaitableTimerW(NULL, FALSE, NULL);
        CHECK(watchdog != NULL, "create progress watchdog timer");
        LARGE_INTEGER due;
        due.QuadPart = -1000000LL; /* 100 ms */
        SetWaitableTimer(watchdog, &due, 50, NULL, NULL, FALSE);
        HandleWait *hw = add_handle_wait(watchdog, watchdog_handle, NULL);

        int steps = 0;
        DWORD cursor = 0;
        MSG msg;
        ULONGLONG start_tick = GetTickCount64();
        bool loop_ok = true;
        while (steps < 5 && (GetTickCount64() - start_tick) < 3000) {
            if (!win_tab_main_loop_step(app, &msg, &cursor)) {
                loop_ok = false;
                break;
            }
            steps++;
        }
        CHECK(loop_ok && steps == 5, "main loop steps cleanly while about is open without returning false");

        delete_handle_wait(hw);
        CloseHandle(watchdog);

        /* Switch from About to Licence */
        SendMessageW(about_hwnd, WM_COMMAND, MAKEWPARAM(IDA_LICENCE, BN_CLICKED), (LPARAM)lic_btn);
        win_app_drain(app);
    }

    HWND licence_hwnd = require_window(app, TEST_ROLE_INFO_LICENCE, NULL);
    CHECK(licence_hwnd != NULL, "licence dialog presented after switch");
    if (licence_hwnd) {
        wchar_t title[128];
        GetWindowTextW(licence_hwnd, title, lenof(title));
        CHECK(wcsstr(title, L"Licence") != NULL, "licence window title confirmed");

        WinPromptTestSnapshot lsnap = {0};
        CHECK(win_prompt_test_snapshot_by_hwnd(app, licence_hwnd, &lsnap), "prompt snapshot for licence dialog");
        WinInfoViewKind lview = WIN_INFO_VIEW_LICENCE;
        uint64_t lserial = 0, lview_gen = 0;
        bool l_ok = win_info_dialog_get_identity(licence_hwnd, &lview, &lserial, &lview_gen);
        CHECK(l_ok && lview == WIN_INFO_VIEW_LICENCE, "licence matches INFO identity");
        CHECK(lserial == lsnap.serial && lview_gen == lsnap.view_generation &&
              (int)lview == lsnap.info_view, "licence identity matches prompt snapshot");

        /* Switch back from Licence to About */
        SendMessageW(licence_hwnd, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
        win_app_drain(app);
    }

    HWND about_back = require_window(app, TEST_ROLE_INFO_ABOUT, NULL);
    CHECK(about_back != NULL, "switched back to about dialog");
    if (about_back) {
        wchar_t title[128];
        GetWindowTextW(about_back, title, lenof(title));
        CHECK(wcsstr(title, L"About") != NULL, "returned to about title");
        SendMessageW(about_back, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
        win_app_drain(app);
    }
    CHECK(require_window(app, TEST_ROLE_INFO_ABOUT, NULL) == NULL &&
          require_window(app, TEST_ROLE_INFO_LICENCE, NULL) == NULL, "all info views closed cleanly");
    WinInfoViewKind cview;
    uint64_t cserial = 0, cgen = 0;
    CHECK(!win_info_dialog_get_identity(about_hwnd, &cview, &cserial, &cgen),
          "closed about dialog identity accessor returns false");
    CHECK(!win_info_dialog_get_identity(licence_hwnd, &cview, &cserial, &cgen),
          "closed licence dialog identity accessor returns false");

    /* 2. Unicode Prompt with Chinese chars and mandatory live seat assertion */
    const struct WinGuiPromptFns *fns = win_tab_prompt_fns();
    WinLaunchRequest *tab_req = win_launch_request_new(WIN_LAUNCH_OPEN_SESSION);
    win_launch_request_set_conf(tab_req, conf_template);
    win_app_submit(app, tab_req);
    win_app_drain(app);
    WinGuiSeat *live_seat = win_app_seat(app, next_id - 1);
    CHECK(live_seat != NULL, "seat creation must succeed for unicode prompt test");
    if (live_seat) {
        Filename *fn = filename_from_wstr(L"D:\\测试\\日志_file_🎉.log");
        fns->logappend(live_seat, fn, NULL, NULL);
        win_app_drain(app);
        HWND prompt = require_window(app, TEST_ROLE_BACKEND_PROMPT, NULL);
        CHECK(prompt != NULL, "unicode log prompt window found");
        if (prompt) {
            CHECK(IsWindowUnicode(prompt), "prompt window is unicode");
            HWND edit = FindWindowExW(prompt, NULL, L"EDIT", NULL);
            CHECK(edit != NULL, "found multiline edit child");
            if (edit) {
                wchar_t text[512];
                GetWindowTextW(edit, text, lenof(text));
                CHECK(wcsstr(text, L"测试") != NULL, "edit contains chinese unicode text");
            }

            /* Step main loop while Unicode Prompt is active to ensure loop does not block or return false */
            HANDLE prompt_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
            CHECK(prompt_timer != NULL, "create prompt watchdog timer");
            LARGE_INTEGER pdue;
            pdue.QuadPart = -1000000LL; /* 100 ms */
            SetWaitableTimer(prompt_timer, &pdue, 50, NULL, NULL, FALSE);
            HandleWait *phw = add_handle_wait(prompt_timer, watchdog_handle, NULL);

            int psteps = 0;
            DWORD pcursor = 0;
            MSG pmsg;
            ULONGLONG pstart = GetTickCount64();
            bool ploop_ok = true;
            while (psteps < 5 && (GetTickCount64() - pstart) < 3000) {
                if (!win_tab_main_loop_step(app, &pmsg, &pcursor)) {
                    ploop_ok = false;
                    break;
                }
                psteps++;
            }
            CHECK(ploop_ok && psteps == 5, "main loop steps cleanly while unicode prompt is open");

            delete_handle_wait(phw);
            CloseHandle(prompt_timer);

            SendMessageW(prompt, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
            win_app_drain(app);
        }
        filename_free(fn);
    }

    test_message_layout(app);
    if (live_seat)
        test_message_keys(app, live_seat);
    test_wm_quit_loop_step_failure(app);
    win_app_shutdown(wrong_app);
    win_app_shutdown(app);
    drain_messages();
}

static void test_seat_abort_isolation(void)
{
    Conf *conf1 = conf_new();
    do_defaults(NULL, conf1);
    Conf *conf2 = conf_new();
    do_defaults(NULL, conf2);

    struct unicode_data ucs1, ucs2;
    memset(&ucs1, 0, sizeof(ucs1));
    memset(&ucs2, 0, sizeof(ucs2));
    init_ucs_generic(conf1, &ucs1);
    init_ucs_generic(conf2, &ucs2);

    TermWin tw1, tw2;
    memset(&tw1, 0, sizeof(tw1));
    memset(&tw2, 0, sizeof(tw2));
    tw1.vt = &dummy_termwin_vt;
    tw2.vt = &dummy_termwin_vt;

    Terminal *term1 = term_init(conf1, &ucs1, &tw1);
    term_size(term1, 24, 80, 0);
    Terminal *term2 = term_init(conf2, &ucs2, &tw2);
    term_size(term2, 24, 80, 0);
    set_legacy_charset_handling(false);

    term_set_userpass_charset(term1, 1); /* force UTF-8 */
    term_set_userpass_charset(term2, 2); /* force legacy non-UTF-8 */

    CHECK(term_get_userpass_charset(term1) == 1, "term1 charset override is UTF-8");
    CHECK(term_get_userpass_charset(term2) == 2, "term2 charset override is non-UTF-8");
    CHECK(term1 != NULL && term2 != NULL, "terminals initialized");

    Backend *b1 = NULL;
    Backend *b2 = NULL;
    char *rh1 = NULL, *rh2 = NULL;
    static const SeatVtable test_seat_vt = {
        .output = nullseat_output,
        .eof = nullseat_eof,
        .sent = nullseat_sent,
        .banner = nullseat_banner_to_stderr,
        .get_userpass_input = nullseat_get_userpass_input,
        .notify_session_started = nullseat_notify_session_started,
        .notify_remote_exit = nullseat_notify_remote_exit,
        .notify_remote_disconnect = nullseat_notify_remote_disconnect,
        .connection_fatal = nullseat_connection_fatal,
        .nonfatal = nullseat_nonfatal,
        .update_specials_menu = nullseat_update_specials_menu,
        .get_ttymode = nullseat_get_ttymode,
        .set_busy_status = nullseat_set_busy_status,
        .confirm_ssh_host_key = nullseat_confirm_ssh_host_key,
        .confirm_weak_crypto_primitive = nullseat_confirm_weak_crypto_primitive,
        .confirm_weak_cached_hostkey = nullseat_confirm_weak_cached_hostkey,
        .is_utf8 = nullseat_is_never_utf8,
        .echoedit_update = nullseat_echoedit_update,
        .get_display = nullseat_get_display,
        .get_windowid = nullseat_get_windowid,
        .get_window_pixel_size = nullseat_get_window_pixel_size,
        .stripctrl_new = nullseat_stripctrl_new,
        .set_trust_status = nullseat_set_trust_status,
        .can_set_trust_status = nullseat_can_set_trust_status_yes,
        .has_mixed_input_stream = nullseat_has_mixed_input_stream_yes,
        .verbose = nullseat_verbose_no,
        .interactive = nullseat_interactive_yes,
        .get_cursor_position = nullseat_get_cursor_position,
        .prompt_descriptions = nullseat_prompt_descriptions,
    };
    Seat seat1 = { &test_seat_vt };
    Seat seat2 = { &test_seat_vt };
    backend_init(&null_backend, &seat1, &b1, NULL, conf1, "127.0.0.1", 0, &rh1, false, false);
    backend_init(&null_backend, &seat2, &b2, NULL, conf2, "127.0.0.1", 0, &rh2, false, false);
    sfree(rh1);
    sfree(rh2);
    term_provide_backend(term1, b1);
    term_provide_backend(term2, b2);
    Ldisc *ldisc1 = ldisc_create(conf1, term1, b1, &seat1);
    Ldisc *ldisc2 = ldisc_create(conf2, term2, b2, &seat2);

    /* Verify actual response encoding: tab 1 sends UTF-8 "é" (0xC3 0xA9) and tab 2 gets legacy non-UTF8 */
    prompts_t *p1 = new_prompts();
    p1->callback = dummy_prompt_callback;
    p1->callback_ctx = term1;
    p1->to_server = true;
    p1->utf8 = true;
    add_prompt(p1, dupstr("P1: "), true);
    term_get_userpass_input(term1, p1);

    prompts_t *p2 = new_prompts();
    p2->callback = dummy_prompt_callback;
    p2->callback_ctx = term2;
    p2->to_server = true;
    p2->utf8 = true;
    add_prompt(p2, dupstr("P2: "), true);
    term_get_userpass_input(term2, p2);

    CHECK(term_get_userpass_utf8_override(term1) == true, "tab1 userpass utf8 override active");
    CHECK(term_get_userpass_utf8_override(term2) == false, "tab2 userpass utf8 override inactive");

    /* Send "é" into tab1 (UTF-8) followed by Enter */
    ldisc_send(ldisc1, "\xC3\xA9\r", 3, true);
    run_toplevel_callbacks();
    SeatPromptResult r1 = term_get_userpass_input(term1, p1);
    CHECK(r1.kind == SPRK_OK, "tab1 prompt completed with input");
    CHECK(p1->n_prompts == 1 && p1->prompts[0]->result != NULL, "tab1 prompt has result");
    if (p1->n_prompts == 1 && p1->prompts[0]->result) {
        CHECK(!strcmp(p1->prompts[0]->result->s, "\xC3\xA9"), "tab1 prompt receives UTF-8 encoded é bytes");
    }

    /* Send "é" into tab2 (legacy CP1252 / ACP) followed by Enter */
    ldisc_send(ldisc2, "\xE9\r", 2, true);
    run_toplevel_callbacks();
    SeatPromptResult r2 = term_get_userpass_input(term2, p2);
    CHECK(r2.kind == SPRK_OK, "tab2 prompt completed with input");
    CHECK(p2->n_prompts == 1 && p2->prompts[0]->result != NULL, "tab2 prompt has result");
    if (p2->n_prompts == 1 && p2->prompts[0]->result) {
        CHECK(!strcmp(p2->prompts[0]->result->s, "\xE9"), "tab2 prompt receives legacy non-UTF8 encoded é bytes");
    }

    free_prompts(p1);
    free_prompts(p2);

    ldisc_free(ldisc1);
    ldisc_free(ldisc2);
    backend_free(b1);
    backend_free(b2);
    term_free(term1);
    term_free(term2);
    conf_free(conf1);
    conf_free(conf2);
}

int test_win_instance_main(int argc, char **argv);
int test_pickers_clipboard(Conf *defaults);
int test_geometry_demo(Conf *defaults);

int test_launch_integration(void);
int test_launch_integration_child(int id);
int test_launch_helper_child(void);
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--helper-child"))
        return test_launch_helper_child();
    if (argc > 1 && !strcmp(argv[1], "--launch-integration"))
        return test_launch_integration();
    if (argc == 3 && !strcmp(argv[1], "--parser-child"))
        return test_launch_integration_child(atoi(argv[2]));
    bool picker_tests = argc > 1 && !strcmp(argv[1], "--picker-clipboard-tests");
    bool geometry_tests = argc > 1 && !strcmp(argv[1], "--geometry-demo-tests");
    if (argc > 1 && !picker_tests && !geometry_tests) return test_win_instance_main(argc, argv);
    /* Isolate every registry read/write of this process without providing an
     * environment-controlled production namespace override. */
    char keyname[160];
    uint8_t registry_nonce[8];
    CHECK(win_read_random(registry_nonce, sizeof(registry_nonce)), "random registry namespace");
    snprintf(keyname, sizeof(keyname), "Software\\PuTTYTabTests\\Foundation-%lu-%02x%02x%02x%02x%02x%02x%02x%02x",
             (unsigned long)GetCurrentProcessId(), registry_nonce[0], registry_nonce[1],
             registry_nonce[2], registry_nonce[3], registry_nonce[4], registry_nonce[5],
             registry_nonce[6], registry_nonce[7]);
    HKEY isolated;
    CHECK(RegCreateKeyExA(HKEY_CURRENT_USER, keyname, 0, NULL, 0,
                         KEY_ALL_ACCESS, NULL, &isolated, NULL) == ERROR_SUCCESS,
          "create isolated test registry");
    CHECK(RegOverridePredefKey(HKEY_CURRENT_USER, isolated) == ERROR_SUCCESS,
          "isolate test registry");
    hinst = GetModuleHandle(NULL);
    sk_init();
    prompts_t *password_prompts = new_prompts();
    password_prompts->to_server = true;
    add_prompt(password_prompts, dupstr("Password:"), false);
    char *one_shot_password = dupstr("local-test-secret");
    cmdline_get_passwd_input_state password_state = cmdline_get_passwd_input_state_new;
    CHECK(cmdline_get_passwd_input_explicit(password_prompts, &password_state,
          &one_shot_password, false).kind == SPRK_OK && !one_shot_password,
          "actual explicit password consumes and clears its slot once");
    CHECK(cmdline_get_passwd_input_explicit(password_prompts, &password_state,
          &one_shot_password, false).kind == SPRK_SW_ABORT,
          "same attempt cannot replay consumed password");
    password_state = cmdline_get_passwd_input_state_new;
    CHECK(cmdline_get_passwd_input_explicit(password_prompts, &password_state,
          &one_shot_password, false).kind == SPRK_INCOMPLETE,
          "restart without command password returns to interactive input");
    free_prompts(password_prompts);
    test_charset_prompt_abort();
    defaults = conf_new();
    do_defaults(NULL, defaults);
    conf_launch_schema_init(defaults);
    if (picker_tests || geometry_tests) {
        int result = geometry_tests ? test_geometry_demo(defaults) :
            test_pickers_clipboard(defaults);
        conf_free(defaults);
        sk_cleanup();
        RegOverridePredefKey(HKEY_CURRENT_USER, NULL);
        RegCloseKey(isolated);
        RegDeleteTreeA(HKEY_CURRENT_USER, keyname);
        return (failures > 0) ? 1 : result;
    }
    conf_set_str(defaults, CONF_host, "local-test.invalid");
    /* Real Windows compiled defaults contain all three canonical GSS entries,
     * even if no corresponding DLL is installed on this machine. */
    CHECK(conf_has_int_key(defaults, CONF_ssh_gsslist, 2), "nonzero production GSS domain");
    Conf *bad = conf_copy(defaults);
    conf_set_int_int(bad, CONF_ssh_gsslist, 1,
                     conf_get_int_int(bad, CONF_ssh_gsslist, 0));
    char *schema_err = NULL;
    CHECK(!conf_validate_for_launch(bad, &schema_err), "reject duplicate GSS preference");
    sfree(schema_err);
    conf_copy_into(bad, defaults);
    conf_set_int_int(bad, CONF_ssh_kexlist, 0, KEX_MAX);
    CHECK(!conf_validate_for_launch(bad, &schema_err), "reject out-of-domain KEX");
    sfree(schema_err);
    conf_copy_into(bad, defaults);
    conf_set_int_int(bad, CONF_colours, 0, 256);
    CHECK(!conf_validate_for_launch(bad, &schema_err), "reject colour outside byte range");
    sfree(schema_err);
    conf_free(bad);
    /* The existing non-wire data is retained, not allocated a second time. */
    WinLaunchRequest *boundary = win_launch_request_new(WIN_LAUNCH_OPEN_SESSION);
    boundary->password = snewn(60001, char);
    memset(boundary->password, 'x', 60000);
    boundary->password[60000] = '\0';
    win_launch_request_set_conf(boundary, defaults);
    char *boundary_err = NULL;
    CHECK(win_launch_request_assign_id(boundary, &boundary_err),
          "assign boundary request ID");
    size_t boundary_charge = win_launch_request_charge(boundary, &boundary_err);
    size_t replacement_len = win_launch_measure_conf(defaults);
    WinAdmitBudget *boundary_budget = win_admit_budget_new(
        1, boundary_charge + replacement_len);
    CHECK(win_admit_try_reserve(boundary_budget, boundary_charge,
                                &boundary->ticket) == 1,
          "reserve boundary draft");
    CHECK(win_launch_prepare_draft(boundary, defaults, &boundary_err),
          "draft replacement fits without duplicating unchanged data");
    sfree(boundary_err);
    win_launch_request_free(boundary);
    win_admit_budget_owner_release(boundary_budget);
    budget = win_admit_budget_new(64, WIN_LAUNCH_MAX_QUEUE_BYTES);
    WinAppEffects effects;
    memset(&effects, 0, sizeof(effects));
    effects.create = fake_create;
    effects.destroy = fake_destroy;
    effects.is_live = fake_live;
    effects.apply_reconfig = fake_apply;
    win_app_test_fail_creation(1);
    CHECK(!win_app_new_with_effects(hinst, &effects),
          "frame creation failure is reported and unwound");
    win_app_test_fail_creation(2);
    CHECK(!win_app_new_with_effects(hinst, &effects),
          "tab strip creation failure is reported and unwound");
    win_app_test_fail_creation(0);
    WinApp *app = win_app_new_with_effects(hinst, &effects);
    CHECK(win_app_hwnd(app) != NULL, "create own frame");
    /* Saturate the actual production outer loop with WM_NETEVENT messages.
     * Every turn must still drain root effects and service a ready HANDLE. */
    HANDLE loop_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    HandleWait *loop_wait = add_handle_wait(loop_event, loop_handle, NULL);
    MSG loop_msg; memset(&loop_msg, 0, sizeof(loop_msg)); DWORD loop_cursor = 0;
    for (int turn=0; turn<20; turn++) {
        for (int n=0; n<96; n++)
            CHECK(PostMessageW(win_app_hwnd(app), WM_NETEVENT, 0, 0),
                  "post sustained network message stream");
        win_app_enqueue_effect(app, loop_effect, NULL, NULL);
        SetEvent(loop_event);
        CHECK(win_tab_main_loop_step(app, &loop_msg, &loop_cursor),
              "production outer loop survives sustained network messages");
        CHECK(loop_handle_runs == turn+1 && loop_effect_runs == turn+1,
              "ready handle and root effect progress under message pressure");
    }
    delete_handle_wait(loop_wait); CloseHandle(loop_event);
    while (PeekMessageW(&loop_msg, win_app_hwnd(app), WM_NETEVENT, WM_NETEVENT, PM_REMOVE)) {}
    char *save_error = save_settings("queued-deleted-session", defaults);
    CHECK(!save_error, "save isolated queued session");
    sfree(save_error);
    win_app_open_saved(app, "queued-deleted-session");
    del_settings("queued-deleted-session");
    win_app_drain(app);
    CHECK(created == 0, "deleted queued session does not open defaults");
    HWND missing_notice = require_window(app, TEST_ROLE_NOTICE, NULL);
    CHECK(missing_notice != NULL, "deleted queued session shows error");
    if (missing_notice) SendMessage(missing_notice, WM_COMMAND, IDOK, 0);
    win_app_drain(app);
    win_app_submit(app, request(WIN_LAUNCH_OPEN_SESSION));
    win_app_drain(app);
    CHECK(created == 1, "root creates first session");
    for (int i = 0; i < 40; i++) {
        win_app_enqueue_completion(app, count_completion, snew(int), discard_payload);
        win_app_enqueue_effect(app, count_effect, snew(int), discard_payload);
    }
    win_app_begin_modal(app);
    win_app_drain(app);
    CHECK(completion_runs == 32 && effect_runs == 0,
          "actual root bounds completions at 32 and blocks ordinary effects");
    win_app_drain(app);
    CHECK(completion_runs == 40 && effect_runs == 0 && !win_app_has_runnable_work(app),
          "barrier-aware runnable work does not spin on blocked effects");
    win_app_end_modal(app);
    win_app_drain(app);
    CHECK(effect_runs == 32, "actual root bounds eligible lifecycle effects at 32");
    win_app_drain(app);
    CHECK(effect_runs == 40 && discarded == 0, "executed callback ownership detached exactly once");
    nonfatal("Local asynchronous informational notice");
    CHECK(require_window(app, TEST_ROLE_NOTICE, NULL) == NULL, "nonfatal notice only queues from caller");
    win_app_drain(app);
    HWND nf_prompt = require_window(app, TEST_ROLE_NOTICE, NULL);
    CHECK(nf_prompt != NULL, "nonfatal notice presents at root");
    if (nf_prompt) SendMessage(nf_prompt, WM_COMMAND, IDOK, 0);
    win_app_drain(app);
    old_keyfile_warning();
    win_app_drain(app);
    HWND kf_prompt = require_window(app, TEST_ROLE_NOTICE, NULL);
    CHECK(kf_prompt != NULL, "shared old-key warning uses optional async hook");
    if (kf_prompt) SendMessage(kf_prompt, WM_COMMAND, IDOK, 0);
    win_app_drain(app);
    WinGuiSeat *seat = win_app_seat(app, 1);
    const struct WinGuiPromptFns *fns = win_tab_prompt_fns();
    SeatDialogText *text = seat_dialog_text_new();
    seat_dialog_text_append(text, SDT_TITLE, "Local test");
    seat_dialog_text_append(text, SDT_PARA, "No connection is made");
    fns->weak(seat, text, false, answer, seat);
    win_app_submit(app, request(WIN_LAUNCH_OPEN_SESSION));
    win_app_drain(app);
    HWND prompt = require_window(app, TEST_ROLE_BACKEND_PROMPT, NULL);
    CHECK(prompt != NULL, "pending modal presents despite barrier");
    CHECK(created == 1, "pending modal suppresses queued launch");
    CHECK(!IsWindowEnabled(win_app_hwnd(app)), "modal disables frame");
    fns->cancel(seat, seat);
    CHECK(IsWindow(prompt), "consumer cancel leaves retirement to root");
    win_app_drain(app);
    CHECK(!IsWindow(prompt), "root retires cancelled UI");
    CHECK(callbacks == 0, "consumer cancel never calls dead consumer");
    CHECK(created == 2, "launch runs after retirement");

    fns->weak(seat, text, false, answer, seat);
    win_app_drain(app);
    prompt = require_window(app, TEST_ROLE_BACKEND_PROMPT, NULL);
    SendMessage(prompt, WM_COMMAND, IDYES, 0);
    fns->cancel(seat, seat);
    win_app_drain(app);
    CHECK(callbacks == 0, "answered-before-cancel invalidates callback");
    CHECK(IsWindowEnabled(win_app_hwnd(app)), "duplicate retire releases barrier");

    fns->weak(seat, text, false, answer, seat);
    win_app_drain(app);
    prompt = require_window(app, TEST_ROLE_BACKEND_PROMPT, NULL);
    MSG cancel_key;
    memset(&cancel_key, 0, sizeof(cancel_key));
    cancel_key.hwnd = prompt;
    cancel_key.message = WM_KEYDOWN;
    cancel_key.wParam = VK_ESCAPE;
    CHECK(win_app_filter_message(app, &cancel_key), "active prompt handles its own Escape key");
    CHECK(callbacks == 0, "WndProc only records answer");
    win_app_drain(app);
    CHECK(callbacks == 1 && last_result == SPRK_USER_ABORT,
          "user cancel is distinct from consumer cancellation");

    seat->initialising_backend = true;
    win_app_request_close_tab(app, seat);
    win_app_request_close_tab(app, seat);
    win_app_drain(app);
    HWND confirm = require_window(app, TEST_ROLE_CONFIRM, NULL);
    CHECK(confirm != NULL, "close confirmation shown");
    SendMessage(confirm, WM_COMMAND, IDCANCEL, 0);
    win_app_drain(app);
    CHECK(destroyed == 0 && !win_app_busy(app), "cancel coalesces close repeats");
    SendMessage(win_app_hwnd(app), WM_CLOSE, 0, 0);
    SendMessage(win_app_hwnd(app), WM_CLOSE, 0, 0);
    win_app_drain(app);
    confirm = require_window(app, TEST_ROLE_CONFIRM, NULL);
    CHECK(confirm != NULL, "whole-frame live exit confirmation shown");
    SendMessage(confirm, WM_COMMAND, IDCANCEL, 0);
    win_app_drain(app);
    CHECK(destroyed == 0 && IsWindow(win_app_hwnd(app)) && !win_app_busy(app),
          "cancel removes repeated whole-frame exits without any session effects");
    win_app_request_close_tab(app, seat);
    win_app_drain(app);
    confirm = require_window(app, TEST_ROLE_CONFIRM, NULL);
    CHECK(confirm != NULL, "find confirm for commit test");
    if (confirm) SendMessage(confirm, WM_COMMAND, IDOK, 0);
    CHECK(destroyed == 0, "confirm WndProc does not destroy session");
    win_app_drain(app);
    CHECK(destroyed == 1, "own root commit closes session under barrier");

    WinLaunchRequest *draft = request(WIN_LAUNCH_SHOW_PREFILLED_CONFIG);
    win_app_submit(app, draft);
    win_app_drain(app);
    HWND editor = win_app_config_hwnd(app);
    CHECK(editor != NULL, "production modeless draft opens");
    if (!editor || require_window(app, TEST_ROLE_DRAFT, win_app_hwnd(app)) != editor) {
        CHECK(false, "validate draft identity before child enumeration");
        goto shutdown_app;
    }
    HWND open = NULL;
    EnumChildWindows(editor, find_open, (LPARAM)&open);
    CHECK(open != NULL, "find production Open control");
    if (!open) goto shutdown_app;
    bool edited = false;
    EnumChildWindows(editor, edit_host, (LPARAM)&edited);
    CHECK(edited, "edit live production host field");
    /* Force old+new preallocation to fail. The same HWND, Conf snapshot,
     * password, context, and ticket must survive, rather than reopening a
     * saved snapshot and silently discarding edits. */
    size_t draft_charge = win_admit_ticket_bytes(draft->ticket);
    strbuf *original_wire = draft->conf_wire;
    WinAdmitTicket *blocker = NULL;
    CHECK(win_admit_try_reserve(budget, WIN_LAUNCH_MAX_QUEUE_BYTES - draft_charge - 1,
                               &blocker) == 1, "fill draft snapshot budget");
    SendMessage(editor, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(open), BN_CLICKED), (LPARAM)open);
    CHECK(IsWindow(editor), "draft remains FINISH_PENDING until root");
    win_app_drain(app);
    CHECK(win_app_config_hwnd(app) == editor && IsWindow(editor),
          "preallocation failure preserves the same editable window");
    CHECK(draft->conf_wire == original_wire &&
          win_admit_ticket_bytes(draft->ticket) == draft_charge,
          "failed preallocation keeps original snapshot and ticket charge");
    win_admit_ticket_release(blocker);
    HWND budget_prompt = require_window(app, TEST_ROLE_NOTICE, NULL);
    CHECK(budget_prompt != NULL, "budget failure presents notice");
    if (budget_prompt) SendMessage(budget_prompt, WM_COMMAND, IDOK, 0);
    win_app_drain(app);
    CHECK(IsWindowEnabled(editor), "draft editing reenabled after budget notice");
    SendMessage(editor, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(open), BN_CLICKED), (LPARAM)open);
    win_app_drain(app);
    CHECK(!IsWindow(editor) && created == 3, "root finalizes and commits draft");
    CHECK(!strcmp(last_created_host, "edited-draft.invalid"),
          "budget failure preserves unsaved edits through successful retry");
    CHECK(win_admit_outstanding_count(budget) == 0, "draft ticket retired");

    seat = win_app_seat(app, 2);
    seat->fatal_seen = true;
    seat->fatal_message = dupstr("local deterministic fatal");
    win_app_on_remote_exit(app, seat);
    win_app_drain(app);
    CHECK(seat->error_shown && seat->pinned, "fatal keeps restartable error tab");
    HWND fatal_prompt = require_window(app, TEST_ROLE_NOTICE, NULL);
    CHECK(fatal_prompt != NULL, "fatal uses coordinated modeless notice");
    if (fatal_prompt) SendMessage(fatal_prompt, WM_COMMAND, IDOK, 0);
    win_app_drain(app);
    win_app_on_remote_exit(app, seat);
    win_app_drain(app);
    CHECK(require_window(app, TEST_ROLE_NOTICE, NULL) == NULL, "fatal shown once per attempt");
    seat->has_pending_resize = true;
    seat->session_started = true;
    seat->attention = true;
    seat->pending_cols = 100;
    seat->decision_pending = true;
    seat->cmdline_password_local = dupstr("one-attempt-secret");
    uint64_t generation = seat->attempt_generation;
    win_tab_reset_attempt(seat);
    CHECK(seat->attempt_generation == generation + 1 && !seat->error_shown &&
          !seat->fatal_seen && !seat->decision_pending && !seat->has_pending_resize &&
          !seat->session_started && !seat->attention &&
          !seat->fatal_message && !seat->cmdline_password_local,
          "actual production reset clears all attempt-local flags and secrets");

    win_app_submit(app, request(WIN_LAUNCH_SHOW_PREFILLED_CONFIG));
    win_app_drain(app);
    editor = win_app_config_hwnd(app);
    win_app_request_reconfig(app, seat);
    fns->weak(seat, text, false, answer, seat);
    win_app_submit(app, request(WIN_LAUNCH_OPEN_SESSION));
    win_app_drain(app);
    CHECK(created == 3 && !IsWindowEnabled(editor), "pending prompt and reconfig preserve disabled draft");
    fns->cancel(seat, seat);
    win_app_drain(app);
    HWND reconfig = require_window(app, TEST_ROLE_RECONFIG, NULL);
    CHECK(reconfig != NULL && seat->pin_count == 1, "reconfig pins stable target at open");
    SendMessage(reconfig, WM_CLOSE, 0, 0);
    CHECK(seat->pin_count == 1, "cancel finish intent retains pin until root");
    win_app_drain(app);
    CHECK(seat->pin_count == 0 && win_app_config_hwnd(app) == editor &&
          IsWindowEnabled(editor), "root cancel preserves and reenables same draft");
    CHECK(created == 4, "queued launch resumes after reconfig cancel");
    win_app_request_reconfig(app, seat);
    win_app_drain(app);
    reconfig = require_window(app, TEST_ROLE_RECONFIG, NULL);
    CHECK(reconfig && IsWindow(reconfig), "validate reconfig before child enumeration");
    if (!reconfig || !IsWindow(reconfig)) goto shutdown_app;
    open = NULL;
    EnumChildWindows(reconfig, find_open, (LPARAM)&open);
    CHECK(open != NULL, "find production Apply control");
    if (!open) goto shutdown_app;
    win_app_submit(app, request(WIN_LAUNCH_OPEN_SESSION));
    SendMessage(reconfig, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(open), BN_CLICKED), (LPARAM)open);
    win_app_drain(app);
    CHECK(applies == 1 && apply_under_token && created_at_apply == 4 && created == 5,
          "own reconfig commit applies under pin and disabled frame before queued launch");
    SendMessage(editor, WM_CLOSE, 0, 0);
    CHECK(IsWindow(editor), "cancel draft waits for root finish");
    win_app_drain(app);
    CHECK(win_app_config_hwnd(app) == NULL, "root consumes cancelled draft slot");

    show_ca_config_box(NULL);
    CHECK(require_window(app, TEST_ROLE_CA, NULL) == NULL, "shared CA hook only enqueues");
    win_app_drain(app);
    HWND ca = require_window(app, TEST_ROLE_CA, NULL);
    CHECK(ca != NULL && !IsWindowEnabled(win_app_hwnd(app)), "CA uses modeless coordinated transaction");
    if (ca) {
        win_app_request_about(app, ca);
        win_app_drain(app);
        HWND nested_info = require_window(app, TEST_ROLE_INFO_ABOUT, ca);
        CHECK(nested_info != NULL, "INFO matcher accepts live CA parent identity");
        if (nested_info) {
            WinPromptTestSnapshot nested = {0};
            bool have_nested = win_prompt_test_snapshot_by_hwnd(app, nested_info, &nested);
            CHECK(have_nested && win_app_ui_parent_alive(app, &nested.parent), "INFO parent production check accepts current epoch");
            WinUiParentIdentity stale = nested.parent;
            stale.epoch++;
            CHECK(!win_app_ui_parent_alive(app, &stale), "production parent check rejects stale epoch");
            SendMessageW(nested_info, WM_CLOSE, 0, 0);
            win_app_drain(app);
        }
    }
    SendMessage(ca, WM_CLOSE, 0, 0);
    win_app_drain(app);
    CHECK(IsWindowEnabled(win_app_hwnd(app)), "CA root finish releases transaction");

    /* The actual New command captures a fresh context and obtains the same
     * broker admission ticket as initial and forwarded requests. */
    char controller_ns[120];
    snprintf(controller_ns, sizeof(controller_ns), "Controller-%lu-%02x%02x%02x%02x",
             (unsigned long)GetCurrentProcessId(), registry_nonce[0], registry_nonce[1],
             registry_nonce[2], registry_nonce[3]);
    WinLaunchRequest *initial_new = win_launch_request_new(WIN_LAUNCH_SHOW_NEW_CONFIG);
    char *new_err = NULL;
    CHECK(win_launch_request_assign_id(initial_new, &new_err), "initial New ID");
    sfree(new_err); new_err = NULL;
    CHECK(win_launch_context_capture(&initial_new->ctx, false, false, &new_err), "initial New context");
    sfree(initial_new->ctx->cwd);
    initial_new->ctx->cwd = dupwcs(L"C:\\captured-picker-origin");
    sfree(initial_new->ctx->cwd_utf8);
    initial_new->ctx->cwd_utf8 = dupstr("C:\\captured-picker-origin");
    sfree(new_err); new_err = NULL;
    WinInstanceOptions instance_options = { controller_ns };
    CHECK(win_instance_claim_with_options(initial_new, &instance_options, &new_err) == WIN_INSTANCE_PRIMARY,
          "isolated initial New admitted through same queue");
    sfree(new_err);
    win_instance_set_hwnd(win_app_hwnd(app));
    win_instance_drain(submit_from_broker, app);
    win_app_drain(app);
    editor = win_app_config_hwnd(app);
    wchar_t *picker_initial = win_app_picker_initial(editor, L"keys\\test.ppk");
    CHECK(picker_initial && !_wcsicmp(picker_initial, L"C:\\captured-picker-origin\\keys\\test.ppk"),
          "draft picker initial path uses the forwarding caller's cwd");
    sfree(picker_initial);
    win_app_show_new_config(app);
    win_instance_drain(submit_from_broker, app);
    win_app_drain(app);
    CHECK(editor && win_app_config_hwnd(app) == editor,
          "local noargs coalesces without replacing existing draft context");
    SendMessage(editor, WM_CLOSE, 0, 0);
    win_app_drain(app);
    win_app_show_new_config(app);
    win_instance_drain(submit_from_broker, app);
    win_app_drain(app);
    editor = win_app_config_hwnd(app);
    if (!editor || require_window(app, TEST_ROLE_DRAFT, win_app_hwnd(app)) != editor) {
        CHECK(false, "validate local New draft before child enumeration");
        goto shutdown_app;
    }
    edited = false;
    EnumChildWindows(editor, fill_empty_host, (LPARAM)&edited);
    open = NULL;
    EnumChildWindows(editor, find_open, (LPARAM)&open);
    CHECK(edited && open, "edit actual locally admitted New draft");
    if (!edited || !open) goto shutdown_app;
    SendMessage(editor, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(open), BN_CLICKED), (LPARAM)open);
    win_app_drain(app);
    CHECK(!win_app_config_hwnd(app) && created == 6 && last_create_had_context,
          "local New accepts with ticket and fresh Unicode cwd/env/app context");

    win_app_submit(app, request(WIN_LAUNCH_SHOW_PREFILLED_CONFIG));
    win_app_submit(app, request(WIN_LAUNCH_SHOW_PREFILLED_CONFIG));
    win_app_drain(app);
    editor = win_app_config_hwnd(app);
    if (!editor || require_window(app, TEST_ROLE_DRAFT, win_app_hwnd(app)) != editor) {
        CHECK(false, "validate FIFO draft before child enumeration");
        goto shutdown_app;
    }
    open = NULL;
    EnumChildWindows(editor, find_open, (LPARAM)&open);
    CHECK(open != NULL, "validate FIFO Open control");
    if (!open) goto shutdown_app;
    fail_next_create = true;
    SendMessage(editor, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(open), BN_CLICKED), (LPARAM)open);
    win_app_drain(app);
    CHECK(created == 6 && !win_app_config_hwnd(app) &&
          win_admit_outstanding_count(budget) == 1,
          "failed final window effect retires current request but reserves FIFO transition");
    HWND fail_prompt = require_window(app, TEST_ROLE_NOTICE, NULL);
    CHECK(fail_prompt != NULL, "window creation failure is visible");
    win_app_show_new_config(app);
    win_instance_drain(submit_from_broker, app);
    if (fail_prompt) SendMessage(fail_prompt, WM_COMMAND, IDOK, 0);
    win_app_drain(app);
    editor = win_app_config_hwnd(app);
    CHECK(editor && win_admit_outstanding_count(budget) == 1,
          "FIFO successor installs before coalesced noargs after create failure");
    SendMessage(editor, WM_CLOSE, 0, 0);
    win_app_drain(app);
    CHECK(win_admit_outstanding_count(budget) == 0, "cancel FIFO successor releases its ticket");

    /* Shutdown owns queued completions and still-open dialogs. */
    fns->weak(win_app_seat(app, 2), text, false, answer, win_app_seat(app, 2));
    win_app_submit(app, request(WIN_LAUNCH_SHOW_PREFILLED_CONFIG));
    win_app_enqueue_completion(app, count_completion, snew(int), discard_payload);
    win_app_enqueue_effect(app, count_effect, snew(int), discard_payload);
shutdown_app:
    win_app_shutdown(app);
    drain_messages();
    CHECK(discarded == 2 && completion_runs == 40 && effect_runs == 40,
          "shutdown releases owned completion and lifecycle payloads without invocation");
    CHECK(callbacks == 1, "shutdown invokes no consumer");
    CHECK(win_admit_outstanding_count(budget) == 0, "shutdown frees all queues");
    seat_dialog_text_free(text);

    /* Run the targeted regression test suites */
    run_standalone_regression_tests(defaults, &effects);
    test_seat_abort_isolation();

    conf_free(defaults);
    win_admit_budget_owner_release(budget);

    sk_cleanup();
    RegOverridePredefKey(HKEY_CURRENT_USER, NULL);
    RegCloseKey(isolated);
    RegDeleteTreeA(HKEY_CURRENT_USER, keyname);
    printf("production controller: %d failures; created=%d destroyed=%d\n", failures, created, destroyed);
    return failures ? 1 : 0;
}
