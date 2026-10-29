/*
 * Exercise the dynamic HANDLE wait list at and above the native
 * 64-object limit. This links the production handle-wait.c.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "putty.h"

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

static int failures = 0;
static int seen = -1;

static void expect(int cond, const char *name)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", name);
        failures++;
    }
}

static void note(void *ctx)
{
    seen = (int)(intptr_t)ctx;
}

static void wait_for(HANDLE event, const char *name)
{
    HandleWaitList *hwl = get_handle_wait_list();
    static DWORD cursor = 0;
    HandleWaitSelectResult sel = handle_wait_select(
        hwl, hwl ? (size_t)hwl->nhandles : 0, 1000, false, &cursor);
    expect(sel.kind == HWSEL_HANDLE, name);
    if (sel.kind == HWSEL_HANDLE)
        handle_wait_activate(hwl, (int)sel.index);
    handle_wait_list_free(hwl);
    (void)event;
}

static void exhaustive_waits(void)
{
    int populations[] = {0, 1, 63, 64, 65, 200};
    MSG msg;
    PeekMessage(&msg, NULL, 0, 0, PM_NOREMOVE); /* establish GUI queue */
    for (size_t p = 0; p < lenof(populations); p++) {
        int count = populations[p];
        for (int gui = 0; gui < 2; gui++) {
            HANDLE events[200];
            HandleWait *regs[200];
            for (int i = 0; i < count; i++) {
                events[i] = CreateEvent(NULL, FALSE, FALSE, NULL);
                regs[i] = add_handle_wait(events[i], note, (void *)(intptr_t)i);
            }
            HandleWaitList *list = get_handle_wait_list();
            DWORD cursor = 0;
            DWORD start = GetTickCount();
            HandleWaitSelectResult result = handle_wait_select(list, count, 25, gui, &cursor);
            expect(result.kind == HWSEL_TIMEOUT, "global finite timeout");
            expect(GetTickCount() - start < 250, "timeout not multiplied by slices");
            for (int i = 0; i < count; i++) {
                if (gui) PostThreadMessage(GetCurrentThreadId(), WM_APP + 1, 0, 0);
                SetEvent(events[i]);
                result = handle_wait_select(list, count, 100, gui, &cursor);
                expect(result.kind == HWSEL_HANDLE, "each index beats pending continuous messages");
                seen = -1;
                if (result.kind == HWSEL_HANDLE) handle_wait_activate(list, result.index);
                expect(seen == i, "each-index callback");
                expect(WaitForSingleObject(events[i], 0) == WAIT_TIMEOUT,
                       "auto-reset selection consumed exactly once");
                while (PeekMessage(&msg, NULL, WM_APP + 1, WM_APP + 1, PM_REMOVE)) {}
            }
            handle_wait_list_free(list);
            for (int i = 0; i < count; i++) {
                delete_handle_wait(regs[i]);
                CloseHandle(events[i]);
                events[i] = CreateEvent(NULL, TRUE, TRUE, NULL);
                regs[i] = add_handle_wait(events[i], note, (void *)(intptr_t)i);
            }
            list = get_handle_wait_list();
            bool got[200] = {false};
            for (int i = 0; i < count; i++) {
                result = handle_wait_select(list, count, 0, gui, &cursor);
                expect(result.kind == HWSEL_HANDLE, "all-ready fairness returns handle");
                if (result.kind == HWSEL_HANDLE && result.index < (unsigned)count) {
                    expect(!got[result.index], "all-ready fair rotation");
                    got[result.index] = true;
                }
            }
            for (int i = 0; i < count; i++) ResetEvent(events[i]);
            if (count) {
                delete_handle_wait(regs[0]);
                regs[0] = NULL;
                seen = -1;
                handle_wait_activate(list, 0);
                expect(seen == -1, "stale registration snapshot cannot invoke deleted callback");
                CloseHandle(events[0]);
                events[0] = NULL;
                result = handle_wait_select(list, count, 0, gui, &cursor);
                expect(result.kind == HWSEL_FAILED && result.error == ERROR_INVALID_HANDLE,
                       "invalid handle explicitly reported");
            }
            handle_wait_list_free(list);
            for (int i = 0; i < count; i++) {
                if (regs[i]) delete_handle_wait(regs[i]);
                if (events[i]) CloseHandle(events[i]);
            }
            /* CLI extras are appended to a snapshot, without winsel event. */
            list = get_handle_wait_list_with_extra(count);
            for (int i = 0; i < count; i++) {
                events[i] = CreateEvent(NULL, FALSE, FALSE, NULL);
                list->handles[i] = events[i];
            }
            for (int i = 0; i < count; i++) {
                SetEvent(events[i]);
                result = handle_wait_select(list, count, 100, false, &cursor);
                expect(result.kind == HWSEL_HANDLE && result.index == (unsigned)i,
                       "CLI extras without winsel preserve indices");
            }
            for (int i = 0; i < count; i++) CloseHandle(events[i]);
            handle_wait_list_free(list);
        }
    }
}

