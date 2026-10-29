#include <limits.h>

#include "putty-tab-end.h"

TabEndAction tab_end_decide(const TabEndState *state)
{
    if (state->destroying || state->initialising)
        return TAB_END_WAIT;
    if (state->fatal_seen || state->init_error || state->user_cancelled)
        return TAB_END_ERROR_KEEP;
    if (!state->have_backend)
        return TAB_END_WAIT;
    if (state->exitcode < 0)
        return TAB_END_WAIT;
    if (state->exitcode == INT_MAX)
        return TAB_END_ERROR_KEEP;
    return TAB_END_CLOSE;
}
