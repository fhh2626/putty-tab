/* Production controller, terminal HWNDs, menus and per-job timer captures.
 * No broker claim and no network endpoint; demo tabs use null_backend. */
#include <stdio.h>
#include <string.h>
#include "putty.h"
#include <commctrl.h>
#include "putty-app.h"
#include "win-gui-seat.h"
#include "terminal.h"

static int failures;
#define CHECK(x, msg) do { if (!(x)) { fprintf(stderr, "FAIL geometry/demo: %s\n", msg); failures++; } } while (0)

/* Final platform effect only. The production root controller, demo timers,
 * job identities and cancellation are unchanged; the screen-capture effect
 * is recorded because a hidden verification desktop has no display surface. */
struct shot { HWND hwnd; wchar_t path[MAX_PATH]; };
static struct shot shots[16];
static int nshots;
static char *record_shot(HWND hwnd, const wchar_t *path)
{
    if (nshots < (int)lenof(shots)) {
        shots[nshots].hwnd = hwnd;
        wcsncpy(shots[nshots].path, path, lenof(shots[nshots].path)-1);
        shots[nshots].path[lenof(shots[nshots].path)-1] = 0;
        nshots++;
    }
    return NULL;
}
static bool shot_seen(const wchar_t *path)
{
    for (int i = 0; i < nshots; i++)
        if (!wcscmp(shots[i].path, path)) return true;
    return false;
}
static HWND shot_target(const wchar_t *path)
{
    for (int i = 0; i < nshots; i++)
        if (!wcscmp(shots[i].path, path)) return shots[i].hwnd;
    return NULL;
}

