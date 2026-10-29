/* Shared raw launcher syntax. A recognised but invalid special argument must
 * never be reinterpreted as an ordinary hostname. Handles are local only. */
#include "putty.h"
#include "storage.h"
#include <ctype.h>

#define SPECIAL_MAX_BYTES (16u * 1024u * 1024u)
static bool number(const char **pp, unsigned radix, uintptr_t limit, uintptr_t *out)
{
    const char *p = *pp;
    uintptr_t value = 0; size_t digits = 0;
    while (*p) {
        unsigned d = *p >= '0' && *p <= '9' ? *p-'0' :
            *p >= 'a' && *p <= 'f' ? *p-'a'+10 :
            *p >= 'A' && *p <= 'F' ? *p-'A'+10 : radix;
        if (d >= radix) break;
        if (value > (limit-d)/radix) return false;
        value = value*radix+d; p++; digits++;
    }
    if (!digits) return false;
    *pp = p; *out = value; return true;
}
WinSpecialParse win_parse_special_cmdline(const char *p, Conf *conf)
{
    if (*p == '@') {
        ptrlen name = ptrlen_from_asciz(p+1);
        while (name.len && isspace(((const unsigned char *)name.ptr)[name.len-1])) name.len--;
        char *text = mkstr(name);
        Conf *candidate = conf_copy(conf);
        bool ok = name.len && do_defaults(text, candidate);
        if (ok) conf_copy_into(conf, candidate);
        conf_free(candidate); sfree(text);
        return ok ? WIN_SPECIAL_SUCCESS : WIN_SPECIAL_INVALID;
    }
    if (*p != '&') return WIN_SPECIAL_NOT_SYNTAX;
    /* The caller supplies platform defaults, never the mapped data, as the
     * immutable schema source. Validate before any conf getters can assert. */
    conf_launch_schema_init(conf);
    p++;
    uintptr_t h, size;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    if (!number(&p, 16, UINTPTR_MAX, &h) || !h)
        return WIN_SPECIAL_INVALID;
    HANDLE mapping = (HANDLE)h;
    if (*p != ':') {
        CloseHandle(mapping);
        return WIN_SPECIAL_INVALID;
    }
    p++;
    bool syntax = number(&p, 10, SPECIAL_MAX_BYTES, &size);
    while (isspace((unsigned char)*p)) p++;
    syntax = syntax && !*p && size > 0;
    bool ok = false;
    if (syntax) {
        void *view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size);
        if (view) {
            BinarySource src[1]; BinarySource_BARE_INIT(src, view, size);
            Conf *candidate = conf_new();
            ok = conf_deserialise(candidate, src) && !get_err(src) && !get_avail(src) &&
                conf_validate_for_launch(candidate, NULL);
            if (ok) conf_copy_into(conf, candidate);
            conf_free(candidate); UnmapViewOfFile(view);
        }
    }
    CloseHandle(mapping);
    return ok ? WIN_SPECIAL_SUCCESS : WIN_SPECIAL_INVALID;
}
