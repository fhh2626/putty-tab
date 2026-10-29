#include <limits.h>
#include <stdio.h>
#include "putty.h"

int ssh_test_backend_exitcode(Seat *, bool, bool, bool, int);
static bool keep(Seat *seat) { (void)seat; return true; }
static int failures;
#define CHECK(x, name) do { if (!(x)) { fprintf(stderr, "FAIL backend end: %s\n", name); failures++; } } while (0)
int main(void)
{
    SeatVtable old_vt = {0}, tab_vt = {0};
    tab_vt.keep_until_backend_ends = keep;
    Seat old = { &old_vt }, tab = { &tab_vt };
    CHECK(!seat_keep_until_backend_ends(&old), "NULL optional hook preserves old frontends");
    CHECK(ssh_test_backend_exitcode(&old, true, false, true, 7) == 7,
          "historic foreground exit semantics unchanged");
    CHECK(ssh_test_backend_exitcode(&tab, true, false, true, 7) == -1,
          "tab waits for transport after nonzero foreground exit");
    CHECK(ssh_test_backend_exitcode(&tab, true, true, true, 7) == -1,
          "forwarding and sharing keep backend live");
    CHECK(ssh_test_backend_exitcode(&tab, true, true, false, -1) == -1,
          "connecting and auth remain live");
    CHECK(ssh_test_backend_exitcode(&tab, true, false, false, -1) == -1,
          "no-main-channel -N remains live until backend closes");
    CHECK(ssh_test_backend_exitcode(&tab, false, false, true, 7) == 7,
          "actual whole-backend nonzero termination is complete");
    CHECK(ssh_test_backend_exitcode(&tab, false, false, true, 0) == 0,
          "actual whole-backend zero termination is complete");
    CHECK(ssh_test_backend_exitcode(&tab, false, false, false, -1) == INT_MAX,
          "abnormal init end remains distinguishable");
    Seat *temporary = tempseat_new(&tab);
    CHECK(seat_keep_until_backend_ends(temporary), "proxy temporary Seat forwards lifetime policy");
    tempseat_free(temporary);
    printf("production SSH backend-end method: %d failures\n", failures);
    return failures ? 1 : 0;
}
