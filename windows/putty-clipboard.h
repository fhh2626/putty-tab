#ifndef PUTTY_WINDOWS_CLIPBOARD_H
#define PUTTY_WINDOWS_CLIPBOARD_H
/* No consumer pointer crosses this mailbox. Item ownership retains both its
 * byte charge and mailbox reference until the root operation is freed. */
typedef struct WinClipMailbox WinClipMailbox;
typedef struct WinClipItem {
    WinClipMailbox *mailbox;
    struct WinClipItem *next;
    uint64_t tab_id, generation, activation_epoch, paste_epoch;
    wchar_t *text;
    size_t len, charge;
} WinClipItem;
WinClipMailbox *win_clip_new(HWND notify);
void win_clip_close(WinClipMailbox *m);
void win_clip_barrier(WinClipMailbox *m, bool blocked);
bool win_clip_start(WinClipMailbox *m, uint64_t id, uint64_t gen, uint64_t epoch);
WinClipItem *win_clip_collect(WinClipMailbox *m);
bool win_clip_valid(WinClipItem *item);
void win_clip_free(WinClipItem *item);
/* Final provider seam. NULL uses the actual Windows clipboard. Returned
 * HGLOBAL is borrowed (provider retains ownership), as with GetClipboardData. */
typedef HGLOBAL (*WinClipProvider)(bool *unicode);
bool win_clip_start_provider(WinClipMailbox *, uint64_t, uint64_t, uint64_t,
                              WinClipProvider);
/* Used by the worker, also permits exact malformed-HGLOBAL regression tests. */
WinClipItem *win_clip_decode(WinClipMailbox *, HGLOBAL, bool unicode,
                             uint64_t id, uint64_t gen, uint64_t activation,
                             uint64_t paste_epoch);
size_t win_clip_bytes(WinClipMailbox *m);
size_t win_clip_workers(WinClipMailbox *m);
uint64_t win_clip_epoch(WinClipMailbox *m);
#endif
