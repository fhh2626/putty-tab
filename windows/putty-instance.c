#include <stdio.h>
#include <string.h>

#include "putty.h"
#include "security-api.h"
#include "putty-instance.h"
#include "putty-admission.h"

DECL_WINDOWS_FUNCTION(static, BOOL, GetNamedPipeClientProcessId,
                      (HANDLE, PULONG));
DECL_WINDOWS_FUNCTION(static, BOOL, GetNamedPipeServerProcessId,
                      (HANDLE, PULONG));
DECLSPEC_IMPORT BOOL WINAPI ConvertSidToStringSidW(PSID Sid, LPWSTR *StringSid);

static HANDLE instance_mutex = NULL;
static HANDLE shutdown_event = NULL;
static HANDLE broker_thread = NULL;
static HANDLE broker_ready_event = NULL;
static HANDLE broker_go_event = NULL;
static DWORD broker_start_error;
static char *broker_start_message;
static HWND notify_hwnd = NULL;
static CRITICAL_SECTION queue_lock;
static WinAdmitBudget *admit_budget;
static bool queue_ready = false;
struct HeldLaunch {
    WinLaunchRequest *req;
};
static struct HeldLaunch queue[WIN_LAUNCH_MAX_QUEUE];
static size_t queue_count = 0;
static char *pipe_name = NULL;
static char *mutex_name_holder = NULL;
static DWORD our_session = 0;
static DWORD our_il = 0;
static PSID our_sid = NULL;

#define WM_PUTTY_LAUNCH (WM_APP + 70)
#ifdef PUTTY_INSTANCE_TEST
/* Final transport fault seam, absent from production binaries. */
static LONG test_drop_next_ack;
void win_instance_test_drop_next_ack(void)
{
    InterlockedExchange(&test_drop_next_ack, 1);
}
#endif

static bool load_pipe_ids(void)
{
    static bool tried = false, ok = false;
    if (!tried) {
        tried = true;
        HMODULE k = load_system32_dll("kernel32.dll");
        HMODULE a = load_system32_dll("advapi32.dll");
        ok = k && a &&
            GET_WINDOWS_FUNCTION(k, GetNamedPipeClientProcessId) &&
            GET_WINDOWS_FUNCTION(k, GetNamedPipeServerProcessId) &&
            got_advapi();
    }
    return ok;
}

static bool sid_equal(PSID a, PSID b)
{
    return a && b && EqualSid(a, b);
}