int main(void)
{
    HandleWaitList *empty = get_handle_wait_list();
    expect(empty->nhandles == 0, "empty list");
    handle_wait_list_free(empty);
    exhaustive_waits();

    HANDLE one = CreateEventW(NULL, FALSE, FALSE, NULL);
    HandleWait *hw = add_handle_wait(one, note, (void *)(intptr_t)1);
    SetEvent(one);
    seen = -1;
    wait_for(one, "one handle wakes");
    expect(seen == 1, "one handle callback");
    delete_handle_wait(hw);
    CloseHandle(one);

    enum { N = 200 };
    HANDLE events[N];
    HandleWait *waits[N];
    for (int i = 0; i < N; i++) {
        events[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
        waits[i] = add_handle_wait(events[i], note, (void *)(intptr_t)i);
    }
    HandleWaitList *hwl = get_handle_wait_list();
    expect(hwl && hwl->nhandles == N, "200 handles registered");
    handle_wait_list_free(hwl);

    int probe[] = { 0, 1, 62, 63, 64, 65, 199 };
    for (size_t p = 0; p < sizeof(probe) / sizeof(probe[0]); p++) {
        int i = probe[p];
        seen = -1;
        SetEvent(events[i]);
        wait_for(events[i], "slice wakes");
        expect(seen == i, "callback matches the signalled handle");
    }

    for (int i = 0; i < N; i++) {
        delete_handle_wait(waits[i]);
        CloseHandle(events[i]);
    }
    hwl = get_handle_wait_list();
    expect(hwl && hwl->nhandles == 0, "list empty after delete");
    handle_wait_list_free(hwl);

    {
        enum { M = 70 };
        HANDLE stuck[M];
        HandleWait *sw[M];
        bool got[M];
        for (int i = 0; i < M; i++) {
            stuck[i] = CreateEventW(NULL, TRUE, TRUE, NULL);
            sw[i] = add_handle_wait(stuck[i], note, (void *)(intptr_t)i);
            got[i] = false;
        }
        DWORD cursor = 0;
        for (int n = 0; n < M; n++) {
            HandleWaitList *list = get_handle_wait_list();
            HandleWaitSelectResult sel = handle_wait_select(
                list, list ? (size_t)list->nhandles : 0, 1000, false, &cursor);
            expect(sel.kind == HWSEL_HANDLE, "fair wait returns a handle");
            if (sel.kind == HWSEL_HANDLE && sel.index < M) {
                expect(!got[sel.index], "fair wait does not repeat a ready handle");
                got[sel.index] = true;
                handle_wait_activate(list, (int)sel.index);
            }
            handle_wait_list_free(list);
        }
        for (int i = 0; i < M; i++) {
            delete_handle_wait(sw[i]);
            CloseHandle(stuck[i]);
        }
    }

    int populations[] = { 0, 1, 63, 64, 65, 200 };
    for (size_t pop = 0; pop < sizeof(populations) / sizeof(populations[0]); pop++) {
        int count = populations[pop];
        HANDLE *ev = count ? snewn(count, HANDLE) : NULL;
        HandleWait **hw = count ? snewn(count, HandleWait *) : NULL;
        for (int i = 0; i < count; i++) {
            ev[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
            hw[i] = add_handle_wait(ev[i], note, (void *)(intptr_t)i);
        }
        for (int gui = 0; gui < 2; gui++) {
            HandleWaitList *list = get_handle_wait_list();
            expect(list && list->nhandles == (size_t)count, "population size");
            DWORD cursor = 0;
            if (count == 0) {
                HandleWaitSelectResult sel = handle_wait_select(
                    list, 0, 0, gui != 0, &cursor);
                expect(sel.kind == HWSEL_TIMEOUT || sel.kind == HWSEL_MESSAGE,
                       "empty population does not invent a handle");
            } else {
                int target = count - 1;
                seen = -1;
                SetEvent(ev[target]);
                HandleWaitSelectResult sel = handle_wait_select(
                    list, (size_t)count, 1000, gui != 0, &cursor);
                expect(sel.kind == HWSEL_HANDLE, "population wait finds the last handle");
                if (sel.kind == HWSEL_HANDLE)
                    handle_wait_activate(list, (int)sel.index);
                expect(seen == target, "population callback is the last handle");
            }
            handle_wait_list_free(list);
        }
        for (int i = 0; i < count; i++) {
            delete_handle_wait(hw[i]);
            CloseHandle(ev[i]);
        }
        sfree(hw);
        sfree(ev);
    }

    if (failures) {
        fprintf(stderr, "%d handle-wait checks failed\n", failures);
        return 1;
    }
    return 0;
}
