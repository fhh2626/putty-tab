/*
 * Pure session-end decision used by the tabbed Windows front end.
 * CONF_close_on_exit is intentionally not an input.
 */
#ifndef PUTTY_WINDOWS_PUTTY_TAB_END_H
#define PUTTY_WINDOWS_PUTTY_TAB_END_H

#include <stdbool.h>

typedef struct TabEndState {
    bool destroying;
    bool initialising;
    bool fatal_seen;
    bool init_error;
    bool user_cancelled;
    bool have_backend;
    int exitcode; /* -1 still active, INT_MAX abnormal, otherwise finished */
} TabEndState;

typedef enum TabEndAction {
    TAB_END_WAIT,        /* do nothing yet */
    TAB_END_ERROR_KEEP,  /* stop the connection, keep the tab */
    TAB_END_CLOSE        /* normal completion, close the tab */
} TabEndAction;

TabEndAction tab_end_decide(const TabEndState *state);

#endif
