/* Single STA picker service. Only the main-thread registry knows consumers.
 * The refcounted worker state survives owner shutdown, including a late UI exit. */
#include "putty.h"
#include "putty-app.h"
#include <shobjidl.h>

#define PICKER_CANCEL (WM_APP + 93)
#define PICKER_CANCEL_TIMER 1
struct PickerJob {
    struct PickerJob *next;
    WinPickerIdentity id;
    bool cancelled, save;
    char *title;
    wchar_t *initial;
    int filter;
    char face[LF_FACESIZE];
    int height, charset;
    bool bold, fixed;
    unsigned char r, g, b;
    int colour_index;
};
struct PickerState {
    LONG refs;
    CRITICAL_SECTION lock;
    HANDLE wake;
    bool stop, failed;
    HWND notify, helper, active_hwnd;
    IFileDialog *active_file;       /* accessed on STA only */
    struct PickerJob *head, *tail, *active;
    struct PickerReply *replies, *reply_tail;
    DWORD custom[16];              /* STA only */
};
struct PickerReply {
    struct PickerReply *next;
    struct WinPickerResult result;
};
struct PickerConsumer {
    struct PickerConsumer *next;
    WinPickerIdentity id;
    struct dlgparam *dp;           /* MAIN THREAD ONLY */
    HWND source;
};
static struct PickerState *service;
static struct PickerConsumer *consumers;
static HWND notify_hwnd;
static bool service_closed;
static uint64_t dialog_serial, request_serial;
/* The hook runs only on the single STA. */
static __declspec(thread) struct PickerState *hook_state;
#ifdef PUTTY_PICKER_TEST
static volatile LONG test_fail_wait, test_fail_wake;
#endif

