#ifndef PUTTY_WINDOWS_PUTTY_INSTANCE_H
#define PUTTY_WINDOWS_PUTTY_INSTANCE_H

#include "putty-launch.h"

typedef enum WinInstanceStatus {
    WIN_INSTANCE_FAILED = 0,
    WIN_INSTANCE_PRIMARY = 1,
    WIN_INSTANCE_FORWARDED = 2
} WinInstanceStatus;

/*
 * Become the primary instance or forward req to the existing one.
 * PRIMARY: broker owns req in its admitted queue; caller later shuts it down.
 * FORWARDED: req has been accepted and freed.
 * FAILED: caller still owns req; *err is a freshly allocated message.
 */
typedef struct WinInstanceOptions {
    /* Explicit isolated namespace, never read from environment or used as a
     * fallback. NULL options retains the normal user namespace. */
    const char *isolated_namespace;
} WinInstanceOptions;
WinInstanceStatus win_instance_claim_with_options(
    WinLaunchRequest *req, const WinInstanceOptions *options, char **err);
WinInstanceStatus win_instance_claim(WinLaunchRequest *req, char **err);
void win_instance_set_hwnd(HWND hwnd);
void win_instance_drain(void (*fn)(WinLaunchRequest *req, void *ctx), void *ctx);
void win_instance_shutdown(void);
/* Takes ownership on ACCEPTED; otherwise caller retains the request. */
WinLaunchAck win_instance_admit_local(WinLaunchRequest *req);
#ifdef PUTTY_INSTANCE_TEST
const char *win_instance_test_pipe_name(void);
void win_instance_test_drop_next_ack(void);
#endif

#endif
