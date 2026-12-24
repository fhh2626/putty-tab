/*
 * Layout and painting of the modeless message windows in the tabbed GUI:
 * an icon and some selectable text on a plain panel, above a row of buttons.
 * Everything is sized from the text and the DPI of the monitor in use.
 */
#include "putty.h"
#include "putty-message.h"
#include <commctrl.h>

#define PANEL_PROP L"PuTTYTabMessagePanel"

/* Dimensions at 96 DPI */
#define MARGIN 20
#define ICON_SIZE 32
#define ICON_GAP 14
#define TEXT_MIN_W 200
#define TEXT_MAX_W 520
#define BUTTON_MIN_W 88
#define BUTTON_H 28
#define BUTTON_PAD 14
#define BUTTON_GAP 8
#define BUTTON_MARGIN 12

typedef struct MessagePanel {
    HWND edit, buttons[WIN_MESSAGE_MAX_BUTTONS], focus;
    HFONT font;
    HICON icon;
    LPCWSTR icon_id;
    int default_id;
    int dpi;
    int strip_top;                     /* client y of the button row */
} MessagePanel;

static int window_dpi(HWND hwnd)
{
    typedef UINT (WINAPI *GetDpiFn)(HWND);
    GetDpiFn get_dpi = (GetDpiFn)GetProcAddress(
        GetModuleHandleA("user32.dll"), "GetDpiForWindow");
    UINT dpi = get_dpi ? get_dpi(hwnd) : 0;
    if (!dpi) {
        HDC dc = GetDC(NULL);
        dpi = dc ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
        if (dc)
            ReleaseDC(NULL, dc);
    }
    return dpi >= 96 ? (int)dpi : 96;
}

static HFONT message_font(int dpi)
{
    NONCLIENTMETRICSW metrics = {sizeof(metrics)};
    if (!SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics),
                               &metrics, 0))
        return NULL;
    HDC dc = GetDC(NULL);
    int system_dpi = dc ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
    if (dc)
        ReleaseDC(NULL, dc);
    metrics.lfMessageFont.lfHeight =
        MulDiv(metrics.lfMessageFont.lfHeight, dpi, system_dpi);
    return CreateFontIndirectW(&metrics.lfMessageFont);
}

static HICON message_icon(LPCWSTR id, int size)
{
    typedef HRESULT (WINAPI *LoadScaledFn)(HINSTANCE, PCWSTR, int, int,
                                           HICON *);
    HMODULE comctl = GetModuleHandleA("comctl32.dll");
    LoadScaledFn load_scaled = comctl ? (LoadScaledFn)GetProcAddress(
        comctl, "LoadIconWithScaleDown") : NULL;
    HICON icon = NULL;
    if (load_scaled && SUCCEEDED(load_scaled(NULL, id, size, size, &icon)) &&
        icon)
        return icon;
    icon = LoadIconW(NULL, id);
    return icon ? CopyIcon(icon) : NULL;
}

static void frame_size(HWND hwnd, int dpi, int *w, int *h)
{
    typedef BOOL (WINAPI *AdjustFn)(LPRECT, DWORD, BOOL, DWORD, UINT);
    AdjustFn adjust = (AdjustFn)GetProcAddress(
        GetModuleHandleA("user32.dll"), "AdjustWindowRectExForDpi");
    DWORD style = GetWindowLongW(hwnd, GWL_STYLE);
    DWORD exstyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
    RECT rc = {0, 0, 0, 0};
    if (!adjust || !adjust(&rc, style, FALSE, exstyle, dpi))
        AdjustWindowRectEx(&rc, style, FALSE, exstyle);
    *w = rc.right - rc.left;
    *h = rc.bottom - rc.top;
}

static RECT work_area(HWND hwnd)
{
    MONITORINFO mi = {sizeof(mi)};
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(mon, &mi))
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &mi.rcWork, 0);
    return mi.rcWork;
}

/* Set fonts, sizes and child positions for the window's current monitor, and
 * return the outer size the window needs. */
