#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <wchar.h>

#define CHECK(cond, msg) do { if (!(cond)) { \
    fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); goto cleanup; \
} } while (0)

typedef struct FindWndData {
    DWORD pid;
    const char *cls;
    HWND owner, found;
    unsigned count;
    bool confirm;
} FindWndData;

static BOOL CALLBACK enum_find_window(HWND hwnd, LPARAM lp)
{
    FindWndData *d = (FindWndData *)lp;
    DWORD pid = 0;
    char cls[100] = {0};
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != d->pid || GetWindow(hwnd, GW_OWNER) != d->owner)
        return TRUE;
    GetClassNameA(hwnd, cls, sizeof(cls));
    if (strcmp(cls, d->cls)) return TRUE;
    /* The exit role is the terminal-owned OK/Cancel confirmation, never an
     * arbitrary dialog in the process. Config has its own exact class. */
    if (d->confirm && (!GetDlgItem(hwnd, IDOK) || !GetDlgItem(hwnd, IDCANCEL)))
        return TRUE;
    d->found = hwnd;
    d->count++;
    return TRUE;
}

static HWND wait_window(DWORD pid, const char *cls, HWND owner, bool confirm, DWORD timeout)
{
    DWORD start = GetTickCount();
    do {
        FindWndData d = {pid, cls, owner, NULL, 0, confirm};
        EnumWindows(enum_find_window, (LPARAM)&d);
        if (d.count == 1) return d.found;
        if (d.count > 1) return NULL;
        Sleep(20);
    } while (GetTickCount() - start < timeout);
    return NULL;
}

static BOOL CALLBACK find_apply(HWND hwnd, LPARAM lp)
{
    wchar_t cls[40] = {0}, text[80] = {0};
    GetClassNameW(hwnd, cls, 40);
    GetWindowTextW(hwnd, text, 80);
    if (!_wcsicmp(cls, L"Button") &&
        (!wcscmp(text, L"Apply") || !wcscmp(text, L"&Apply"))) {
        FindWndData *d = (FindWndData *)lp;
        d->found = hwnd; d->count++;
    }
    return TRUE;
}
static bool apply(HWND dlg)
{
    if (!dlg || !IsWindow(dlg)) return false;
    FindWndData d = {0};
    EnumChildWindows(dlg, find_apply, (LPARAM)&d);
    if (d.count != 1) return false;
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(dlg, WM_COMMAND,
        MAKEWPARAM(GetDlgCtrlID(d.found), BN_CLICKED), (LPARAM)d.found,
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &result) != 0;
}
static bool wait_gone(HWND hwnd, DWORD timeout)
{
    DWORD start = GetTickCount();
    while (IsWindow(hwnd) && GetTickCount() - start < timeout) Sleep(20);
    return !IsWindow(hwnd);
}

/* Both success and injected failure use the same child/socket/registry cleanup.
 * The listener stays open throughout: a real Telnet session, no credentials,
 * no demo screenshot timer, and no dependence on saved Default Settings. */
