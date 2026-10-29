#ifndef PUTTY_WINDOWS_PUTTY_APP_H
#define PUTTY_WINDOWS_PUTTY_APP_H

#include "putty.h"
#include "putty-launch.h"

typedef struct WinApp WinApp;
typedef struct WinGuiSeat WinGuiSeat;

/* Narrow final effects adapter. NULL members select unchanged production
 * behavior; tests drive the same root queues and controller with fake backends. */
typedef struct WinAppEffects {
    WinGuiSeat *(*create)(WinApp *, HWND, Conf *, WinLaunchContext *, char *,
                          const char *, const wchar_t *, char **);
    void (*destroy)(WinGuiSeat *);
    void (*restart)(WinGuiSeat *);
    void (*apply_reconfig)(WinGuiSeat *, Conf *);
    void (*stop)(WinGuiSeat *);
    bool (*is_live)(WinGuiSeat *);
    void (*paste)(WinGuiSeat *, const wchar_t *, size_t);
    /* Final platform screenshot effect; NULL keeps production save_screenshot. */
    char *(*screenshot)(HWND, const wchar_t *);
} WinAppEffects;
WinApp *win_app_new(HINSTANCE inst);
WinApp *win_app_new_with_effects(HINSTANCE inst, const WinAppEffects *effects);
#ifdef PUTTY_INSTANCE_TEST
void win_app_test_fail_creation(int stage);
#endif
HWND win_app_hwnd(WinApp *app);
HWND win_app_config_hwnd(WinApp *app);
/* Resolve a picker initial path on the main thread, before worker handoff. */
wchar_t *win_app_picker_initial(HWND dialog, const wchar_t *path);
WinGuiSeat *win_app_seat(WinApp *app, uint64_t tab_id);
const struct WinGuiPromptFns *win_tab_prompt_fns(void);
void win_app_submit(WinApp *app, WinLaunchRequest *req);
bool win_app_filter_message(WinApp *app, MSG *msg);
void win_app_dispatch_message(WinApp *app, MSG *msg);
/* One production outer-loop turn; false means quit or a wait failure. */
bool win_tab_main_loop_step(WinApp *app, MSG *msg, DWORD *handle_cursor);
void win_app_shutdown(WinApp *app);

void win_app_request_close_tab(WinApp *app, WinGuiSeat *wgs);
void win_app_request_restart(WinApp *app, WinGuiSeat *wgs);
void win_app_on_remote_exit(WinApp *app, WinGuiSeat *wgs);
void win_app_show_new_config(WinApp *app);
void win_app_duplicate_tab(WinApp *app, WinGuiSeat *wgs);
void win_app_open_saved(WinApp *app, const char *session_name);
void win_app_begin_modal(WinApp *app);
void win_app_end_modal(WinApp *app);
bool win_app_is_active(WinApp *app, WinGuiSeat *wgs);

/* Implemented in window.c. */
void win_tab_platform_init(void);
WinGuiSeat *win_tab_create(WinApp *app, HWND parent, Conf *conf,
                           WinLaunchContext *ctx, char *password,
                           const char *demo_input, const wchar_t *demo_output,
                           char **err);
void win_tab_destroy(WinGuiSeat *wgs);
void win_tab_apply_reconfig(WinGuiSeat *wgs, Conf *accepted);
void win_tab_frame_sized(WinGuiSeat *wgs);
void win_tab_activate(WinGuiSeat *wgs, bool active);
void win_tab_fit(WinGuiSeat *wgs, int x, int y, int w, int h);
void win_tab_fit_grid(WinGuiSeat *wgs);
void win_tab_reinit_dpi(WinGuiSeat *wgs, int xdpi, int ydpi);
void win_tab_refresh_system_palette(WinGuiSeat *wgs);
char *win_tab_render_client(WinGuiSeat *wgs, Filename *outfile);
bool win_tab_is_live(WinGuiSeat *wgs);
int win_tab_exitcode(WinGuiSeat *wgs);
const wchar_t *win_tab_title(WinGuiSeat *wgs);
uint64_t win_tab_id(WinGuiSeat *wgs);
uint64_t win_tab_generation(WinGuiSeat *wgs);
uint64_t win_tab_activation_epoch(WinGuiSeat *wgs);
Conf *win_tab_copy_source(WinGuiSeat *wgs);
void win_app_drain(WinApp *app);
/* Main-thread producers transfer ctx ownership. At root fn receives detached
 * ownership; if shutdown drops the operation, discard releases it instead.
 * Completions validate/detach/retire only; effects are barrier-gated lifecycle.
 * Worker threads must post to an independently refcounted mailbox, not WinApp. */