static DWORD token_il_rid(HANDLE token)
{
    DWORD len = 0;
    if (p_GetTokenInformation(token, TokenIntegrityLevel, NULL, 0, &len) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return 0;
    TOKEN_MANDATORY_LABEL *tml =
        (TOKEN_MANDATORY_LABEL *)LocalAlloc(LPTR, len);
    DWORD rid = 0;
    if (tml && p_GetTokenInformation(token, TokenIntegrityLevel, tml, len, &len)) {
        PSID sid = tml->Label.Sid;
        PUCHAR count = GetSidSubAuthorityCount(sid);
        if (count && *count > 0)
            rid = *GetSidSubAuthority(sid, *count - 1);
    }
    if (tml)
        LocalFree(tml);
    return rid;
}

static bool token_matches(HANDLE token)
{
    DWORD len = 0;
    if (!p_GetTokenInformation(token, TokenUser, NULL, 0, &len) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return false;
    TOKEN_USER *user = (TOKEN_USER *)LocalAlloc(LPTR, len);
    bool user_ok = user &&
        p_GetTokenInformation(token, TokenUser, user, len, &len) &&
        sid_equal(user->User.Sid, our_sid);
    if (user)
        LocalFree(user);
    if (!user_ok)
        return false;
    DWORD session = 0;
    DWORD slen = sizeof(session);
    if (!p_GetTokenInformation(token, TokenSessionId, &session, slen, &slen))
        return false;
    if (session != our_session)
        return false;
    return token_il_rid(token) == our_il && our_il != 0;
}

static bool process_token_matches(DWORD pid)
{
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
        proc = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!proc)
        return false;
    HANDLE token = NULL;
    bool ok = p_OpenProcessToken(proc, TOKEN_QUERY, &token) &&
        token_matches(token);
    if (token)
        CloseHandle(token);
    CloseHandle(proc);
    return ok;
}

static bool init_identity(char **err)
{
    if (!load_pipe_ids()) {
        *err = dupstr("PuTTY single-instance security APIs are unavailable");
        return false;
    }
    HANDLE token = NULL;
    if (!p_OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        *err = dupprintf("unable to open process token: %s",
                         win_strerror(GetLastError()));
        return false;
    }
    DWORD len = 0;
    p_GetTokenInformation(token, TokenUser, NULL, 0, &len);
    TOKEN_USER *user = (TOKEN_USER *)LocalAlloc(LPTR, len);
    if (!user || !p_GetTokenInformation(token, TokenUser, user, len, &len)) {
        if (user) LocalFree(user);
        CloseHandle(token);
        *err = dupstr("unable to read the user SID");
        return false;
    }
    DWORD sidlen = GetLengthSid(user->User.Sid);
    our_sid = smalloc(sidlen);
    CopySid(sidlen, our_sid, user->User.Sid);
    LocalFree(user);
    DWORD slen = sizeof(our_session);
    if (!p_GetTokenInformation(token, TokenSessionId, &our_session, slen, &slen)) {
        CloseHandle(token);
        *err = dupstr("unable to read the Windows session id");
        return false;
    }
    our_il = token_il_rid(token);
    CloseHandle(token);
    if (!our_il) {
        *err = dupstr("unable to read the process integrity level");
        return false;
    }
    LPWSTR sidstr = NULL;
    if (!ConvertSidToStringSidW(our_sid, &sidstr) || !sidstr) {
        *err = dupstr("unable to format the user SID");
        return false;
    }
    char *sid_utf8 = dup_wc_to_mb(CP_UTF8, sidstr, "?");
    pipe_name = dupprintf("\\\\.\\pipe\\PuTTYTab.Instance.%s.%lu.%lu",
                          sid_utf8 ? sid_utf8 : "unknown",
                          (unsigned long)our_session,
                          (unsigned long)our_il);
    sfree(sid_utf8);
    LocalFree(sidstr);
    return true;
}

static char *mutex_name(void)
{
    /* pipe_name begins with \\.\pipe\ ; mutex uses the same suffix. */
    const char *suffix = pipe_name + 9; /* skip \\.\pipe\ */
    return dupprintf("Local\\%s", suffix);
}

static void wake_ui(void)
{
    EnterCriticalSection(&queue_lock);
    if (notify_hwnd)
        PostMessage(notify_hwnd, WM_PUTTY_LAUNCH, 0, 0);
    LeaveCriticalSection(&queue_lock);
}

static int enqueue_request(WinLaunchRequest *req)
{
    char *charge_err = NULL;
    size_t charge = win_launch_request_charge(req, &charge_err);
    sfree(charge_err);
    if (charge == 0)
        return 2;
    if (!req->ticket) {
        WinAdmitTicket *ticket = NULL;
        int admitted = win_admit_try_reserve_id(
            admit_budget, charge, req->request_id, &ticket);
        if (admitted == 1 && !ticket) {
            win_launch_request_free(req);
            return 1; /* active or recently completed; do not queue again */
        }
        if (admitted != 1)
            return admitted == 5 ? 5 : 4;
        req->ticket = ticket;
    }
    /* A count ticket reserves a fixed queue slot. Publishing cannot fail and
     * no budget lock is ever acquired while holding queue_lock. */
    win_admit_ticket_publish(req->ticket);
    EnterCriticalSection(&queue_lock);
    assert(queue_count < WIN_LAUNCH_MAX_QUEUE);
    queue[queue_count].req = req;
    queue_count++;
    LeaveCriticalSection(&queue_lock);
    wake_ui();
    return 1;
}

WinLaunchAck win_instance_admit_local(WinLaunchRequest *req)
{
    if (!queue_ready) return WIN_LAUNCH_ACK_STOPPING;
    return (WinLaunchAck)enqueue_request(req);
}

void win_instance_drain(void (*fn)(WinLaunchRequest *req, void *ctx), void *ctx)
{
    if (!queue_ready)
        return;
    for (;;) {
        WinLaunchRequest *req = NULL;
        EnterCriticalSection(&queue_lock);
        if (queue_count > 0) {
            req = queue[0].req;
            memmove(queue, queue + 1, (queue_count - 1) * sizeof(*queue));
            queue_count--;
        }
        LeaveCriticalSection(&queue_lock);
        if (!req)
            break;
        fn(req, ctx);
    }
}

static bool ov_transfer(HANDLE pipe, bool writing, void *data, DWORD len,
                         HANDLE stop, DWORD deadline)
{
    char *p = (char *)data;
    DWORD done = 0;
    while (done < len) {
        DWORD now = GetTickCount();
        if ((LONG)(deadline - now) <= 0)
            return false;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!ov.hEvent)
            return false;
        DWORD n = 0;
        BOOL ok = writing
            ? WriteFile(pipe, p + done, len - done, &n, &ov)
            : ReadFile(pipe, p + done, len - done, &n, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            HANDLE waits[2] = { ov.hEvent, stop };
            DWORD wait = WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE,
                                                deadline - now);
            if (wait != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                GetOverlappedResult(pipe, &ov, &n, TRUE);
                CloseHandle(ov.hEvent);
                return false;
            }
            if (!GetOverlappedResult(pipe, &ov, &n, FALSE)) {
                CloseHandle(ov.hEvent);
                return false;
            }
        } else if (!ok) {
            CloseHandle(ov.hEvent);
            return false;
        }
        CloseHandle(ov.hEvent);
        if (n == 0)
            return false;
        done += n;
    }
    return true;
}

