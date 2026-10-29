/* Captured Windows path semantics, shared by filenames and local helpers.
 * Never consult per-drive process state until the path is fully qualified. */
#include "putty.h"
#include <wchar.h>

static bool drive(wchar_t c)
{ return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); }
static bool slash(wchar_t c) { return c == L'\\' || c == L'/'; }
static bool absolute(const wchar_t *p)
{ return (slash(p[0]) && slash(p[1])) ||
    (drive(p[0]) && p[1] == L':' && slash(p[2])); }

wchar_t *win_launch_path(const wchar_t *cwd, const wchar_t *const *drives,
                         const wchar_t *path)
{
    if (!path || !*path) return dupwcs(L"");
    if (!cwd && !absolute(path)) return dupwcs(path);
    const wchar_t *base = cwd, *rest = path;
    wchar_t root[4] = L"A:\\";
    wchar_t *owned = NULL;
    if (absolute(path)) base = L"";
    else if (drive(path[0]) && path[1] == L':') {
        int d = (path[0] | 32) - L'a';
        root[0] = path[0];
        base = drives && drives[d] ? drives[d] : root;
        rest += 2;
    } else if (slash(path[0])) {
        if (slash(cwd[0]) && slash(cwd[1])) {
            const wchar_t *p = cwd + 2;
            while (*p && !slash(*p)) p++;
            if (*p) p++;
            while (*p && !slash(*p)) p++;
            size_t n = p - cwd;
            owned = snewn(n + 1, wchar_t);
            memcpy(owned, cwd, n * sizeof(wchar_t)); owned[n] = 0;
            base = owned;
        } else { root[0] = cwd[0]; base = root; }
        rest++;
    }
    size_t n = wcslen(base), r = wcslen(rest);
    wchar_t *joined = snewn(n + r + 2, wchar_t);
    wcscpy(joined, base);
    if (n && !slash(base[n-1]) && r) joined[n++] = L'\\';
    wcscpy(joined + n, rest);
    sfree(owned);
    /* The OS sees only an absolute path; it cannot substitute its cwd. */
    if (absolute(joined)) {
        DWORD cap = GetFullPathNameW(joined, 0, NULL, NULL);
        if (cap) {
            wchar_t *full = snewn(cap, wchar_t);
            DWORD got = GetFullPathNameW(joined, cap, full, NULL);
            if (got && got < cap) { sfree(joined); return full; }
            sfree(full);
        }
    }
    return joined;
}
