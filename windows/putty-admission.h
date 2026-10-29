#ifndef PUTTY_WINDOWS_PUTTY_ADMISSION_H
#define PUTTY_WINDOWS_PUTTY_ADMISSION_H

/*
 * Local-only admission budget. Tickets are never serialised.
 * Releasing a ticket does not touch the broker queue lock.
 */
typedef struct WinAdmitBudget WinAdmitBudget;
typedef struct WinAdmitTicket WinAdmitTicket;

WinAdmitBudget *win_admit_budget_new(size_t max_count, size_t max_bytes);
void win_admit_budget_stop(WinAdmitBudget *budget);
void win_admit_budget_owner_release(WinAdmitBudget *budget);

/* 1 reserved, 4 busy, 5 stopping.
 * win_admit_try_reserve_id returns 1 with *out == NULL when id is already
 * active or in the completed-history ring: no second ticket is created. */
int win_admit_try_reserve(WinAdmitBudget *budget, size_t bytes,
                          WinAdmitTicket **out);
int win_admit_try_reserve_id(WinAdmitBudget *budget, size_t bytes,
                             const uint8_t id[16], WinAdmitTicket **out);
void win_admit_ticket_publish(WinAdmitTicket *ticket);
size_t win_admit_ticket_bytes(const WinAdmitTicket *ticket);
bool win_admit_ticket_resize(WinAdmitTicket *ticket, size_t new_bytes);
void win_admit_ticket_release(WinAdmitTicket *ticket);
size_t win_admit_outstanding_count(WinAdmitBudget *budget);
size_t win_admit_outstanding_bytes(WinAdmitBudget *budget);

#endif