/* Disconnecting a pipe throws away whatever the client has not read yet, so
 * after answering, wait for the client to close its end. Anything more it
 * sends is ignored. */
static void reply_code_ov(HANDLE pipe, unsigned char code, DWORD deadline)
{
    char ignored[4096];
    if (!ov_transfer(pipe, true, &code, 1, NULL, deadline))
        return;
    while (ov_transfer(pipe, false, ignored, sizeof(ignored), shutdown_event, deadline));
    if (WaitForSingleObject(shutdown_event, 0) == WAIT_OBJECT_0) {
        /* Still allow a moment for the answer to be read. */
        deadline = GetTickCount() + 500;
        while (ov_transfer(pipe, false, ignored, sizeof(ignored), NULL, deadline));
    }
}

static void serve_one(HANDLE pipe)
{
    DWORD deadline = GetTickCount() + 10000;
    ULONG pid = 0;
    if (!p_GetNamedPipeClientProcessId(pipe, &pid) ||
        !process_token_matches(pid)) {
        reply_code_ov(pipe, 2, deadline);
        return;
    }
    unsigned char lenbuf[4];
    if (!ov_transfer(pipe, false, lenbuf, 4, shutdown_event, deadline))
        return;
    unsigned total = ((unsigned)lenbuf[0] << 24) | ((unsigned)lenbuf[1] << 16) |
        ((unsigned)lenbuf[2] << 8) | (unsigned)lenbuf[3];
    if (total < 8 || total > WIN_LAUNCH_MAX_BYTES) {
        reply_code_ov(pipe, 2, deadline);
        return;
    }
    char *body = snewn(total, char);
    if (!ov_transfer(pipe, false, body, total, shutdown_event, deadline)) {
        smemclr(body, total);
        sfree(body);
        return;
    }
    const char *why = NULL;
    WinLaunchRequest *req = win_launch_request_decode(body, total, &why);
    smemclr(body, total);
    sfree(body);
    unsigned char code = 2;
    if (!req)
        code = (why && strstr(why, "incompatible")) ? 3 : 2;
    else if (WaitForSingleObject(shutdown_event, 0) == WAIT_OBJECT_0) {
        win_launch_request_free(req);
        code = 5;
    } else {
        int queued = enqueue_request(req);
        if (queued != 1)
            win_launch_request_free(req);
        code = (unsigned char)queued;
    }
#ifdef PUTTY_INSTANCE_TEST
    if (code == WIN_LAUNCH_ACK_ACCEPTED && InterlockedExchange(&test_drop_next_ack, 0))
        return;
#endif
    reply_code_ov(pipe, code, deadline);
}