static void free_job(struct PickerJob *j)
{
    sfree(j->initial); sfree(j->title); sfree(j);
}
static void free_reply(void *v)
{
    struct PickerReply *r = v;
    sfree(r->result.path); sfree(r->result.font_name); sfree(r);
}
static void release_state(struct PickerState *s)
{
    if (InterlockedDecrement(&s->refs)) return;
    assert(!s->head && !s->replies && !s->active);
    CloseHandle(s->wake);
    DeleteCriticalSection(&s->lock);
    sfree(s);
}
static bool cancelled(struct PickerState *s)
{
    EnterCriticalSection(&s->lock);
    bool b = s->stop || !s->active || s->active->cancelled;
    LeaveCriticalSection(&s->lock);
    return b;
}
static LRESULT CALLBACK helper_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    struct PickerState *s = (void *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        s = ((CREATESTRUCTW *)lp)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)s);
    }
    if ((msg == PICKER_CANCEL ||
         (msg == WM_TIMER && wp == PICKER_CANCEL_TIMER)) &&
        s && cancelled(s)) {
        if (s->active_file)
            s->active_file->lpVtbl->Close(s->active_file, HRESULT_FROM_WIN32(ERROR_CANCELLED));
        if (s->active_hwnd)
            PostMessageW(s->active_hwnd, WM_COMMAND, IDCANCEL, 0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static UINT_PTR CALLBACK picker_hook(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp; (void)lp;
    if (msg == WM_INITDIALOG) {
        hook_state->active_hwnd = hwnd;
        /* Cancellation may have preceded the common dialog's HWND. */
        if (cancelled(hook_state)) PostMessageW(hwnd, WM_COMMAND, IDCANCEL, 0);
    }
    return 0;
}

/* These are the same filters/default extensions as request_file.c. */
static HRESULT file_options(IFileDialog *dlg, struct PickerJob *j)
{
    COMDLG_FILTERSPEC filters[2] = {{L"All Files (*.*)", L"*"},
                                   {L"All Files (*.*)", L"*"}};
    LPCWSTR ext = NULL;
    switch (j->filter) {
      case FILTER_KEY_FILES:
        filters[0].pszName = L"PuTTY Private Key Files (*.ppk)";
        filters[0].pszSpec = L"*.ppk"; ext = L"ppk"; break;
      case FILTER_DYNLIB_FILES:
        filters[0].pszName = L"Dynamic Library Files (*.dll)";
        filters[0].pszSpec = L"*.dll"; ext = L"dll"; break;
      case FILTER_SOUND_FILES:
        filters[0].pszName = L"Wave Files (*.wav)";
        filters[0].pszSpec = L"*.WAV"; ext = L"wav"; break;
    }
    HRESULT hr = dlg->lpVtbl->SetFileTypes(dlg, ext ? 2 : 1, filters);
    if (SUCCEEDED(hr)) hr = dlg->lpVtbl->SetFileTypeIndex(dlg, 1);
    if (SUCCEEDED(hr) && ext) hr = dlg->lpVtbl->SetDefaultExtension(dlg, ext);
    DWORD opts;
    if (SUCCEEDED(hr)) hr = dlg->lpVtbl->GetOptions(dlg, &opts);
    if (SUCCEEDED(hr)) hr = dlg->lpVtbl->SetOptions(dlg, opts | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    if (SUCCEEDED(hr) && j->title) {
        wchar_t *title = dup_mb_to_wc(CP_UTF8, j->title);
        hr = dlg->lpVtbl->SetTitle(dlg, title); sfree(title);
    }
    if (SUCCEEDED(hr) && j->initial && *j->initial) {
        DWORD n = GetFullPathNameW(j->initial, 0, NULL, NULL);
        wchar_t *full = snewn((size_t)n + 1, wchar_t), *leaf = NULL;
        if (!n || !GetFullPathNameW(j->initial, n + 1, full, &leaf)) {
            DWORD why = GetLastError();
            hr = HRESULT_FROM_WIN32(why ? why : ERROR_GEN_FAILURE);
        } else {
            DWORD attr = GetFileAttributesW(full);
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                leaf = NULL;
            } else if (leaf) {
                hr = dlg->lpVtbl->SetFileName(dlg, leaf);
                *leaf = 0;
            }
            if (SUCCEEDED(hr)) {
                IShellItem *folder = NULL;
                HRESULT folder_hr = SHCreateItemFromParsingName(
                    full, NULL, &IID_IShellItem, (void **)&folder);
                if (SUCCEEDED(folder_hr)) {
                    /* A stale saved directory must not prevent Browse. */
                    dlg->lpVtbl->SetFolder(dlg, folder);
                    folder->lpVtbl->Release(folder);
                }
            }
        }
        sfree(full);
    }
    return hr;
}
static void run_job(struct PickerState *s, struct PickerJob *j, HRESULT init)
{
    struct PickerReply *reply = snew(struct PickerReply);
    memset(reply, 0, sizeof(*reply));
    struct WinPickerResult *r = &reply->result;
    r->identity = j->id; r->kind = j->id.kind; r->ctrl_id = j->id.ctrl_id;
    r->picker_gen = j->id.panel_generation; r->colour_index = j->colour_index;
    if (FAILED(init)) r->error = (DWORD)init;
    else if (!cancelled(s) && j->id.kind == PICKER_FILE) {
        IFileDialog *dlg = NULL;
        HRESULT hr = CoCreateInstance(j->save ? &CLSID_FileSaveDialog : &CLSID_FileOpenDialog,
                                      NULL, CLSCTX_INPROC_SERVER, &IID_IFileDialog, (void **)&dlg);
        if (SUCCEEDED(hr)) {
            s->active_file = dlg;
            hr = file_options(dlg, j);
            /* Close before Show can fail while the shell is still constructing
             * its modal window. Retry on the STA until Show actually exits;
             * this also covers cancel between the check and entering Show. */
            bool timer = false;
            if (SUCCEEDED(hr) && !cancelled(s)) {
                timer = SetTimer(s->helper, PICKER_CANCEL_TIMER, 50, NULL) != 0;
                if (!timer) hr = HRESULT_FROM_WIN32(GetLastError() ? GetLastError() : ERROR_GEN_FAILURE);
                else hr = dlg->lpVtbl->Show(dlg, s->helper);
            }
            if (timer) KillTimer(s->helper, PICKER_CANCEL_TIMER);
            if (SUCCEEDED(hr) && !cancelled(s)) {
                IShellItem *item = NULL;
                hr = dlg->lpVtbl->GetResult(dlg, &item);
                if (SUCCEEDED(hr)) {
                    PWSTR path = NULL;
                    hr = item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &path);
                    if (SUCCEEDED(hr)) { r->path = dupwcs(path); r->ok = true; CoTaskMemFree(path); }
                    item->lpVtbl->Release(item);
                }
            }
            s->active_file = NULL;
            dlg->lpVtbl->Release(dlg);
        }
        if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) r->error = (DWORD)hr;
    } else if (!cancelled(s) && j->id.kind == PICKER_FONT) {
        LOGFONT lf; CHOOSEFONT cf;
        memset(&lf, 0, sizeof(lf)); memset(&cf, 0, sizeof(cf));
        HDC dc = GetDC(NULL);
        int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
        if (dc) ReleaseDC(NULL, dc);
        lf.lfHeight = -MulDiv(j->height, dpi, 72);
        lf.lfWeight = j->bold ? FW_BOLD : FW_NORMAL; lf.lfCharSet = (BYTE)j->charset;
        lf.lfPitchAndFamily = FIXED_PITCH | FF_DONTCARE;
        strncpy(lf.lfFaceName, j->face, sizeof(lf.lfFaceName)-1);
        cf.lStructSize = sizeof(cf); cf.hwndOwner = s->helper; cf.lpLogFont = &lf;
        cf.Flags = (j->fixed ? CF_FIXEDPITCHONLY : 0) | CF_FORCEFONTEXIST |
            CF_INITTOLOGFONTSTRUCT | CF_SCREENFONTS | CF_ENABLEHOOK;
        cf.lpfnHook = picker_hook;
        if (ChooseFont(&cf)) {
            r->ok = true; r->font_name = dupstr(lf.lfFaceName);
            r->font_bold = lf.lfWeight >= FW_BOLD; r->font_charset = lf.lfCharSet;
            r->font_height = cf.iPointSize / 10;
        } else r->error = CommDlgExtendedError();
    } else if (!cancelled(s) && j->id.kind == PICKER_COLOUR) {
        CHOOSECOLOR cc; memset(&cc, 0, sizeof(cc));
        cc.lStructSize = sizeof(cc); cc.hwndOwner = s->helper; cc.lpCustColors = s->custom;
        cc.rgbResult = RGB(j->r,j->g,j->b); cc.Flags = CC_FULLOPEN | CC_RGBINIT | CC_ENABLEHOOK;
        cc.lpfnHook = picker_hook;
        if (ChooseColor(&cc)) {
            r->ok = true; r->r = GetRValue(cc.rgbResult);
            r->g = GetGValue(cc.rgbResult); r->b = GetBValue(cc.rgbResult);
        } else r->error = CommDlgExtendedError();
    }
    s->active_hwnd = NULL;
    EnterCriticalSection(&s->lock);
    s->active = NULL;
    if (!s->stop && !j->cancelled) {
        if (s->reply_tail) s->reply_tail->next = reply; else s->replies = reply;
        s->reply_tail = reply; reply = NULL;
        if (s->notify) PostMessageW(s->notify, WM_NULL, 0, 0);
    }
    LeaveCriticalSection(&s->lock);
    if (reply) free_reply(reply);
    free_job(j);
}
/* Called with the lock held. Publish a failure for every queued consumer;
 * the active job, if any, remains owned by the worker. */
