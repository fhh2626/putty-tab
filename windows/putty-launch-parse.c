/*
 * Real tabbed-GUI command-line parser. putty.exe and tests link this
 * file; it is not a second copy of the decision logic.
 */
#include "putty.h"
#include "storage.h"
#include "putty-launch.h"
#ifdef PUTTY_TABBED_GUI
static bool arg_is(CmdlineArg *arg, const char *name)
{
    const char *s = cmdline_arg_to_str(arg);
    return s && !strcmp(s, name);
}

static bool aux_action(WinLaunchAction action)
{
    return action == WIN_LAUNCH_CLEANUP ||
        action == WIN_LAUNCH_SHOW_PGP_FINGERPRINTS ||
        action == WIN_LAUNCH_SHOW_HOST_CA;
}

static void launch_load_error_cb(const char *session_name)
{
    cmdline_error("Unable to load session \"%s\"", session_name);
}

WinLaunchRequest *putty_make_launch_request(CmdlineArgList *arglist,
                                            const char *raw_cmdline,
                                            char **local_error)
{
    if (local_error)
        *local_error = NULL;
    cmdline_load_error = launch_load_error_cb;
    settings_set_default_protocol(be_default_protocol);
    {
        const struct BackendVtable *vt =
            backend_vt_from_proto(be_default_protocol);
        settings_set_default_port(0);
        if (vt)
            settings_set_default_port(vt->default_port);
    }
    cmdline_cleanup();
    cmdline_reset_parse_state();
    Conf *conf = conf_new();
    do_defaults(NULL, conf);
    conf_launch_schema_init(conf);
    conf_set_int(conf, CONF_logtype, LGTYP_NONE);

    WinLaunchAction action = WIN_LAUNCH_SHOW_NEW_CONFIG;
    bool saw_option = false;
    bool special = false;
    char *demo_input = NULL;
    wchar_t *demo_output = NULL;
    char *raw_copy = dupstr(raw_cmdline ? raw_cmdline : "");
    char *p = handle_restrict_acl_cmdline_prefix(raw_copy);

    WinSpecialParse parsed = win_parse_special_cmdline(p, conf);
    if (parsed == WIN_SPECIAL_INVALID)
        cmdline_error("Invalid special launch argument");
    if (parsed == WIN_SPECIAL_SUCCESS) {
        special = true;
        saw_option = true;
    } else if (!*p) {
        /* No arguments after an optional adjacent &R prefix. */
    } else if (arglist) {
        size_t i = 0;
        while (i < arglist->nargs && arglist->args[i]) {
            CmdlineArg *arg = arglist->args[i];
            const char *s = cmdline_arg_to_str(arg);
            if (!s) {
                i++;
                continue;
            }
            if (!strcmp(s, "-cleanup")) {
                action = WIN_LAUNCH_CLEANUP;
                break;
            }
            if (!strcmp(s, "-pgpfp")) {
                action = WIN_LAUNCH_SHOW_PGP_FINGERPRINTS;
                break;
            }
            if (has_ca_config_box &&
                (!strcmp(s, "-host-ca") || !strcmp(s, "--host-ca") ||
                 !strcmp(s, "-host_ca") || !strcmp(s, "--host_ca"))) {
                action = WIN_LAUNCH_SHOW_HOST_CA;
                break;
            }
            if (!strcmp(s, "-demo-config-box")) {
                action = WIN_LAUNCH_DEMO_CONFIG;
                if (!arglist->args[i + 1])
                    cmdline_error("%s expects an output filename", s);
                Filename *fn = cmdline_arg_to_filename(arglist->args[++i]);
                demo_output = dupwcs(filename_to_wstr(fn));
                filename_free(fn);
                i++;
                saw_option = true;
                continue;
            }
            if (!strcmp(s, "-demo-terminal")) {
                action = WIN_LAUNCH_DEMO_TERMINAL;
                if (!arglist->args[i + 1] || !arglist->args[i + 2])
                    cmdline_error("%s expects input and output filenames", s);
                Filename *infn = cmdline_arg_to_filename(arglist->args[++i]);
                Filename *outfn = cmdline_arg_to_filename(arglist->args[++i]);
                demo_output = dupwcs(filename_to_wstr(outfn));
                filename_free(outfn);
                FILE *fp = f_open(infn, "rb", false);
                if (!fp) {
                    cmdline_error("can't open input file '%s'",
                                  filename_to_str(infn));
                }
                filename_free(infn);
                strbuf *data = strbuf_new();
                char buf[4096];
                int nread;
                while ((nread = (int)fread(buf, 1, sizeof(buf), fp)) > 0) {
                    if (data->len > WIN_LAUNCH_MAX_BYTES - (size_t)nread)
                        cmdline_error("demo input exceeds packet limit");
                    if (memchr(buf, 0, nread))
                        cmdline_error("demo input contains embedded NUL");
                    put_data(data, buf, nread);
                }
                if (ferror(fp))
                    cmdline_error("error reading demo input");
                fclose(fp);
                demo_input = dupstr(data->s);
                strbuf_free(data);
                i++;
                saw_option = true;
                continue;
            }
            CmdlineArg *next = arglist->args[i + 1];
            int used = cmdline_process_param(arg, next, 1, conf);
            if (used == -2)
                cmdline_error("option \"%s\" requires an argument", s);
            if (used == 2) {
                i += 2;
                saw_option = true;
                continue;
            }
            if (used == 1) {
                i++;
                saw_option = true;
                continue;
            }
            if (used == 0) {
                if (*s != '-')
                    cmdline_error("unexpected argument \"%s\"", s);
                cmdline_error("unknown option \"%s\"", s);
            }
            cmdline_error("unable to parse option \"%s\"", s);
        }
    }
    sfree(raw_copy);

    if (!aux_action(action) && action != WIN_LAUNCH_DEMO_TERMINAL &&
        action != WIN_LAUNCH_DEMO_CONFIG) {
        cmdline_run_saved(conf);
        action = win_launch_classify_main(
            special, conf_launchable(conf), saw_option, cmdline_host_ok(conf));
    }

    char *ctx_err = NULL;
    WinLaunchContext *ctx = NULL;
    if (!win_launch_context_capture(&ctx, cmdline_seen_legacy_charset(),
                                    restricted_acl() ||
                                    cmdline_seen_restrict_acl(), &ctx_err)) {
        if (local_error)
            *local_error = ctx_err ? ctx_err : dupstr("unable to capture the launch context");
        else
            sfree(ctx_err);
        if (demo_input) {
            smemclr(demo_input, strlen(demo_input));
            sfree(demo_input);
        }
        sfree(demo_output);
        cmdline_cleanup();
        conf_free(conf);
        cmdline_load_error = NULL;
        return NULL;
    }

    WinLaunchRequest *req = win_launch_request_new(action);
    char *id_err = NULL;
    if (!win_launch_request_assign_id(req, &id_err)) {
        if (local_error)
            *local_error = id_err;
        else
            sfree(id_err);
        win_launch_request_free(req);
        win_launch_context_free(ctx);
        if (demo_input) {
            smemclr(demo_input, strlen(demo_input));
            sfree(demo_input);
        }
        sfree(demo_output);
        cmdline_cleanup();
        conf_free(conf);
        cmdline_load_error = NULL;
        return NULL;
    }
    if (!aux_action(action))
        win_launch_request_set_conf(req, conf);
    req->password = cmdline_take_password();
    cmdline_cleanup();
    req->ctx = ctx;
    req->demo_input_utf8 = demo_input;
    req->demo_output = demo_output;
    conf_free(conf);
    cmdline_load_error = NULL;
    return req;
}
#endif

