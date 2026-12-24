#ifndef PUTTY_MESSAGE_H
#define PUTTY_MESSAGE_H

/* Shared appearance of the modeless message windows in the tabbed GUI. The
 * caller owns the window class and what the buttons do. */

typedef struct WinMessageButton {
    const wchar_t *label;              /* NULL for an unused button */
    int id;
} WinMessageButton;

#define WIN_MESSAGE_MAX_BUTTONS 3

typedef struct WinMessageSpec {
    const wchar_t *classname, *title, *text;
    LPCWSTR icon;                      /* IDI_ERROR and friends */
    WinMessageButton buttons[WIN_MESSAGE_MAX_BUTTONS];
    int default_id;                    /* button that Enter presses */
    HWND owner;                        /* may be NULL */
    HWND centre_on;                    /* may be NULL, hidden or minimised */
    void *param;                       /* passed to WM_CREATE */
} WinMessageSpec;

/* Create, lay out, centre and show a message window. */
HWND win_message_open(const WinMessageSpec *spec);

/* Call first from the window procedure. Returns true if *result is the
 * answer to the message. */
bool win_message_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                      LRESULT *result);

#endif