static DWORD WINAPI broker_main(void *param)
{
    (void)param;
    PSECURITY_DESCRIPTOR psd = NULL;
    PACL acl = NULL;
    char *sderr = NULL;
    if (!make_private_security_descriptor(
            GENERIC_READ | GENERIC_WRITE, &psd, &acl, &sderr)) {
        broker_start_message = sderr;
        broker_start_error = GetLastError();
        if (!broker_start_error) broker_start_error = ERROR_ACCESS_DENIED;
        SetEvent(broker_ready_event);
        return 1;
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = psd;
    sa.bInheritHandle = FALSE;
    HANDLE pipe = CreateNamedPipeA(
        pipe_name,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, &sa);
    LocalFree(psd);
    LocalFree(acl);
    if (pipe == INVALID_HANDLE_VALUE) {
        broker_start_error = GetLastError();
        SetEvent(broker_ready_event);
        return 1;
    }
    HANDLE connect_event = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!connect_event) {
        broker_start_error = GetLastError();
        SetEvent(broker_ready_event);
        CloseHandle(pipe);
        return 1;
    }
    SetEvent(broker_ready_event);
    HANDLE start_waits[2] = { broker_go_event, shutdown_event };
    if (WaitForMultipleObjects(2, start_waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
        CloseHandle(connect_event);
        CloseHandle(pipe);
        return 0;
    }
    while (WaitForSingleObject(shutdown_event, 0) != WAIT_OBJECT_0) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ResetEvent(connect_event);
        ov.hEvent = connect_event;
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        DWORD cerr = GetLastError();
        if (!connected && cerr == ERROR_IO_PENDING) {
            HANDLE waits[2] = { ov.hEvent, shutdown_event };
            DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (w != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                DWORD unused = 0;
                GetOverlappedResult(pipe, &ov, &unused, TRUE);
                break;
            }
        } else if (!connected && cerr != ERROR_PIPE_CONNECTED) {
            Sleep(200);
            continue;
        }
        serve_one(pipe);
        DisconnectNamedPipe(pipe);
    }
    CloseHandle(connect_event);
    CloseHandle(pipe);
    return 0;
}

static bool send_request(HANDLE pipe, const WinLaunchRequest *req, char **err)
{
    strbuf *body = strbuf_new_nm();
    char *encode_err = NULL;
    if (!win_launch_request_encode(req, body, &encode_err)) {
        sfree(encode_err);
        strbuf_free(body);
        *err = dupstr("unable to encode the launch request");
        return false;
    }
    if (body->len > WIN_LAUNCH_MAX_BYTES) {
        strbuf_free(body);
        *err = dupstr("launch request is too large");
        return false;
    }
    unsigned total = (unsigned)body->len;
    unsigned char lenbuf[4] = {
        (unsigned char)(total >> 24), (unsigned char)(total >> 16),
        (unsigned char)(total >> 8), (unsigned char)total
    };
    DWORD deadline = GetTickCount() + 10000;
    bool ok = ov_transfer(pipe, true, lenbuf, 4, NULL, deadline) &&
        ov_transfer(pipe, true, body->u, total, NULL, deadline);
    smemclr(body->u, body->len);
    strbuf_free(body);
    if (!ok) {
        *err = dupstr("the existing PuTTY instance stopped reading the request");
        return false;
    }
    unsigned char code = 0;
    if (!ov_transfer(pipe, false, &code, 1, NULL, deadline)) {
        *err = dupstr("the existing PuTTY instance did not acknowledge the request");
        return false;
    }
    if (code == 1)
        return true;
    if (code == 4)
        *err = dupstr("the existing PuTTY instance is busy");
    else if (code == 3)
        *err = dupstr("the existing PuTTY instance uses an incompatible launch protocol");
    else if (code == 5)
        *err = dupstr("the existing PuTTY instance is shutting down");
    else
        *err = dupstr("the existing PuTTY instance rejected the request");
    return false;
}

/* 1 accepted, 0 nothing was submitted, -1 unknown after submit, -2 rejected. */
static int forward_to_primary(WinLaunchRequest *req, char **err)
{
    DWORD start = GetTickCount();
    for (;;) {
        if (!WaitNamedPipeA(pipe_name, 200)) {
            if (GetTickCount() - start > 10000) {
                *err = dupstr("the existing PuTTY instance is not responding");
                return 0;
            }
            continue;
        }
        HANDLE pipe = CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE,
                                  0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            if (GetTickCount() - start > 10000) {
                *err = dupstr("unable to connect to the existing PuTTY instance");
                return 0;
            }
            Sleep(50);
            continue;
        }
        ULONG pid = 0;
        if (!p_GetNamedPipeServerProcessId(pipe, &pid) ||
            !process_token_matches(pid)) {
            CloseHandle(pipe);
            *err = dupstr("the existing PuTTY pipe failed authentication");
            return -2;
        }
        AllowSetForegroundWindow(pid);
        bool ok = send_request(pipe, req, err);
        CloseHandle(pipe);
        if (ok)
            return 1;
        if (err && *err && strstr(*err, "did not acknowledge"))
            return -1;
        if (err && *err && strstr(*err, "stopped reading"))
            return -1;
        return -2;
    }
}

