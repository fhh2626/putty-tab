#include <stdarg.h>
#include <stdio.h>

#include "putty.h"
#include "putty-admission.h"

void modalfatalbox(const char *p, ...)
{
    va_list ap;
    fprintf(stderr, "FATAL ERROR: ");
    va_start(ap, p);
    vfprintf(stderr, p, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static int failures;

static void expect(int cond, const char *name)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", name);
        failures++;
    }
}

int main(void)
{
    WinAdmitBudget *budget = win_admit_budget_new(4, 1000);
    WinAdmitTicket *a = NULL, *b = NULL, *c = NULL;
    expect(win_admit_try_reserve(budget, 100, &a) == 1, "first reserve");
    expect(win_admit_try_reserve(budget, 100, &b) == 1, "second reserve");
    expect(win_admit_outstanding_count(budget) == 2, "two tickets before the cap");
    win_admit_budget_stop(NULL);
    {
        WinAdmitBudget *tiny = win_admit_budget_new(2, 1000);
        WinAdmitTicket *x = NULL, *y = NULL, *z = NULL;
        expect(win_admit_try_reserve(tiny, 100, &x) == 1, "tiny first");
        expect(win_admit_try_reserve(tiny, 100, &y) == 1, "tiny second");
        expect(win_admit_try_reserve(tiny, 100, &z) == 4, "count cap is busy");
        expect(z == NULL, "busy does not return a ticket");
        win_admit_ticket_release(x);
        win_admit_ticket_release(y);
        win_admit_budget_owner_release(tiny);
    }
    expect(win_admit_try_reserve(budget, 100, &c) == 1, "third fits the larger count");
    win_admit_ticket_release(c);
    c = NULL;
    expect(win_admit_outstanding_count(budget) == 2, "two tickets outstanding");
    win_admit_ticket_release(a);
    a = NULL;
    expect(win_admit_try_reserve(budget, 900, &c) == 1, "exact byte cap is allowed");
    expect(win_admit_try_reserve(budget, 1, &a) == 4, "one byte over the cap is busy");
    expect(a == NULL, "over-cap does not replace the ticket");
    expect(win_admit_outstanding_bytes(budget) == 1000, "bytes follow the tickets");
    expect(win_admit_ticket_resize(c, 100), "shrink stays reserved");
    expect(win_admit_outstanding_bytes(budget) == 200, "resize updates the charge");
    expect(!win_admit_ticket_resize(c, 901), "resize refuses to exceed the cap");
    expect(win_admit_outstanding_bytes(budget) == 200, "refused resize keeps the old charge");
    win_admit_ticket_release(b);
    win_admit_ticket_release(c);
    {
        uint8_t id[16];
        memset(id, 7, sizeof(id));
        WinAdmitTicket *held = NULL, *again = NULL;
        expect(win_admit_try_reserve_id(budget, 10, id, &held) == 1 && held,
               "named ticket");
        expect(win_admit_try_reserve_id(budget, 10, id, &again) == 1 && !again,
               "active id is not admitted twice");
        win_admit_ticket_publish(held);
        win_admit_ticket_release(held);
        again = NULL;
        expect(win_admit_try_reserve_id(budget, 10, id, &again) == 1 && !again,
               "completed id stays in the history");
    }
    {
        /* Active IDs must not fall out when more than 64 other requests
         * complete; only completed history is bounded to 64. */
        WinAdmitBudget *history = win_admit_budget_new(64, 10000);
        uint8_t active_id[16] = { 250 }, abort_id[16] = { 251 };
        WinAdmitTicket *active = NULL, *again = NULL, *aborted = NULL;
        expect(win_admit_try_reserve_id(history, 1, active_id, &active) == 1,
               "reserve long-lived active ID");
        for (int i = 0; i < 70; i++) {
            uint8_t completed_id[16] = { 0 };
            completed_id[0] = (uint8_t)(i + 1);
            WinAdmitTicket *done = NULL;
            expect(win_admit_try_reserve_id(history, 1, completed_id, &done) == 1 && done,
                   "reserve completed history entry");
            win_admit_ticket_publish(done);
            win_admit_ticket_release(done);
        }
        expect(win_admit_try_reserve_id(history, 1, active_id, &again) == 1 && !again,
               "active ID survives completed history rollover");
        uint8_t expired[16] = { 1 };
        expect(win_admit_try_reserve_id(history, 1, expired, &again) == 1 && again,
               "expired completion can be admitted again");
        win_admit_ticket_release(again);
        expect(win_admit_try_reserve_id(history, 1, abort_id, &aborted) == 1 && aborted,
               "reserve unpublished ID");
        win_admit_ticket_release(aborted);
        expect(win_admit_try_reserve_id(history, 1, abort_id, &aborted) == 1 && aborted,
               "unpublished abort creates no completion history");
        win_admit_ticket_release(aborted);
        win_admit_budget_stop(history);
        win_admit_budget_owner_release(history);
        /* Last surviving ticket owns the budget lock after owner shutdown. */
        expect(!win_admit_ticket_resize(active, 2), "stopped surviving ticket cannot grow");
        win_admit_ticket_release(active);
    }
    expect(win_admit_outstanding_count(budget) == 0, "tickets released");
    expect(win_admit_outstanding_bytes(budget) == 0, "bytes released");
    win_admit_budget_stop(budget);
    expect(win_admit_try_reserve(budget, 10, &a) == 5, "stopped budget refuses");
    win_admit_budget_owner_release(budget);
    if (failures) {
        fprintf(stderr, "%d admission checks failed\n", failures);
        return 1;
    }
    return 0;
}
