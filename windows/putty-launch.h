/*
 * Structured launch requests for tabbed PuTTY. These names are new.
 * A request owns its configuration blob, password and launch context.
 */
#ifndef PUTTY_WINDOWS_PUTTY_LAUNCH_H
#define PUTTY_WINDOWS_PUTTY_LAUNCH_H

#include "putty.h"

typedef enum WinLaunchAction {
    WIN_LAUNCH_SHOW_NEW_CONFIG,
    WIN_LAUNCH_OPEN_SESSION,
    WIN_LAUNCH_SHOW_PREFILLED_CONFIG,
    WIN_LAUNCH_CLEANUP,
    WIN_LAUNCH_SHOW_PGP_FINGERPRINTS,
    WIN_LAUNCH_SHOW_HOST_CA,
    WIN_LAUNCH_DEMO_CONFIG,
    WIN_LAUNCH_DEMO_TERMINAL,
    WIN_LAUNCH_ERROR
} WinLaunchAction;

typedef enum WinLaunchAck {
    WIN_LAUNCH_ACK_ACCEPTED = 1,
    WIN_LAUNCH_ACK_INVALID = 2,
    WIN_LAUNCH_ACK_INCOMPATIBLE = 3,
    WIN_LAUNCH_ACK_BUSY = 4,
    WIN_LAUNCH_ACK_STOPPING = 5,
    WIN_LAUNCH_ACK_UNKNOWN = 6
} WinLaunchAck;

typedef struct WinLaunchContext WinLaunchContext;
typedef struct WinLaunchRequest WinLaunchRequest;

struct WinLaunchContext {
    wchar_t *cwd;
    char *cwd_utf8;
    wchar_t *drive_cwd[26];
    wchar_t *environment;       /* double-NUL Unicode block, sensitive */
    size_t environment_wchars;   /* includes the extra terminating NUL */
    wchar_t *app_directory;
    bool legacy_charset;
    bool restrict_acl;
};

struct WinLaunchRequest {
    WinLaunchAction action;
    uint8_t request_id[16];
    strbuf *conf_wire;          /* sensitive conf_serialise bytes; may be empty */
    char *password;             /* owned, may be NULL */
    WinLaunchContext *ctx;      /* owned, may be NULL */
    char *demo_input_utf8;      /* terminal demo input, may be NULL */
    wchar_t *demo_output;       /* screenshot output path, may be NULL */
    char *error;                /* owned when action is WIN_LAUNCH_ERROR */
    struct WinAdmitTicket *ticket; /* local only; never encoded */
};

/* false on failure. Does not substitute "." for a missing directory. */
bool win_launch_context_capture(WinLaunchContext **out, bool legacy_charset,
                                bool restrict_acl, char **err);
WinLaunchContext *win_launch_context_dup(const WinLaunchContext *ctx);
void win_launch_context_free(WinLaunchContext *ctx);
const char *win_launch_context_cwd_utf8(const WinLaunchContext *ctx);

/* Resolve path against the captured directories. Returns a new wide string.
 * Empty input returns an empty string. */
wchar_t *win_launch_absolutise(const WinLaunchContext *ctx, const wchar_t *path);

WinLaunchRequest *win_launch_request_new(WinLaunchAction action);
bool win_launch_request_assign_id(WinLaunchRequest *req, char **err);
void win_launch_request_free(WinLaunchRequest *req);
void win_launch_request_set_conf(WinLaunchRequest *req, Conf *conf);
/* Loads into a temporary Conf, validates, then replaces *conf_out.
 * On failure the caller's Conf is unchanged. */
bool win_launch_request_load_conf(const WinLaunchRequest *req, Conf **conf_out,
                                  char **err);

bool win_launch_request_encode(const WinLaunchRequest *req, strbuf *out,
                               char **err);
WinLaunchRequest *win_launch_request_decode(const void *data, size_t len,
                                            const char **error);
bool win_launch_request_validate(const WinLaunchRequest *req, char **err);
/* 0 and *err set on overflow or an invalid request. */
size_t win_launch_request_charge(const WinLaunchRequest *req, char **err);
/* Counting serialization first; reserve old+new snapshots before allocating.
 * Failure leaves request, ticket, and candidate unchanged. */
bool win_launch_prepare_draft(WinLaunchRequest *req, Conf *candidate, char **err);
size_t win_launch_measure_conf(Conf *conf);

/* Parse the launching process's command line exactly once.
 * raw_cmdline is the original Windows command tail, not argv. */
/* 新增: the only main-action decision used by the real parser. */
WinLaunchAction win_launch_classify_main(bool special, bool launchable,
                                         bool saw_option, bool host_ok);
WinLaunchRequest *putty_make_launch_request(CmdlineArgList *arglist,
                                            const char *raw_cmdline,
                                            char **local_error);

#define WIN_LAUNCH_MAX_BYTES (16u * 1024u * 1024u)
#define WIN_LAUNCH_MAX_QUEUE 64
#define WIN_LAUNCH_MAX_QUEUE_BYTES (32u * 1024u * 1024u)
#define WIN_LAUNCH_VERSION 2u

#endif