static int run_case(bool inject_failure)
{
    int rc = 1;
    bool injected = false, winsock = false;
    WSADATA wsa;
    SOCKET listener = INVALID_SOCKET, peer = INVALID_SOCKET;
    PROCESS_INFORMATION pi = {0};
    STARTUPINFOW si = {0};
    wchar_t path[MAX_PATH] = {0}, command[MAX_PATH * 2] = {0};
    wchar_t desktop[256] = {0}, private_key[128] = {0};
    DWORD needed = 0, exit_code = STILL_ACTIVE;
    HWND terminal = NULL;
    CHECK(WSAStartup(MAKEWORD(2,2), &wsa) == 0, "Winsock startup");
    winsock = true;
    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(listener != INVALID_SOCKET, "create loopback listener");
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0, "bind ephemeral loopback port");
    CHECK(listen(listener, 1) == 0, "listen");
    int addrlen = sizeof(address);
    CHECK(getsockname(listener, (struct sockaddr *)&address, &addrlen) == 0, "listener port");
    CHECK(GetModuleFileNameW(NULL, path, MAX_PATH) > 0, "test executable path");
    wchar_t *slash = wcsrchr(path, L'\\');
    CHECK(slash != NULL, "executable directory");
    *slash = 0;
    _snwprintf(command, sizeof(command)/sizeof(command[0]),
        L"\"%s\\legacy_reconfig_fixture.exe\" -telnet -P %u 127.0.0.1", path, ntohs(address.sin_port));
    CHECK(GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                    desktop, sizeof(desktop), &needed), "explicit inherited hidden desktop");
    CHECK(wcscmp(desktop, L"Default") != 0, "GUI test requires hidden runner");
    si.cb = sizeof(si); si.lpDesktop = desktop;
    CHECK(CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi), "launch historical fixture");
    _snwprintf(private_key, 128, L"Software\\PuTTY-Reconfig-Test-%lu", pi.dwProcessId);
    printf("child PID=%lu%s\n", pi.dwProcessId, inject_failure ? " (failure cleanup probe)" : "");
    fd_set readset; FD_ZERO(&readset); FD_SET(listener, &readset);
    struct timeval tv = {10, 0};
    CHECK(select(0, &readset, NULL, NULL, &tv) == 1, "real Telnet connected to loopback");
    peer = accept(listener, NULL, NULL);
    CHECK(peer != INVALID_SOCKET, "accept real Telnet connection");
    terminal = wait_window(pi.dwProcessId, "PuTTYtel", NULL, false, 10000);
    CHECK(terminal != NULL, "unique PID+unowned exact terminal class");
    if (inject_failure) { injected = true; goto cleanup; }
    for (int i = 0; i < 2; i++) {
        CHECK(PostMessageW(terminal, WM_COMMAND, 0x0050, 0), "post actual Change Settings");
        HWND dlg = wait_window(pi.dwProcessId, "PuTTYConfigBox", NULL, false, 5000);
        CHECK(dlg != NULL, "unique PID+unowned exact reconfig class");
        CHECK(apply(dlg), "actual Apply command within timeout");
        CHECK(wait_gone(dlg, 3000), "Apply closes real dialog");
        CHECK(GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code == STILL_ACTIVE,
              "historical process alive after Apply");
        printf("Apply %d completed\n", i+1);
    }
    CHECK(PostMessageW(terminal, WM_CLOSE, 0, 0), "post normal WM_CLOSE");
    HWND confirm = wait_window(pi.dwProcessId, "#32770", terminal, true, 3000);
    CHECK(confirm != NULL, "unique terminal-owned OK/Cancel exit confirmation");
    DWORD_PTR result = 0;
    CHECK(SendMessageTimeoutW(confirm, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED),
                              (LPARAM)GetDlgItem(confirm, IDOK), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                              2000, &result), "bounded exit confirmation");
    CHECK(WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0, "normal process exit");
    CHECK(!IsWindow(terminal), "real terminal window destroyed");
    CHECK(GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code == 0, "normal exit code zero");
    rc = 0;
cleanup:
    if (pi.hProcess) {
        if (WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0) {
            if (!TerminateProcess(pi.hProcess, 99) || WaitForSingleObject(pi.hProcess, 5000) != WAIT_OBJECT_0) {
                fprintf(stderr, "FAIL: cleanup own child PID=%lu\n", pi.dwProcessId);
                injected = false; rc = 1;
            }
        }
        if (injected && WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
            printf("PASS: injected failure reaped own child PID=%lu\n", pi.dwProcessId);
            rc = 2;
        }
        CloseHandle(pi.hProcess);
    }
    if (pi.hThread) CloseHandle(pi.hThread);
    if (peer != INVALID_SOCKET) closesocket(peer);
    if (listener != INVALID_SOCKET) closesocket(listener);
    if (winsock) WSACleanup();
    if (private_key[0]) {
        LSTATUS status = RegDeleteTreeW(HKEY_CURRENT_USER, private_key);
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
            fprintf(stderr, "FAIL: delete isolated settings (%ld)\n", status); rc = 1;
        }
    }
    return rc;
}
int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (run_case(true) != 2) return 1;
    if (run_case(false) != 0) return 1;
    puts("PASS: historical production Change Settings twice and normal close");
    return 0;
}
