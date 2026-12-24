/*
 * Run one test program on a private, never-displayed desktop, so that its
 * windows neither appear on the user's screen nor take the keyboard focus.
 *
 * Usage: hidden_desktop <program>
 *
 * The exit status is that of the program. There is no timeout here: CTest
 * has one, and if it kills this process then closing the job handle also
 * kills the program and everything the program started.
 */
#include <windows.h>
#include <stdio.h>

static int fail(const char *what)
{
    fprintf(stderr, "hidden_desktop: %s failed: error %lu\n",
            what, GetLastError());
    return 125;
}

int main(void)
{
    int argc;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
        return fail("CommandLineToArgvW");
    if (argc != 2) {
        fprintf(stderr, "usage: hidden_desktop <program>\n");
        return 125;
    }

    /* Named after our pid, so that concurrent runs do not share one. */
    wchar_t desktop[64];
    swprintf(desktop, 64, L"PuTTYTest-%lu", GetCurrentProcessId());
    HDESK desk = CreateDesktopW(desktop, NULL, NULL, 0, GENERIC_ALL, NULL);
    if (!desk)
        return fail("CreateDesktop");

    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job)
        return fail("CreateJobObject");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits)))
        return fail("SetInformationJobObject");

    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    si.lpDesktop = desktop;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    /* Suspended until it is in the job, so no descendant can escape it. */
    if (!CreateProcessW(argv[1], NULL, NULL, NULL, TRUE, CREATE_SUSPENDED,
                        NULL, NULL, &si, &pi))
        return fail("CreateProcess");
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        int ret = fail("AssignProcessToJobObject");
        TerminateProcess(pi.hProcess, 125);
        return ret;
    }
    ResumeThread(pi.hThread);

    DWORD status;
    if (WaitForSingleObject(pi.hProcess, INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(pi.hProcess, &status))
        return fail("waiting for the program");

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    CloseDesktop(desk);
    LocalFree(argv);
    return (int)status;
}
