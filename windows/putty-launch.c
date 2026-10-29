#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "putty.h"
#include "putty-launch.h"
#include "putty-admission.h"

#define LAUNCH_MAGIC "PuTTYTab"

static bool add_size(size_t *acc, size_t extra)
{
    if (*acc > SIZE_MAX - extra)
        return false;
    *acc += extra;
    return true;
}

static bool utf16_units_ok(const wchar_t *s, size_t n, bool allow_nul)
{
    if (!s && n)
        return false;
    for (size_t i = 0; i < n; i++) {
        unsigned u = (unsigned)s[i];
        if (u == 0 && !allow_nul)
            return false;
        if (u >= 0xDC00 && u <= 0xDFFF)
            return false;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 >= n)
                return false;
            unsigned v = (unsigned)s[++i];
            if (v < 0xDC00 || v > 0xDFFF)
                return false;
        }
    }
    return true;
}

static bool wide_cstr_ok(const wchar_t *s)
{
    return !s || utf16_units_ok(s, wcslen(s), false);
}

static bool bytes_no_nul(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (s[i] == '\0')
            return false;
    return true;
}

static bool is_drive_letter(wchar_t c)
{
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

static bool is_drive_absolute(const wchar_t *path)
{
    return path && is_drive_letter(path[0]) && path[1] == L':' &&
        (path[2] == L'\\' || path[2] == L'/');
}

static bool is_unc(const wchar_t *path)
{
    return path && path[0] == L'\\' && path[1] == L'\\' && path[2] != L'\0';
}

static bool is_extended(const wchar_t *path)
{
    return path && (!wcsncmp(path, L"\\\\?\\", 4) || !wcsncmp(path, L"\\\\.\\", 4));
}

static bool is_absolute_any(const wchar_t *path)
{
    return is_drive_absolute(path) || is_unc(path) || is_extended(path);
}

static wchar_t *dup_w(const wchar_t *s)
{
    return s ? dupwcs(s) : NULL;
}

static void set_err(char **err, const char *text)
{
    if (err && !*err)
        *err = dupstr(text);
}

static bool retry_current_directory(wchar_t **out, char **err)
{
    for (int attempt = 0; attempt < 8; attempt++) {
        DWORD need = GetCurrentDirectoryW(0, NULL);
        if (need == 0) {
            set_err(err, "unable to read the current directory");
            return false;
        }
        wchar_t *buf = snewn(need, wchar_t);
        DWORD got = GetCurrentDirectoryW(need, buf);
        if (got > 0 && got < need) {
            *out = buf;
            return true;
        }
        sfree(buf);
        if (got == 0) {
            set_err(err, "unable to read the current directory");
            return false;
        }
    }
    set_err(err, "the current directory changed while it was being captured");
    return false;
}

static wchar_t *capture_module_directory(void)
{
    DWORD cap = 512;
    wchar_t *buf = snewn(cap, wchar_t);
    for (;;) {
        DWORD n = GetModuleFileNameW(NULL, buf, cap);
        if (n == 0) {
            sfree(buf);
            return NULL;
        }
        if (n < cap - 1)
            break;
        cap *= 2;
        buf = sresize(buf, cap, wchar_t);
    }
    wchar_t *slash = wcsrchr(buf, L'\\');
    if (!slash) {
        sfree(buf);
        return NULL;
    }
    slash[1] = 0;
    return buf;
}

bool win_launch_context_capture(WinLaunchContext **out, bool legacy_charset,
                                bool restrict_acl, char **err)
{
    if (err)
        *err = NULL;
    if (!out)
        return false;
    *out = NULL;
    WinLaunchContext *ctx = snew(WinLaunchContext);
    memset(ctx, 0, sizeof(*ctx));
    ctx->legacy_charset = legacy_charset;
    ctx->restrict_acl = restrict_acl;
    if (!retry_current_directory(&ctx->cwd, err) || !is_absolute_any(ctx->cwd)) {
        win_launch_context_free(ctx);
        set_err(err, "the current directory is not an absolute path");
        return false;
    }
    ctx->cwd_utf8 = encode_wide_string_as_utf8(ctx->cwd);
    ctx->app_directory = capture_module_directory();
    if (!ctx->app_directory || !is_absolute_any(ctx->app_directory)) {
        win_launch_context_free(ctx);
        set_err(err, "unable to determine the program directory");
        return false;
    }

    for (int i = 0; i < 26; i++) {
        wchar_t spec[4] = { (wchar_t)(L'A' + i), L':', L'.', 0 };
        DWORD n = GetFullPathNameW(spec, 0, NULL, NULL);
        if (n == 0)
            continue;
        wchar_t *buf = snewn(n, wchar_t);
        DWORD got = GetFullPathNameW(spec, n, buf, NULL);
        if (got > 0 && got < n && is_absolute_any(buf))
            ctx->drive_cwd[i] = buf;
        else
            sfree(buf);
    }

    wchar_t *block = GetEnvironmentStringsW();
    if (!block) {
        win_launch_context_free(ctx);
        set_err(err, "unable to capture the environment");
        return false;
    }
    const wchar_t *p = block;
    size_t chars = 0;
    while (!(p[chars] == 0 && chars > 0 && p[chars - 1] == 0)) {
        if (chars > (256u * 1024u)) {
            FreeEnvironmentStringsW(block);
            win_launch_context_free(ctx);
            set_err(err, "the environment block is too large");
            return false;
        }
        chars++;
        if (p[chars - 1] == 0 && p[chars] == 0) {
            chars++;
            break;
        }
    }
    if (chars < 2 || p[chars - 1] != 0 || p[chars - 2] != 0 ||
        !utf16_units_ok(block, chars, true)) {
        FreeEnvironmentStringsW(block);
        win_launch_context_free(ctx);
        set_err(err, "the environment block is not valid");
        return false;
    }
    ctx->environment = snewn(chars, wchar_t);
    memcpy(ctx->environment, block, chars * sizeof(wchar_t));
    ctx->environment_wchars = chars;
    FreeEnvironmentStringsW(block);
    *out = ctx;
    return true;
}

WinLaunchContext *win_launch_context_dup(const WinLaunchContext *ctx)
{
    if (!ctx)
        return NULL;
    WinLaunchContext *out = snew(WinLaunchContext);
    memset(out, 0, sizeof(*out));
    out->cwd = dup_w(ctx->cwd);
    out->cwd_utf8 = ctx->cwd_utf8 ? dupstr(ctx->cwd_utf8) : NULL;
    out->legacy_charset = ctx->legacy_charset;
    out->restrict_acl = ctx->restrict_acl;
    out->app_directory = dup_w(ctx->app_directory);
    out->environment_wchars = ctx->environment_wchars;
    if (ctx->environment && ctx->environment_wchars) {
        out->environment = snewn(ctx->environment_wchars, wchar_t);
        memcpy(out->environment, ctx->environment,
               ctx->environment_wchars * sizeof(wchar_t));
    }
    for (int i = 0; i < 26; i++)
        out->drive_cwd[i] = dup_w(ctx->drive_cwd[i]);
    return out;
}

void win_launch_context_free(WinLaunchContext *ctx)
{
    if (!ctx)
        return;
    sfree(ctx->cwd);
    sfree(ctx->cwd_utf8);
    sfree(ctx->app_directory);
    if (ctx->environment && ctx->environment_wchars)
        smemclr(ctx->environment, ctx->environment_wchars * sizeof(wchar_t));
    sfree(ctx->environment);
    for (int i = 0; i < 26; i++)
        sfree(ctx->drive_cwd[i]);
    smemclr(ctx, sizeof(*ctx));
    sfree(ctx);
}

const char *win_launch_context_cwd_utf8(const WinLaunchContext *ctx)
{
    return ctx ? ctx->cwd_utf8 : NULL;
}

wchar_t *win_launch_absolutise(const WinLaunchContext *ctx, const wchar_t *path)
{
    return win_launch_path(ctx ? ctx->cwd : NULL,
                           ctx ? (const wchar_t *const *)ctx->drive_cwd : NULL,
                           path);
}

WinLaunchRequest *win_launch_request_new(WinLaunchAction action)
{
    WinLaunchRequest *req = snew(WinLaunchRequest);
    memset(req, 0, sizeof(*req));
    req->action = action;
    req->conf_wire = strbuf_new_nm();
    return req;
}

bool win_launch_request_assign_id(WinLaunchRequest *req, char **err)
{
    if (err)
        *err = NULL;
    if (!req) {
        set_err(err, "missing launch request");
        return false;
    }
    for (int attempt = 0; attempt < 4; attempt++) {
        memset(req->request_id, 0, sizeof(req->request_id));
        if (!win_read_random(req->request_id, sizeof(req->request_id))) {
            set_err(err, "unable to generate a launch request id");
            return false;
        }
        for (size_t i = 0; i < sizeof(req->request_id); i++)
            if (req->request_id[i] != 0)
                return true;
    }
    set_err(err, "the launch request id generator returned zeros");
    return false;
}

void win_launch_request_free(WinLaunchRequest *req)
{
    if (!req)
        return;
    if (req->conf_wire)
        strbuf_free(req->conf_wire);
    if (req->password) {
        smemclr(req->password, strlen(req->password));
        sfree(req->password);
    }
    win_admit_ticket_release(req->ticket);
    req->ticket = NULL;
    win_launch_context_free(req->ctx);
    if (req->demo_input_utf8) {
        smemclr(req->demo_input_utf8, strlen(req->demo_input_utf8));
        sfree(req->demo_input_utf8);
    }
    sfree(req->demo_output);
    sfree(req->error);
    smemclr(req, sizeof(*req));
    sfree(req);
}

void win_launch_request_set_conf(WinLaunchRequest *req, Conf *conf)
{
    if (!req->conf_wire)
        req->conf_wire = strbuf_new_nm();
    strbuf_clear(req->conf_wire);
    if (conf)
        conf_serialise(BinarySink_UPCAST(req->conf_wire), conf);
}

static bool gui_protocol_supported(Conf *conf)
{
    switch (conf_get_int(conf, CONF_protocol)) {
      case PROT_RAW: case PROT_TELNET: case PROT_RLOGIN:
      case PROT_SSH: case PROT_SERIAL: case PROT_SUPDUP:
        return true;
      default:
        return false;
    }
}

bool win_launch_request_load_conf(const WinLaunchRequest *req, Conf **conf_out,
                                  char **err)
{
    if (err)
        *err = NULL;
    if (!req || !conf_out || !req->conf_wire || req->conf_wire->len == 0) {
        set_err(err, "launch request did not contain a session");
        return false;
    }
    Conf *tmp = conf_new();
    BinarySource src[1];
    BinarySource_BARE_INIT(src, req->conf_wire->u, req->conf_wire->len);
    char *why = NULL;
    if (!conf_deserialise_launch(tmp, src, &why) || get_avail(src) != 0 ||
        !conf_validate_for_launch(tmp, why ? NULL : &why)) {
        if (!why)
            why = dupstr("launch configuration was not fully consumed");
        conf_free(tmp);
        if (err)
            *err = why;
        else
            sfree(why);
        return false;
    }
    /* Required spans and preference permutations were checked against the
     * immutable main-thread schema, never worker-local platform state. */
    if (!gui_protocol_supported(tmp)) {
        conf_free(tmp);
        set_err(err, "launch configuration protocol is not supported by the GUI");
        return false;
    }
    if (*conf_out)
        conf_free(*conf_out);
    *conf_out = tmp;
    return true;
}

static bool put_u32_checked(BinarySink *bs, size_t value, char **err)
{
    if (value > 0xFFFFFFFFu) {
        set_err(err, "launch request field is too large");
        return false;
    }
    put_uint32(bs, (unsigned)value);
    return true;
}

static bool put_wstr_checked(BinarySink *bs, const wchar_t *s, char **err)
{
    if (!s) {
        put_uint32(bs, 0xFFFFFFFFu);
        return true;
    }
    if (!wide_cstr_ok(s)) {
        set_err(err, "launch request text is not valid");
        return false;
    }
    size_t n = wcslen(s);
    if (!put_u32_checked(bs, n, err))
        return false;
    for (size_t i = 0; i < n; i++)
        put_uint16(bs, (unsigned)s[i]);
    return true;
}

bool win_launch_request_encode(const WinLaunchRequest *req, strbuf *out,
                               char **err)
{
    if (err)
        *err = NULL;
    char *why = NULL;
    if (!win_launch_request_validate(req, &why)) {
        if (err)
            *err = why;
        else
            sfree(why);
        return false;
    }
    size_t start = out->len;
    put_data(out, LAUNCH_MAGIC, 8);
    put_uint32(out, WIN_LAUNCH_VERSION);
    put_uint32(out, (unsigned)req->action);
    put_data(out, req->request_id, 16);
    unsigned flags = 0;
    if (req->ctx && req->ctx->legacy_charset)
        flags |= 1u;
    if (req->ctx && req->ctx->restrict_acl)
        flags |= 2u;
    put_uint32(out, flags);
    size_t conf_len = req->conf_wire ? req->conf_wire->len : 0;
    if (!put_u32_checked(BinarySink_UPCAST(out), conf_len, err))
        goto fail;
    if (conf_len)
        put_data(out, req->conf_wire->u, conf_len);
    if (req->password) {
        size_t n = strlen(req->password);
        if (!put_u32_checked(BinarySink_UPCAST(out), n, err))
            goto fail;
        put_data(out, req->password, n);
    } else {
        put_uint32(out, 0xFFFFFFFFu);
    }
    if (req->error) {
        size_t n = strlen(req->error);
        if (!put_u32_checked(BinarySink_UPCAST(out), n, err))
            goto fail;
        put_data(out, req->error, n);
    } else {
        put_uint32(out, 0xFFFFFFFFu);
    }
    if (!put_wstr_checked(BinarySink_UPCAST(out),
                          req->ctx ? req->ctx->cwd : NULL, err))
        goto fail;
    for (int i = 0; i < 26; i++) {
        if (!put_wstr_checked(BinarySink_UPCAST(out),
                              req->ctx ? req->ctx->drive_cwd[i] : NULL, err))
            goto fail;
    }
    if (req->ctx && req->ctx->environment) {
        size_t n = req->ctx->environment_wchars;
        if (!put_u32_checked(BinarySink_UPCAST(out), n, err))
            goto fail;
        for (size_t i = 0; i < n; i++)
            put_uint16(BinarySink_UPCAST(out), (unsigned)req->ctx->environment[i]);
    } else {
        put_uint32(out, 0xFFFFFFFFu);
    }
    if (!put_wstr_checked(BinarySink_UPCAST(out),
                          req->ctx ? req->ctx->app_directory : NULL, err))
        goto fail;
    if (req->demo_input_utf8) {
        size_t n = strlen(req->demo_input_utf8);
        if (!put_u32_checked(BinarySink_UPCAST(out), n, err))
            goto fail;
        put_data(out, req->demo_input_utf8, n);
    } else {
        put_uint32(out, 0xFFFFFFFFu);
    }
    if (!put_wstr_checked(BinarySink_UPCAST(out), req->demo_output, err))
        goto fail;
    if (out->len - start > WIN_LAUNCH_MAX_BYTES) {
        set_err(err, "launch request is too large");
        goto fail;
    }
    return true;
  fail:
    strbuf_shrink_to(out, start);
    return false;
}

struct LaunchCounter {
    size_t bytes;
    BinarySink_IMPLEMENTATION;
};

static void launch_count_write(BinarySink *bs, const void *data, size_t len)
{
    struct LaunchCounter *counter = BinarySink_DOWNCAST(bs, struct LaunchCounter);
    (void)data;
    if (len > SIZE_MAX - counter->bytes)
        counter->bytes = SIZE_MAX;
    else
        counter->bytes += len;
}

size_t win_launch_measure_conf(Conf *conf)
{
    struct LaunchCounter counter;
    counter.bytes = 0;
    BinarySink_INIT(&counter, launch_count_write);
    conf_serialise(BinarySink_UPCAST(&counter), conf);
    return counter.bytes;
}

static bool launch_packet_size(const WinLaunchRequest *req, size_t len,
                                size_t *size_out)
{
    /* Exact packet-v2 fixed fields plus all retained variable fields. */
    size_t packet = 36 + 4 + 4 + 4 + 27 * 4 + 4 + 4 + 4 + 4;
    bool fits = add_size(&packet, len);
    if (req->password) fits &= add_size(&packet, strlen(req->password));
    if (req->error) fits &= add_size(&packet, strlen(req->error));
    if (req->demo_input_utf8) fits &= add_size(&packet, strlen(req->demo_input_utf8));
    if (req->demo_output) fits &= add_size(&packet, 2 * wcslen(req->demo_output));
    if (req->ctx) {
        WinLaunchContext *ctx = req->ctx;
        if (ctx->cwd) fits &= add_size(&packet, 2 * wcslen(ctx->cwd));
        if (ctx->app_directory) fits &= add_size(&packet, 2 * wcslen(ctx->app_directory));
        fits &= add_size(&packet, 2 * ctx->environment_wchars);
        for (int i = 0; i < 26; i++)
            if (ctx->drive_cwd[i])
                fits &= add_size(&packet, 2 * wcslen(ctx->drive_cwd[i]));
    }
    *size_out = packet;
    return fits && packet <= WIN_LAUNCH_MAX_BYTES;
}

bool win_launch_prepare_draft(WinLaunchRequest *req, Conf *candidate, char **err)
{
    if (err) *err = NULL;
    if (!req || !req->ticket || !conf_validate_for_launch(candidate, err))
        return false;
    if (!gui_protocol_supported(candidate)) {
        set_err(err, "configuration protocol is not supported by the GUI");
        return false;
    }
    size_t len = win_launch_measure_conf(candidate), packet;
    bool fits = launch_packet_size(req, len, &packet);
    size_t old = win_admit_ticket_bytes(req->ticket);
    size_t oldwire = req->conf_wire ? req->conf_wire->len : 0;
    if (!fits || packet > WIN_LAUNCH_MAX_BYTES || old < oldwire ||
        len > SIZE_MAX - (old - oldwire)) {
        set_err(err, "configuration exceeds the launch packet limit");
        return false;
    }
    size_t charge = old - oldwire + len;
    if (len > SIZE_MAX - old ||
        !win_admit_ticket_resize(req->ticket, old + len)) {
        set_err(err, "configuration exceeds the launch admission budget");
        return false;
    }
    strbuf *wire = strbuf_new();
    conf_serialise(BinarySink_UPCAST(wire), candidate);
    assert(wire->len == len);
    strbuf *saved = req->conf_wire;
    req->conf_wire = wire;
    if (saved) strbuf_free(saved);
    win_admit_ticket_resize(req->ticket, charge);
    return true;
}

static bool id_nonzero(const uint8_t id[16])
{
    for (size_t i = 0; i < 16; i++)
        if (id[i])
            return true;
    return false;
}

static wchar_t *get_wstr_checked(BinarySource *src, const char **error)
{
    unsigned n = get_uint32(src);
    if (get_err(src)) {
        if (error) *error = "launch request text length is truncated";
        return NULL;
    }
    if (n == 0xFFFFFFFFu)
        return NULL;
    if ((size_t)n > WIN_LAUNCH_MAX_BYTES / sizeof(wchar_t) ||
        get_avail(src) < (size_t)n * 2) {
        src->err = BSE_OUT_OF_DATA;
        if (error) *error = "launch request text is truncated";
        return NULL;
    }
    wchar_t *s = snewn((size_t)n + 1, wchar_t);
    for (unsigned i = 0; i < n; i++)
        s[i] = (wchar_t)get_uint16(src);
    s[n] = 0;
    if (get_err(src) || !wide_cstr_ok(s) || wcslen(s) != n) {
        sfree(s);
        if (error) *error = "launch request text is not valid";
        src->err = BSE_OUT_OF_DATA;
        return NULL;
    }
    return s;
}

bool win_launch_request_validate(const WinLaunchRequest *req, char **err)
{
    if (err)
        *err = NULL;
    if (!req || !id_nonzero(req->request_id)) {
        set_err(err, "launch request id is missing");
        return false;
    }
    if ((unsigned)req->action > WIN_LAUNCH_ERROR) {
        set_err(err, "launch request type is invalid");
        return false;
    }
    if (req->action == WIN_LAUNCH_ERROR) {
        set_err(err, "launch errors are local and are not forwarded");
        return false;
    }
    if ((req->conf_wire && req->conf_wire->len > WIN_LAUNCH_MAX_BYTES) ||
        (req->password && strlen(req->password) > 64 * 1024)) {
        set_err(err, "launch request configuration or password is too long");
        return false;
    }
    if (req->demo_output && !wide_cstr_ok(req->demo_output)) {
        set_err(err, "launch screenshot path is invalid");
        return false;
    }
    if (req->error && strlen(req->error) > 4096) {
        set_err(err, "launch request error text is too long");
        return false;
    }
    if ((req->action == WIN_LAUNCH_OPEN_SESSION ||
         req->action == WIN_LAUNCH_DEMO_TERMINAL)) {
        Conf *loaded = NULL;
        char *why = NULL;
        if (!win_launch_request_load_conf(req, &loaded, &why)) {
            if (err)
                *err = why;
            else
                sfree(why);
            return false;
        }
        if (req->action == WIN_LAUNCH_OPEN_SESSION && !conf_launchable(loaded)) {
            conf_free(loaded);
            set_err(err, "open-session request is incomplete");
            return false;
        }
        conf_free(loaded);
    } else if (req->conf_wire && req->conf_wire->len) {
        Conf *loaded = NULL;
        char *why = NULL;
        if (!win_launch_request_load_conf(req, &loaded, &why)) {
            if (err)
                *err = why;
            else
                sfree(why);
            return false;
        }
        conf_free(loaded);
    }
    if (req->ctx) {
        if (!req->ctx->cwd || !is_absolute_any(req->ctx->cwd) ||
            !wide_cstr_ok(req->ctx->cwd)) {
            set_err(err, "launch working directory is invalid");
            return false;
        }
        if (!req->ctx->app_directory || !is_absolute_any(req->ctx->app_directory) ||
            !wide_cstr_ok(req->ctx->app_directory)) {
            set_err(err, "launch program directory is invalid");
            return false;
        }
        for (int i = 0; i < 26; i++) {
            const wchar_t *d = req->ctx->drive_cwd[i];
            if (!d)
                continue;
            if (!is_drive_absolute(d) || !wide_cstr_ok(d)) {
                set_err(err, "launch per-drive directory is invalid");
                return false;
            }
            wchar_t letter = d[0];
            if (letter >= L'a')
                letter = (wchar_t)(letter - L'a' + L'A');
            if (letter != (wchar_t)(L'A' + i)) {
                set_err(err, "launch per-drive directory has the wrong drive");
                return false;
            }
        }
        if (!req->ctx->environment || req->ctx->environment_wchars < 2 ||
            req->ctx->environment[req->ctx->environment_wchars - 1] != 0 ||
            req->ctx->environment[req->ctx->environment_wchars - 2] != 0 ||
            !utf16_units_ok(req->ctx->environment, req->ctx->environment_wchars,
                            true)) {
            set_err(err, "launch environment is invalid");
            return false;
        }
    }
    bool demo_action = req->action == WIN_LAUNCH_DEMO_CONFIG ||
        req->action == WIN_LAUNCH_DEMO_TERMINAL;
    if (!demo_action && (req->demo_input_utf8 || req->demo_output)) {
        set_err(err, "launch request demo fields are not valid for this action");
        return false;
    }
    if (req->action == WIN_LAUNCH_DEMO_TERMINAL && !req->demo_input_utf8) {
        set_err(err, "launch request demo terminal input is missing");
        return false;
    }
    return true;
}

WinLaunchAction win_launch_classify_main(bool special, bool launchable,
                                         bool saw_option, bool host_ok)
{
    if (special && launchable)
        return WIN_LAUNCH_OPEN_SESSION;
    if (special)
        return WIN_LAUNCH_SHOW_PREFILLED_CONFIG;
    if (!saw_option)
        return WIN_LAUNCH_SHOW_NEW_CONFIG;
    if (host_ok)
        return WIN_LAUNCH_OPEN_SESSION;
    return WIN_LAUNCH_SHOW_PREFILLED_CONFIG;
}

size_t win_launch_request_charge(const WinLaunchRequest *req, char **err)
{
    if (err)
        *err = NULL;
    char *why = NULL;
    if (!win_launch_request_validate(req, &why)) {
        if (err)
            *err = why;
        else
            sfree(why);
        return 0;
    }
    size_t packet;
    if (!launch_packet_size(req, req->conf_wire ? req->conf_wire->len : 0, &packet)) {
        set_err(err, "launch request exceeds the packet limit");
        return 0;
    }
    size_t n = 1024;
    if (req->conf_wire && !add_size(&n, req->conf_wire->len))
        goto overflow;
    if (req->password && !add_size(&n, strlen(req->password)))
        goto overflow;
    if (req->error && !add_size(&n, strlen(req->error)))
        goto overflow;
    if (req->demo_input_utf8 && !add_size(&n, strlen(req->demo_input_utf8)))
        goto overflow;
    if (req->ctx) {
        if (req->ctx->cwd && !add_size(&n, wcslen(req->ctx->cwd) * sizeof(wchar_t)))
            goto overflow;
        if (req->ctx->cwd_utf8 && !add_size(&n, strlen(req->ctx->cwd_utf8)))
            goto overflow;
        if (req->ctx->app_directory &&
            !add_size(&n, wcslen(req->ctx->app_directory) * sizeof(wchar_t)))
            goto overflow;
        if (!add_size(&n, req->ctx->environment_wchars * sizeof(wchar_t)))
            goto overflow;
        for (int i = 0; i < 26; i++) {
            if (req->ctx->drive_cwd[i] &&
                !add_size(&n, wcslen(req->ctx->drive_cwd[i]) * sizeof(wchar_t)))
                goto overflow;
        }
    }
    if (req->demo_output && !add_size(&n, wcslen(req->demo_output) * sizeof(wchar_t)))
        goto overflow;
    return n;
  overflow:
    set_err(err, "launch request charge overflowed");
    return 0;
}

WinLaunchRequest *win_launch_request_decode(const void *data, size_t len,
                                            const char **error)
{
    if (error)
        *error = NULL;
    if (len < 40 || len > WIN_LAUNCH_MAX_BYTES) {
        if (error) *error = "launch request has an invalid size";
        return NULL;
    }
    BinarySource src[1];
    BinarySource_BARE_INIT(src, data, len);
    ptrlen magic = get_data(src, 8);
    if (get_err(src) || magic.len != 8 || memcmp(magic.ptr, LAUNCH_MAGIC, 8)) {
        if (error) *error = "launch request has a bad magic";
        return NULL;
    }
    unsigned version = get_uint32(src);
    if (get_err(src) || version != WIN_LAUNCH_VERSION) {
        if (error) *error = "launch request version is incompatible";
        return NULL;
    }
    unsigned action = get_uint32(src);
    if (get_err(src) || action > WIN_LAUNCH_ERROR) {
        if (error) *error = "launch request type is invalid";
        return NULL;
    }
    WinLaunchRequest *req = win_launch_request_new((WinLaunchAction)action);
    ptrlen id = get_data(src, 16);
    if (get_err(src) || id.len != 16) {
        win_launch_request_free(req);
        if (error) *error = "launch request id is truncated";
        return NULL;
    }
    memcpy(req->request_id, id.ptr, 16);
    unsigned flags = get_uint32(src);
    if (get_err(src) || (flags & ~3u)) {
        win_launch_request_free(req);
        if (error) *error = "launch request flags are invalid";
        return NULL;
    }
    unsigned conf_len = get_uint32(src);
    if (get_err(src) || (size_t)conf_len > get_avail(src)) {
        win_launch_request_free(req);
        if (error) *error = "launch request configuration length is invalid";
        return NULL;
    }
    if (conf_len) {
        ptrlen blob = get_data(src, conf_len);
        if (get_err(src)) {
            win_launch_request_free(req);
            if (error) *error = "launch request configuration is truncated";
            return NULL;
        }
        put_datapl(req->conf_wire, blob);
    }
    unsigned pwlen = get_uint32(src);
    if (get_err(src)) {
        win_launch_request_free(req);
        if (error) *error = "launch request password length is truncated";
        return NULL;
    }
    if (pwlen != 0xFFFFFFFFu) {
        if (pwlen > 64 * 1024 || (size_t)pwlen > get_avail(src)) {
            win_launch_request_free(req);
            if (error) *error = "launch request password is invalid";
            return NULL;
        }
        ptrlen pw = get_data(src, pwlen);
        if (get_err(src) || !bytes_no_nul(pw.ptr, pw.len)) {
            win_launch_request_free(req);
            if (error) *error = "launch request password is invalid";
            return NULL;
        }
        req->password = mkstr(pw);
    }
    unsigned elen = get_uint32(src);
    if (get_err(src)) {
        win_launch_request_free(req);
        if (error) *error = "launch request error length is truncated";
        return NULL;
    }
    if (elen != 0xFFFFFFFFu) {
        if (elen > 4096 || (size_t)elen > get_avail(src)) {
            win_launch_request_free(req);
            if (error) *error = "launch request error text is invalid";
            return NULL;
        }
        ptrlen text = get_data(src, elen);
        if (get_err(src) || !bytes_no_nul(text.ptr, text.len)) {
            win_launch_request_free(req);
            if (error) *error = "launch request error text is invalid";
            return NULL;
        }
        req->error = mkstr(text);
    }
    req->ctx = snew(WinLaunchContext);
    memset(req->ctx, 0, sizeof(*req->ctx));
    req->ctx->legacy_charset = (flags & 1u) != 0;
    req->ctx->restrict_acl = (flags & 2u) != 0;
    req->ctx->cwd = get_wstr_checked(src, error);
    if (get_err(src)) {
        win_launch_request_free(req);
        return NULL;
    }
    if (req->ctx->cwd)
        req->ctx->cwd_utf8 = encode_wide_string_as_utf8(req->ctx->cwd);
    for (int i = 0; i < 26; i++) {
        req->ctx->drive_cwd[i] = get_wstr_checked(src, error);
        if (get_err(src)) {
            win_launch_request_free(req);
            return NULL;
        }
    }
    unsigned env_n = get_uint32(src);
    if (get_err(src)) {
        win_launch_request_free(req);
        if (error && !*error) *error = "launch environment length is truncated";
        return NULL;
    }
    if (env_n != 0xFFFFFFFFu) {
        if (env_n < 2 || (size_t)env_n > WIN_LAUNCH_MAX_BYTES / sizeof(wchar_t) ||
            get_avail(src) < (size_t)env_n * 2) {
            win_launch_request_free(req);
            if (error) *error = "launch environment is invalid";
            return NULL;
        }
        req->ctx->environment = snewn(env_n, wchar_t);
        req->ctx->environment_wchars = env_n;
        for (unsigned i = 0; i < env_n; i++)
            req->ctx->environment[i] = (wchar_t)get_uint16(src);
        if (get_err(src)) {
            win_launch_request_free(req);
            if (error) *error = "launch environment is truncated";
            return NULL;
        }
    }
    req->ctx->app_directory = get_wstr_checked(src, error);
    if (get_err(src)) {
        win_launch_request_free(req);
        return NULL;
    }
    unsigned dlen = get_uint32(src);
    if (dlen != 0xFFFFFFFFu) {
        if (get_err(src) || (size_t)dlen > get_avail(src)) {
            win_launch_request_free(req);
            if (error) *error = "launch request demo data is invalid";
            return NULL;
        }
        ptrlen demo = get_data(src, dlen);
        if (get_err(src) || !bytes_no_nul(demo.ptr, demo.len)) {
            win_launch_request_free(req);
            if (error) *error = "launch request demo data is invalid";
            return NULL;
        }
        req->demo_input_utf8 = mkstr(demo);
    }
    req->demo_output = get_wstr_checked(src, error);
    if (get_err(src) || get_avail(src) != 0) {
        win_launch_request_free(req);
        if (error && !*error)
            *error = "launch request is truncated or has trailing data";
        return NULL;
    }
    bool context_present = req->ctx->cwd || req->ctx->environment ||
        req->ctx->app_directory || flags;
    for (int i = 0; i < 26; i++)
        context_present |= req->ctx->drive_cwd[i] != NULL;
    if (!context_present) {
        win_launch_context_free(req->ctx);
        req->ctx = NULL;
    }
    char *why = NULL;
    if (!win_launch_request_validate(req, &why)) {
        sfree(why);
        win_launch_request_free(req);
        if (error)
            *error = "launch request is invalid";
        return NULL;
    }
    return req;
}