static SIZE layout_panel(HWND hwnd, MessagePanel *panel)
{
    int dpi = panel->dpi = window_dpi(hwnd);
#define PX(n) MulDiv(n, dpi, 96)

    HFONT font = message_font(dpi);
    HFONT use = font ? font : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    SendMessageW(panel->edit, WM_SETFONT, (WPARAM)use, FALSE);
    if (panel->icon)
        DestroyIcon(panel->icon);
    panel->icon = message_icon(panel->icon_id, PX(ICON_SIZE));

    int frame_w, frame_h;
    frame_size(hwnd, dpi, &frame_w, &frame_h);
    RECT work = work_area(hwnd);
    int max_w = work.right - work.left - frame_w;
    int max_h = (work.bottom - work.top) * 4 / 5 - frame_h;

    HDC dc = GetDC(hwnd);
    HGDIOBJ old = SelectObject(dc, use);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);

    int button_w[WIN_MESSAGE_MAX_BUTTONS], buttons_w = 0;
    int button_h = max(PX(BUTTON_H), (int)tm.tmHeight + PX(10));
    for (int i = 0; i < WIN_MESSAGE_MAX_BUTTONS; i++) {
        if (!panel->buttons[i])
            continue;
        SendMessageW(panel->buttons[i], WM_SETFONT, (WPARAM)use, FALSE);
        wchar_t label[80];
        SIZE size = {0, 0};
        int len = GetWindowTextW(panel->buttons[i], label, lenof(label));
        GetTextExtentPoint32W(dc, label, len, &size);
        button_w[i] = max((int)size.cx + 2 * PX(BUTTON_PAD), PX(BUTTON_MIN_W));
        buttons_w += button_w[i] + (buttons_w ? PX(BUTTON_GAP) : 0);
    }

    /* As wide as the longest line, within reason. */
    int len = GetWindowTextLengthW(panel->edit);
    wchar_t *text = snewn(len + 1, wchar_t);
    GetWindowTextW(panel->edit, text, len + 1);
    RECT natural = {0, 0, 0, 0};
    DrawTextW(dc, text, -1, &natural,
              DT_CALCRECT | DT_NOPREFIX | DT_EDITCONTROL | DT_EXPANDTABS);
    sfree(text);
    SelectObject(dc, old);
    ReleaseDC(hwnd, dc);
    int text_x = PX(MARGIN) + PX(ICON_SIZE) + PX(ICON_GAP);
    int text_w = max((int)natural.right + PX(4), PX(TEXT_MIN_W));
    text_w = min(text_w, PX(TEXT_MAX_W));
    text_w = max(text_w, buttons_w + 2 * PX(BUTTON_MARGIN) -
                 text_x - PX(MARGIN));
    text_w = min(text_w, max_w - text_x - PX(MARGIN));

    /* Let the edit control wrap the text itself, so that the height matches
     * what it will draw. It only gets a scroll bar if it has to. */
    int strip_h = button_h + 2 * PX(BUTTON_MARGIN);
    int max_text_h = max(max_h - strip_h - 2 * PX(MARGIN), (int)tm.tmHeight);
    SendMessageW(panel->edit, EM_SETMARGINS,
                 EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    ShowScrollBar(panel->edit, SB_VERT, FALSE);
    SetWindowPos(panel->edit, NULL, 0, 0, text_w, max_text_h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    int text_h = (int)SendMessageW(panel->edit, EM_GETLINECOUNT, 0, 0) *
        (int)tm.tmHeight;
    if (text_h > max_text_h) {
        text_h = max_text_h;
        ShowScrollBar(panel->edit, SB_VERT, TRUE);
    }
    int content_h = max(text_h, PX(ICON_SIZE));
    SetWindowPos(panel->edit, NULL, text_x,
                 PX(MARGIN) + (content_h - text_h) / 2, text_w, text_h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    SendMessageW(panel->edit, WM_VSCROLL, SB_TOP, 0);

    int client_w = text_x + text_w + PX(MARGIN);
    panel->strip_top = content_h + 2 * PX(MARGIN);
    int x = client_w - PX(BUTTON_MARGIN) - buttons_w;
    for (int i = 0; i < WIN_MESSAGE_MAX_BUTTONS; i++) {
        if (!panel->buttons[i])
            continue;
        SetWindowPos(panel->buttons[i], NULL, x,
                     panel->strip_top + PX(BUTTON_MARGIN),
                     button_w[i], button_h, SWP_NOZORDER | SWP_NOACTIVATE);
        x += button_w[i] + PX(BUTTON_GAP);
    }
#undef PX

    if (panel->font)
        DeleteObject(panel->font);
    panel->font = font;

    SIZE outer = {client_w + frame_w, panel->strip_top + strip_h + frame_h};
    return outer;
}

/* Edit controls only break lines at CR LF. */
static wchar_t *normalise_newlines(const wchar_t *in)
{
    wchar_t *out = snewn(2 * wcslen(in) + 1, wchar_t), *q = out;
    for (const wchar_t *p = in; *p; p++) {
        if (*p == L'\r' || *p == L'\n') {
            if (*p == L'\r' && p[1] == L'\n')
                p++;
            *q++ = L'\r';
            *q++ = L'\n';
        } else {
            *q++ = *p;
        }
    }
    while (q > out && (q[-1] == L'\r' || q[-1] == L'\n'))
        q--;
    *q = L'\0';
    return out;
}

/* A multiline edit control claims every key, which would leave Tab, Enter and
 * Escape doing nothing while the text has the focus. */
static LRESULT CALLBACK text_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                  UINT_PTR id, DWORD_PTR ctx)
{
    if (msg == WM_GETDLGCODE)
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    if (msg == WM_NCDESTROY)
        RemoveWindowSubclass(hwnd, text_proc, id);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

HWND win_message_open(const WinMessageSpec *spec)
{
    HINSTANCE inst = GetModuleHandleW(NULL);
    bool on_window = spec->centre_on && IsWindowVisible(spec->centre_on) &&
        !IsIconic(spec->centre_on);
    RECT work = work_area(spec->centre_on), target = work;
    if (on_window)
        GetWindowRect(spec->centre_on, &target);
    int cx = target.left + (target.right - target.left) / 2;
    int cy = target.top + (target.bottom - target.top) / 2;
    cx = max((int)work.left, min(cx, (int)work.right - 1));
    cy = max((int)work.top, min(cy, (int)work.bottom - 1));

    /* Start out hidden on the right monitor, so as to get its DPI. */
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST | WS_EX_CONTROLPARENT,
        spec->classname, spec->title,
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
        cx, cy, 1, 1, spec->owner, NULL, inst, spec->param);
    if (!hwnd)
        return NULL;

    MessagePanel *panel = snew(MessagePanel);
    memset(panel, 0, sizeof(*panel));
    panel->icon_id = spec->icon;
    panel->default_id = spec->default_id;
    wchar_t *text = normalise_newlines(spec->text ? spec->text : L"");
    panel->edit = CreateWindowExW(
        0, L"EDIT", text,
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP |
        ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
        0, 0, 100, 100, hwnd, NULL, inst, NULL);
    sfree(text);
    bool ok = panel->edit && SetWindowSubclass(panel->edit, text_proc, 0, 0);
    for (int i = 0; i < WIN_MESSAGE_MAX_BUTTONS; i++) {
        const WinMessageButton *b = &spec->buttons[i];
        if (!b->label)
            continue;
        panel->buttons[i] = CreateWindowExW(
            0, L"BUTTON", b->label, WS_CHILD | WS_VISIBLE | WS_TABSTOP |
            (b->id == spec->default_id ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
            0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)b->id, inst, NULL);
        if (!panel->buttons[i])
            ok = false;
        else if (b->id == spec->default_id)
            panel->focus = panel->buttons[i];
    }
    if (!ok || !SetPropW(hwnd, PANEL_PROP, panel)) {
        sfree(panel);
        DestroyWindow(hwnd);
        return NULL;
    }

    SIZE size = layout_panel(hwnd, panel);
    int x = target.left + (target.right - target.left - size.cx) / 2;
    int y = target.top + (target.bottom - target.top - size.cy) / 2;
    x = max((int)work.left, min(x, (int)(work.right - size.cx)));
    y = max((int)work.top, min(y, (int)(work.bottom - size.cy)));
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, size.cx, size.cy, SWP_SHOWWINDOW);
    if (panel->focus && GetActiveWindow() == hwnd)
        SetFocus(panel->focus);
    return hwnd;
}