void win_app_enqueue_completion(WinApp *app, void (*fn)(void *), void *ctx,
                                void (*discard)(void *));
void win_app_enqueue_effect(WinApp *app, void (*fn)(void *), void *ctx,
                            void (*discard)(void *));
void win_app_refresh_enabled(WinApp *app);
void win_app_relayout(WinApp *app);
void win_app_request_command(WinApp *app, WinGuiSeat *wgs, unsigned command);
bool win_app_dispatching_command(WinApp *app);
void win_app_request_fullscreen(WinApp *app, WinGuiSeat *wgs);
bool win_app_is_fullscreen(WinApp *app);
typedef enum WinFrameAction {
    WIN_FRAME_MOVE, WIN_FRAME_MINIMISE, WIN_FRAME_MAXIMISE, WIN_FRAME_ZORDER
} WinFrameAction;
void win_app_request_frame(WinApp *app, WinGuiSeat *wgs,
                           WinFrameAction action, int x, int y);
typedef enum WinGeometryOrigin {
    WIN_GEOM_REMOTE,
    WIN_GEOM_RECONFIG
} WinGeometryOrigin;

void win_app_request_geometry(WinApp *app, WinGuiSeat *wgs, int cols, int rows);
void win_app_apply_geometry(WinApp *app, WinGuiSeat *wgs, int cols, int rows);
void win_app_apply_geometry_origin(WinApp *app, WinGuiSeat *wgs, int cols, int rows, WinGeometryOrigin origin);

void win_tab_reconcile(WinGuiSeat *wgs);
void win_app_schedule_demo(WinApp *app, WinGuiSeat *wgs,
                           const wchar_t *path, const WinLaunchContext *ctx);
/* 新增 */
void win_app_post_completion(WinApp *app, uint64_t serial, int result);
void win_app_post_ui_view_result(WinApp *app, uint64_t serial, uint64_t view_gen, int action);
void win_app_post_lifecycle_present(WinApp *app);
bool win_app_has_runnable_work(WinApp *app);
typedef enum WinUiTransactionKind {
    WIN_UI_NONE, WIN_UI_PROMPT, WIN_UI_CONFIRM, WIN_UI_RECONFIG, WIN_UI_CA
} WinUiTransactionKind;
typedef enum WinUiParentKind {
    WIN_UI_PARENT_NONE,
    WIN_UI_PARENT_DRAFT,
    WIN_UI_PARENT_RECONFIG,
    WIN_UI_PARENT_CA
} WinUiParentKind;

typedef struct WinUiParentIdentity {
    WinUiParentKind kind;
    HWND hwnd;
    uint64_t token;
    uint64_t epoch;
    uint64_t generation;
} WinUiParentIdentity;

bool win_app_ui_acquire(WinApp *app, WinUiTransactionKind kind, uint64_t token);
void win_app_ui_release(WinApp *app, WinUiTransactionKind kind, uint64_t token);
WinUiParentIdentity win_app_ui_snapshot_parent(WinApp *app, HWND caller_hwnd);
bool win_app_ui_parent_alive(WinApp *app, const WinUiParentIdentity *parent);
bool win_app_ui_can_acquire_prompt(WinApp *app);
bool win_app_ui_can_attach(WinApp *app, const WinUiParentIdentity *parent, uint64_t child_serial);
bool win_app_ui_owns_slot(WinApp *app, bool owns_token, const WinUiParentIdentity *parent, uint64_t child_serial);
bool win_app_ui_attach(WinApp *app, const WinUiParentIdentity *parent, uint64_t child_serial);
void win_app_ui_detach(WinApp *app, uint64_t child_serial);
void win_prompt_deliver_view_result(WinApp *app, uint64_t serial, uint64_t view_gen, int action);
void win_prompt_cancel_owner(WinApp *app, const WinUiParentIdentity *parent);


