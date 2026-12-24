/* Subprocess tests of the actual production parser and captured-path resolver.
 * Each child uses a random HKCU override. Fatal cmdline_error really exits;
 * the parent dismisses only dialogs belonging to that child process. */
#include "putty.h"
#include "storage.h"
#include "network.h"
#include "putty-launch.h"
#include <stdio.h>
#include <wchar.h>

static int failures;
#define CHECK(x, s) do { if (!(x)) { fprintf(stderr,"FAIL launch: %s\n",s); failures++; } } while(0)
static HKEY sandbox;
static char sandbox_name[160];
static char demo_fixture[MAX_PATH];
static void registry_end(void);
static void registry_start(void)
{
    uint8_t n[8]; CHECK(win_read_random(n,sizeof(n)),"registry nonce");
    snprintf(sandbox_name,sizeof(sandbox_name),"Software\\PuTTY-Parser-Test-%lu-%02x%02x%02x%02x%02x%02x%02x%02x",
        (unsigned long)GetCurrentProcessId(),n[0],n[1],n[2],n[3],n[4],n[5],n[6],n[7]);
    CHECK(RegCreateKeyExA(HKEY_CURRENT_USER,sandbox_name,0,NULL,0,KEY_ALL_ACCESS,NULL,&sandbox,NULL)==ERROR_SUCCESS,"create isolated registry");
    CHECK(RegOverridePredefKey(HKEY_CURRENT_USER,sandbox)==ERROR_SUCCESS,"override only child HKCU");
    atexit(registry_end);
}
static void registry_end(void)
{
    RegOverridePredefKey(HKEY_CURRENT_USER,NULL); RegCloseKey(sandbox);
    RegDeleteTreeA(HKEY_CURRENT_USER,sandbox_name);
    if(demo_fixture[0]) DeleteFileA(demo_fixture);
}
static WinLaunchRequest *parse(const char *raw, const char *const *argv)
{
    CmdlineArgList list; memset(&list,0,sizeof(list));
    for (size_t i=0; argv && argv[i]; i++) cmdline_arg_from_str(&list,argv[i]);
    sgrowarray(list.args,list.argssize,list.nargs); list.args[list.nargs++]=NULL;
    char *err=NULL;
    WinLaunchRequest *r=putty_make_launch_request(&list,raw,&err);
    CHECK(r && !err,"real parser returns request"); sfree(err);
    for(size_t i=0;i<list.nargs;i++) cmdline_arg_free(list.args[i]);
    sfree(list.args); return r;
}
static int parser_child(int id)
{
    registry_start();
    Conf *saved=conf_new(); do_defaults(NULL,saved);
    conf_set_str(saved,CONF_host,"saved.example");
    conf_set_int(saved,CONF_port,2201);
    conf_set_int(saved,CONF_protocol,PROT_SSH);
    char *err=save_settings("raw session with spaces",saved);
    CHECK(!err,"save isolated session"); sfree(err);
    if(id==0) {
        err=save_settings("Default Settings",saved); CHECK(!err,"save launchable defaults in sandbox");sfree(err);
        WinLaunchRequest *r=parse("",NULL);
        CHECK(r && r->action==WIN_LAUNCH_SHOW_NEW_CONFIG,"noargs always NEW"); win_launch_request_free(r);
    } else if(id==1 || id==2) {
        WinLaunchRequest *r=parse(id==1?"@raw session with spaces":"&R@raw session with spaces",NULL);
        CHECK(r && r->action==WIN_LAUNCH_OPEN_SESSION,"raw session / adjacent restrict prefix opens");
        Conf *c=NULL; CHECK(win_launch_request_load_conf(r,&c,&err),"decode parsed conf");
        CHECK(!strcmp(conf_get_str(c,CONF_host),"saved.example") && conf_get_int(c,CONF_port)==2201,"exact saved session replay");
        conf_free(c); win_launch_request_free(r);
    } else if(id==3) {
        const char *args[]={"-P","2299","-load","raw session with spaces",NULL};
        WinLaunchRequest *r=parse("-P 2299 -load x",args);
        Conf *c=NULL; CHECK(win_launch_request_load_conf(r,&c,&err),"decode option replay");
        CHECK(conf_get_int(c,CONF_port)==2299,"saved option replay overrides loaded session");
        conf_free(c); win_launch_request_free(r);
    } else if(id>=4 && id<=8) {
        strbuf *wire=strbuf_new(); conf_serialise(BinarySink_UPCAST(wire),saved);
        if(id==5) put_byte(wire,0x55);
        HANDLE map=CreateFileMappingW(INVALID_HANDLE_VALUE,NULL,PAGE_READWRITE,0,(DWORD)wire->len,NULL);
        void *v=MapViewOfFile(map,FILE_MAP_WRITE,0,0,wire->len); memcpy(v,wire->s,wire->len); UnmapViewOfFile(v);
        char raw[160]; snprintf(raw,sizeof(raw),"%s&%p:%zu%s",id==4?"&R":"",map,
            id==7?(size_t)WIN_LAUNCH_MAX_BYTES+1:id==8?wire->len-1:wire->len,id==6?"garbage":"");
        WinLaunchRequest *r=parse(raw,NULL);
        CHECK(id==4 && r && r->action==WIN_LAUNCH_OPEN_SESSION,"strict mapping launch accepted only when exact");
        CHECK(!GetHandleInformation(map,(LPDWORD)&id),"launcher closes mapping handle");
        win_launch_request_free(r); strbuf_free(wire);
    } else if(id==9) parse("@missing session",NULL);
    else if(id==10) { const char *a[]={"-P",NULL}; parse("-P",a); }
    else if(id==11) { const char *a[]={"-unknown-option",NULL}; parse("-unknown-option",a); }
    else if(id==12) { const char *a[]={"-demo-terminal","missing-input-file","out.png",NULL}; parse("-demo-terminal missing-input-file out.png",a); }
    else if(id==13) {
        conf_set_str(saved,CONF_host,""); err=save_settings("incomplete",saved);CHECK(!err,"save incomplete");sfree(err);
        WinLaunchRequest *r=parse("@incomplete",NULL);
        CHECK(r && r->action==WIN_LAUNCH_SHOW_PREFILLED_CONFIG,"valid incomplete special is PREFILLED");win_launch_request_free(r);
    } else if(id==14 || id==15 || id==16) {
        char tmp[MAX_PATH],name[MAX_PATH];GetTempPathA(lenof(tmp),tmp);GetTempFileNameA(tmp,"ptp",0,name);
        strcpy(demo_fixture,name); /* atexit also cleans fatal-parser cases */
        FILE *f=fopen(name,"wb");CHECK(f,"create demo fixture");
        if(id==14) { const char data[]={ 'a',0,'b' };fwrite(data,1,sizeof(data),f); }
        else if(id==15) { char data[4096];memset(data,'x',sizeof(data));for(size_t i=0;i<=WIN_LAUNCH_MAX_BYTES/sizeof(data);i++)fwrite(data,1,sizeof(data),f); }
        else fputs("demo data",f);
        fclose(f);
        const char *a[]={"-demo-terminal",name,"out.png",NULL};
        WinLaunchRequest *r=parse("-demo-terminal input out.png",a);
        CHECK(id==16 && r && r->action==WIN_LAUNCH_DEMO_TERMINAL && !strcmp(r->demo_input_utf8,"demo data"),"actual valid demo input");
        win_launch_request_free(r);DeleteFileA(name);
    } else if(id==17) parse("&this-is-not-a-handle",NULL);
    else if(id==18) {
        const char *a[]={"-load","nonexistent session 12345",NULL};
        parse("-load nonexistent",a);
    } else if(id==19) {
        /* What WinSCP runs: an exported session, a password file, and a
         * custom command that changes to the directory it is showing. */
        err=save_settings("WinSCP temporary session",saved); CHECK(!err,"save WinSCP session"); sfree(err);
        char tmp[MAX_PATH],cmdfile[MAX_PATH],pwfile[MAX_PATH];GetTempPathA(lenof(tmp),tmp);
        GetTempFileNameA(tmp,"ptm",0,cmdfile);GetTempFileNameA(tmp,"ptw",0,pwfile);
        const char *command="cd \"/srv/some dir/\" ; /bin/bash --login\n";
        FILE *f=fopen(cmdfile,"w");CHECK(f,"create command file");fputs(command,f);fclose(f);
        f=fopen(pwfile,"w");CHECK(f,"create password file");fputs("secret\n",f);fclose(f);
        const char *a[]={"-load","WinSCP temporary session","-pwfile",pwfile,"-t","-m",cmdfile,NULL};
        WinLaunchRequest *r=parse("-load x",a);
        DeleteFileA(cmdfile);DeleteFileA(pwfile);
        CHECK(r && r->action==WIN_LAUNCH_OPEN_SESSION,"WinSCP launch opens a session");
        strbuf *wire=strbuf_new();
        CHECK(win_launch_request_encode(r,wire,&err),"WinSCP launch can be forwarded");
        if(err) fprintf(stderr,"%s\n",err);
        sfree(err);
        const char *why=NULL;
        WinLaunchRequest *d=win_launch_request_decode(wire->u,wire->len,&why);
        CHECK(d,"forwarded WinSCP launch decodes");
        if(why) fprintf(stderr,"%s\n",why);
        Conf *c=NULL;
        if(d && win_launch_request_load_conf(d,&c,&err)) {
            CHECK(!strcmp(conf_get_str(c,CONF_host),"saved.example") && conf_get_int(c,CONF_port)==2201,"WinSCP host and port kept");
            CHECK(!strcmp(conf_get_str_ambi(c,CONF_remote_cmd,NULL),command),"WinSCP remote directory command kept");
            CHECK(!conf_get_bool(c,CONF_nopty),"-t keeps the terminal");
            CHECK(d->password && !strcmp(d->password,"secret"),"WinSCP password kept");
            conf_free(c);
        } else CHECK(false,"forwarded WinSCP conf loads");
        if(d) win_launch_request_free(d);
        win_launch_request_free(r); strbuf_free(wire);
    }
    conf_free(saved); return failures?2:0;
}
static BOOL CALLBACK dismiss(HWND hwnd, LPARAM value)
{
    DWORD pid=0; GetWindowThreadProcessId(hwnd,&pid);
    if(pid==(DWORD)value) {
        wchar_t kind[40]; GetClassNameW(hwnd,kind,lenof(kind));
        if(!wcscmp(kind,L"#32770")) {
            HWND ok=GetDlgItem(hwnd,IDOK);
            if(ok) PostMessage(ok,BM_CLICK,0,0);
            else PostMessage(hwnd,WM_CLOSE,0,0);
        }
    }
    return TRUE;
}
static DWORD child(const wchar_t *arguments, const wchar_t *cwd, void *env)
{
    wchar_t exe[32768]; GetModuleFileNameW(NULL,exe,lenof(exe));
    wchar_t *cmd=snewn(wcslen(exe)+wcslen(arguments)+5,wchar_t);
    swprintf(cmd,wcslen(exe)+wcslen(arguments)+5,L"\"%s\" %s",exe,arguments);
    STARTUPINFOW si; PROCESS_INFORMATION pi; memset(&si,0,sizeof(si)); si.cb=sizeof(si);
    BOOL ok=CreateProcessW(exe,cmd,NULL,NULL,FALSE,env?CREATE_UNICODE_ENVIRONMENT:0,env,cwd,&si,&pi);
    sfree(cmd); CHECK(ok,"spawn own test child"); if(!ok)return 99;
    ULONGLONG deadline=GetTickCount64()+10000;
    while(WaitForSingleObject(pi.hProcess,10)==WAIT_TIMEOUT && GetTickCount64()<deadline)
        EnumWindows(dismiss,(LPARAM)pi.dwProcessId);
    DWORD code=99;
    if(WaitForSingleObject(pi.hProcess,0)!=WAIT_OBJECT_0) { TerminateProcess(pi.hProcess,98); CHECK(false,"bounded child wait"); }
    GetExitCodeProcess(pi.hProcess,&code); CloseHandle(pi.hThread); CloseHandle(pi.hProcess); return code;
}
int test_launch_integration_child(int id) { return parser_child(id); }
int test_launch_helper_child(void)
{
    CmdlineArgList *args=cmdline_arg_list_from_GetCommandLineW();
    Filename *file=cmdline_arg_to_filename(args->args[1]);
    FILE *fp=f_open(file,"wb",false);
    if(!fp) return 3;
    wchar_t cwd[32768], value[256]={0};
    GetCurrentDirectoryW(lenof(cwd),cwd);
    GetEnvironmentVariableW(L"PUTTY_HELPER_TEST",value,lenof(value));
    fwrite(cwd,sizeof(wchar_t),wcslen(cwd)+1,fp);
    fwrite(value,sizeof(wchar_t),wcslen(value)+1,fp);
    const wchar_t *command=GetCommandLineW();
    fwrite(command,sizeof(wchar_t),wcslen(command)+1,fp);
    for (size_t i = 0; args->args[i]; i++) {
        wchar_t *arg = dup_mb_to_wc(CP_UTF8, cmdline_arg_to_utf8(args->args[i]));
        fwrite(arg,sizeof(wchar_t),wcslen(arg)+1,fp);
        sfree(arg);
    }
    fclose(fp); filename_free(file); cmdline_arg_list_free(args);return 0;
}
static void dummy_eventlog(LogPolicy *lp, const char *s) { (void)lp; (void)s; }
static int dummy_askappend(LogPolicy *lp, Filename *fn, void (*cb)(void *, int), void *ctx) { (void)lp; (void)fn; (void)cb; (void)ctx; return 0; }
static void dummy_logerror(LogPolicy *lp, const char *s) { (void)lp; (void)s; }
static const LogPolicyVtable dummy_lp_vt = {
    .eventlog = dummy_eventlog,
    .askappend = dummy_askappend,
    .logging_error = dummy_logerror,
    .verbose = null_lp_verbose_no,
};
static LogPolicy dummy_lp = { &dummy_lp_vt };

