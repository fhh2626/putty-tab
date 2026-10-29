/* Windows executable search using only captured caller state. */
#include "putty.h"
#include <wchar.h>

static wchar_t *try_candidate(const wchar_t *cwd, const wchar_t *const *drives,
                               const wchar_t *dir, const wchar_t *name)
{
    wchar_t *base = win_launch_path(cwd, drives, dir ? dir : L"");
    size_t n = wcslen(base), m = wcslen(name);
    wchar_t *joined = snewn(n + m + 7, wchar_t);
    wcscpy(joined, base);
    if (n && base[n-1] != L'\\' && base[n-1] != L'/') joined[n++] = L'\\';
    wcscpy(joined+n, name);
    sfree(base);
    const wchar_t *leaf = joined;
    for (const wchar_t *p = joined; *p; p++)
        if (*p == L'\\' || *p == L'/') leaf = p+1;
    /* CreateProcess appends .exe only when the leaf has no suffix (a
     * trailing dot is an explicit suffix). Never try an extensionless file. */
    if (!wcschr(leaf, L'.')) wcscat(joined, L".exe");
    wchar_t *full = win_launch_path(cwd, drives, joined);
    /* GetFullPathName may discard a trailing dot. It is significant to
     * CreateProcess's extension rule, so retain the caller's explicit suffix. */
    size_t dots = 0, length = wcslen(leaf);
    while (dots < length && leaf[length-dots-1] == L'.') dots++;
    if (dots && dots < length && full[wcslen(full)-1] != L'.') {
        size_t count = wcslen(full);
        full = sresize(full, count+dots+1, wchar_t);
        for (size_t i=0;i<dots;i++) full[count+i] = L'.';
        full[count+dots] = 0;
    }
    sfree(joined);
    DWORD attr = GetFileAttributesW(full);
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
        return full;
    sfree(full); return NULL;
}

static wchar_t *resolve_name(const wchar_t *app, const wchar_t *cwd,
                             const wchar_t *env, const wchar_t *const *drives,
                             const wchar_t *name)
{
    if (!*name) return NULL;
    if (wcschr(name, L'\\') || wcschr(name, L'/') || wcschr(name, L':'))
        return try_candidate(cwd, drives, NULL, name);
    wchar_t *found = try_candidate(cwd, drives, app, name);
    if (!found) found = try_candidate(cwd, drives, cwd, name);
    wchar_t system[32768], windows[32768];
    if (!found && GetSystemDirectoryW(system, lenof(system)))
        found = try_candidate(cwd, drives, system, name);
    if (!found && GetWindowsDirectoryW(windows, lenof(windows)))
        found = try_candidate(cwd, drives, windows, name);
    const wchar_t *path = NULL;
    for (const wchar_t *p = env; p && *p; p += wcslen(p)+1)
        if (!_wcsnicmp(p, L"PATH=", 5)) { path = p+5; break; }
    while (!found && path) {
        const wchar_t *semi = wcschr(path, L';');
        size_t n = semi ? semi-path : wcslen(path);
        const wchar_t *start = path;
        if (n >= 2 && start[0] == L'"' && start[n-1] == L'"') { start++; n-=2; }
        wchar_t *dir = snewn(n+1, wchar_t);
        memcpy(dir, start, n*sizeof(wchar_t)); dir[n]=0;
        found = try_candidate(cwd, drives, n ? dir : cwd, name);
        sfree(dir); path = semi ? semi+1 : NULL;
    }
    return found;
}

wchar_t *win_resolve_helper_with_drives(
    const wchar_t *app, const wchar_t *cwd, const wchar_t *env,
    const wchar_t *const *captured_drives, const wchar_t *command)
{
    if (!command) return NULL;
    const wchar_t *drives[26] = {0};
    for (const wchar_t *p = env; p && *p; p += wcslen(p)+1) {
        if (p[0] == L'=' && ((p[1] >= L'A' && p[1] <= L'Z') ||
                            (p[1] >= L'a' && p[1] <= L'z')) &&
            p[2] == L':' && p[3] == L'=') drives[(p[1]|32)-L'a'] = p+4;
    }
    /* Explicit launch-context entries are authoritative, including absent
     * entries (which mean drive root, never the broker process drive cwd). */
    if (captured_drives)
        for (size_t i=0;i<lenof(drives);i++) drives[i]=captured_drives[i];
    /* Current drive cwd takes precedence over the hidden environment entry. */
    if (cwd && ((cwd[0] >= L'A' && cwd[0] <= L'Z') ||
                (cwd[0] >= L'a' && cwd[0] <= L'z')) && cwd[1] == L':')
        drives[(cwd[0]|32)-L'a'] = cwd;
    while (*command == L' ' || *command == L'\t') command++;
    bool quoted = *command == L'"';
    if (quoted) command++;
    const wchar_t *end = command;
    for (;;) {
        while (*end && (quoted ? *end != L'"' : (*end != L' ' && *end != L'\t'))) end++;
        if (quoted && !*end) return NULL;
        size_t n = end-command;
        wchar_t *name = snewn(n+1, wchar_t);
        memcpy(name, command, n*sizeof(wchar_t)); name[n]=0;
        wchar_t *found = resolve_name(app, cwd, env, drives, name);
        sfree(name);
        if (found || quoted || !*end) return found;
        /* Windows progressively considers each unquoted whitespace boundary. */
        do { end++; } while (*end == L' ' || *end == L'\t');
    }
}

wchar_t *win_resolve_helper(const wchar_t *app, const wchar_t *cwd,
                            const wchar_t *env, const wchar_t *command)
{
    return win_resolve_helper_with_drives(app,cwd,env,NULL,command);
}
