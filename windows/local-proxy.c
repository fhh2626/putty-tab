/*
 * local-proxy.c: Windows implementation of platform_new_connection(),
 * supporting an OpenSSH-like proxy command via the handle-io.c
 * mechanism.
 */

#include <stdio.h>
#include <assert.h>

#include "tree234.h"
#include "putty.h"
#include "network.h"
#include "proxy/proxy.h"
#include "putty-launch.h"

static char *start_subprocess_handle_socket(
    Socket *socket, const char *cmd, SubprocessWaiter **waiter,
    const wchar_t *cwd, wchar_t *environment, const wchar_t *app_dir,
    const wchar_t *const *drive_cwd)
{
    HANDLE us_to_cmd, cmd_from_us;
    HANDLE us_from_cmd, cmd_to_us;
    HANDLE us_from_cmd_err, cmd_err_to_us;
    SECURITY_ATTRIBUTES sa;
    STARTUPINFO si;
    PROCESS_INFORMATION pi;

    /*
     * Create the pipes to the proxy command, and spawn the proxy
     * command process.
     */
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;    /* default */
    sa.bInheritHandle = true;
    if (!CreatePipe(&us_from_cmd, &cmd_to_us, &sa, 0)) {
        return dupprintf("Unable to create pipes for proxy command: %s",
                         win_strerror(GetLastError()));
    }

    if (!CreatePipe(&cmd_from_us, &us_to_cmd, &sa, 0)) {
        CloseHandle(us_from_cmd);
        CloseHandle(cmd_to_us);
        return dupprintf("Unable to create pipes for proxy command: %s",
                         win_strerror(GetLastError()));
    }

    if (!CreatePipe(&us_from_cmd_err, &cmd_err_to_us, &sa, 0)) {
        CloseHandle(us_from_cmd);
        CloseHandle(cmd_to_us);
        CloseHandle(us_to_cmd);
        CloseHandle(cmd_from_us);
        return dupprintf("Unable to create pipes for proxy command: %s",
                         win_strerror(GetLastError()));
    }

    SetHandleInformation(us_to_cmd, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(us_from_cmd, HANDLE_FLAG_INHERIT, 0);
    if (us_from_cmd_err != NULL)
        SetHandleInformation(us_from_cmd_err, HANDLE_FLAG_INHERIT, 0);

    si.cb = sizeof(si);
    si.lpReserved = NULL;
    si.lpDesktop = NULL;
    si.lpTitle = NULL;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.cbReserved2 = 0;
    si.lpReserved2 = NULL;
    si.hStdInput = cmd_from_us;
    si.hStdOutput = cmd_to_us;
    si.hStdError = cmd_err_to_us;
    char *cmd_mutable = dupstr(cmd); /* CreateProcess needs non-const char * */
    BOOL created = FALSE;
    memset(&pi, 0, sizeof(pi));
    if ((cwd && cwd[0]) || environment || app_dir) {
        wchar_t *wcmd = dup_mb_to_wc(CP_ACP, cmd_mutable);
        STARTUPINFOW siw;
        memset(&siw, 0, sizeof(siw));
        siw.cb = sizeof(siw);
        siw.dwFlags = STARTF_USESTDHANDLES;
        siw.hStdInput = cmd_from_us;
        siw.hStdOutput = cmd_to_us;
        siw.hStdError = cmd_err_to_us;
        DWORD flags = CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS;
        if (environment)
            flags |= CREATE_UNICODE_ENVIRONMENT;
        wchar_t *resolved = win_resolve_helper_with_drives(
            app_dir, cwd, environment, drive_cwd, wcmd);
        if (!resolved) {
            sfree(wcmd);
            sfree(cmd_mutable);
            CloseHandle(us_to_cmd);
            CloseHandle(us_from_cmd);
            CloseHandle(us_from_cmd_err);
            CloseHandle(cmd_from_us);
            CloseHandle(cmd_to_us);
            CloseHandle(cmd_err_to_us);
            return dupprintf("Unable to resolve proxy command");
        }
        created = CreateProcessW(resolved, wcmd, NULL, NULL, true, flags,
                                 environment, cwd && cwd[0] ? cwd : NULL,
                                 &siw, &pi);
        DWORD create_err = created ? 0 : GetLastError();
        sfree(resolved);
        sfree(wcmd);
        if (!created) {
            sfree(cmd_mutable);
            CloseHandle(us_to_cmd);
            CloseHandle(us_from_cmd);
            CloseHandle(us_from_cmd_err);
            CloseHandle(cmd_from_us);
            CloseHandle(cmd_to_us);
            CloseHandle(cmd_err_to_us);
            return dupprintf("Unable to run proxy command: %s",
                             win_strerror(create_err));
        }
    } else {
        created = CreateProcess(NULL, cmd_mutable, NULL, NULL, true,
                                CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS,
                                NULL, NULL, &si, &pi);
    }
    sfree(cmd_mutable);
    if (!created) {
        char *err = dupprintf("Unable to run proxy command: %s",
                              win_strerror(GetLastError()));
        CloseHandle(us_to_cmd);
        CloseHandle(us_from_cmd);
        CloseHandle(us_from_cmd_err);
        CloseHandle(cmd_from_us);
        CloseHandle(cmd_to_us);
        CloseHandle(cmd_err_to_us);
        return err;
    }
    CloseHandle(pi.hThread);

    if (waiter)
        *waiter = subproc_waiter_from_hprocess(pi.hProcess);
    else
        CloseHandle(pi.hProcess);

    CloseHandle(cmd_from_us);
    CloseHandle(cmd_to_us);

    if (cmd_err_to_us != NULL)
        CloseHandle(cmd_err_to_us);

    setup_handle_socket(socket, us_to_cmd, us_from_cmd, us_from_cmd_err,
                        false);

    return NULL;
}

char *platform_setup_local_proxy(Socket *socket, const char *cmd)
{
    /* In this context, no SubprocessWaiter is needed */
    return start_subprocess_handle_socket(socket, cmd, NULL, NULL, NULL, NULL, NULL);
}

char *platform_setup_local_proxy_with_cwd(Socket *socket, const char *cmd,
                                          const char *cwd_utf8)
{
    wchar_t *cwd = (cwd_utf8 && *cwd_utf8) ? dup_mb_to_wc(CP_UTF8, cwd_utf8) : NULL;
    char *err = start_subprocess_handle_socket(socket, cmd, NULL, cwd, NULL, NULL, NULL);
    sfree(cwd);
    return err;
}

char *platform_setup_local_proxy_with_ctx(Socket *socket, const char *cmd,
                                          const void *launch_ctx)
{
    const WinLaunchContext *ctx = (const WinLaunchContext *)launch_ctx;
    if (!ctx)
        return platform_setup_local_proxy(socket, cmd);
    return start_subprocess_handle_socket(
        socket, cmd, NULL, ctx->cwd, ctx->environment, ctx->app_directory,
        (const wchar_t *const *)ctx->drive_cwd);
}

Socket *platform_new_connection(SockAddr *addr, const char *hostname,
                                int port, bool privport,
                                bool oobinline, bool nodelay, bool keepalive,
                                Plug *plug, Conf *conf, Interactor *itr)
{
    if (conf_get_int(conf, CONF_proxy_type) != PROXY_CMD)
        return NULL;

    DeferredSocketOpener *opener = local_proxy_opener(
        addr, port, plug, conf, itr);
    Socket *socket = make_deferred_handle_socket(opener, addr, port, plug);
    local_proxy_opener_set_socket(opener, socket);
    return socket;
}

Socket *platform_start_subprocess(
    const char *cmd, Plug *plug, const char *pfx, SubprocessWaiter **waiter)
{
    Socket *socket = make_deferred_handle_socket(
        null_deferred_socket_opener(),
        sk_nonamelookup("<local command>"), 0, plug);
    char *err = start_subprocess_handle_socket(socket, cmd, waiter, NULL, NULL, NULL, NULL);

    if (err) {
        sk_close(socket);
        socket = new_error_socket_fmt(plug, "%s", err);
        sfree(err);
    } else {
        handle_socket_set_psb_prefix(socket, pfx);
    }

    return socket;
}

Socket *platform_start_subprocess_with_cwd(
    const char *cmd, Plug *plug, const char *pfx, SubprocessWaiter **waiter,
    const char *cwd_utf8)
{
    Socket *socket = make_deferred_handle_socket(
        null_deferred_socket_opener(),
        sk_nonamelookup("<local command>"), 0, plug);
    wchar_t *cwd = (cwd_utf8 && *cwd_utf8) ? dup_mb_to_wc(CP_UTF8, cwd_utf8) : NULL;
    char *err = start_subprocess_handle_socket(socket, cmd, waiter, cwd, NULL, NULL, NULL);
    sfree(cwd);

    if (err) {
        sk_close(socket);
        socket = new_error_socket_fmt(plug, "%s", err);
        sfree(err);
    } else {
        handle_socket_set_psb_prefix(socket, pfx);
    }

    return socket;
}

Socket *platform_start_subprocess_with_ctx(
    const char *cmd, Plug *plug, const char *pfx, SubprocessWaiter **waiter,
    const void *launch_ctx)
{
    const WinLaunchContext *ctx = (const WinLaunchContext *)launch_ctx;
    Socket *socket = make_deferred_handle_socket(
        null_deferred_socket_opener(),
        sk_nonamelookup("<local command>"), 0, plug);
    char *err = start_subprocess_handle_socket(
        socket, cmd, waiter,
        ctx ? ctx->cwd : NULL,
        ctx ? ctx->environment : NULL,
        ctx ? ctx->app_directory : NULL,
        ctx ? (const wchar_t *const *)ctx->drive_cwd : NULL);
    if (err) {
        sk_close(socket);
        socket = new_error_socket_fmt(plug, "%s", err);
        sfree(err);
    } else {
        handle_socket_set_psb_prefix(socket, pfx);
    }
    return socket;
}
