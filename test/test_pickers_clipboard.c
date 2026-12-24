/* Regression tests of the production picker registry/STA, real common-dialog
 * cancellation, production colour handler (including EN_CHANGE), and mailbox. */
#include <stdio.h>
#include <string.h>
#include "putty.h"
#include "dialog.h"
#include "putty-app.h"
#include "putty-picker-test.h"
#include "putty-admission.h"
#include "win-gui-seat.h"
#include <shobjidl.h>
static int failures, callbacks, notices, values, actions, pastes;
static WinGuiSeat *test_seat;
#define CHECK(c,s) do { if (!(c)) { fprintf(stderr,"FAIL: %s (line %d)\n",s,__LINE__); failures++; } } while (0)
static void pump(WinApp *app)
{
    MSG msg;
    for (int n=0;n<100 && PeekMessageW(&msg,NULL,0,0,PM_REMOVE);n++)
        if (msg.message != WM_QUIT) win_app_dispatch_message(app,&msg);
    win_picker_collect(app); win_app_collect_clipboard(app); win_app_drain(app);
}
static LRESULT CALLBACK test_proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp)
{
    struct dlgparam *dp=(void *)GetWindowLongPtrW(hwnd,GWLP_USERDATA);
    if (msg == WM_COMMAND && dp) {
        winctrl_handle_command(dp,msg,wp,lp); return 0;
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}
static HWND make_dialog(struct dlgparam *dp)
{
    WNDCLASSW wc; memset(&wc,0,sizeof(wc)); wc.hInstance=hinst;
    wc.lpfnWndProc=test_proc; wc.lpszClassName=L"PuTTYPickerTestConsumer";
    RegisterClassW(&wc);
    HWND hwnd=CreateWindowW(wc.lpszClassName,L"Own test consumer",WS_OVERLAPPEDWINDOW,
                            0,0,600,500,NULL,NULL,hinst,NULL);
    SetWindowLongPtrW(hwnd,GWLP_USERDATA,(LONG_PTR)dp); dp->hwnd=hwnd; return hwnd;
}
static HWND native_dialog;
static BOOL CALLBACK find_native(HWND hwnd,LPARAM lp)
{
    (void)lp;
    DWORD pid; GetWindowThreadProcessId(hwnd,&pid);
    wchar_t cls[80]; GetClassNameW(hwnd,cls,lenof(cls));
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && !wcscmp(cls,L"#32770")) {
        HWND owner=GetWindow(hwnd,GW_OWNER);
        GetClassNameW(owner,cls,lenof(cls));
        if (!wcscmp(cls,L"PuTTYPickerWorker")) { native_dialog=hwnd; return FALSE; }
    }
    return TRUE;
}
static HWND wait_native(WinApp *app)
{
    DWORD start=GetTickCount();
    do {
        native_dialog=NULL; EnumWindows(find_native,0);
        if (native_dialog) return native_dialog;
        pump(app); Sleep(5);
    } while (GetTickCount()-start < 5000);
    return NULL;
}
static bool wait_gone(WinApp *app,HWND hwnd)
{
    DWORD start=GetTickCount();
    /* The shell can retain a hidden IFileDialog HWND after Close/Release. */
    while (IsWindow(hwnd) && IsWindowVisible(hwnd) && GetTickCount()-start < 5000) { pump(app); Sleep(5); }
    return !IsWindow(hwnd) || !IsWindowVisible(hwnd);
}
static void notice(const char *title,const char *text)
{ (void)title; (void)text; notices++; }
static void callback(dlgcontrol *ctrl,dlgparam *dp,void *data,int event)
{
    (void)ctrl;(void)dp;(void)data;
    if (event == EVENT_CALLBACK) callbacks++;
    if (event == EVENT_VALCHANGE) values++;
    if (event == EVENT_ACTION) actions++;
}
static struct WinPickerResult result_for(WinPickerIdentity id)
{
    struct WinPickerResult r; memset(&r,0,sizeof(r)); r.identity=id;
    r.kind=id.kind; r.ctrl_id=id.ctrl_id; r.picker_gen=id.panel_generation;
    r.ok=true; r.colour_index=0; r.r=17; r.g=29; r.b=43; return r;
}
static wchar_t option_name[260], option_folder[1024], option_ext[30], option_pattern[30];
static UINT option_count, option_index;
static DWORD option_flags;
static HRESULT STDMETHODCALLTYPE capture_types(IFileDialog *d,UINT n,const COMDLG_FILTERSPEC *f)
{ (void)d; option_count=n; wcscpy(option_pattern,f[0].pszSpec); return S_OK; }
static HRESULT STDMETHODCALLTYPE capture_index(IFileDialog *d,UINT n)
{ (void)d; option_index=n; return S_OK; }
static HRESULT STDMETHODCALLTYPE capture_ext(IFileDialog *d,LPCWSTR ext)
{ (void)d; wcscpy(option_ext,ext); return S_OK; }
static HRESULT STDMETHODCALLTYPE capture_getopts(IFileDialog *d,DWORD *opts)
{ (void)d; *opts=FOS_OVERWRITEPROMPT; return S_OK; }
static HRESULT STDMETHODCALLTYPE capture_setopts(IFileDialog *d,DWORD opts)
{ (void)d; option_flags=opts; return S_OK; }
static HRESULT STDMETHODCALLTYPE capture_name(IFileDialog *d,LPCWSTR name)
{ (void)d; wcscpy(option_name,name); return S_OK; }
static HRESULT STDMETHODCALLTYPE capture_folder(IFileDialog *d,IShellItem *folder)
{
    (void)d; PWSTR path=NULL;
    HRESULT hr=folder->lpVtbl->GetDisplayName(folder,SIGDN_FILESYSPATH,&path);
    if (SUCCEEDED(hr)) { wcscpy(option_folder,path); CoTaskMemFree(path); }
    return hr;
}
/* The shell turns 8.3 names, such as C:\Users\RUNNER~1, into long ones. */
static void get_long_temp_path(wchar_t *out, DWORD size)
{
    GetTempPathW(size,out);
    DWORD got=GetLongPathNameW(out,out,size);
    CHECK(got && got<size,"get long temp directory name");
}
static void file_options_tests(void)
{
    HRESULT init=CoInitializeEx(NULL,COINIT_APARTMENTTHREADED);
    CHECK(SUCCEEDED(init),"test COM initialized");
    IFileDialogVtbl vt; memset(&vt,0,sizeof(vt));
    vt.SetFileTypes=capture_types; vt.SetFileTypeIndex=capture_index;
    vt.SetDefaultExtension=capture_ext; vt.GetOptions=capture_getopts;
    vt.SetOptions=capture_setopts; vt.SetFileName=capture_name; vt.SetFolder=capture_folder;
    IFileDialog dlg; dlg.lpVtbl=&vt;
    wchar_t dir[1024],initial[1300]; get_long_temp_path(dir,lenof(dir));
    swprintf(initial,lenof(initial),L"%ls\x521d\x59cb.ppk",dir);
    int filters[]={FILTER_ALL_FILES,FILTER_KEY_FILES,FILTER_DYNLIB_FILES,FILTER_SOUND_FILES};
    const wchar_t *exts[]={L"",L"ppk",L"dll",L"wav"};
    const wchar_t *patterns[]={L"*",L"*.ppk",L"*.dll",L"*.WAV"};
    for (int n=0;n<4;n++) {
        option_name[0]=option_folder[0]=option_ext[0]=0;
        CHECK(SUCCEEDED(win_picker_test_file_options(&dlg,initial,filters[n],n%2)),
              "production IFileDialog options configured without nested main UI");
        CHECK(option_count == (n ? 2u : 1u) && option_index == 1 &&
              !wcscmp(option_pattern,patterns[n]) && !wcscmp(option_ext,exts[n]),
              "file type filter and default extension preserved for every historical filter");
        CHECK(!wcscmp(option_name,L"\x521d\x59cb.ppk"),"Unicode initial leaf preserved");
        size_t len=wcslen(dir); while (len && (dir[len-1] == L'\\' || dir[len-1] == L'/')) dir[--len]=0;
        CHECK(!_wcsicmp(option_folder,dir),"initial folder exact absolute path preserved");
        /* restore separator for the next iteration's expected directory */
        dir[len]=L'\\'; dir[len+1]=0;
        CHECK((option_flags & (FOS_FORCEFILESYSTEM|FOS_NOCHANGEDIR|FOS_OVERWRITEPROMPT)) ==
              (FOS_FORCEFILESYSTEM|FOS_NOCHANGEDIR|FOS_OVERWRITEPROMPT),
              "file picker forces filesystem, preserves existing flags, never mutates cwd");
    }
    swprintf(initial,lenof(initial),L"%lsPuTTY-nonexistent-%lu\\missing.ppk",
             dir,(unsigned long)GetCurrentProcessId());
    option_name[0]=option_folder[0]=0;
    CHECK(SUCCEEDED(win_picker_test_file_options(&dlg,initial,FILTER_KEY_FILES,false)),
          "missing saved parent does not prevent the picker opening");
    CHECK(!wcscmp(option_name,L"missing.ppk") && !option_folder[0],
          "missing saved parent preserves leaf and falls back to shell folder");
    if (SUCCEEDED(init)) CoUninitialize();
}
static void picker_tests(WinApp *app,Conf *defaults)
{
    file_options_tests();
    struct dlgparam dp;
    memset(&dp,0xA5,sizeof(dp)); dp_init(&dp);
    CHECK(!dp.async_file && !dp.async_font && !dp.async_colour && !dp.async_invalidate,
          "dp_init explicitly clears every optional hook");
    dp.data=conf_copy(defaults);
    HWND hwnd=make_dialog(&dp);
    struct winctrls tree; winctrl_init(&tree); dp_add_tree(&dp,&tree);
    struct controlbox *box=ctrl_new_box();
    struct controlset *set=ctrl_getset(box,"test","pickers","test");
    dlgcontrol *button=ctrl_pushbutton(set,"Colour",'c',HELPCTX(no_help),callback,I(0));
    dlgcontrol *file=ctrl_filesel(set,"File",'f',FILTER_KEY_FILES,false,"Pick a file",HELPCTX(no_help),callback,I(0));
    dlgcontrol *font=ctrl_fontsel(set,"Font",'n',HELPCTX(no_help),callback,I(0));
    struct ctlpos cp; ctlposinit(&cp,hwnd,3,3,3); int base=100;
    winctrl_layout(&dp,&tree,&cp,set,&base);
    struct winctrl *wc=winctrl_findbyctrl(&tree,button); CHECK(wc,"real picker source control");
    win_arm_tab_pickers(&dp); win_picker_set_notify(win_app_hwnd(app));
    void (*saved_notice)(const char *,const char *)=win_modeless_notice_dispatch;
    win_modeless_notice_dispatch=notice;
    win_picker_test_fail_start(true);
    CHECK(dp.async_colour(&dp,wc->base_id,1,2,3) && notices == 1,
          "thread/event startup failure is consumed explicitly, not synchronous fallback");
    CHECK(IsWindowEnabled(GetDlgItem(hwnd,wc->base_id)),"failure leaves source enabled");
    win_picker_test_fail_start(false);
    dp.async_colour(&dp,wc->base_id,1,2,3);
    WinPickerIdentity id;
    CHECK(win_picker_test_identity(&dp,wc->base_id,&id),"main registry stores full request identity");
    CHECK(!IsWindowEnabled(GetDlgItem(hwnd,wc->base_id)),"outstanding source disabled");
    HWND native=wait_native(app); CHECK(native,"actual STA ChooseColor hook registers native dialog");
    dp.async_colour(&dp,wc->base_id,9,9,9);
    WinPickerIdentity same;
    CHECK(win_picker_test_identity(&dp,wc->base_id,&same) && same.serial == id.serial,
          "second request from same source cannot replace outstanding serial");
    struct WinPickerResult r=result_for(id);
    /* Each field is independently required, even with recycled control IDs. */
    for (int field=0;field<6;field++) {
        struct WinPickerResult bad=r;
        switch(field) {
          case 0: bad.identity.dialog_id++; break;
          case 1: bad.identity.dialog_generation++; break;
          case 2: bad.identity.panel_generation++; break;
          case 3: bad.identity.serial++; break;
          case 4: bad.identity.ctrl_id++; break;
          case 5: bad.identity.kind=PICKER_FONT; break;
        }
        win_picker_test_reply(app,&bad); win_app_drain(app);
    }
    CHECK(callbacks == 0,"all six stale identity/kind variants rejected");
    win_picker_test_reply(app,&r);
    CHECK(callbacks == 0,"collection never invokes consumer before root");
    win_app_drain(app);
    CHECK(callbacks == 1 && IsWindowEnabled(GetDlgItem(hwnd,wc->base_id)),
          "root detaches identity and restores source before consumer");
    /* The injected completed value retired the registry; close the genuine UI
     * as a user would, so the next test does not reuse a live request. */
    if (native) PostMessageW(native,WM_COMMAND,IDCANCEL,0);
    CHECK(!native || wait_gone(app,native),"actual native user Cancel completes without main-thread modal loop");
    pump(app);
    struct winctrl *fwc=winctrl_findbyctrl(&tree,font);
    dp.async_font(&dp,fwc->base_id,"Consolas",10,DEFAULT_CHARSET,false,true);
    native=wait_native(app); CHECK(native,"actual STA ChooseFont hook registers native dialog");
    dp.async_invalidate(&dp);
    CHECK(!native || wait_gone(app,native),"consumer invalidation cancels active native font picker");
    CHECK(callbacks == 1,"consumer cancel does not invoke callback");
    struct winctrl *filewc=winctrl_findbyctrl(&tree,file);
    dp.async_file(&dp,filewc->base_id,"Pick a file",NULL,false,FILTER_KEY_FILES);
    native=wait_native(app); CHECK(native,"actual STA IFileDialog opens");
    CHECK(!IsWindowEnabled(GetDlgItem(hwnd,filewc->base_id+2)),"file Browse source disabled");
    dp.async_invalidate(&dp);
    CHECK(!native || wait_gone(app,native),"worker helper closes active IFileDialog on cancellation");
    CHECK(IsWindowEnabled(GetDlgItem(hwnd,filewc->base_id+2)),"cancel restores file Browse source");
    wchar_t tempdir[MAX_PATH],tempfile[MAX_PATH];
    get_long_temp_path(tempdir,lenof(tempdir)); CHECK(GetTempFileNameW(tempdir,L"ptp",0,tempfile),"create own local file-picker fixture");
    wchar_t unicodefile[MAX_PATH];
    swprintf(unicodefile,lenof(unicodefile),L"%ls-\x521d\x59cb",tempfile);
    CHECK(MoveFileW(tempfile,unicodefile),"create Unicode file-picker fixture name");
    wcscpy(tempfile,unicodefile);
    int previous_values=values;
    dp.async_file(&dp,filewc->base_id,"Pick own local fixture",tempfile,false,FILTER_ALL_FILES);
    native=wait_native(app); CHECK(native,"native IFileDialog with initial folder/name");
    if (native) PostMessageW(native,WM_COMMAND,IDOK,0);
    bool accepted=!native || wait_gone(app,native);
    CHECK(accepted,"native IFileDialog accepts initial existing absolute filename");
    if (!accepted) {
        dp.async_invalidate(&dp);
        CHECK(wait_gone(app,native),"failed file automation can still be consumer-cancelled");
    }
    for (int n=0;n<100 && values == previous_values;n++) { pump(app); Sleep(2); }
    wchar_t *actual=GetDlgItemTextW_alloc(hwnd,filewc->base_id+1);
    CHECK(values > previous_values && !_wcsicmp(actual,tempfile),"actual file result copies exact absolute Unicode path at root");
    sfree(actual); DeleteFileW(tempfile);
    previous_values=values;
    dp.async_font(&dp,fwc->base_id,"Consolas",10,DEFAULT_CHARSET,false,true);
    native=wait_native(app); CHECK(native,"native font dialog for accepted copied font");
    if (native) PostMessageW(native,WM_COMMAND,IDOK,0);
    accepted=!native || wait_gone(app,native); CHECK(accepted,"native font OK closes");
    if (!accepted) dp.async_invalidate(&dp);
    for (int n=0;n<100 && values == previous_values;n++) { pump(app); Sleep(2); }
    FontSpec *chosen=dlg_fontsel_get(font,&dp);
    CHECK(values > previous_values && chosen && !strcmp(chosen->name,"Consolas") && chosen->height == 10,
          "actual native font result applied through identity registry to correct font source");
    fontspec_free(chosen);
    /* Actual worker user-cancel is a typed colour result, unlike consumer
     * cancellation. Actual OK applies the copied RGB values at root. */
    dp.async_colour(&dp,wc->base_id,5,7,11);
    native=wait_native(app); CHECK(native,"native colour dialog for typed user Cancel");
    if (native) PostMessageW(native,WM_COMMAND,IDCANCEL,0);
    CHECK(!native || wait_gone(app,native),"native colour user Cancel closes");
    for (int n=0;n<100 && callbacks < 2;n++) { pump(app); Sleep(2); }
    CHECK(callbacks == 2 && !dp.coloursel_result.ok,"user Cancel delivered as typed unsuccessful result");
    dp.async_colour(&dp,wc->base_id,5,7,11);
    native=wait_native(app); CHECK(native,"native colour dialog for OK");
    if (native) PostMessageW(native,WM_COMMAND,IDOK,0);
    CHECK(!native || wait_gone(app,native),"native colour OK closes");
    for (int n=0;n<100 && callbacks < 3;n++) { pump(app); Sleep(2); }
    CHECK(callbacks == 3 && dp.coloursel_result.ok && dp.coloursel_result.r == 5 &&
          dp.coloursel_result.g == 7 && dp.coloursel_result.b == 11,"real native colour result copied through worker mailbox/root");
    int old_values=values,old_actions=actions;
    r=result_for(id); r.ctrl_id=wc->base_id; r.picker_gen=dp.picker_gen;
    r.kind=PICKER_FILE; r.path=L"C:\\wrong-kind.ppk";
    winctrl_apply_async_picker(&dp,&r);
    r.kind=PICKER_FONT; r.font_name="Consolas";
    winctrl_apply_async_picker(&dp,&r);
    r.kind=PICKER_COLOUR; r.ctrl_id=filewc->base_id;
    winctrl_apply_async_picker(&dp,&r);
    CHECK(callbacks == 3 && values == old_values && actions == old_actions,
          "file/font/colour type checks reject wrong logical control types");
    dp.async_colour(&dp,wc->base_id,1,2,3);
    CHECK(win_picker_test_identity(&dp,wc->base_id,&id),"new colour request registered");
    r=result_for(id); win_picker_test_reply(app,&r);
    dp.async_invalidate(&dp); dp.picker_gen++;
    win_app_drain(app);
    CHECK(callbacks == 3,"panel invalidation after collection blocks stale root callback");
    for (int n=0;n<30;n++) { pump(app); Sleep(2); }
    native_dialog=NULL; EnumWindows(find_native,0);
    CHECK(!native_dialog,"cancel before HWND registration cannot leave late native UI open");
    /* Queue several jobs then invalidate all while the first dialog is open. */
    dp.async_colour(&dp,wc->base_id,1,2,3); native=wait_native(app);
    dp.async_colour(&dp,wc->base_id+10,1,2,3);
    dp.async_font(&dp,wc->base_id+20,"Consolas",10,DEFAULT_CHARSET,false,true);
    dp.async_invalidate(&dp);
    CHECK(!native || wait_gone(app,native),"queue and active cancellation terminate first native dialog");
    for (int n=0;n<20;n++) { pump(app); Sleep(5); }
    native_dialog=NULL; EnumWindows(find_native,0);
    CHECK(!native_dialog && callbacks == 3,"cancelled queued jobs skipped without UI or callbacks");
    /* Exercise the real worker failure paths, not a substitute controller. */
    int prior_notices=notices;
    win_picker_test_fail_next_wait();
    for (int n=0;n<1000 && !win_picker_test_failed();n++) { pump(app); Sleep(5); }
    CHECK(win_picker_test_failed(),"injected worker WAIT_FAILED reaches the service");
    dp.async_colour(&dp,wc->base_id,1,2,3);
    for (int n=0;n<200 && notices == prior_notices;n++) { pump(app); Sleep(5); }
    CHECK(notices == prior_notices+1 && IsWindowEnabled(GetDlgItem(hwnd,wc->base_id)),
          "worker WAIT_FAILED rejects later requests and restores source at root");
    win_picker_shutdown(); win_picker_set_notify(win_app_hwnd(app));
    prior_notices=notices;
    win_picker_test_fail_next_wake();
    dp.async_colour(&dp,wc->base_id,1,2,3);
    for (int n=0;n<200 && notices == prior_notices;n++) { pump(app); Sleep(5); }
    CHECK(notices == prior_notices+1 && IsWindowEnabled(GetDlgItem(hwnd,wc->base_id)),
          "wake failure reports queued consumer and restores source at root");
    win_picker_shutdown(); win_picker_set_notify(win_app_hwnd(app));
    /* A live registry must also be invalidated by dp_cleanup before free. */
    dp.async_colour(&dp,wc->base_id,1,2,3); native=wait_native(app);
    dp_cleanup(&dp);
    CHECK(!native || wait_gone(app,native),"dp_cleanup invalidates active request before consumer is freed");
    winctrl_cleanup(&tree); ctrl_free_box(box); DestroyWindow(hwnd);
    conf_free(dp.data);
    win_modeless_notice_dispatch=saved_notice;

    /* Exercise the actual config colour handler and real Windows EN_CHANGE.
     * An A result must not rewrite B via RGB-edit refresh notifications. */
    struct dlgparam colour; dp_init(&colour); hwnd=make_dialog(&colour);
    winctrl_init(&tree); dp_add_tree(&colour,&tree); colour.data=conf_copy(defaults);
    box=ctrl_new_box(); setup_config_box(box,false,PROT_SSH,0);
    ctlposinit(&cp,hwnd,3,3,3); base=200;
    dlgcontrol *list=NULL,*pick=NULL;
    for (int ix=-1;(ix=ctrl_find_path(box,"Window/Colours",ix)) >= 0;) {
        struct controlset *s=box->ctrlsets[ix]; winctrl_layout(&colour,&tree,&cp,s,&base);
        for (int k=0;k<s->ncontrols;k++) {
            if (s->ctrls[k]->type == CTRL_LISTBOX) list=s->ctrls[k];
            if (s->ctrls[k]->type == CTRL_BUTTON) pick=s->ctrls[k];
        }
    }
    CHECK(list && pick,"production colour controls laid out");
    dlg_refresh(NULL,&colour);
    dlg_listbox_select(list,&colour,0);
    int old_b[3]; for (int k=0;k<3;k++) old_b[k]=conf_get_int_int(colour.data,CONF_colours,3+k);
    dlg_listbox_select(list,&colour,1);
    list->handler(list,&colour,colour.data,EVENT_SELCHANGE);
    wc=winctrl_findbyctrl(&tree,pick);
    memset(&r,0,sizeof(r)); r.kind=PICKER_COLOUR; r.ctrl_id=wc->base_id;
    r.picker_gen=colour.picker_gen; r.colour_index=0; r.ok=true; r.r=19; r.g=31; r.b=47;
    winctrl_apply_async_picker(&colour,&r);
    CHECK(conf_get_int_int(colour.data,CONF_colours,0) == 19 &&
          conf_get_int_int(colour.data,CONF_colours,1) == 31 &&
          conf_get_int_int(colour.data,CONF_colours,2) == 47,"colour A exact target updated");
    for (int k=0;k<3;k++) CHECK(conf_get_int_int(colour.data,CONF_colours,3+k) == old_b[k],
                               "colour B survives A result and EN_CHANGE");
    dlg_listbox_select(list,&colour,0);
    winctrl_apply_async_picker(&colour,&r);
    CHECK(conf_get_int_int(colour.data,CONF_colours,0) == 19,"selected A RGB refresh remains valid");
    conf_free(colour.data); dp_cleanup(&colour); winctrl_cleanup(&tree); ctrl_free_box(box); DestroyWindow(hwnd);
}
static HGLOBAL provider_data;
static HANDLE provider_gate;
static HGLOBAL provider(bool *unicode)
{ *unicode=true; if (provider_gate) WaitForSingleObject(provider_gate,5000); return provider_data; }
static HGLOBAL block(size_t bytes,int fill)
{
    HGLOBAL h=GlobalAlloc(GMEM_MOVEABLE,bytes);
    void *p=GlobalLock(h); memset(p,fill,bytes); GlobalUnlock(h); return h;
}
static void wait_workers(WinClipMailbox *m)
{
    DWORD start=GetTickCount();
    while (win_clip_workers(m) && GetTickCount()-start < 6000) Sleep(1);
    CHECK(!win_clip_workers(m),"clipboard workers finish within local test bound");
}
static WinClipItem *decode(WinClipMailbox *m,HGLOBAL h,bool unicode)
{ return win_clip_decode(m,h,unicode,7,9,11,win_clip_epoch(m)); }
static void clipboard_tests(WinApp *app)
{
    WinClipMailbox *m=win_clip_new(NULL);
    HGLOBAL h=block(12,0x61);
    CHECK(!decode(m,h,true) && !decode(m,h,false),"missing Unicode and ANSI NUL rejected");
    CHECK(!win_clip_bytes(m),"malformed data rejected before owned buffer allocation/charge"); GlobalFree(h);
    h=block(3,0); CHECK(!decode(m,h,true),"odd Unicode GlobalSize rejected"); GlobalFree(h);
    h=block(16u*1024u*1024u+2,0); CHECK(!decode(m,h,true),"oversized input rejected"); GlobalFree(h);
    h=block(8u*1024u*1024u+1,'a');
    char *a=GlobalLock(h); a[8u*1024u*1024u]=0; GlobalUnlock(h);
    CHECK(!decode(m,h,false),"ANSI converted output including NUL cannot exceed 16MiB"); GlobalFree(h);
    h=block(16u*1024u*1024u,0x41);
    wchar_t *w=GlobalLock(h); w[8u*1024u*1024u-1]=0; GlobalUnlock(h);
    WinClipItem *i=decode(m,h,true),*j=decode(m,h,true);
    CHECK(i && j && win_clip_bytes(m) == 32u*1024u*1024u,"two exact 16MiB including NUL items exhaust 32MiB charge");
    CHECK(!decode(m,h,true),"third retained item exceeds total byte cap");
    win_clip_free(i); win_clip_free(j); GlobalFree(h);
    h=block(2,0); WinClipItem *items[64];
    for (int n=0;n<64;n++) items[n]=decode(m,h,true);
    CHECK(items[63] && !decode(m,h,true),"completion item count bounded at exactly 64");
    for (int n=0;n<64;n++) win_clip_free(items[n]);
    provider_data=h; provider_gate=CreateEventW(NULL,TRUE,FALSE,NULL);
    for (int n=0;n<4;n++) CHECK(win_clip_start_provider(m,7,9,11,provider),"four workers admitted");
    CHECK(!win_clip_start_provider(m,7,9,11,provider),"fifth outstanding worker rejected");
    win_clip_barrier(m,true); win_clip_barrier(m,false);
    SetEvent(provider_gate); wait_workers(m);
    CHECK(!win_clip_collect(m) && !win_clip_bytes(m),"late worker result invalid across modal open/close epoch");
    CloseHandle(provider_gate); provider_gate=NULL;
    CHECK(win_clip_start_provider(m,7,9,11,provider),"fresh post-modal worker accepted"); wait_workers(m);
    i=win_clip_collect(m);
    CHECK(i && i->tab_id == 7 && i->generation == 9 && i->activation_epoch == 11 &&
          win_clip_bytes(m) == sizeof(wchar_t),"collect transfers identity and retains NUL charge");
    win_clip_barrier(m,true); win_clip_barrier(m,false);
    CHECK(i && !win_clip_valid(i),"already collected operation invalidated by modal epoch");
    win_clip_free(i); CHECK(!win_clip_bytes(m),"charge released only when operation freed");
    win_clip_close(m);

    /* Real WinApp root operation owns charge; its coordinator invalidates it. */
    m=win_app_clipboard(app);
    CHECK(win_clip_start_provider(m,7,9,11,provider),"controller mailbox provider started"); wait_workers(m);
    win_app_collect_clipboard(app);
    CHECK(win_clip_bytes(m) == sizeof(wchar_t),"APP_OP retains mailbox charge after collection");
    uint64_t before=win_clip_epoch(m);
    win_app_begin_modal(app);
    CHECK(win_clip_epoch(m) != before && !win_app_request_paste(app,7,9,11),
          "unified modal coordinator raises epoch and rejects new paste");
    win_app_end_modal(app); win_app_drain(app);
    CHECK(!win_clip_bytes(m) && pastes == 0,"root drops invalid operation and refunds charge without paste");
    CHECK(win_clip_start_provider(m,7,9,11,provider),"valid target paste worker started"); wait_workers(m);
    win_app_collect_clipboard(app); win_app_drain(app);
    CHECK(pastes == 1,"actual root controller delivers valid identity through final paste adapter");
    uint64_t ids[]={8,7,7}, gens[]={9,10,9}, epochs[]={11,11,12};
    for (int n=0;n<3;n++) {
        CHECK(win_clip_start_provider(m,ids[n],gens[n],epochs[n],provider),"stale identity worker copied");
        wait_workers(m); win_app_collect_clipboard(app); win_app_drain(app);
    }
    CHECK(pastes == 1,"root rejects stale tab ID, backend generation and activation epoch independently");
    CHECK(win_clip_start_provider(m,7,9,11,provider),"queued paste before switch started"); wait_workers(m);
    win_app_collect_clipboard(app); test_seat->activation_epoch++;
    win_app_drain(app); test_seat->activation_epoch--;
    CHECK(pastes == 1,"activation change after collection drops queued root operation");
    HGLOBAL large=block(16u*1024u*1024u,0x41);
    wchar_t *last=GlobalLock(large); last[8u*1024u*1024u-1]=0; GlobalUnlock(large);
    provider_data=large;
    for (int n=0;n<2;n++) {
        CHECK(win_clip_start_provider(m,7,9,11,provider),"large clipboard worker admitted");
        wait_workers(m); win_app_collect_clipboard(app);
    }
    CHECK(win_clip_bytes(m) == 32u*1024u*1024u,"two collected APP_OPs retain exact full 32MiB budget");
    CHECK(win_clip_start_provider(m,7,9,11,provider),"third worker can check byte admission");
    wait_workers(m); win_app_collect_clipboard(app);
    CHECK(win_clip_bytes(m) == 32u*1024u*1024u,"collect cannot evade total budget with another 16MiB result");
    win_app_drain(app);
    CHECK(!win_clip_bytes(m),"consuming/dropping root operations releases large item charges");
    provider_data=h; GlobalFree(large);
    /* Owner shutdown must return without waiting on delayed provider; worker
     * retains the mailbox, not the WinApp or a consumer HWND. */
    m=win_clip_new(NULL); provider_gate=CreateEventW(NULL,TRUE,FALSE,NULL);
    WinClipItem *survivor=decode(m,h,true); /* ref permits observing late worker exit */
    CHECK(win_clip_start_provider(m,7,9,11,provider),"late provider started");
    DWORD start=GetTickCount(); win_clip_close(m);
    CHECK(GetTickCount()-start < 500,"owner close does not wait on delayed provider");
    SetEvent(provider_gate); wait_workers(m);
    CHECK(!win_clip_valid(survivor),"surviving charged item safely observes owner shutdown");
    win_clip_free(survivor);
    CloseHandle(provider_gate); provider_gate=NULL;
    GlobalFree(h); provider_data=NULL;
}

