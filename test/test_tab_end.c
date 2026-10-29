#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "putty-tab-end.h"

static int failures = 0;

static void expect(const char *name, TabEndAction got, TabEndAction want)
{
    if (got != want) {
        fprintf(stderr, "FAIL %s: got %d want %d\n", name, (int)got, (int)want);
        failures++;
    }
}

int main(void)
{
    TabEndState s;
    memset(&s, 0, sizeof(s));
    s.have_backend = true;
    s.exitcode = -1;
    expect("still running", tab_end_decide(&s), TAB_END_WAIT);

    s.exitcode = 0;
    expect("clean zero", tab_end_decide(&s), TAB_END_CLOSE);
    s.exitcode = 1;
    expect("remote nonzero", tab_end_decide(&s), TAB_END_CLOSE);
    s.exitcode = INT_MAX;
    expect("abnormal", tab_end_decide(&s), TAB_END_ERROR_KEEP);

    s.exitcode = 0;
    s.fatal_seen = true;
    expect("fatal beats exit code", tab_end_decide(&s), TAB_END_ERROR_KEEP);
    s.fatal_seen = false;
    s.destroying = true;
    expect("destroying waits", tab_end_decide(&s), TAB_END_WAIT);
    s.destroying = false;
    s.initialising = true;
    expect("initialising waits", tab_end_decide(&s), TAB_END_WAIT);
    s.initialising = false;
    s.have_backend = false;
    s.exitcode = 0;
    expect("no backend waits", tab_end_decide(&s), TAB_END_WAIT);
    s.have_backend = true;
    s.user_cancelled = true;
    expect("auth cancel keeps tab", tab_end_decide(&s), TAB_END_ERROR_KEEP);

    if (failures) {
        fprintf(stderr, "%d tab-end checks failed\n", failures);
        return 1;
    }
    return 0;
}
