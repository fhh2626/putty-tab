/* Actual sequential authenticated pipe broker in an explicit random namespace.
 * No production mutex/pipe name, user session, or network endpoint is touched. */
#include <stdio.h>
#include <string.h>
#include "putty.h"
#include "putty-instance.h"
#include "putty-admission.h"

static int failures, consumed;
static DWORD ack_read_delay;
#define CHECK(x, what) do { if (!(x)) { fprintf(stderr, "FAIL broker: %s\n", what); failures++; } } while (0)
static WinInstanceStatus isolated_claim(WinLaunchRequest *req, const char *ns, char **err)
{
    WinInstanceOptions options = { ns };
    return win_instance_claim_with_options(req, &options, err);
}
static WinLaunchRequest *new_request(unsigned id)
{
    WinLaunchRequest *req = win_launch_request_new(WIN_LAUNCH_SHOW_NEW_CONFIG);
    memset(req->request_id, 0, 16);
    req->request_id[0] = (uint8_t)id;
    req->request_id[1] = (uint8_t)(id >> 8);
    return req;
}
static void consume(WinLaunchRequest *req, void *ctx)
{
    (void)ctx;
    consumed++;
    win_launch_request_free(req);
}
static void hold(WinLaunchRequest *req, void *ctx)
{
    *(WinLaunchRequest **)ctx = req;
}
static unsigned raw_send(const char *name, const void *data, size_t len,
                         bool partial, bool discard_ack)
{
    CHECK(WaitNamedPipeA(name, 5000), "wait for own broker");
    HANDLE pipe = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                              OPEN_EXISTING, 0, NULL);
    if (pipe == INVALID_HANDLE_VALUE) { CHECK(false, "open own pipe"); return 0; }
    unsigned char header[4] = { (unsigned char)(len >> 24),
        (unsigned char)(len >> 16), (unsigned char)(len >> 8), (unsigned char)len };
    DWORD written = 0, got = 0;
    CHECK(WriteFile(pipe, header, 4, &written, NULL) && written == 4, "write packet framing");
    DWORD bodylen = partial ? (DWORD)(len / 2) : (DWORD)len;
    CHECK(WriteFile(pipe, data, bodylen, &written, NULL) && written == bodylen,
          "write actual packet bytes");
    unsigned char ack = 0;
    if (!partial && !discard_ack) {
        Sleep(ack_read_delay);
        CHECK(ReadFile(pipe, &ack, 1, &got, NULL) && got == 1, "read broker acknowledgement");
    }
    CloseHandle(pipe);
    return ack;
}
static strbuf *encode(unsigned id)
{
    WinLaunchRequest *req = new_request(id);
    strbuf *wire = strbuf_new();
    char *err = NULL;
    CHECK(win_launch_request_encode(req, wire, &err), "encode real launch request");
    sfree(err);
    win_launch_request_free(req);
    return wire;
}
static int follower(const char *ns, bool unknown, bool retry)
{
    WinLaunchRequest *req = new_request(unknown || retry ? 703 : 700);
    char *err = NULL;
    WinInstanceStatus status = isolated_claim(req, ns, &err);
    if (unknown) {
        bool correct = status == WIN_INSTANCE_FAILED && err &&
            strstr(err, "did not acknowledge") && !req->ticket;
        if (status == WIN_INSTANCE_FAILED) win_launch_request_free(req);
        win_instance_shutdown();
        sfree(err);
        return correct ? 0 : 1;
    }
    if (status != WIN_INSTANCE_FORWARDED) {
        fprintf(stderr, "follower failed: %s\n", err ? err : "became primary");
        if (status == WIN_INSTANCE_FAILED) win_launch_request_free(req);
        win_instance_shutdown();
        sfree(err);
        return 1;
    }
    return 0;
}
static void run_follower(const char *ns, const wchar_t *mode)
{
    wchar_t executable[32768];
    CHECK(GetModuleFileNameW(NULL, executable, lenof(executable)) != 0, "get test executable");
    wchar_t *wns = dup_mb_to_wc(CP_UTF8, ns);
    wchar_t command[33000];
    _snwprintf(command, lenof(command), L"\"%s\" %s %s", executable, mode, wns);
    sfree(wns);
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    memset(&startup, 0, sizeof(startup));
    memset(&process, 0, sizeof(process));
    startup.cb = sizeof(startup);
    BOOL started = CreateProcessW(executable, command, NULL, NULL, FALSE, 0,
                                  NULL, NULL, &startup, &process);
    CHECK(started, "start isolated follower subprocess");
    if (!started) return;
    DWORD joined = WaitForSingleObject(process.hProcess, 15000), code = 1;
    CHECK(joined == WAIT_OBJECT_0, "bounded follower completion");
    GetExitCodeProcess(process.hProcess, &code);
    CHECK(code == 0, "actual follower accepted");
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}
int test_win_instance_main(int argc, char **argv)
{
    if (argc == 3) return follower(argv[2], !strcmp(argv[1], "--broker-unknown"),
                                    !strcmp(argv[1], "--broker-retry"));
    char ns[120];
    uint8_t nonce[8];
    CHECK(win_read_random(nonce, sizeof(nonce)), "random isolated namespace");
    snprintf(ns, sizeof(ns), "Foundation-%lu-%02x%02x%02x%02x%02x%02x%02x%02x",
             (unsigned long)GetCurrentProcessId(), nonce[0], nonce[1], nonce[2], nonce[3],
             nonce[4], nonce[5], nonce[6], nonce[7]);
    WinLaunchRequest *initial = new_request(600);
    char *err = NULL;
    WinInstanceOptions invalid_options = { "" };
    CHECK(win_instance_claim_with_options(initial, &invalid_options, &err) == WIN_INSTANCE_FAILED &&
          err && !initial->ticket, "empty isolation namespace fails instead of using user namespace");
    sfree(err); err = NULL;
    invalid_options.isolated_namespace = "bad\\namespace";
    CHECK(win_instance_claim_with_options(initial, &invalid_options, &err) == WIN_INSTANCE_FAILED &&
          err && !initial->ticket, "malformed namespace fails without normal broker fallback");
    sfree(err); err = NULL;
    CHECK(isolated_claim(initial, ns, &err) == WIN_INSTANCE_PRIMARY,
          "ready handshake yields PRIMARY");
    if (err) { fprintf(stderr, "%s\n", err); sfree(err); return 1; }
    char *name = dupstr(win_instance_test_pipe_name());
    run_follower(ns, L"--broker-forward");
    run_follower(ns, L"--broker-forward");
    win_instance_drain(consume, NULL);
    CHECK(consumed == 2, "initial and follower share queue; active duplicate accepted once");
    run_follower(ns, L"--broker-forward");
    win_instance_drain(consume, NULL);
    CHECK(consumed == 2, "completed duplicate does not replay");
    strbuf *wire = encode(701);
    wire->u[0] ^= 0xff;
    /* A client that is slow to read must still get its answer. */
    ack_read_delay = 200;
    CHECK(raw_send(name, wire->u, wire->len, false, false) == WIN_LAUNCH_ACK_INVALID,
          "answer waits for a slow reader");
    ack_read_delay = 0;
    CHECK(raw_send(name, wire->u, wire->len, false, false) == WIN_LAUNCH_ACK_INVALID,
          "invalid packet rejected");
    wire->u[0] ^= 0xff;
    wire->u[11] = WIN_LAUNCH_VERSION + 1;
    CHECK(raw_send(name, wire->u, wire->len, false, false) == WIN_LAUNCH_ACK_INCOMPATIBLE,
          "incompatible protocol rejected");
    wire->u[11] = WIN_LAUNCH_VERSION;
    raw_send(name, wire->u, wire->len, true, true);
    CHECK(raw_send(name, wire->u, wire->len, false, false) == WIN_LAUNCH_ACK_ACCEPTED,
          "partial disconnected packet not accepted; next full packet accepted");
    win_instance_drain(consume, NULL);
    CHECK(consumed == 3, "partial I/O cannot publish a partial request");
    strbuf_free(wire);
    wire = encode(702);
    raw_send(name, wire->u, wire->len, false, true);
    CHECK(raw_send(name, wire->u, wire->len, false, false) == WIN_LAUNCH_ACK_ACCEPTED,
          "lost acknowledgement remains deduplicated");
    win_instance_drain(consume, NULL);
    CHECK(consumed == 4, "lost acknowledgement never causes duplicate execution");
    strbuf_free(wire);
    win_instance_test_drop_next_ack();
    run_follower(ns, L"--broker-unknown");
    run_follower(ns, L"--broker-retry");
    win_instance_drain(consume, NULL);
    CHECK(consumed == 5, "actual UNKNOWN status never falls back to local execution or replay");
    for (unsigned i = 1; i <= 64; i++) {
        wire = encode(800 + i);
        CHECK(raw_send(name, wire->u, wire->len, false, false) == WIN_LAUNCH_ACK_ACCEPTED,
              "fixed reserved queue slot accepts request");
        strbuf_free(wire);
    }
    wire = encode(900);
    CHECK(raw_send(name, wire->u, wire->len, false, false) == WIN_LAUNCH_ACK_BUSY,
          "65th retained request is BUSY");
    strbuf_free(wire);
    win_instance_drain(consume, NULL);
    CHECK(consumed == 69, "exactly 64 accepted queue entries consumed");
    WinLaunchRequest *survivor = NULL;
    WinLaunchRequest *local = new_request(1000);
    CHECK(win_instance_admit_local(local) == WIN_LAUNCH_ACK_ACCEPTED,
          "menu-style local request uses broker budget and queue");
    win_instance_drain(hold, &survivor);
    CHECK(WaitNamedPipeA(name, 5000), "wait before slow client");
    HANDLE slow = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                              OPEN_EXISTING, 0, NULL);
    CHECK(slow != INVALID_HANDLE_VALUE, "connect intentionally slow client");
    if (slow != INVALID_HANDLE_VALUE) {
        unsigned char prefix[] = { 0, 0, 1, 0, 0x50 };
        DWORD written;
        CHECK(WriteFile(slow, prefix, sizeof(prefix), &written, NULL), "partial slow writer");
        Sleep(20);
    }
    ULONGLONG stopping = GetTickCount64();
    win_instance_shutdown();
    CHECK(GetTickCount64() - stopping < 2500, "shutdown bounded during slow partial read");
    if (slow != INVALID_HANDLE_VALUE) CloseHandle(slow);
    CHECK(survivor && win_admit_ticket_bytes(survivor->ticket) > 0,
          "ticket keeps budget state alive after owner shutdown");
    win_launch_request_free(survivor);

    HANDLE occupied = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
    CHECK(occupied != INVALID_HANDLE_VALUE, "occupy isolated first-instance pipe");
    WinLaunchRequest *failed = new_request(1001);
    err = NULL;
    CHECK(isolated_claim(failed, ns, &err) == WIN_INSTANCE_FAILED,
          "actual broker pipe startup error propagates FAILED");
    CHECK(err && !failed->ticket, "startup failure leaves caller request without provisional ticket");
    sfree(err);
    win_launch_request_free(failed);
    if (occupied != INVALID_HANDLE_VALUE) CloseHandle(occupied);

    /* A client that gets its answer but never hangs up */
    err = NULL;
    CHECK(isolated_claim(new_request(1002), ns, &err) == WIN_INSTANCE_PRIMARY,
          "become primary again after the pipe is free");
    sfree(err);
    CHECK(WaitNamedPipeA(name, 5000), "wait before lingering client");
    HANDLE linger = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                                OPEN_EXISTING, 0, NULL);
    CHECK(linger != INVALID_HANDLE_VALUE, "connect lingering client");
    if (linger != INVALID_HANDLE_VALUE) {
        wire = encode(1003);
        unsigned char header[4] = { 0, 0, (unsigned char)(wire->len >> 8),
                                    (unsigned char)wire->len }, ack = 0;
        DWORD n;
        CHECK(wire->len < 65536 && WriteFile(linger, header, 4, &n, NULL) &&
              WriteFile(linger, wire->u, (DWORD)wire->len, &n, NULL) &&
              ReadFile(linger, &ack, 1, &n, NULL) &&
              ack == WIN_LAUNCH_ACK_ACCEPTED, "lingering client is answered");
        strbuf_free(wire);
    }
    stopping = GetTickCount64();
    win_instance_shutdown();
    CHECK(GetTickCount64() - stopping < 2500,
          "shutdown bounded while an answered client stays connected");
    if (linger != INVALID_HANDLE_VALUE) CloseHandle(linger);
    sfree(name);
    printf("production broker: %d failures\n", failures);
    return failures ? 1 : 0;
}