static WinGuiSeat *create_seat(WinApp *app,HWND parent,Conf *conf,WinLaunchContext *ctx,
                                char *password,const char *demo,const wchar_t *output,char **error)
{
    (void)parent; (void)ctx; (void)demo; (void)output; (void)error; sfree(password);
    WinGuiSeat *s=snew(WinGuiSeat); memset(s,0,sizeof(*s));
    s->app=app; s->tab_id=7; s->attempt_generation=9; s->activation_epoch=11;
    s->conf=conf_copy(conf); s->source_conf=conf_copy(conf); test_seat=s; return s;
}
static void destroy_seat(WinGuiSeat *s)
{ conf_free(s->conf); conf_free(s->source_conf); sfree(s); test_seat=NULL; }
static bool live_seat(WinGuiSeat *s) { (void)s; return false; }
static void paste_seat(WinGuiSeat *s,const wchar_t *text,size_t len)
{ CHECK(s == test_seat && text && !text[len],"final paste effect receives owned terminated buffer"); pastes++; }
int test_pickers_clipboard(Conf *defaults)
{
    WinAppEffects effects; memset(&effects,0,sizeof(effects));
    effects.create=create_seat; effects.destroy=destroy_seat; effects.is_live=live_seat; effects.paste=paste_seat;
    WinApp *app=win_app_new_with_effects(hinst,&effects);
    picker_tests(app,defaults);
    Conf *source=conf_copy(defaults); conf_set_str(source,CONF_host,"clipboard-test.invalid");
    WinLaunchRequest *req=win_launch_request_new(WIN_LAUNCH_OPEN_SESSION);
    char *error=NULL; CHECK(win_launch_request_assign_id(req,&error),"local paste fixture request ID"); sfree(error); error=NULL;
    win_launch_request_set_conf(req,source); conf_free(source);
    WinAdmitBudget *budget=win_admit_budget_new(64,32u*1024u*1024u);
    size_t charge=win_launch_request_charge(req,&error); sfree(error);
    CHECK(win_admit_try_reserve_id(budget,charge,req->request_id,&req->ticket) == 1,"local paste fixture admission");
    win_admit_ticket_publish(req->ticket); win_app_submit(app,req); win_app_drain(app);
    CHECK(test_seat && win_app_is_active(app,test_seat),"real controller installs active stable target for clipboard tests");
    clipboard_tests(app);
    /* Shutdown an actually displayed native colour dialog. */
    struct dlgparam dp; dp_init(&dp); make_dialog(&dp); win_arm_tab_pickers(&dp);
    dp.async_colour(&dp,123,1,2,3);
    HWND native=wait_native(app); CHECK(native,"native dialog before service shutdown");
    DWORD start=GetTickCount(); win_picker_shutdown();
    CHECK(GetTickCount()-start < 500,"picker shutdown never waits on worker UI");
    CHECK(!native || wait_gone(app,native),"shutdown cancels active native colour window");
    void (*saved_notice)(const char *,const char *)=win_modeless_notice_dispatch;
    win_modeless_notice_dispatch=notice;
    int before_notice=notices;
    dp.async_colour(&dp,123,1,2,3); WinPickerIdentity no_id;
    CHECK(!win_picker_test_identity(&dp,123,&no_id) && notices == before_notice+1,
          "service shutdown rejects later requests without restarting a worker or falling back");
    win_modeless_notice_dispatch=saved_notice;
    dp_cleanup(&dp); DestroyWindow(dp.hwnd);
    WinClipMailbox *m=win_app_clipboard(app);
    provider_data=block(2,0); provider_gate=CreateEventW(NULL,TRUE,FALSE,NULL);
    WinClipItem *survivor=decode(m,provider_data,true);
    CHECK(win_clip_start_provider(m,7,9,11,provider),"delayed provider attached to actual application");
    start=GetTickCount(); win_app_shutdown(app);
    CHECK(GetTickCount()-start < 500,"actual WinApp shutdown never waits on delayed clipboard provider");
    SetEvent(provider_gate); wait_workers(m);
    CHECK(!win_clip_valid(survivor),"late provider/charged item sees closed actual application mailbox");
    win_clip_free(survivor); CloseHandle(provider_gate); provider_gate=NULL;
    GlobalFree(provider_data); provider_data=NULL;
    CHECK(!win_admit_outstanding_count(budget),"clipboard fixture request ticket released");
    win_admit_budget_owner_release(budget);
    printf("picker/clipboard production tests: %d failures\n",failures);
    return failures ? 1 : 0;
}