WinInstanceStatus win_instance_claim_with_options(
    WinLaunchRequest *req, const WinInstanceOptions *options, char **err)
{
    *err = NULL;
    const char *ns = options ? options->isolated_namespace : NULL;
    if (options) {
        if (!ns || !*ns || strlen(ns) > 120) {
            *err = dupstr("Invalid isolated instance namespace");
            return WIN_INSTANCE_FAILED;
        }
        for (const char *p = ns; *p; p++) {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '-')) {
                *err = dupstr("Invalid isolated instance namespace");
                return WIN_INSTANCE_FAILED;
            }
        }
    }
    if (!init_identity(err))
        return WIN_INSTANCE_FAILED;
    /* Explicit namespace only. Never fall back to the normal user broker. */
    if (ns) {
        char *isolated = dupprintf("%s.Test.%s", pipe_name, ns);
        sfree(pipe_name);
        pipe_name = isolated;
    }
    mutex_name_holder = mutex_name();
    PSECURITY_DESCRIPTOR psd = NULL;
    PACL acl = NULL;
    char *sderr = NULL;
    if (!make_private_security_descriptor(MUTEX_ALL_ACCESS, &psd, &acl, &sderr)) {
        *err = sderr ? sderr : dupstr("unable to create the instance ACL");
        return WIN_INSTANCE_FAILED;
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = psd;
    sa.bInheritHandle = FALSE;
    instance_mutex = CreateMutexA(&sa, FALSE, mutex_name_holder);
    LocalFree(psd);
    LocalFree(acl);
    if (!instance_mutex) {
        *err = dupprintf("unable to create the instance mutex: %s",
                         win_strerror(GetLastError()));
        return WIN_INSTANCE_FAILED;
    }
    DWORD wait = WaitForSingleObject(instance_mutex, 0);
    if (wait == WAIT_TIMEOUT) {
        int forwarded = forward_to_primary(req, err);
        if (forwarded == 1) {
            CloseHandle(instance_mutex);
            instance_mutex = NULL;
            win_launch_request_free(req);
            return WIN_INSTANCE_FORWARDED;
        }
        if (forwarded != 0) {
            CloseHandle(instance_mutex);
            instance_mutex = NULL;
            if (forwarded == -1 && err && !*err)
                *err = dupstr("PuTTY could not tell whether the existing instance accepted the request");
            return WIN_INSTANCE_FAILED;
        }
        wait = WaitForSingleObject(instance_mutex, 0);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            CloseHandle(instance_mutex);
            instance_mutex = NULL;
            return WIN_INSTANCE_FAILED;
        }
    }
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        *err = dupstr("unable to lock the PuTTY instance mutex");
        CloseHandle(instance_mutex);
        instance_mutex = NULL;
        return WIN_INSTANCE_FAILED;
    }
    InitializeCriticalSection(&queue_lock);
    queue_ready = true;
    if (!admit_budget)
        admit_budget = win_admit_budget_new(WIN_LAUNCH_MAX_QUEUE,
                                            WIN_LAUNCH_MAX_QUEUE_BYTES);
    if (req && !req->ticket) {
        char *charge_err = NULL;
        size_t charge = win_launch_request_charge(req, &charge_err);
        sfree(charge_err);
        if (charge == 0) {
            *err = dupstr("unable to budget the initial launch request");
            win_instance_shutdown();
            return WIN_INSTANCE_FAILED;
        }
        WinAdmitTicket *ticket = NULL;
        int admitted = win_admit_try_reserve_id(
            admit_budget, charge, req->request_id, &ticket);
        if (admitted != 1 || !ticket) {
            *err = dupstr("unable to admit the initial launch request");
            win_instance_shutdown();
            return WIN_INSTANCE_FAILED;
        }
        req->ticket = ticket;
    }
    DWORD startup_error = ERROR_SUCCESS;
    shutdown_event = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!shutdown_event) startup_error = GetLastError();
    if (!startup_error) {
        broker_ready_event = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!broker_ready_event) startup_error = GetLastError();
    }
    if (!startup_error) {
        broker_go_event = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!broker_go_event) startup_error = GetLastError();
    }
    if (!startup_error) {
        broker_thread = CreateThread(NULL, 0, broker_main, NULL, 0, NULL);
        if (!broker_thread) startup_error = GetLastError();
    }
    char *startup_reason = NULL;
    if (broker_thread) {
        DWORD ready = WaitForSingleObject(broker_ready_event, 2000);
        if (ready == WAIT_OBJECT_0 && broker_start_message)
            startup_reason = dupstr(broker_start_message);
        startup_error = ready == WAIT_OBJECT_0 ? broker_start_error :
            ready == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
    }
    if (!broker_thread || startup_error) {
        *err = dupprintf("unable to start the PuTTY instance broker: %s",
                         startup_reason ? startup_reason : win_strerror(startup_error));
        sfree(startup_reason);
        if (req && req->ticket) {
            win_admit_ticket_release(req->ticket);
            req->ticket = NULL;
        }
        win_instance_shutdown();
        return WIN_INSTANCE_FAILED;
    }
    sfree(startup_reason);
    /* The worker cannot process followers until the primary is published in
     * exactly the same queue, ahead of every follower. PRIMARY consumes req. */
    int queued = enqueue_request(req);
    assert(queued == WIN_LAUNCH_ACK_ACCEPTED);
    (void)queued;
    SetEvent(broker_go_event);
    return WIN_INSTANCE_PRIMARY;
}