int win_prompt_blocks(void);
bool win_prompt_has_runnable(WinApp *app);
void win_prompt_show_head(WinApp *app);
bool win_prompt_filter(MSG *msg);
void win_app_notice(WinApp *app, const char *title, const char *message);
void win_app_dialog_notice(WinApp *app, HWND owner, const char *title, const char *message);
void win_app_request_about(WinApp *app, HWND owner);

void win_prompt_shutdown(WinApp *app);
void win_app_request_reconfig(WinApp *app, WinGuiSeat *wgs);
void win_app_note_title(WinApp *app, WinGuiSeat *wgs);
void win_app_enqueue_prompt(WinApp *app, uint64_t serial, int result);
void win_app_deliver_prompt(WinApp *app, uint64_t serial, int result);
void win_app_prompt_hostkey(
    WinGuiSeat *wgs, const char *host, int port, const char *keytype,
    const char *keystr, SeatDialogText *text, const char *helpctx,
    void (*callback)(void *ctx, SeatPromptResult result), void *cbctx);
void win_app_prompt_weak(
    WinGuiSeat *wgs, SeatDialogText *text, bool cached_hostkey,
    void (*callback)(void *ctx, SeatPromptResult result), void *cbctx);
void win_app_prompt_log(
    WinGuiSeat *wgs, Filename *filename,
    void (*callback)(void *ctx, int result), void *cbctx);
void win_app_cancel_prompts(WinApp *app, void *cbctx);
HWND win_reconfig_open(HWND owner, Conf *initial, int protcfginfo,
                       WinConfigDoneFn done, void *done_ctx);
bool win_reconfig_filter(HWND hwnd, MSG *msg);
#include "putty-clipboard.h"
bool win_app_request_paste(WinApp *app, uint64_t tab_id, uint64_t generation,
                            uint64_t activation_epoch);
WinClipMailbox *win_app_clipboard(WinApp *app);
void win_app_collect_clipboard(WinApp *app);
bool win_app_busy(WinApp *app);
int win_app_modal_depth(WinApp *app);
void win_tab_stop_connection(WinGuiSeat *wgs);
void win_tab_restart(WinGuiSeat *wgs);
/* Attempt-local state reset, shared by restart and deterministic local tests. */
void win_tab_reset_attempt(WinGuiSeat *wgs);
int putty_tabbed_win_main(HINSTANCE inst, HINSTANCE prev,
                          LPSTR cmdline, int show);
void win_tab_fill_saved_menu(HMENU menu);
const char *win_tab_saved_session_at(unsigned cmd);

#ifdef PUTTY_INSTANCE_TEST
typedef struct WinAppTestSnapshot {
    HWND hwnd;
    HWND config_hwnd;
    HWND reconfig_hwnd;
    HWND ca_hwnd;
    HWND confirm_hwnd;
    WinUiTransactionKind active_ui;
    uint64_t ui_token;
    uint64_t ui_epoch;
    uint64_t ui_child_serial;
    uint64_t reconfig_tab;
    uint64_t reconfig_gen;
    bool confirm_open;
    bool reconfig_open;
    bool modal_depth;
    uint64_t draft_generation;
    int draft_state;
    uint64_t app_instance;
} WinAppTestSnapshot;
bool win_app_test_snapshot(WinApp *app, WinAppTestSnapshot *out);

typedef struct WinPromptTestSnapshot {
    uint64_t serial;
    uint64_t tab_id;
    uint64_t generation;
    int kind;
    HWND hwnd;
    bool holds_frame;
    bool owns_ui_token;
    WinUiParentIdentity parent;
    int info_view;
    uint64_t view_generation;
    bool has_pending_view_switch;
} WinPromptTestSnapshot;
bool win_prompt_test_snapshot(WinApp *app, uint64_t serial, WinPromptTestSnapshot *out);
bool win_prompt_test_snapshot_by_hwnd(WinApp *app, HWND hwnd, WinPromptTestSnapshot *out);
#endif

#endif