static void helper_tests(void)
{
    static wchar_t tmp[32768],base[32768],cwd[32768],tool[32768],report[32768],self[32768];
    static wchar_t before[32768];GetCurrentDirectoryW(lenof(before),before);
    GetTempPathW(lenof(tmp),tmp);
    swprintf(base,lenof(base),L"%sPuTTY-helper-%lu-%llu",tmp,GetCurrentProcessId(),GetTickCount64());
    CHECK(CreateDirectoryW(base,NULL),"create helper temp directory");
    swprintf(cwd,lenof(cwd),L"%s\\caller-\x4e2d",base);
    CHECK(CreateDirectoryW(cwd,NULL),"create Unicode caller cwd");
    swprintf(tool,lenof(tool),L"%s\\space helper.exe",cwd);
    swprintf(report,lenof(report),L"%s\\report.bin",cwd);
    GetModuleFileNameW(NULL,self,lenof(self));
    CHECK(CopyFileW(self,tool,TRUE),"copy real helper executable");
    /* Captured relative PATH is resolved against caller cwd, not this process. */
    const wchar_t env[]=L"PATH=.\0PUTTY_HELPER_TEST=caller-\x4e2d\0\0";
    static wchar_t command[32768];
    swprintf(command,lenof(command),L"\"space helper\" --helper-child \"%s\" \"argument-\x4e2d\"",report);
    wchar_t *resolved=win_resolve_helper(base,cwd,env,command);
    CHECK(resolved && !wcscmp(resolved,tool),"exact quoted helper .exe resolution");
    if(resolved) {
        wchar_t *mutable=dupwcs(command);
        STARTUPINFOW si;PROCESS_INFORMATION pi;memset(&si,0,sizeof(si));si.cb=sizeof(si);
        BOOL ok=CreateProcessW(resolved,mutable,NULL,NULL,FALSE,CREATE_UNICODE_ENVIRONMENT,(void *)env,cwd,&si,&pi);
        CHECK(ok,"real helper CreateProcessW with explicit application/captured Unicode context");
        if(ok) {
            CHECK(WaitForSingleObject(pi.hProcess,10000)==WAIT_OBJECT_0,"real helper bounded completion");
            DWORD code;GetExitCodeProcess(pi.hProcess,&code);CHECK(code==0,"helper success");
            CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
            FILE *fp=_wfopen(report,L"rb");CHECK(fp,"helper report exists");
            if(fp) {
                static wchar_t data[65536];size_t n=fread(data,sizeof(wchar_t),lenof(data)-1,fp);data[n]=0;fclose(fp);
                CHECK(!wcscmp(data,cwd),"real helper exact Unicode cwd");
                const wchar_t *v=data+wcslen(data)+1;
                CHECK(!wcscmp(v,L"caller-\x4e2d"),"real helper captured Unicode environment");
                CHECK(!wcscmp(v+wcslen(v)+1,command),"original Unicode command line unchanged");
            }
        }
        sfree(mutable);sfree(resolved);
    }
    /* Exercise the real production subprocess entry, not a copied wrapper. */
    DeleteFileW(report);
    WinLaunchContext context;memset(&context,0,sizeof(context));
    context.cwd=cwd;context.app_directory=base;context.environment=(wchar_t *)env;
    context.drive_cwd[(cwd[0]|32)-L'a']=cwd;
    const wchar_t *candidates[] = {L"\x00e9", L"\x4e2d", L"\x0416", L"\x03a9"};
    char *acp_arg = NULL;
    wchar_t *wide_arg = NULL;
    for (size_t i=0; i<lenof(candidates); i++) {
        char *candidate = dup_wc_to_mb(CP_ACP, candidates[i], "?");
        wchar_t *roundtrip = dup_mb_to_wc(CP_ACP, candidate);
        if (!wcscmp(roundtrip, candidates[i])) {
            acp_arg = candidate; wide_arg = roundtrip; break;
        }
        sfree(candidate); sfree(roundtrip);
    }
    CHECK(acp_arg != NULL, "find non-ASCII argument representable in active ACP");
    if (!acp_arg) { acp_arg=dupstr("fallback"); wide_arg=dupwcs(L"fallback"); }
    char *proxy_command=dupprintf("\"space helper\" --helper-child report.bin \"quoted spaces\" %s", acp_arg);
    wchar_t *expected_command=dup_mb_to_wc(CP_ACP,proxy_command);
    sk_init();
    Socket *socket=platform_start_subprocess_with_ctx(proxy_command,nullplug,"test",NULL,&context);
    CHECK(!sk_socket_error(socket),"real production helper subprocess starts");
    ULONGLONG deadline=GetTickCount64()+10000;
    bool reported=false;
    while(GetTickCount64()<deadline && !reported) {
        FILE *fp=_wfopen(report,L"rb");
        if(fp) {
            static wchar_t data[65536];size_t n=fread(data,sizeof(wchar_t),lenof(data)-1,fp);data[n]=0;fclose(fp);
            const wchar_t *v=data+wcslen(data)+1;
            if(n>wcslen(cwd)+wcslen(L"caller-\x4e2d")+4) {
                const wchar_t *cmd=v+wcslen(v)+1;
                const wchar_t *a0=cmd+wcslen(cmd)+1;
                const wchar_t *a1=a0+wcslen(a0)+1;
                const wchar_t *a2=a1+wcslen(a1)+1;
                const wchar_t *a3=a2+wcslen(a2)+1;
                if (a3 < data+n) {
                    reported=a3+wcslen(a3)+1 == data+n && !wcscmp(data,cwd) &&
                        !wcscmp(v,L"caller-\x4e2d") && !wcscmp(cmd,expected_command) &&
                        !wcscmp(a0,L"--helper-child") && !wcscmp(a1,L"report.bin") &&
                        !wcscmp(a2,L"quoted spaces") && !wcscmp(a3,wide_arg);
                }
            }
        }
        if(!reported)Sleep(10);
    }
    CHECK(reported,"production subprocess preserves Unicode cwd/env and exact four parsed ACP arguments");
    sk_close(socket);
    sfree(expected_command); sfree(proxy_command); sfree(acp_arg); sfree(wide_arg);
    static wchar_t historic_report[32768];swprintf(historic_report,lenof(historic_report),L"%s\\historic.bin",base);
    char *acp_self=dup_wc_to_mb(CP_ACP,self,"");
    char *acp_report=dup_wc_to_mb(CP_ACP,historic_report,"");
    char *historic_command=dupprintf("\"%s\" --helper-child \"%s\" historic",acp_self,acp_report);
    socket=platform_start_subprocess_with_ctx(historic_command,nullplug,"test",NULL,NULL);
    CHECK(!sk_socket_error(socket),"NULL context historical subprocess API starts");
    reported=false;deadline=GetTickCount64()+10000;
    while(GetTickCount64()<deadline && !reported) {
        FILE *fp=_wfopen(historic_report,L"rb");
        if(fp) {
            static wchar_t data[65536];size_t n=fread(data,sizeof(wchar_t),lenof(data)-1,fp);data[n]=0;fclose(fp);
            reported=n>wcslen(before) && !wcscmp(data,before);
        }
        if(!reported)Sleep(10);
    }
    CHECK(reported,"NULL context retains process cwd");
    sk_close(socket);sk_cleanup();
    sfree(historic_command);sfree(acp_self);sfree(acp_report);DeleteFileW(historic_report);
    swprintf(command,lenof(command),L"%s --helper-child x",tool);
    resolved=win_resolve_helper(base,cwd,env,command);
    CHECK(resolved && !wcscmp(resolved,tool),"progressive unquoted executable containing spaces");sfree(resolved);
    static wchar_t extensionless[32768];wcscpy(extensionless,tool);extensionless[wcslen(extensionless)-4]=0;
    HANDLE f=CreateFileW(extensionless,GENERIC_WRITE,0,NULL,CREATE_NEW,0,NULL);CHECK(f!=INVALID_HANDLE_VALUE,"extensionless decoy");if(f!=INVALID_HANDLE_VALUE)CloseHandle(f);
    resolved=win_resolve_helper(base,cwd,env,L"\"space helper\" arg");
    CHECK(resolved && !wcscmp(resolved,tool),".exe wins over extensionless file");sfree(resolved);
    resolved=win_resolve_helper(base,cwd,env,L"\"space helper.\" arg");
    static wchar_t dotted[32768];swprintf(dotted,lenof(dotted),L"%s.",extensionless);
    if(!resolved || wcscmp(resolved,dotted)) fwprintf(stderr,L"trailing-dot resolved=%s expected=%s\n",resolved?resolved:L"(null)",dotted);
    CHECK(resolved && !wcscmp(resolved,dotted),"explicit trailing dot is kept without .exe");sfree(resolved);
    static wchar_t prefix[32768];swprintf(prefix,lenof(prefix),L"%s\\space.exe",cwd);
    CHECK(CopyFileW(self,prefix,TRUE),"create earlier progressive candidate");
    swprintf(command,lenof(command),L"%s --helper-child x",tool);
    resolved=win_resolve_helper(base,cwd,env,command);
    CHECK(resolved && !wcscmp(resolved,prefix),"Windows first progressive candidate wins");sfree(resolved);DeleteFileW(prefix);
    static wchar_t drive_env[32768];swprintf(drive_env,lenof(drive_env),L"=%c:=%s",cwd[0],cwd);
    size_t envlen=wcslen(drive_env);drive_env[envlen+1]=0;
    wchar_t drive_command[100];swprintf(drive_command,lenof(drive_command),L"\"%c:space helper\" arg",cwd[0]);
    /* The caller is on another drive, wherever the temp directory is. */
    const wchar_t *elsewhere=(cwd[0]|32)==L'c' ? L"D:\\different-caller" : L"C:\\different-caller";
    resolved=win_resolve_helper(base,elsewhere,drive_env,drive_command);
    CHECK(resolved && !wcscmp(resolved,tool),"helper drive-relative uses captured per-drive cwd");sfree(resolved);
    const wchar_t *captured_drives[26]={0};captured_drives[(cwd[0]|32)-L'a']=cwd;
    resolved=win_resolve_helper_with_drives(base,elsewhere,NULL,captured_drives,drive_command);
    CHECK(resolved && !wcscmp(resolved,tool),"explicit launch context per-drive cwd does not require environment entries");sfree(resolved);
    const wchar_t relative_env[]=L"PATH=caller-\x4e2d\0\0";
    resolved=win_resolve_helper(base,base,relative_env,L"\"space helper\" arg");
    CHECK(resolved && !wcscmp(resolved,tool),"captured relative PATH directory exact result");sfree(resolved);
    swprintf(drive_env,lenof(drive_env),L"PATH=%s",cwd+2);
    envlen=wcslen(drive_env);drive_env[envlen+1]=0;
    resolved=win_resolve_helper(base,base,drive_env,L"\"space helper\" arg");
    CHECK(resolved && !wcscmp(resolved,tool),"captured root-relative PATH directory exact result");sfree(resolved);
    resolved=win_resolve_helper(base,cwd,env,L".\\missing\\space helper arg");
    CHECK(!resolved,"qualified missing helper never PATH fallback");sfree(resolved);
    resolved=win_resolve_helper(base,base,env,L"space-helper-missing");
    CHECK(!resolved,"missing helper not shell/PATHEXT resolved");sfree(resolved);
    /* Production test for S1: preconn_close & failure handling in new_main_connection */
    {
        sk_init();
        Conf *pconf = conf_new();
        do_defaults(NULL, pconf);
        conf_set_str(pconf, CONF_pre_connect_command, "C:\\nonexistent_random_dir_12345\\missing_helper.exe");
        LogContext *tlog = log_init(&dummy_lp, pconf);
        SockAddr *saddr = sk_nonamelookup("127.0.0.1");
        Socket *msock = new_main_connection(saddr, "127.0.0.1", 22, false, false, false, false, nullplug, pconf, NULL, tlog);
        CHECK(msock != NULL, "new_main_connection returns socket on pre-connect helper launch failure");
        const char *sock_err = sk_socket_error(msock);
        CHECK(sock_err != NULL, "new_main_connection reports error when pre-connect helper missing");
        sk_close(msock);
        log_free(tlog);
        conf_free(pconf);
        sk_cleanup();
    }
    static wchar_t after[32768];GetCurrentDirectoryW(lenof(after),after);
    CHECK(!wcscmp(before,after),"resolver and subprocess never mutate parent cwd");
    DeleteFileW(report);DeleteFileW(extensionless);DeleteFileW(tool);RemoveDirectoryW(cwd);RemoveDirectoryW(base);
}
int test_launch_integration(void)
{
    /* Test win_launch_request_validate on WIN_LAUNCH_DEMO_TERMINAL with NULL demo_input_utf8 */
    {
        Conf *schema_defaults = conf_new();
        do_defaults(NULL, schema_defaults);
        conf_launch_schema_init(schema_defaults);
        conf_free(schema_defaults);

        WinLaunchRequest *req = win_launch_request_new(WIN_LAUNCH_DEMO_TERMINAL);
        char *id_err = NULL;
        win_launch_request_assign_id(req, &id_err);
        sfree(id_err);
        Conf *conf = conf_new();
        do_defaults(NULL, conf);
        win_launch_request_set_conf(req, conf);
        conf_free(conf);
        char *val_err = NULL;
        bool valid = win_launch_request_validate(req, &val_err);
        CHECK(!valid, "WIN_LAUNCH_DEMO_TERMINAL without input must fail validate");
        CHECK(val_err && strstr(val_err, "demo terminal input is missing"), "validate gives missing demo input error");
        sfree(val_err);
        win_launch_request_free(req);
    }
    for(int id=0;id<=19;id++) {
        wchar_t args[80]; _snwprintf(args,lenof(args),L"--parser-child %d",id);
        DWORD code=child(args,NULL,NULL);
        DWORD expected=(id>=5 && id<=12) || id==14 || id==15 || id==17 || id==18 ? 1 : 0;
        if(code!=expected) fprintf(stderr,"parser case %d exited %lu\n",id,(unsigned long)code);
        CHECK(code==expected,"production parser subprocess exit status");
    }
    const wchar_t *drives[26]={0}; drives[3]=L"D:\\captured\\drive";
    wchar_t *p=win_launch_path(L"C:\\caller\\cwd",drives,L"D:file");
    CHECK(!wcscmp(p,L"D:\\captured\\drive\\file"),"captured per-drive exact path");sfree(p);
    p=win_launch_path(L"C:\\caller\\cwd",NULL,L"D:file");
    CHECK(!wcscmp(p,L"D:\\file"),"missing per-drive uses drive root");sfree(p);
    p=win_launch_path(L"\\\\server\\share\\caller",NULL,L"\\root\\file");
    CHECK(!wcscmp(p,L"\\\\server\\share\\root\\file"),"UNC caller root-relative exact path");sfree(p);
    helper_tests();
    printf("production parser/path/helper: %d failures\n",failures);return failures?1:0;
}
