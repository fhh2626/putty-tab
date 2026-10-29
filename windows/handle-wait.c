/*
 * handle-wait.c: collection of HANDLEs waited on by GUI and CLI loops.
 *
 * The snapshot is dynamically sized. A registration stays alive while
 * any snapshot still names it, but an inactive registration is never
 * delivered. Callers must release the snapshot after one activation
 * and must not wait again on that same snapshot.
 */

#include "putty.h"

struct HandleWait {
    HANDLE handle;
    handle_wait_callback_fn_t callback;
    void *callback_ctx;
    int index;
    bool active;
    int refcount;
};

struct HandleWaitListInner {
    HandleWait **hws;
    size_t nregistered;
    struct HandleWaitList hwl;
};

static int handlewait_cmp(void *av, void *bv)
{
    HandleWait *a = (HandleWait *)av, *b = (HandleWait *)bv;
    if (a->index < b->index)
        return -1;
    if (a->index > b->index)
        return +1;
    return 0;
}

static tree234 *handlewaits_tree_real;

static inline tree234 *ensure_handlewaits_tree_exists(void)
{
    if (!handlewaits_tree_real)
        handlewaits_tree_real = newtree234(handlewait_cmp);
    return handlewaits_tree_real;
}

static int allocate_index(void)
{
    tree234 *t = ensure_handlewaits_tree_exists();
    search234_state st[1];

    search234_start(st, t);
    while (st->element) {
        HandleWait *hw = (HandleWait *)st->element;
        if (st->index < hw->index)
            search234_step(st, -1);
        else {
            assert(st->index == hw->index);
            search234_step(st, +1);
        }
    }
    return st->index;
}

static void registration_drop(HandleWait *hw)
{
    if (!hw)
        return;
    assert(hw->refcount > 0);
    hw->refcount--;
    if (!hw->active && hw->refcount == 0)
        sfree(hw);
}

HandleWait *add_handle_wait(HANDLE h, handle_wait_callback_fn_t callback,
                            void *callback_ctx)
{
    HandleWait *hw = snew(HandleWait);
    hw->handle = h;
    hw->callback = callback;
    hw->callback_ctx = callback_ctx;
    hw->active = true;
    hw->refcount = 0;

    tree234 *t = ensure_handlewaits_tree_exists();
    hw->index = allocate_index();
    HandleWait *added = add234(t, hw);
    assert(added == hw);
    return hw;
}

void delete_handle_wait(HandleWait *hw)
{
    if (!hw)
        return;
    tree234 *t = ensure_handlewaits_tree_exists();
    HandleWait *deleted = del234(t, hw);
    assert(deleted == hw);
    hw->active = false;
    if (hw->refcount == 0)
        sfree(hw);
}

static HandleWaitList *snapshot_with_extra(size_t extra, bool legacy_floor)
{
    tree234 *t = ensure_handlewaits_tree_exists();
    size_t n = count234(t);
    size_t cap = n + extra;
    if (legacy_floor && cap < MAXIMUM_WAIT_OBJECTS)
        cap = MAXIMUM_WAIT_OBJECTS;

    struct HandleWaitListInner *hwli = snew(struct HandleWaitListInner);
    hwli->hws = cap ? snewn(cap, HandleWait *) : NULL;
    hwli->hwl.handles = cap ? snewn(cap, HANDLE) : NULL;
    hwli->hwl.capacity = cap;
    hwli->nregistered = n;
    if (cap) {
        memset(hwli->hws, 0, cap * sizeof(*hwli->hws));
        memset(hwli->hwl.handles, 0, cap * sizeof(HANDLE));
    }

    size_t i = 0;
    HandleWait *hw;
    for (int k = 0; (hw = index234(t, k)) != NULL; k++) {
        hw->refcount++;
        hwli->hws[i] = hw;
        hwli->hwl.handles[i] = hw->handle;
        i++;
    }
    hwli->hwl.nhandles = (int)n;
    return &hwli->hwl;
}

HandleWaitList *get_handle_wait_list(void)
{
    return snapshot_with_extra(0, true);
}

HandleWaitList *get_handle_wait_list_with_extra(size_t extra_capacity)
{
    return snapshot_with_extra(extra_capacity, false);
}

void handle_wait_activate(HandleWaitList *hwl, int index)
{
    struct HandleWaitListInner *hwli =
        container_of(hwl, struct HandleWaitListInner, hwl);
    if (index < 0 || (size_t)index >= hwli->nregistered)
        return;
    HandleWait *hw = hwli->hws[index];
    if (!hw || !hw->active)
        return;
    hw->callback(hw->callback_ctx);
}

void handle_wait_list_free(HandleWaitList *hwl)
{
    if (!hwl)
        return;
    struct HandleWaitListInner *hwli =
        container_of(hwl, struct HandleWaitListInner, hwl);
    for (size_t i = 0; i < hwli->nregistered; i++)
        registration_drop(hwli->hws[i]);
    sfree(hwli->hws);
    sfree(hwli->hwl.handles);
    sfree(hwli);
}

