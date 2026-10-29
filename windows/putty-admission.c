#include <assert.h>
#include <stddef.h>

#include "putty.h"
#include "putty-admission.h"

struct WinAdmitBudget {
    CRITICAL_SECTION lock;
    size_t max_count, max_bytes;
    size_t count, bytes;
    int refs;
    bool stopping;
    bool lock_alive;
    struct WinAdmitTicket *active;
    uint8_t completed[64][16];
    size_t ncompleted;
    size_t completed_pos;
};

struct WinAdmitTicket {
    WinAdmitBudget *budget;
    struct WinAdmitTicket *next;
    size_t bytes;
    bool count_held;
    bool has_id;
    bool published;
    uint8_t id[16];
};

static void budget_destroy(WinAdmitBudget *budget)
{
    if (budget->lock_alive) {
        DeleteCriticalSection(&budget->lock);
        budget->lock_alive = false;
    }
    sfree(budget);
}

WinAdmitBudget *win_admit_budget_new(size_t max_count, size_t max_bytes)
{
    WinAdmitBudget *budget = snew(WinAdmitBudget);
    memset(budget, 0, sizeof(*budget));
    InitializeCriticalSection(&budget->lock);
    budget->lock_alive = true;
    budget->max_count = max_count;
    budget->max_bytes = max_bytes;
    budget->refs = 1;
    return budget;
}

void win_admit_budget_stop(WinAdmitBudget *budget)
{
    if (!budget)
        return;
    EnterCriticalSection(&budget->lock);
    budget->stopping = true;
    LeaveCriticalSection(&budget->lock);
}

void win_admit_budget_owner_release(WinAdmitBudget *budget)
{
    if (!budget)
        return;
    EnterCriticalSection(&budget->lock);
    int left = --budget->refs;
    LeaveCriticalSection(&budget->lock);
    if (left == 0)
        budget_destroy(budget);
}

static bool id_eq(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, 16) == 0;
}

static bool id_known_locked(WinAdmitBudget *budget, const uint8_t id[16])
{
    for (WinAdmitTicket *t = budget->active; t; t = t->next)
        if (t->has_id && id_eq(t->id, id))
            return true;
    for (size_t i = 0; i < budget->ncompleted; i++)
        if (id_eq(budget->completed[i], id))
            return true;
    return false;
}

int win_admit_try_reserve_id(WinAdmitBudget *budget, size_t bytes,
                             const uint8_t id[16], WinAdmitTicket **out)
{
    if (out)
        *out = NULL;
    if (!budget || !out || bytes == 0)
        return 5;
    EnterCriticalSection(&budget->lock);
    if (budget->stopping) {
        LeaveCriticalSection(&budget->lock);
        return 5;
    }
    if (id && id_known_locked(budget, id)) {
        LeaveCriticalSection(&budget->lock);
        return 1;
    }
    if (budget->count >= budget->max_count || bytes > budget->max_bytes ||
        budget->bytes > budget->max_bytes - bytes) {
        LeaveCriticalSection(&budget->lock);
        return 4;
    }
    WinAdmitTicket *ticket = snew(WinAdmitTicket);
    memset(ticket, 0, sizeof(*ticket));
    ticket->budget = budget;
    ticket->bytes = bytes;
    ticket->count_held = true;
    if (id) {
        memcpy(ticket->id, id, 16);
        ticket->has_id = true;
    }
    ticket->next = budget->active;
    budget->active = ticket;
    budget->count++;
    budget->bytes += bytes;
    budget->refs++;
    LeaveCriticalSection(&budget->lock);
    *out = ticket;
    return 1;
}

int win_admit_try_reserve(WinAdmitBudget *budget, size_t bytes,
                          WinAdmitTicket **out)
{
    return win_admit_try_reserve_id(budget, bytes, NULL, out);
}

void win_admit_ticket_publish(WinAdmitTicket *ticket)
{
    if (!ticket || !ticket->budget)
        return;
    EnterCriticalSection(&ticket->budget->lock);
    ticket->published = true;
    LeaveCriticalSection(&ticket->budget->lock);
}

size_t win_admit_ticket_bytes(const WinAdmitTicket *ticket)
{
    return ticket ? ticket->bytes : 0;
}

bool win_admit_ticket_resize(WinAdmitTicket *ticket, size_t new_bytes)
{
    if (!ticket || !ticket->count_held || new_bytes == 0)
        return false;
    WinAdmitBudget *budget = ticket->budget;
    EnterCriticalSection(&budget->lock);
    if (new_bytes > ticket->bytes) {
        size_t extra = new_bytes - ticket->bytes;
        if (budget->stopping || extra > budget->max_bytes ||
            budget->bytes > budget->max_bytes - extra) {
            LeaveCriticalSection(&budget->lock);
            return false;
        }
        budget->bytes += extra;
    } else {
        budget->bytes -= ticket->bytes - new_bytes;
    }
    ticket->bytes = new_bytes;
    LeaveCriticalSection(&budget->lock);
    return true;
}

void win_admit_ticket_release(WinAdmitTicket *ticket)
{
    if (!ticket)
        return;
    WinAdmitBudget *budget = ticket->budget;
    EnterCriticalSection(&budget->lock);
    if (ticket->count_held) {
        if (budget->count > 0)
            budget->count--;
        if (budget->bytes >= ticket->bytes)
            budget->bytes -= ticket->bytes;
        else
            budget->bytes = 0;
        ticket->count_held = false;
    }
    WinAdmitTicket **link = &budget->active;
    while (*link) {
        if (*link == ticket) {
            *link = ticket->next;
            break;
        }
        link = &(*link)->next;
    }
    if (ticket->published && ticket->has_id) {
        size_t slot = budget->ncompleted < 64 ? budget->ncompleted
                                              : budget->completed_pos;
        memcpy(budget->completed[slot], ticket->id, 16);
        if (budget->ncompleted < 64)
            budget->ncompleted++;
        budget->completed_pos = (slot + 1) % 64;
    }
    ticket->budget = NULL;
    int left = --budget->refs;
    LeaveCriticalSection(&budget->lock);
    sfree(ticket);
    if (left == 0)
        budget_destroy(budget);
}

size_t win_admit_outstanding_count(WinAdmitBudget *budget)
{
    if (!budget)
        return 0;
    EnterCriticalSection(&budget->lock);
    size_t n = budget->count;
    LeaveCriticalSection(&budget->lock);
    return n;
}

size_t win_admit_outstanding_bytes(WinAdmitBudget *budget)
{
    if (!budget)
        return 0;
    EnterCriticalSection(&budget->lock);
    size_t n = budget->bytes;
    LeaveCriticalSection(&budget->lock);
    return n;
}