static void fail_queue(struct PickerState *s, DWORD error)
{
    s->failed = true;
    struct PickerJob *j = s->head;
    s->head = s->tail = NULL;
    while (j) {
        struct PickerJob *next = j->next;
        if (!j->cancelled && !s->stop) {
            struct PickerReply *r = snew(struct PickerReply);
            memset(r, 0, sizeof(*r));
            r->result.identity = j->id;
            r->result.kind = j->id.kind;
            r->result.ctrl_id = j->id.ctrl_id;
            r->result.picker_gen = j->id.panel_generation;
            r->result.error = error ? error : ERROR_GEN_FAILURE;
            if (s->reply_tail) s->reply_tail->next = r; else s->replies = r;
            s->reply_tail = r;
        }
        free_job(j);
        j = next;
    }
    if (s->notify) PostMessageW(s->notify, WM_NULL, 0, 0);
}
static DWORD WINAPI picker_main(void *v)
{
    struct PickerState *s = v;
    hook_state = s;
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool uninit = SUCCEEDED(init);
    WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
    wc.hInstance = GetModuleHandle(NULL); wc.lpfnWndProc = helper_proc;
    wc.lpszClassName = L"PuTTYPickerWorker";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        init = HRESULT_FROM_WIN32(GetLastError());
    HWND helper = CreateWindowW(wc.lpszClassName, L"", WS_POPUP, 0,0,0,0,
                                 NULL, NULL, wc.hInstance, s);
    if (!helper) init = HRESULT_FROM_WIN32(GetLastError());
    EnterCriticalSection(&s->lock); s->helper = helper; LeaveCriticalSection(&s->lock);
    for (;;) {
        EnterCriticalSection(&s->lock);
        struct PickerJob *j = s->head;
        if (j) { s->head = j->next; if (!s->head) s->tail = NULL; s->active = j; }
        bool stop = s->stop || s->failed;
        LeaveCriticalSection(&s->lock);
        if (j) { run_job(s,j,init); continue; }
        if (stop) break;
        /* A failed SetEvent must not leave the worker's reference alive
         * forever. Periodically recheck stop/failed under the lock. */
        DWORD wait = MsgWaitForMultipleObjects(1, &s->wake, FALSE, 250, QS_ALLINPUT);
#ifdef PUTTY_PICKER_TEST
        if (InterlockedExchange(&test_fail_wait, 0)) {
            SetLastError(ERROR_INVALID_HANDLE);
            wait = WAIT_FAILED;
        }
#endif
        if (wait == WAIT_FAILED) {
            DWORD error = GetLastError();
            EnterCriticalSection(&s->lock);
            fail_queue(s, error);
            LeaveCriticalSection(&s->lock);
            break;
        }
        MSG msg;
        while (PeekMessageW(&msg,NULL,0,0,PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    EnterCriticalSection(&s->lock); s->helper = NULL; LeaveCriticalSection(&s->lock);
    if (helper) DestroyWindow(helper);
    if (uninit) CoUninitialize();
    hook_state = NULL;
    release_state(s);
    return 0;
}
#ifdef PUTTY_PICKER_TEST
static bool fail_start;
void win_picker_test_fail_start(bool fail) { fail_start=fail; }
void win_picker_test_fail_next_wait(void)
{
    InterlockedExchange(&test_fail_wait, 1);
    if (service) SetEvent(service->wake);
}
void win_picker_test_fail_next_wake(void)
{
    InterlockedExchange(&test_fail_wake, 1);
}
bool win_picker_test_failed(void)
{
    if (!service) return false;
    EnterCriticalSection(&service->lock);
    bool failed = service->failed;
    LeaveCriticalSection(&service->lock);
    return failed;
}
#endif
static bool ensure_service(void)
{
    if (service_closed) return false;
#ifdef PUTTY_PICKER_TEST
    if (fail_start) return false;
#endif
    if (service) return true;
    struct PickerState *s = snew(struct PickerState); memset(s,0,sizeof(*s));
    s->refs = 2; s->notify = notify_hwnd; InitializeCriticalSection(&s->lock);
    s->wake = CreateEventW(NULL,FALSE,FALSE,NULL);
    HANDLE thread = s->wake ? CreateThread(NULL,0,picker_main,s,0,NULL) : NULL;
    if (!thread) { s->refs = 1; release_state(s); return false; }
    CloseHandle(thread); service = s; return true;
}
static bool identity_equal(WinPickerIdentity a, WinPickerIdentity b)
{
    return a.dialog_id == b.dialog_id && a.dialog_generation == b.dialog_generation &&
        a.panel_generation == b.panel_generation && a.serial == b.serial &&
        a.ctrl_id == b.ctrl_id && a.kind == b.kind;
}
static void invalidate(struct dlgparam *dp)
{
    dp->picker_dialog_generation++;
    struct PickerConsumer **p = &consumers;
    while (*p) {
        struct PickerConsumer *c = *p;
        if (c->dp != dp) { p = &c->next; continue; }
        *p = c->next;
        if (service) {
            EnterCriticalSection(&service->lock);
            for (struct PickerJob *j = service->head; j; j=j->next)
                if (j->id.serial == c->id.serial) j->cancelled = true;
            if (service->active && service->active->id.serial == c->id.serial) {
                service->active->cancelled = true;
                if (service->helper) PostMessageW(service->helper,PICKER_CANCEL,0,0);
            }
            LeaveCriticalSection(&service->lock);
        }
        if (c->source) EnableWindow(c->source,TRUE);
        sfree(c);
    }
}
static bool enqueue(struct dlgparam *dp, int ctrl_id, struct PickerJob *j)
{
    /* A hook consumes failures as well: never fall back to nested UI. */
    for (struct PickerConsumer *c=consumers;c;c=c->next)
        if (c->dp == dp && c->id.ctrl_id == ctrl_id) { free_job(j); return true; }
    if (!ensure_service()) {
        free_job(j);
        if (win_modeless_notice_dispatch)
            win_modeless_notice_dispatch("PuTTY picker", "Unable to start picker service");
        return true;
    }
    j->id.dialog_id = dp->picker_dialog_id; j->id.dialog_generation = dp->picker_dialog_generation;
    j->id.panel_generation = dp->picker_gen; j->id.serial = ++request_serial; j->id.ctrl_id = ctrl_id;
    struct PickerConsumer *c = snew(struct PickerConsumer);
    c->id = j->id; c->dp = dp; c->next = consumers; consumers = c;
    int button = ctrl_id + (j->id.kind == PICKER_FILE || j->id.kind == PICKER_FONT ? 2 : 0);
    c->source = GetDlgItem(dp->hwnd,button);
    if (c->source) EnableWindow(c->source,FALSE);
    EnterCriticalSection(&service->lock);
    if (service->tail) service->tail->next=j; else service->head=j;
    service->tail=j;
    if (service->failed) {
        fail_queue(service, ERROR_GEN_FAILURE);
    } else {
        bool signalled;
#ifdef PUTTY_PICKER_TEST
        if (InterlockedExchange(&test_fail_wake, 0)) {
            SetLastError(ERROR_INVALID_HANDLE);
            signalled = false;
        } else
#endif
            signalled = SetEvent(service->wake) != 0;
        if (!signalled) fail_queue(service, GetLastError());
    }
    LeaveCriticalSection(&service->lock);
    return true;
}
static struct PickerJob *new_job(int kind)
{
    struct PickerJob *j=snew(struct PickerJob); memset(j,0,sizeof(*j)); j->id.kind=kind; return j;
}
static bool queue_file(struct dlgparam *dp,int id,const char *title,const wchar_t *initial,bool save,int filter)
{
    struct PickerJob *j=new_job(PICKER_FILE); j->title=dupstr(title?title:"PuTTY");
    j->initial=initial?win_app_picker_initial(dp->hwnd,initial):NULL;
    j->save=save; j->filter=filter; return enqueue(dp,id,j);
}
static bool queue_font(struct dlgparam *dp,int id,const char *face,int height,int charset,bool bold,bool fixed)
{
    struct PickerJob *j=new_job(PICKER_FONT); strncpy(j->face,face?face:"",sizeof(j->face)-1);
    j->height=height; j->charset=charset; j->bold=bold; j->fixed=fixed; return enqueue(dp,id,j);
}
static bool queue_colour(struct dlgparam *dp,int id,unsigned char r,unsigned char g,unsigned char b)
{
    struct PickerJob *j=new_job(PICKER_COLOUR); j->r=r; j->g=g; j->b=b;
    j->colour_index=dp->coloursel_index; return enqueue(dp,id,j);
}
void win_arm_tab_pickers(struct dlgparam *dp)
{
    if (!dp->picker_dialog_id) dp->picker_dialog_id=++dialog_serial;
    dp->picker_dialog_generation++;
    dp->async_file=queue_file; dp->async_font=queue_font; dp->async_colour=queue_colour;
    dp->async_invalidate=invalidate;
}
void win_picker_set_notify(HWND hwnd)
{
    notify_hwnd=hwnd;
    if (hwnd) service_closed=false; /* explicit new application owner */
    if (service) { EnterCriticalSection(&service->lock); service->notify=hwnd; LeaveCriticalSection(&service->lock); }
}
static void deliver(void *v)
{
    struct PickerReply *reply=v;
    struct WinPickerResult *r=&reply->result;
    struct PickerConsumer **p=&consumers;
    while (*p && !identity_equal((*p)->id,r->identity)) p=&(*p)->next;
    if (*p) {
        struct PickerConsumer *c=*p; *p=c->next;
        struct dlgparam *dp=c->dp;
        bool valid=r->kind == r->identity.kind && r->ctrl_id == r->identity.ctrl_id &&
            r->picker_gen == r->identity.panel_generation &&
            dp->picker_dialog_id == r->identity.dialog_id &&
            dp->picker_dialog_generation == r->identity.dialog_generation &&
            dp->picker_gen == r->identity.panel_generation && !dp->ended;
        if (c->source) EnableWindow(c->source,TRUE);
        sfree(c);                 /* detach before calling a consumer */
        if (valid) {
            if (r->error && win_modeless_notice_dispatch)
                win_modeless_notice_dispatch("PuTTY picker", "The picker could not be opened or completed");
            if (!r->error) winctrl_apply_async_picker(dp,r);
        }
    }
    free_reply(reply);
}
void win_picker_collect(WinApp *app)
{
    if (!service) return;
    EnterCriticalSection(&service->lock);
    struct PickerReply *r=service->replies;
    service->replies=service->reply_tail=NULL;
    LeaveCriticalSection(&service->lock);
    while (r) {
        struct PickerReply *next=r->next; r->next=NULL;
        win_app_enqueue_completion(app,deliver,r,free_reply); r=next;
    }
}
void win_picker_shutdown(void)
{
    service_closed=true;
    while (consumers) invalidate(consumers->dp);
    notify_hwnd=NULL;
    struct PickerState *s=service; service=NULL;
    if (!s) return;
    EnterCriticalSection(&s->lock);
    s->stop=true; s->notify=NULL;
    if (s->active) s->active->cancelled=true;
    for (struct PickerJob *j=s->head;j;j=j->next) j->cancelled=true;
    if (s->helper) PostMessageW(s->helper,PICKER_CANCEL,0,0);
    struct PickerReply *r=s->replies; s->replies=s->reply_tail=NULL;
    LeaveCriticalSection(&s->lock);
    while (r) { struct PickerReply *next=r->next; free_reply(r); r=next; }
    SetEvent(s->wake); release_state(s); /* no wait on worker UI */
}

#ifdef PUTTY_PICKER_TEST
bool win_picker_test_identity(struct dlgparam *dp,int ctrl_id,WinPickerIdentity *id)
{
    for (struct PickerConsumer *c=consumers;c;c=c->next)
        if (c->dp == dp && c->id.ctrl_id == ctrl_id) { *id=c->id; return true; }
    return false;
}
void win_picker_test_reply(WinApp *app,const struct WinPickerResult *r)
{
    struct PickerReply *reply=snew(struct PickerReply); memset(reply,0,sizeof(*reply));
    reply->result=*r;
    reply->result.path=r->path?dupwcs(r->path):NULL;
    reply->result.font_name=r->font_name?dupstr(r->font_name):NULL;
    win_app_enqueue_completion(app,deliver,reply,free_reply);
}
HRESULT win_picker_test_file_options(void *dlg,const wchar_t *initial,int filter,bool save)
{
    struct PickerJob j; memset(&j,0,sizeof(j));
    j.initial=(wchar_t *)initial; j.filter=filter; j.save=save;
    return file_options(dlg,&j);
}
#endif