static WinLaunchRequest *demo_request(Conf *conf, const wchar_t *path)
{
    WinLaunchRequest *req = win_launch_request_new(WIN_LAUNCH_DEMO_TERMINAL);
    win_launch_request_set_conf(req, conf);
    char *err = NULL;
    CHECK(win_launch_context_capture(&req->ctx, false, false, &err), "capture caller context");
    sfree(err);
    req->demo_input_utf8 = dupstr("local demo\r\n");
    req->demo_output = path ? dupwcs(path) : NULL;
    return req;
}
static void select_tab(WinApp *app, int index)
{
    HWND tabs = FindWindowExW(win_app_hwnd(app), NULL, WC_TABCONTROLW, NULL);
    CHECK(tabs != NULL, "production tabstrip exists");
    TabCtrl_SetCurSel(tabs, index);
    NMHDR hdr = {tabs, (UINT_PTR)GetDlgCtrlID(tabs), TCN_SELCHANGE};
    SendMessageW(win_app_hwnd(app), WM_NOTIFY, hdr.idFrom, (LPARAM)&hdr);
    win_app_drain(app);
}
static uint64_t strip_id(HWND tabs, int index)
{
    TCITEMW item = {0};
    item.mask = TCIF_PARAM;
    SendMessageW(tabs, TCM_GETITEMW, index, (LPARAM)&item);
    return (uint64_t)item.lParam;
}
static LPARAM strip_point(HWND tabs, int index)
{
    RECT rc = {0};
    TabCtrl_GetItemRect(tabs, index, &rc);
    return MAKELPARAM(rc.left + 12, (rc.top + rc.bottom) / 2);
}
static bool press_tab_key(WinApp *app, HWND hwnd, bool shift, bool alt)
{
    BYTE old[256], keys[256];
    GetKeyboardState(old);
    memcpy(keys, old, sizeof(keys));
    keys[VK_CONTROL] = 0x80;
    keys[VK_SHIFT] = shift ? 0x80 : 0;
    keys[VK_MENU] = alt ? 0x80 : 0;
    SetKeyboardState(keys);
    MSG msg = {hwnd, WM_KEYDOWN, VK_TAB, 1};
    bool handled = win_app_filter_message(app, &msg);
    SetKeyboardState(old);
    return handled;
}
static void test_switch_and_reorder(Conf *conf, const WinAppEffects *effects)
{
    WinApp *app = win_app_new_with_effects(hinst, effects);
    CHECK(app != NULL, "tab-order frame");
    if (!app)
        return;
    for (int i = 0; i < 3; i++)
        win_app_submit(app, demo_request(conf, NULL));
    win_app_drain(app);
    HWND tabs = FindWindowExW(win_app_hwnd(app), NULL, WC_TABCONTROLW, NULL);
    CHECK(TabCtrl_GetItemCount(tabs) == 3, "three tabs to reorder");
    uint64_t id[3];
    WinGuiSeat *s[3];
    for (int i = 0; i < 3; i++) {
        id[i] = strip_id(tabs, i);
        s[i] = win_app_seat(app, id[i]);
    }
    if (!s[0] || !s[1] || !s[2]) {
        CHECK(false, "every strip item names a seat");
        win_app_shutdown(app);
        return;
    }

    CHECK(win_app_is_active(app, s[2]), "newest tab starts active");
    CHECK(press_tab_key(app, s[2]->term_hwnd, false, false), "Ctrl+Tab is consumed");
    win_app_drain(app);
    CHECK(win_app_is_active(app, s[0]), "Ctrl+Tab wraps to the first tab");
    press_tab_key(app, s[0]->term_hwnd, true, false);
    win_app_drain(app);
    CHECK(win_app_is_active(app, s[2]), "Ctrl+Shift+Tab wraps to the last tab");
    press_tab_key(app, s[2]->term_hwnd, false, false);
    press_tab_key(app, s[2]->term_hwnd, false, false);
    win_app_drain(app);
    CHECK(win_app_is_active(app, s[1]), "two queued presses advance two tabs");
    CHECK(!press_tab_key(app, s[1]->term_hwnd, false, true), "AltGr+Tab is left alone");

    /* A press without movement selects but does not reorder. */
    SendMessageW(tabs, WM_LBUTTONDOWN, MK_LBUTTON, strip_point(tabs, 0));
    SendMessageW(tabs, WM_LBUTTONUP, 0, strip_point(tabs, 0));
    win_app_drain(app);
    CHECK(win_app_is_active(app, s[0]) && strip_id(tabs, 0) == id[0],
          "plain click only selects");

    SendMessageW(tabs, WM_LBUTTONDOWN, MK_LBUTTON, strip_point(tabs, 0));
    SendMessageW(tabs, WM_MOUSEMOVE, MK_LBUTTON, strip_point(tabs, 2));
    win_app_drain(app);
    SendMessageW(tabs, WM_LBUTTONUP, 0, strip_point(tabs, 2));
    win_app_drain(app);
    CHECK(strip_id(tabs, 0) == id[1] && strip_id(tabs, 1) == id[2] &&
          strip_id(tabs, 2) == id[0], "drag moves the first tab to the end");
    CHECK(win_app_is_active(app, s[0]) && TabCtrl_GetCurSel(tabs) == 2,
          "dragged tab stays selected");
    CHECK(GetCapture() != tabs, "releasing the button ends the drag");

    /* There and back before the queue drains: the return must count. */
    SendMessageW(tabs, WM_LBUTTONDOWN, MK_LBUTTON, strip_point(tabs, 2));
    SendMessageW(tabs, WM_MOUSEMOVE, MK_LBUTTON, strip_point(tabs, 0));
    SendMessageW(tabs, WM_MOUSEMOVE, MK_LBUTTON, strip_point(tabs, 2));
    SendMessageW(tabs, WM_LBUTTONUP, 0, strip_point(tabs, 2));
    win_app_drain(app);
    CHECK(strip_id(tabs, 0) == id[1] && strip_id(tabs, 1) == id[2] &&
          strip_id(tabs, 2) == id[0], "drag out and back restores the order");

    SendMessageW(tabs, WM_MOUSEMOVE, 0, strip_point(tabs, 0));
    win_app_drain(app);
    CHECK(strip_id(tabs, 2) == id[0], "moving after release does not reorder");

    SendMessageW(tabs, WM_LBUTTONDOWN, MK_LBUTTON, strip_point(tabs, 2));
    SendMessageW(tabs, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(-50, 200));
    win_app_drain(app);
    SendMessageW(tabs, WM_LBUTTONUP, 0, MAKELPARAM(-50, 200));
    CHECK(strip_id(tabs, 0) == id[0] && strip_id(tabs, 1) == id[1] &&
          strip_id(tabs, 2) == id[2], "drag past the left edge moves to the front");
    press_tab_key(app, s[0]->term_hwnd, false, false);
    win_app_drain(app);
    CHECK(win_app_is_active(app, s[1]), "Ctrl+Tab follows the strip order");

    /* Pressing a clipped tab scrolls the strip under a still pointer. That
     * press must select the tab, not start dragging whatever slid there. */
    win_app_submit(app, demo_request(conf, NULL));
    win_app_drain(app);
    uint64_t extra = strip_id(tabs, 3);
    WinGuiSeat *fourth = win_app_seat(app, extra);
    CHECK(fourth && win_app_is_active(app, fourth), "fourth tab opens at the end");
    if (fourth)
        press_tab_key(app, fourth->term_hwnd, false, false);
    win_app_drain(app);
    RECT frame, client, before = {0}, after = {0};
    GetWindowRect(win_app_hwnd(app), &frame);
    GetClientRect(win_app_hwnd(app), &client);
    TabCtrl_GetItemRect(tabs, 0, &before);
    int tab_w = before.right - before.left;
    SetWindowPos(win_app_hwnd(app), NULL, 0, 0,
                 (frame.right - frame.left) - client.right + tab_w * 14 / 5,
                 frame.bottom - frame.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    win_app_drain(app);
    LPARAM press = strip_point(tabs, 2);
    TabCtrl_GetItemRect(tabs, 2, &before);
    SendMessageW(tabs, WM_LBUTTONDOWN, MK_LBUTTON, press);
    TabCtrl_GetItemRect(tabs, 2, &after);
    CHECK(after.left < before.left, "pressing a clipped tab scrolls the strip");
    CHECK(GetCapture() != tabs, "scrolling press does not arm a drag");
    int nudge = GetSystemMetrics(SM_CXDRAG) + 2;
    SendMessageW(tabs, WM_MOUSEMOVE, MK_LBUTTON,
                 MAKELPARAM(LOWORD(press) + nudge, HIWORD(press)));
    win_app_drain(app);
    SendMessageW(tabs, WM_LBUTTONUP, 0, press);
    win_app_drain(app);
    CHECK(win_app_is_active(app, s[2]), "clipped tab is selected");
    CHECK(strip_id(tabs, 0) == id[0] && strip_id(tabs, 1) == id[1] &&
          strip_id(tabs, 2) == id[2] && strip_id(tabs, 3) == extra,
          "scrolling press does not reorder");
    CHECK(GetCapture() != tabs, "scrolling press leaves no capture");

    /* The second press of a quick pair arrives as a double click. */
    SendMessageW(tabs, WM_LBUTTONDBLCLK, MK_LBUTTON, strip_point(tabs, 2));
    CHECK(GetCapture() == tabs, "double-click press can start a drag");
    SendMessageW(tabs, WM_LBUTTONUP, 0, strip_point(tabs, 2));
    win_app_drain(app);
    win_app_shutdown(app);
}
static BOOL CALLBACK find_apply(HWND hwnd, LPARAM param)
{
    wchar_t text[80] = {0};
    GetWindowTextW(hwnd, text, lenof(text));
    if (!wcscmp(text, L"Apply") || !wcscmp(text, L"&Apply")) {
        *(HWND *)param = hwnd;
        return FALSE;
    }
    return TRUE;
}
static BOOL CALLBACK geom_tree_cb(HWND hwnd, LPARAM lp)
{
    char cls[80] = {0}; GetClassNameA(hwnd, cls, sizeof(cls));
    if (!strcmp(cls, "SysTreeView32")) *(HWND *)lp = hwnd;
    return TRUE;
}
static HTREEITEM geom_find_window_item(HWND tree, HTREEITEM item)
{
    for (; item; item = TreeView_GetNextSibling(tree, item)) {
        TVITEMA ti = {0}; ti.hItem = item; ti.mask = TVIF_PARAM;
        SendMessageA(tree, TVM_GETITEMA, 0, (LPARAM)&ti);
        if (ti.lParam && !strcmp((char *)ti.lParam, "Window")) return item;
        HTREEITEM found = geom_find_window_item(tree, TreeView_GetChild(tree, item));
        if (found) return found;
    }
    return NULL;
}
struct geom_edit_param { const wchar_t *label; HWND found; };
static BOOL CALLBACK geom_find_edit(HWND hwnd, LPARAM lp)
{
    struct geom_edit_param *p = (struct geom_edit_param *)lp;
    wchar_t cls[80] = {0}, text[100] = {0}, plain[100] = {0};
    GetClassNameW(hwnd, cls, lenof(cls)); GetWindowTextW(hwnd, text, lenof(text));
    int j = 0;
    for (int i = 0; text[i] && j < 99; i++) if (text[i] != L'&') plain[j++] = text[i];
    plain[j] = 0;
    if (!_wcsicmp(cls, L"Static") && !wcscmp(plain, p->label)) {
        HWND edit = GetDlgItem(GetParent(hwnd), GetDlgCtrlID(hwnd) + 1);
        GetClassNameW(edit, cls, lenof(cls));
        if (!_wcsicmp(cls, L"Edit")) p->found = edit;
    }
    return TRUE;
}
static bool edit_grid_and_apply(WinApp *app, WinGuiSeat *seat, int cols, int rows)
{
    win_app_request_reconfig(app, seat);
    win_app_drain(app);
    WinAppTestSnapshot snap = {0};
    if (!win_app_test_snapshot(app, &snap) || !IsWindow(snap.reconfig_hwnd))
        return false;
    HWND dialog = snap.reconfig_hwnd;
    DWORD pid = 0;
    char cls[80] = {0};
    GetWindowThreadProcessId(dialog, &pid);
    GetClassNameA(dialog, cls, sizeof(cls));
    if (pid != GetCurrentProcessId() || strcmp(cls, "PuTTYConfigBox") ||
        GetWindow(dialog, GW_OWNER) != NULL) return false;
    HWND tree = NULL;
    EnumChildWindows(dialog, geom_tree_cb, (LPARAM)&tree);
    HTREEITEM wi = tree ? geom_find_window_item(tree, TreeView_GetRoot(tree)) : NULL;
    if (!wi)
        return false;
    TreeView_SelectItem(tree, wi);
    struct geom_edit_param c = {L"Columns", NULL}, r = {L"Rows", NULL};
    EnumChildWindows(dialog, geom_find_edit, (LPARAM)&c);
    EnumChildWindows(dialog, geom_find_edit, (LPARAM)&r);
    if (!c.found || !r.found)
        return false;
    wchar_t val[40];
    _snwprintf(val, lenof(val), L"%d", cols);
    SetWindowTextW(c.found, val);
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(c.found), EN_CHANGE), (LPARAM)c.found);
    _snwprintf(val, lenof(val), L"%d", rows);
    SetWindowTextW(r.found, val);
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(r.found), EN_CHANGE), (LPARAM)r.found);
    HWND apply = NULL;
    EnumChildWindows(dialog, find_apply, (LPARAM)&apply);
    if (!apply)
        return false;
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(apply), BN_CLICKED), (LPARAM)apply);
    win_app_drain(app);
    return true;
}
static void apply_policy(WinApp *app, WinGuiSeat *seat, bool disabled)
{
    conf_set_int(seat->source_conf, CONF_resize_action, disabled ? RESIZE_DISABLED : RESIZE_TERM);
    conf_set_bool(seat->source_conf, CONF_scrollbar, !disabled);
    conf_set_bool(seat->source_conf, CONF_sunken_edge, disabled);
    conf_set_bool(seat->source_conf, CONF_alwaysontop, disabled);
    win_app_request_reconfig(app, seat);
    win_app_drain(app);
    WinAppTestSnapshot snap = {0};
    bool have_snapshot = win_app_test_snapshot(app, &snap);
    CHECK(have_snapshot, "snapshot available");
    if (!have_snapshot) return;
    HWND dialog = snap.reconfig_hwnd;
    CHECK(dialog != NULL && IsWindow(dialog), "reconfig dialog exists");
    if (!dialog || !IsWindow(dialog)) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(dialog, &pid);
    CHECK(pid == GetCurrentProcessId(), "reconfig dialog belongs to current process");
    char cls[80] = {0};
    GetClassNameA(dialog, cls, sizeof(cls));
    CHECK(!strcmp(cls, "PuTTYConfigBox"), "reconfig dialog has PuTTYConfigBox class");
    HWND owner = GetWindow(dialog, GW_OWNER);
    CHECK(owner == NULL, "modeless reconfig dialog owner is NULL");
    if (pid != GetCurrentProcessId() || strcmp(cls, "PuTTYConfigBox") || owner != NULL) return;
    CHECK(!win_info_dialog_get_identity(dialog, NULL, NULL, NULL), "live Reconfig rejects INFO identity");
    HWND apply = NULL;
    EnumChildWindows(dialog, find_apply, (LPARAM)&apply);
    CHECK(dialog && apply, "actual reconfiguration Apply control");
    if (apply) SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(apply), BN_CLICKED), (LPARAM)apply);
    win_app_drain(app);
    CHECK(((GetWindowLongPtr(win_app_hwnd(app), GWL_STYLE) & WS_THICKFRAME) == 0) == disabled,
          "accepted active resize policy applies immediately");
    CHECK(((GetWindowLongPtr(win_app_hwnd(app), GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) == disabled,
          "accepted active topmost applies immediately");
    CHECK(((GetWindowLongPtr(seat->term_hwnd, GWL_STYLE) & WS_VSCROLL) == 0) == disabled,
          "accepted child scrollbar policy applies immediately");
    CHECK(((GetWindowLongPtr(seat->term_hwnd, GWL_EXSTYLE) & WS_EX_CLIENTEDGE) != 0) == disabled,
          "accepted child edge policy applies immediately");
}
/* Inspect real screen and decompressed scrollback, including text moved by resize. */
static bool has_sentinel(Terminal *term, int index)
{
    char expected[64];
    int n = snprintf(expected, sizeof(expected), "DPI_CONTENT_LINE_%d", index);
    for (int y = -count234(term->scrollback); y < term->rows; y++) {
        termline *line = term_get_line(term, y);
        bool found = false;
        for (int x = 0; x + n <= line->cols; x++) {
            int j;
            for (j = 0; j < n; j++) {
                unsigned long chr = line->chars[x+j].chr;
                if ((chr & CSET_MASK) == CSET_ASCII) chr &= 0xff;
                if (chr != (unsigned char)expected[j]) break;
            }
            if (j == n) { found = true; break; }
        }
        term_release_line(line);
        if (found) return true;
    }
    return false;
}
static void check_sentinels(Terminal *term)
{
    for (int i = 0; i < 10; i++)
        CHECK(has_sentinel(term, i), "actual terminal retains DPI sentinel characters");
}
static void tick(WinApp *app)
{
    Sleep(1150);
    unsigned long next;
    run_timers(GETTICKCOUNT(), &next);
    win_app_drain(app);
}
int test_geometry_demo(Conf *defaults)
{
    win_tab_platform_init();
    HRESULT hr = CoInitialize(NULL);
    CHECK(hr == S_OK || hr == S_FALSE, "COM init");
    Conf *conf = conf_copy(defaults);
    conf_set_str(conf, CONF_host, "demo.invalid");
    conf_set_int(conf, CONF_close_on_exit, FORCE_OFF);
    conf_set_int(conf, CONF_resize_action, RESIZE_TERM);
    conf_set_bool(conf, CONF_warn_on_close, false);
    /* Windows limits a window to about the size of the screen. Use a font
     * small enough for every grid below to fit on 1024x768, even when the
     * test scales it to 144 DPI. (GitHub runners are 96 DPI and that size.) */
    FontSpec *small_font = fontspec_new("Courier New", false, 7, ANSI_CHARSET);
    conf_set_fontspec(conf, CONF_font, small_font);
    fontspec_free(small_font);
    WinAppEffects effects; memset(&effects, 0, sizeof(effects));
    effects.screenshot = record_shot;
    WinApp *app = win_app_new_with_effects(hinst, &effects);
    wchar_t temp[MAX_PATH], path1[MAX_PATH], path2[MAX_PATH], cancelled[MAX_PATH];
    GetTempPathW(lenof(temp), temp);
    _snwprintf(path1, lenof(path1), L"%sputty-geometry-%lu-\x4e00.png", temp, GetCurrentProcessId());
    _snwprintf(path2, lenof(path2), L"%sputty-geometry-%lu-\x4e8c.png", temp, GetCurrentProcessId());
    _snwprintf(cancelled, lenof(cancelled), L"%sputty-geometry-%lu-cancel.png", temp, GetCurrentProcessId());
    DeleteFileW(path1); DeleteFileW(path2); DeleteFileW(cancelled);
    conf_set_int(conf, CONF_width, 100);
    conf_set_int(conf, CONF_height, 36);
    win_app_submit(app, demo_request(conf, path1));
    win_app_drain(app);
    WinGuiSeat *a = win_app_seat(app, 1);
    CHECK(a && a->term && a->backend && a->demo_null, "real demo terminal uses null backend");
    CHECK(a && a->term && a->term->cols == 100 && a->term->rows == 36,
          "first tab adopts configured 100x36");
    CHECK(a && a->caretbm != NULL,
          "tabbed terminal has an invisible caret bitmap, not a solid caret");
    RECT sized;
    GetWindowRect(win_app_hwnd(app), &sized);
    CHECK(sized.right - sized.left != 900 || sized.bottom - sized.top != 600,
          "first tab replaces the fixed 900x600 frame");
    SetFocus(win_app_hwnd(app));
    CHECK(a && GetFocus() == a->term_hwnd,
          "frame focus is forwarded to the active terminal");
    win_app_begin_modal(app);
    win_app_end_modal(app);
    CHECK(a && GetFocus() == a->term_hwnd,
          "re-enabling the frame returns keyboard focus to the terminal");
    conf_set_int(conf, CONF_width, 40);
    conf_set_int(conf, CONF_height, 12);
    RECT before_second;
    GetWindowRect(win_app_hwnd(app), &before_second);
    win_app_submit(app, demo_request(conf, path2));
    win_app_drain(app);
    WinGuiSeat *b = win_app_seat(app, 2);
    CHECK(b && b->term && b->backend, "second real terminal");
    if (!a || !b) goto done;
    RECT after_second;
    GetWindowRect(win_app_hwnd(app), &after_second);
    CHECK(EqualRect(&before_second, &after_second),
          "second tab does not snap the frame to its configured size");
    CHECK(a->term->cols == 100 && a->term->rows == 36,
          "opening a second tab keeps the first grid");
    CHECK(b->term->cols == a->term->cols && b->term->rows == a->term->rows,
          "second tab adopts the established frame grid");
    {
        HWND tabs = FindWindowExW(win_app_hwnd(app), NULL, WC_TABCONTROLW, NULL);
        int sel = TabCtrl_GetCurSel(tabs);
        RECT item;
        CHECK(tabs && sel == 1 && TabCtrl_GetItemRect(tabs, sel, &item),
              "second tab is the selected tab item");
        SetFocus(tabs);
        LPARAM at = MAKELPARAM(item.left + 8, (item.top + item.bottom) / 2);
        SendMessageW(tabs, WM_LBUTTONDOWN, MK_LBUTTON, at);
        SendMessageW(tabs, WM_LBUTTONUP, 0, at);
        CHECK(GetFocus() == b->term_hwnd,
              "clicking the selected tab returns focus to its terminal");
        RECT first_item;
        CHECK(TabCtrl_GetItemRect(tabs, 0, &first_item) &&
              first_item.right - first_item.left == item.right - item.left,
              "both tabs share one width");
        /* Equal width alone is what TCS_FIXEDWIDTH already guaranteed.
         * The old code also stretched two tabs to half the strip (capped at
         * 240 DIP), so require the content width to stay under that. */
        {
            int dpi = 96;
            typedef UINT (WINAPI *GetDpiFn)(HWND);
            GetDpiFn get_dpi = (GetDpiFn)GetProcAddress(
                GetModuleHandleA("user32.dll"), "GetDpiForWindow");
            if (get_dpi) {
                UINT got = get_dpi(win_app_hwnd(app));
                if (got >= 96)
                    dpi = (int)got;
            }
            HDC dc = GetDC(tabs);
            HFONT font = (HFONT)SendMessageW(tabs, WM_GETFONT, 0, 0);
            HGDIOBJ oldfont = font ? SelectObject(dc, font) : NULL;
            int widest = 0;
            WinGuiSeat *seats[2] = { a, b };
            for (int i = 0; i < 2; i++) {
                const wchar_t *title = win_tab_title(seats[i]);
                wchar_t buf[160];
                _snwprintf(buf, lenof(buf), L"%s", title ? title : L"Terminal");
                buf[lenof(buf) - 1] = 0;
                SIZE sz;
                if (dc && GetTextExtentPoint32W(dc, buf, (int)wcslen(buf), &sz) &&
                    sz.cx > widest)
                    widest = sz.cx;
            }
            if (oldfont)
                SelectObject(dc, oldfont);
            if (dc)
                ReleaseDC(tabs, dc);
            int item_w = item.right - item.left;
            /* pad_left + gap + close + close_pad + slack, plus a few pixels
             * the tab control may add around the size we set. */
            int overhead = MulDiv(8 + 4 + 16 + 8, dpi, 96) + 2 + 8;
            RECT frame;
            GetClientRect(win_app_hwnd(app), &frame);
            int old_share = frame.right / 2;
            int old_cap = MulDiv(240, dpi, 96);
            int old_min = MulDiv(112, dpi, 96);
            if (old_share > old_cap)
                old_share = old_cap;
            if (old_share < old_min)
                old_share = old_min;
            CHECK(widest > 0 && item_w <= widest + overhead,
                  "tab width tracks the title instead of the strip");
            CHECK(item_w < old_share,
                  "tabs stay narrower than the old equal-share width");
        }
    }
    RECT before, after;
    GetWindowRect(win_app_hwnd(app), &before);
    select_tab(app, 0);
    GetWindowRect(win_app_hwnd(app), &after);
    CHECK(EqualRect(&before, &after), "ordinary activation preserves frame rect");
    b->term->win_resize_pending = WIN_RESIZE_AWAIT_REPLY;
    win_request_resize(&b->termwin, 91, 31);
    CHECK(b->term->win_resize_pending == WIN_RESIZE_NO, "original remote request ACKed once");
    b->term->win_resize_pending = WIN_RESIZE_AWAIT_REPLY;
    win_request_resize(&b->termwin, 93, 33);
    CHECK(b->term->win_resize_pending == WIN_RESIZE_NO, "second remote request ACKed once");
    CHECK(!b->has_pending_resize, "remote geometry does not mutate from callback");
    win_app_drain(app);
    CHECK(b->has_pending_resize && b->pending_cols == 93, "background latest geometry retained at root");
    select_tab(app, 1);
    CHECK(b->term->win_resize_pending == WIN_RESIZE_NO,
          "activation does not issue a second protocol ACK");
    CHECK(!b->has_pending_resize && b->term->cols == 93 && b->term->rows == 33,
          "activation applies pending grid once using measured frame metrics");

    /* Target regression R2: Background Apply accepted-grid preserved across remote supersession and layout */
    select_tab(app, 1); /* Tab B is active */
    CHECK(win_app_is_active(app, b), "Tab B is active");
    CHECK(edit_grid_and_apply(app, a, 91, 31), "background edit grid to 91x31 and apply");
    CHECK(win_app_is_active(app, b), "Tab B remains active after background apply");
    CHECK(a->term->cols == 91 && a->term->rows == 31, "background tab A grid updated to 91x31");
    CHECK(a->preserve_accepted_grid == true, "background tab A preserve_accepted_grid is established");

    RECT protected_rect = {0};
    GetWindowRect(win_app_hwnd(app), &protected_rect);
    SendMessageW(win_app_hwnd(app), WM_DPICHANGED, MAKELONG(144,144), (LPARAM)&protected_rect);
    win_app_drain(app);
    CHECK(a->preserve_accepted_grid && a->term->cols == 91 && a->term->rows == 31,
          "background accepted grid survives DPI while protected");
    a->term->win_resize_pending = WIN_RESIZE_AWAIT_REPLY;
    win_request_resize(&a->termwin, 95, 35);
    win_app_drain(app);
    CHECK(a->has_pending_resize && a->pending_cols == 95 && a->pending_rows == 35 &&
          a->preserve_accepted_grid && a->term->cols == 91 && a->term->rows == 31,
          "first supersession retains protected accepted grid");

    /* Remote geometry supersession: latest 93x33 */
    a->term->win_resize_pending = WIN_RESIZE_AWAIT_REPLY;
    win_request_resize(&a->termwin, 93, 33);
    win_app_drain(app);
    CHECK(a->has_pending_resize == true, "background remote resize marked pending");
    CHECK(a->pending_cols == 93 && a->pending_rows == 33, "pending target updated to 93x33");
    CHECK(a->preserve_accepted_grid == true, "preserve_accepted_grid preserved across remote supersession");
    CHECK(a->term->cols == 91 && a->term->rows == 31, "current terminal grid still 91x31 before activation");

    /* Frame resize / layout while A is still inactive */
    RECT outer_rect;
    GetWindowRect(win_app_hwnd(app), &outer_rect);
    SetWindowPos(win_app_hwnd(app), NULL, 0, 0,
                 outer_rect.right - outer_rect.left + 120,
                 outer_rect.bottom - outer_rect.top + 60,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    win_app_drain(app);
    CHECK(a->term->cols == 91 && a->term->rows == 31,
          "background tab A grid still 91x31 after frame resize/layout before activation");
    CHECK(a->preserve_accepted_grid == true,
          "preserve_accepted_grid still active after frame resize/layout");

    /* Activation of A: consumes pending geometry (93x33), releases protection */
    select_tab(app, 0);
    win_app_drain(app);
    CHECK(win_app_is_active(app, a), "Tab A is active");
    CHECK(a->term->cols == 93 && a->term->rows == 33,
          "activation applies latest pending geometry 93x33");
    CHECK(a->has_pending_resize == false, "pending resize cleared on activation");
    CHECK(a->preserve_accepted_grid == false, "preserve_accepted_grid cleared after activation");

    /* Restore active tab to B for subsequent tests */
    select_tab(app, 1);
    win_app_drain(app);
    GetWindowRect(win_app_hwnd(app), &before);
    win_app_request_fullscreen(app, b);
    win_app_drain(app);
    CHECK(!(GetWindowLongPtr(win_app_hwnd(app), GWL_STYLE) & WS_CAPTION), "root fullscreen removes caption");
    select_tab(app, 0);
    CHECK(!(GetWindowLongPtr(win_app_hwnd(app), GWL_STYLE) & WS_CAPTION), "switch preserves fullscreen");
    SendMessageW(win_app_hwnd(app), WM_SYSCOMMAND, SC_RESTORE, 0);
    win_app_drain(app);
    CHECK((GetWindowLongPtr(win_app_hwnd(app), GWL_STYLE) & WS_CAPTION) == WS_CAPTION,
          "other tab restores app fullscreen placement");
    GetWindowRect(win_app_hwnd(app), &after);
    CHECK(EqualRect(&before, &after), "app fullscreen restores original frame rect across tab switch");
    win_app_request_frame(app, a, WIN_FRAME_MAXIMISE, 1, 0);
    win_app_drain(app);
    CHECK(IsZoomed(win_app_hwnd(app)), "remote maximise runs at root");
    win_app_request_fullscreen(app, a);
    win_app_drain(app);
    select_tab(app, 1);
    SendMessageW(win_app_hwnd(app), WM_SYSCOMMAND, SC_RESTORE, 0);
    win_app_drain(app);
    CHECK(IsZoomed(win_app_hwnd(app)) &&
          (GetWindowLongPtr(win_app_hwnd(app), GWL_STYLE) & WS_CAPTION) == WS_CAPTION,
          "fullscreen restores original maximised placement across tabs");
    win_app_request_frame(app, b, WIN_FRAME_MAXIMISE, 0, 0);
    win_app_drain(app);
    select_tab(app, 0);
    CHECK(GetMenuState(a->popup_menus[CTXMENU].menu, 0x0150, MF_BYCOMMAND) != (UINT)-1,
          "historical About menu retained");
    CHECK(GetMenuState(a->popup_menus[CTXMENU].menu, 0x0070, MF_BYCOMMAND) != (UINT)-1,
          "historical reset menu retained");
    apply_policy(app, a, true);
    apply_policy(app, a, false);
    tick(app);
    CHECK(shot_seen(path1) && shot_seen(path2),
          "simultaneous jobs retain independent Unicode output paths");
    CHECK(shot_target(path1) == a->term_hwnd && shot_target(path2) == b->term_hwnd,
          "each demo job captures its own tab terminal");
    a->term->curs.x = 7;
    win_app_request_command(app, a, 0x0070);
    win_tab_reset_attempt(a);
    win_app_drain(app);
    CHECK(a->term->curs.x == 7, "stale generation menu reset is discarded");
    win_app_request_command(app, a, 0x0070);
    CHECK(a->term->curs.x == 7, "menu reset is queued rather than executed in producer");
    win_app_drain(app);
    CHECK(a->term->curs.x == 0, "current generation Reset executes historical terminal command at root");
    for (int i = 0; i < 200; i++)
        term_data(a->term, "scrollback line\r\n", 17);
    CHECK(count234(a->term->scrollback) > 0, "terminal accumulated real scrollback");
    win_app_request_command(app, a, 0x0060);
    win_app_drain(app);
    CHECK(count234(a->term->scrollback) == 0,
          "Clear Scrollback executes historical terminal command at root");
    win_app_request_command(app, a, 0x0010);
    win_app_drain(app);
    HWND elog = event_log_window();
    CHECK(elog != NULL && IsWindow(elog), "historical Event Log command executes at root");
    if (elog) {
        WinInfoViewKind elog_view;
        uint64_t elog_serial = 0, elog_gen = 0;
        bool elog_accepted = win_info_dialog_get_identity(elog, &elog_view, &elog_serial, &elog_gen);
        CHECK(!elog_accepted, "win_info_dialog_get_identity rejects non-INFO Event Log dialog");
        SendMessage(elog, WM_CLOSE, 0, 0);
    }
    DeleteFileW(path2);
    nshots = 0;
    int before_restart_shots = nshots;
    win_app_schedule_demo(app, b, path2, b->launch_ctx);
    win_tab_stop_connection(b);
    CHECK(GetMenuState(b->popup_menus[CTXMENU].menu, 0x0040, MF_BYCOMMAND) != (UINT)-1,
          "stopped tab has Restart");
    b->error_shown = true;
    b->has_pending_resize = true;
    b->pending_resize_is_reconfig = true;
    b->pending_cols = 123; b->pending_rows = 47;
    b->preserve_accepted_grid = true;
    SendMessageW(b->term_hwnd, WM_COMMAND, 0x0040, 0);
    CHECK(!b->backend, "context Restart command queues rather than starting in WndProc");
    win_app_drain(app);
    CHECK(!b->error_shown && !b->has_pending_resize && b->backend,
          "context Restart routes through root and starts real null backend");
    CHECK(!b->pending_resize_is_reconfig && !b->pending_cols && !b->pending_rows &&
          !b->preserve_accepted_grid, "Restart clears all pending geometry fields");
    RECT dpi_rect; GetWindowRect(win_app_hwnd(app), &dpi_rect);
    int new_dpi = a->dpi_info.cur_dpi.y == 144 ? 192 : 144;
    a->offset_width = b->offset_width = -9999;
    SendMessageW(win_app_hwnd(app), WM_DPICHANGED, MAKELONG(new_dpi,new_dpi), (LPARAM)&dpi_rect);
    win_app_drain(app);
    CHECK(a->dpi_info.cur_dpi.y == new_dpi && b->dpi_info.cur_dpi.y == new_dpi &&
          a->font_width > 0 && b->font_width > 0 && a->fonts[0] && b->fonts[0],
          "DPI recreates fonts for both tabs even when frame rect is unchanged");
    CHECK(a->offset_width != -9999 && b->offset_width != -9999,
          "unchanged frame dimensions still reconcile both tab offsets");
    WinGuiSeat *dpi_seats[] = {a, b};
    for (size_t i = 0; i < lenof(dpi_seats); i++) {
        WinGuiSeat *seat = dpi_seats[i]; RECT client;
        GetClientRect(seat->term_hwnd, &client);
        int border = conf_get_int(seat->conf, CONF_window_border);
        CHECK(seat->term->cols == max(1, (client.right - 2*border) / seat->font_width) &&
              seat->term->rows == max(1, (client.bottom - 2*border) / seat->font_height),
              "DPI reconciles terminal grid with actual client and font metrics");
    }

    /* Target regression R3: Iconic DPI does not mutate terminal grid, preserves content on downward DPI */
    int iconic_old_cols = b->term->cols;
    int iconic_old_rows = b->term->rows;
    int iconic_old_dpi = b->dpi_info.cur_dpi.y;
    int iconic_old_font_height = b->font_height;
    int iconic_new_dpi = iconic_old_dpi + 96;
    RECT iconic_dpi_rect;
    GetWindowRect(win_app_hwnd(app), &iconic_dpi_rect);

    for (int li = 0; li < 10; li++) {
        char linebuf[64];
        int llen = snprintf(linebuf, sizeof(linebuf), "DPI_CONTENT_LINE_%d\r\n", li);
        term_data(b->term, linebuf, llen);
    }
    check_sentinels(b->term);

    SendMessageW(win_app_hwnd(app), WM_DPICHANGED,
                 MAKELONG(iconic_new_dpi, iconic_new_dpi), (LPARAM)&iconic_dpi_rect);
    CHECK(b->term->cols == iconic_old_cols && b->term->rows == iconic_old_rows,
          "DPI change queued: terminal grid not mutated in producer");

    ShowWindow(win_app_hwnd(app), SW_MINIMIZE);
    win_app_drain(app);
    CHECK(IsIconic(win_app_hwnd(app)), "frame is iconic during DPI drain");
    CHECK(b->dpi_info.cur_dpi.y == iconic_new_dpi && b->fonts[0] &&
          b->font_width > 0 && b->font_height > iconic_old_font_height,
          "iconic upward drain updates DPI and scales actual font height");
    check_sentinels(b->term);
    CHECK(b->term->cols == iconic_old_cols && b->term->rows == iconic_old_rows,
          "iconic DPI does not mutate terminal grid with invalid client dimensions");

    int upward_font_height = b->font_height;
    int downward_dpi = 96;
    SendMessageW(win_app_hwnd(app), WM_DPICHANGED,
                 MAKELONG(downward_dpi, downward_dpi), (LPARAM)&iconic_dpi_rect);
    win_app_drain(app);
    CHECK(IsIconic(win_app_hwnd(app)), "frame remains iconic after downward DPI drain");
    CHECK(b->dpi_info.cur_dpi.y == downward_dpi && b->fonts[0] &&
          b->font_width > 0 && b->font_height > 0 && b->font_height < upward_font_height,
          "iconic downward drain updates DPI and scales actual font height");
    check_sentinels(b->term);
    CHECK(b->term->cols == iconic_old_cols && b->term->rows == iconic_old_rows,
          "iconic downward DPI still preserves terminal grid");

    ShowWindow(win_app_hwnd(app), SW_RESTORE);
    win_app_drain(app);
    CHECK(!IsIconic(win_app_hwnd(app)), "frame is restored");
    CHECK(b->dpi_info.cur_dpi.y == downward_dpi, "restored frame has updated DPI");
    CHECK(b->font_width > 0 && b->font_height > 0, "restored frame has valid fonts");
    check_sentinels(b->term);
    RECT restored_client = {0};
    CHECK(GetClientRect(b->term_hwnd, &restored_client), "restored client rect available");
    int restored_border = conf_get_int(b->conf, CONF_window_border);
    if (b->font_width > 0 && b->font_height > 0)
        CHECK(b->term->cols == max(1, (restored_client.right - 2*restored_border) / b->font_width) &&
              b->term->rows == max(1, (restored_client.bottom - 2*restored_border) / b->font_height),
              "restore fits grid to actual client rect, border and font metrics");
    tick(app);
    /* Restart invalidates the second original generation's capture. */
    CHECK(!shot_seen(path2) && nshots == before_restart_shots,
          "stale generation screenshot discarded");
    win_app_schedule_demo(app, a, cancelled, a->launch_ctx);
    win_app_request_close_tab(app, a);
    win_app_drain(app);
    tick(app);
    CHECK(!shot_seen(cancelled), "closed tab expires capture job");
    DeleteFileW(path1); DeleteFileW(path2);
    nshots = 0;
    WinLaunchRequest *config1 = demo_request(conf, path1);
    WinLaunchRequest *config2 = demo_request(conf, path2);
    config1->action = config2->action = WIN_LAUNCH_DEMO_CONFIG;
    win_app_submit(app, config1);
    win_app_submit(app, config2);
    win_app_drain(app);
    tick(app);
    CHECK(shot_seen(path1) && !shot_seen(path2),
          "config demo binds output to displayed FIFO request only");
    CHECK(shot_target(path1) == win_app_config_hwnd(app),
          "config demo captures the displayed draft window");
    HWND first_dialog = win_app_config_hwnd(app);
    CHECK(first_dialog != NULL, "first FIFO dialog remains editable");
    SendMessageW(first_dialog, WM_COMMAND, IDCANCEL, 0);
    win_app_drain(app);
    tick(app);
    CHECK(shot_seen(path2),
          "FIFO successor gets its own timer and screenshot output");
    SendMessageW(win_app_config_hwnd(app), WM_COMMAND, IDCANCEL, 0);
    win_app_drain(app);
    /* Target regression: Real offscreen rendering and pixel verification */
    wchar_t pixel_bmp[MAX_PATH];
    _snwprintf(pixel_bmp, lenof(pixel_bmp), L"%sputty-offscreen-%lu.bmp", temp, GetCurrentProcessId());
    Filename *outfn = filename_from_wstr(pixel_bmp);
    char *render_err = win_tab_render_client(b, outfn);
    CHECK(render_err == NULL, "offscreen client render succeeds without desktop dependency");
    if (!render_err) {
        FILE *fp = f_open(outfn, "rb", false);
        CHECK(fp != NULL, "offscreen rendered BMP exists on disk");
        if (fp) {
            BITMAPFILEHEADER bfh;
            BITMAPINFOHEADER bih;
            CHECK(fread(&bfh, 1, sizeof(bfh), fp) == sizeof(bfh), "read bmp file header");
            CHECK(bfh.bfType == ('B' | ('M' << 8)), "valid bmp signature");
            CHECK(fread(&bih, 1, sizeof(bih), fp) == sizeof(bih), "read bmp info header");
            CHECK(bih.biWidth > 0 && bih.biHeight > 0 && bih.biBitCount == 32, "valid 32bpp dimensions");
            size_t pixel_bytes = (size_t)bih.biWidth * bih.biHeight * 4;
            uint8_t *pixels = snewn(pixel_bytes, uint8_t);
            CHECK(fread(pixels, 1, pixel_bytes, fp) == pixel_bytes, "read full pixel buffer from disk");
            /* Verify client area has nonzero rendered bytes (not uninitialized null data) */
            bool has_data = false;
            for (size_t pi = 0; pi < pixel_bytes; pi++) {
                if (pixels[pi] != 0) {
                    has_data = true;
                    break;
                }
            }
            CHECK(has_data, "rendered bitmap contains non-zero client background/text pixels");
            sfree(pixels);
            fclose(fp);
        }
        DeleteFileW(pixel_bmp);
    }
    filename_free(outfn);

    /* Test write_dib_bitmap failure path on unwritable path */
    Filename *bad_fn = filename_from_wstr(L"Z:\\invalid_nonexistent_drive\\test.bmp");
    char *bad_err = win_tab_render_client(b, bad_fn);
    CHECK(bad_err != NULL, "render to unwritable path returns error message");
    sfree(bad_err);
    filename_free(bad_fn);

    /* Target regression: win_tab_apply_reconfig palette update & logpal leak fix */
    Conf *reconf_test = conf_copy(b->source_conf);
    conf_set_bool(reconf_test, CONF_system_colour, !conf_get_bool(reconf_test, CONF_system_colour));
    win_tab_apply_reconfig(b, reconf_test);
    CHECK(b->logpal != NULL, "reconfiguration initializes new logpal");
    CHECK(b->logpal->palNumEntries == OSC4_NCOLOURS, "new logpal has full entries");
    /* Second consecutive reconfig to verify palette replacement without double-free or leak */
    conf_set_bool(reconf_test, CONF_system_colour, !conf_get_bool(reconf_test, CONF_system_colour));
    win_tab_apply_reconfig(b, reconf_test);
    CHECK(b->logpal != NULL, "second reconfiguration maintains new logpal");
    CHECK(b->logpal->palNumEntries == OSC4_NCOLOURS, "second logpal has full entries");
    conf_free(reconf_test);

  done:
    win_app_shutdown(app);
    /* A locked resize that cannot fit the work area must shrink and center
     * instead of painting past the client edge. Run after the main frame is
     * gone so the two controllers do not share the_app. */
    {
        Conf *locked = conf_copy(conf);
        conf_set_int(locked, CONF_resize_action, RESIZE_DISABLED);
        conf_set_int(locked, CONF_width, 4000);
        conf_set_int(locked, CONF_height, 400);
        conf_set_bool(locked, CONF_warn_on_close, false);
        WinApp *locked_app = win_app_new_with_effects(hinst, &effects);
        CHECK(locked_app != NULL, "locked-resize frame");
        if (locked_app) {
            win_app_submit(locked_app, demo_request(locked, NULL));
            win_app_drain(locked_app);
            WinGuiSeat *s = NULL;
            for (uint64_t id = 1; id < 64; id++) {
                WinGuiSeat *cand = win_app_seat(locked_app, id);
                if (cand) {
                    s = cand;
                    break;
                }
            }
            CHECK(s && s->term && s->term_hwnd, "locked-resize tab");
            if (s && s->term && s->term_hwnd) {
                RECT client;
                GetClientRect(s->term_hwnd, &client);
                int border = conf_get_int(s->conf, CONF_window_border);
                int fit_cols = (client.right - 2 * border) / s->font_width;
                int fit_rows = (client.bottom - 2 * border) / s->font_height;
                if (fit_cols < 1) fit_cols = 1;
                if (fit_rows < 1) fit_rows = 1;
                CHECK(s->term->cols < 4000 && s->term->rows < 400,
                      "clamped locked grid is smaller than the request");
                CHECK(s->term->cols == fit_cols && s->term->rows == fit_rows,
                      "clamped locked grid matches the visible client");
                CHECK(s->offset_width == (client.right - s->font_width * s->term->cols) / 2 &&
                      s->offset_height == (client.bottom - s->font_height * s->term->rows) / 2,
                      "clamped locked grid is centered in the client");
            }
            win_app_shutdown(locked_app);
        }
        conf_free(locked);
    }
    test_switch_and_reorder(conf, &effects);
    conf_free(conf);
    DeleteFileW(path1); DeleteFileW(path2); DeleteFileW(cancelled);
    if (hr == S_OK || hr == S_FALSE) CoUninitialize();
    return failures ? 1 : 0;
}