bool win_message_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                      LRESULT *result)
{
    MessagePanel *panel = (MessagePanel *)GetPropW(hwnd, PANEL_PROP);
    if (!panel)
        return false;
    *result = 0;
    switch (msg) {
      case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        RECT top = rc, strip = rc;
        top.bottom = strip.top = panel->strip_top;
        FillRect((HDC)wp, &top, GetSysColorBrush(COLOR_WINDOW));
        FillRect((HDC)wp, &strip, GetSysColorBrush(COLOR_BTNFACE));
        *result = 1;
        return true;
      }
      case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        int size = MulDiv(ICON_SIZE, panel->dpi, 96);
        int margin = MulDiv(MARGIN, panel->dpi, 96);
        if (dc && panel->icon)
            DrawIconEx(dc, margin, margin, panel->icon, size, size, 0, NULL,
                       DI_NORMAL);
        EndPaint(hwnd, &ps);
        return true;
      }
      case WM_CTLCOLORSTATIC:          /* a read-only edit control */
        SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
        SetTextColor((HDC)wp, GetSysColor(COLOR_WINDOWTEXT));
        *result = (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        return true;
      case DM_GETDEFID:
        *result = MAKELRESULT(panel->default_id, DC_HASDEFID);
        return true;
      case WM_ACTIVATE:
        /* Remember which control to go back to. */
        if (LOWORD(wp) == WA_INACTIVE) {
            HWND focus = GetFocus();
            if (focus && IsChild(hwnd, focus))
                panel->focus = focus;
        }
        return false;
      case WM_SETFOCUS:
        if (panel->focus)
            SetFocus(panel->focus);
        return true;
      case WM_DPICHANGED: {
        const RECT *to = (const RECT *)lp;
        SIZE size = layout_panel(hwnd, panel);
        SetWindowPos(hwnd, NULL, to->left, to->top, size.cx, size.cy,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(hwnd, NULL, TRUE);
        return true;
      }
      case WM_NCDESTROY:
        RemovePropW(hwnd, PANEL_PROP);
        if (panel->font)
            DeleteObject(panel->font);
        if (panel->icon)
            DestroyIcon(panel->icon);
        sfree(panel);
        return false;
    }
    return false;
}
