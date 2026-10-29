#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "putty.h"
#include "putty-launch.h"

const struct BackendVtable *const backends[] = { NULL };
void add_session_to_jumplist(const char *sessionname) { (void)sessionname; }
void remove_session_from_jumplist(const char *sessionname) { (void)sessionname; }
void clear_jumplist(void) {}
void nonfatal(const char *fmt, ...) { (void)fmt; }

void modalfatalbox(const char *p, ...)
{
    va_list ap;
    fprintf(stderr, "FATAL ERROR: ");
    va_start(ap, p);
    vfprintf(stderr, p, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static int failures = 0;

static void expect(int cond, const char *name)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", name);
        failures++;
    }
}

int main(void)
{
    expect(win_launch_classify_main(true, true, false, false) ==
           WIN_LAUNCH_OPEN_SESSION, "special launchable opens");
    expect(win_launch_classify_main(true, false, false, false) ==
           WIN_LAUNCH_SHOW_PREFILLED_CONFIG, "special unlaunchable is prefilled");
    expect(win_launch_classify_main(false, false, false, true) ==
           WIN_LAUNCH_SHOW_NEW_CONFIG, "no arguments stay on the new-config dialog");
    expect(win_launch_classify_main(false, true, true, true) ==
           WIN_LAUNCH_OPEN_SESSION, "ordinary host opens");
    expect(win_launch_classify_main(false, false, true, false) ==
           WIN_LAUNCH_SHOW_PREFILLED_CONFIG, "incomplete options stay prefilled");
    WinLaunchRequest *req = win_launch_request_new(WIN_LAUNCH_OPEN_SESSION);
    memset(req->request_id, 0x5a, sizeof(req->request_id));
    req->password = dupstr("secret");
    req->ctx = snew(WinLaunchContext);
    memset(req->ctx, 0, sizeof(*req->ctx));
    req->ctx->cwd = dupwcs(L"C:\\work");
    req->ctx->cwd_utf8 = dupstr("C:\\work");
    req->ctx->app_directory = dupwcs(L"C:\\app\\");
    req->ctx->environment_wchars = 5;
    req->ctx->environment = snewn(5, wchar_t);
    req->ctx->environment[0] = L'A';
    req->ctx->environment[1] = L'=';
    req->ctx->environment[2] = L'B';
    req->ctx->environment[3] = 0;
    req->ctx->environment[4] = 0;
    req->ctx->legacy_charset = true;
    Conf *conf = conf_new();
    do_defaults(NULL, conf);
    conf_launch_schema_init(conf);
    conf_set_str(conf, CONF_host, "example.test");
    conf_set_int(conf, CONF_port, 22);
    win_launch_request_set_conf(req, conf);
    conf_free(conf);

    strbuf *wire = strbuf_new();
    char *encode_err = NULL;
    {
        Conf *empty = conf_new();
        char *missing = NULL;
        expect(!conf_validate_for_launch(empty, &missing),
               "incomplete conf is rejected");
        sfree(missing);
        conf_free(empty);
    }
    expect(win_launch_request_encode(req, wire, &encode_err), "encode succeeds");
    if (encode_err)
        fprintf(stderr, "encode: %s\n", encode_err);
    sfree(encode_err);
    const char *err = NULL;
    WinLaunchRequest *back = win_launch_request_decode(wire->u, wire->len, &err);
    expect(back != NULL, "round trip decodes");
    if (back) {
        expect(back->action == WIN_LAUNCH_OPEN_SESSION, "action preserved");
        expect(back->password && !strcmp(back->password, "secret"), "password preserved");
        expect(back->ctx && back->ctx->legacy_charset, "legacy flag preserved");
        expect(back->ctx->cwd && !wcscmp(back->ctx->cwd, L"C:\\work"), "cwd preserved");
        expect(back->conf_wire && back->conf_wire->len == req->conf_wire->len,
               "conf blob preserved");
        Conf *loaded = NULL;
        char *load_err = NULL;
        expect(win_launch_request_load_conf(back, &loaded, &load_err),
               "conf loads");
        if (load_err)
            fprintf(stderr, "load: %s\n", load_err);
        sfree(load_err);
        if (loaded) {
            expect(!strcmp(conf_get_str(loaded, CONF_host), "example.test"),
                   "host preserved");
            conf_free(loaded);
        }
        expect(memcmp(back->request_id, req->request_id, 16) == 0, "id preserved");
    }

    if (wire->len > 0) {
        unsigned char *bad = snewn(wire->len, unsigned char);
        memcpy(bad, wire->u, wire->len);
        bad[wire->len - 1] ^= 0xff;
        const char *bad_err = NULL;
        WinLaunchRequest *rejected = win_launch_request_decode(bad, wire->len, &bad_err);
        expect(rejected == NULL, "corrupt tail is rejected");
        sfree(bad);
    }
    for (size_t trim = 1; trim <= 32 && trim < wire->len; trim++) {
        const char *truncated_err = NULL;
        WinLaunchRequest *truncated = win_launch_request_decode(
            wire->u, wire->len - trim, &truncated_err);
        expect(truncated == NULL, "true truncated packet is rejected");
        win_launch_request_free(truncated);
    }
    {
        Conf *badconf = conf_new();
        do_defaults(NULL, badconf);
        conf_set_int(badconf, CONF_protocol, PROTOCOL_LIMIT + 10);
        WinLaunchRequest *invalid = win_launch_request_new(WIN_LAUNCH_OPEN_SESSION);
        win_launch_request_set_conf(invalid, badconf);
        Conf *output = conf_copy(badconf), *original = output;
        char *why = NULL;
        expect(!win_launch_request_load_conf(invalid, &output, &why),
               "unsupported GUI protocol rejected without cleanup_exit");
        expect(output == original, "failed load leaves output ownership unchanged");
        sfree(why);
        conf_free(output);
        conf_free(badconf);
        win_launch_request_free(invalid);
    }
    const char *short_err = NULL;
    expect(win_launch_request_decode("nope", 4, &short_err) == NULL,
           "short packet is rejected");

    wchar_t *abs = win_launch_absolutise(req->ctx, L"notes.txt");
    expect(abs && !wcscmp(abs, L"C:\\work\\notes.txt"), "relative path uses exact caller cwd");
    sfree(abs);
    wchar_t *unc = win_launch_absolutise(req->ctx, L"\\\\server\\share\\k");
    expect(unc && !wcscmp(unc, L"\\\\server\\share\\k"), "UNC path is unchanged");
    sfree(unc);

    win_launch_request_free(back);
    win_launch_request_free(req);
    strbuf_free(wire);
    if (failures) {
        fprintf(stderr, "%d launch-packet checks failed\n", failures);
        return 1;
    }
    return 0;
}