static DWORD slice_limit(bool gui_mode)
{
    return gui_mode ? (MAXIMUM_WAIT_OBJECTS - 1) : MAXIMUM_WAIT_OBJECTS;
}

static DWORD native_wait(bool gui_mode, DWORD count, HANDLE *handles,
                         DWORD timeout)
{
    if (gui_mode)
        return MsgWaitForMultipleObjectsEx(
            count, count ? handles : NULL, timeout, QS_ALLINPUT,
            MWMO_INPUTAVAILABLE);
    if (count == 0) {
        if (timeout == 0)
            return WAIT_TIMEOUT;
        Sleep(timeout);
        return WAIT_TIMEOUT;
    }
    return WaitForMultipleObjects(count, handles, FALSE, timeout);
}

static bool wait_rotated(bool gui_mode, HANDLE *handles, size_t total,
                         size_t origin, size_t count, DWORD timeout,
                         DWORD *cursor, HandleWaitSelectResult *out)
{
    HANDLE tmp[MAXIMUM_WAIT_OBJECTS];
    size_t map[MAXIMUM_WAIT_OBJECTS];
    size_t limit = slice_limit(gui_mode);
    size_t n = count;
    if (n > limit)
        n = limit;
    for (size_t i = 0; i < n; i++) {
        size_t idx = total ? (origin + i) % total : 0;
        tmp[i] = handles ? handles[idx] : NULL;
        map[i] = idx;
    }
    DWORD wr = native_wait(gui_mode, total ? (DWORD)n : 0,
                           total ? tmp : NULL, timeout);
    if (wr == WAIT_FAILED) {
        out->kind = HWSEL_FAILED;
        out->error = GetLastError();
        return true;
    }
    if (total && (unsigned)(wr - WAIT_OBJECT_0) < n) {
        size_t local = (size_t)(wr - WAIT_OBJECT_0);
        out->kind = HWSEL_HANDLE;
        out->index = (unsigned)map[local];
        out->error = 0;
        if (cursor)
            *cursor = (DWORD)(map[local] + 1);
        return true;
    }
    if (gui_mode && wr == WAIT_OBJECT_0 + (total ? n : 0)) {
        out->kind = HWSEL_MESSAGE;
        out->index = 0;
        out->error = 0;
        return true;
    }
    if (total && (unsigned)(wr - WAIT_ABANDONED_0) < n) {
        out->kind = HWSEL_FAILED;
        out->error = ERROR_INVALID_HANDLE;
        return true;
    }
    return false;
}

HandleWaitSelectResult handle_wait_select(
    HandleWaitList *hwl, size_t total_handles, DWORD timeout_ms,
    bool gui_mode, DWORD *cursor)
{
    HandleWaitSelectResult out;
    memset(&out, 0, sizeof(out));
    DWORD limit = slice_limit(gui_mode);
    DWORD start = GetTickCount();
    bool infinite = timeout_ms == INFINITE;
    HANDLE *handles = (hwl && hwl->handles) ? hwl->handles : NULL;
    size_t origin = 0;
    if (cursor && total_handles)
        origin = (size_t)(*cursor % total_handles);

    size_t windows = (total_handles + limit - 1) / limit;
    for (;;) {
        /* Probe every handle before treating a GUI message as the result.
         * A message-aware wait returns as soon as the first slice notices
         * input, which previously starved handles past index 63. */
        for (size_t s = 0; s < windows; s++) {
            size_t start_at = (origin + s * limit) % total_handles;
            if (wait_rotated(false, handles, total_handles, start_at,
                             min((size_t)limit, total_handles - s * limit),
                             0, cursor, &out))
                return out;
        }
        if (gui_mode) {
            DWORD wr = MsgWaitForMultipleObjectsEx(
                0, NULL, 0, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (wr == WAIT_OBJECT_0) {
                out.kind = HWSEL_MESSAGE;
                return out;
            }
        }
        DWORD elapsed = GetTickCount() - start;
        if (!infinite && elapsed >= timeout_ms) {
            out.kind = HWSEL_TIMEOUT;
            return out;
        }
        DWORD left = infinite ? 10 : (timeout_ms - elapsed);
        if (left > 10)
            left = 10;
        if (total_handles <= limit)
            left = infinite ? INFINITE : timeout_ms - elapsed;
        if (wait_rotated(gui_mode, handles, total_handles, origin,
                         min((size_t)limit, total_handles), left, cursor, &out)) {
            if (out.kind == HWSEL_MESSAGE) {
                for (size_t s = 0; s < windows; s++) {
                    size_t start_at = (origin + s * limit) % total_handles;
                    HandleWaitSelectResult probe;
                    memset(&probe, 0, sizeof(probe));
                    if (wait_rotated(false, handles, total_handles, start_at,
                                     min((size_t)limit, total_handles - s * limit),
                                     0, cursor, &probe)) {
                        out = probe;
                        return out;
                    }
                }
            }
            return out;
        }
        if (total_handles)
            origin = (origin + limit) % total_handles;
    }
}