WinInstanceStatus win_instance_claim(WinLaunchRequest *req, char **err)
{
    return win_instance_claim_with_options(req, NULL, err);
}

#ifdef PUTTY_INSTANCE_TEST
const char *win_instance_test_pipe_name(void) { return pipe_name; }
#endif

void win_instance_set_hwnd(HWND hwnd)
{
    if (!queue_ready) return;
    EnterCriticalSection(&queue_lock);
    notify_hwnd = hwnd;
    LeaveCriticalSection(&queue_lock);
    wake_ui();
}

void win_instance_shutdown(void)
{
    win_admit_budget_stop(admit_budget);
    if (queue_ready) {
        EnterCriticalSection(&queue_lock);
        notify_hwnd = NULL;
        LeaveCriticalSection(&queue_lock);
    }
    if (shutdown_event)
        SetEvent(shutdown_event);
    bool broker_stopped = true;
    if (broker_thread) {
        DWORD joined = WaitForSingleObject(broker_thread, 2000);
        broker_stopped = joined == WAIT_OBJECT_0;
        if (broker_stopped) {
            CloseHandle(broker_thread);
            broker_thread = NULL;
        }
    }
    if (!broker_stopped)
        return;
    if (queue_ready) {
        WinLaunchRequest *detached[WIN_LAUNCH_MAX_QUEUE];
        EnterCriticalSection(&queue_lock);
        size_t count = queue_count;
        for (size_t i = 0; i < count; i++)
            detached[i] = queue[i].req;
        queue_count = 0;
        LeaveCriticalSection(&queue_lock);
        for (size_t i = 0; i < count; i++)
            win_launch_request_free(detached[i]);
        DeleteCriticalSection(&queue_lock);
        queue_ready = false;
    }
    win_admit_budget_owner_release(admit_budget);
    admit_budget = NULL;
    if (broker_ready_event) {
        CloseHandle(broker_ready_event);
        broker_ready_event = NULL;
    }
    if (broker_go_event) {
        CloseHandle(broker_go_event);
        broker_go_event = NULL;
    }
    if (instance_mutex) {
        ReleaseMutex(instance_mutex);
        CloseHandle(instance_mutex);
        instance_mutex = NULL;
    }
    if (shutdown_event) {
        CloseHandle(shutdown_event);
        shutdown_event = NULL;
    }
    sfree(our_sid);
    our_sid = NULL;
    sfree(pipe_name);
    pipe_name = NULL;
    sfree(mutex_name_holder);
    mutex_name_holder = NULL;
    broker_start_error = 0;
    sfree(broker_start_message);
    broker_start_message = NULL;
}
