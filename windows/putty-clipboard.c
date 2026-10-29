#include "putty.h"
#include "putty-clipboard.h"
#define CLIP_ITEM_MAX (16u * 1024u * 1024u)
#define CLIP_TOTAL_MAX (32u * 1024u * 1024u)
struct WinClipMailbox {
    LONG refs;
    CRITICAL_SECTION lock;
    bool closed, blocked;
    HWND notify;                 /* notification only, cleared under lock */
    uint64_t epoch;
    size_t bytes, items, workers;
    WinClipItem *head, *tail;
};
struct ClipJob {
    WinClipMailbox *mailbox;
    uint64_t id, generation, activation, paste_epoch;
    WinClipProvider provider;
};
static void release(WinClipMailbox *m)
{
    if (InterlockedDecrement(&m->refs)) return;
    assert(!m->bytes && !m->items && !m->workers && !m->head);
    DeleteCriticalSection(&m->lock); sfree(m);
}
WinClipMailbox *win_clip_new(HWND notify)
{
    WinClipMailbox *m=snew(WinClipMailbox); memset(m,0,sizeof(*m));
    m->refs=1; m->epoch=1; m->notify=notify; InitializeCriticalSection(&m->lock); return m;
}
void win_clip_free(WinClipItem *i)
{
    if (!i) return;
    WinClipMailbox *m=i->mailbox;
    sfree(i->text);
    EnterCriticalSection(&m->lock);
    assert(m->bytes >= i->charge && m->items); m->bytes-=i->charge; m->items--;
    LeaveCriticalSection(&m->lock);
    sfree(i); release(m);
}
void win_clip_close(WinClipMailbox *m)
{
    if (!m) return;
    EnterCriticalSection(&m->lock);
    m->closed=true; m->notify=NULL; m->epoch++;
    WinClipItem *i=m->head; m->head=m->tail=NULL;
    LeaveCriticalSection(&m->lock);
    while (i) { WinClipItem *next=i->next; win_clip_free(i); i=next; }
    release(m);                  /* never wait for a delayed provider */
}
void win_clip_barrier(WinClipMailbox *m,bool blocked)
{
    if (!m) return;
    EnterCriticalSection(&m->lock);
    if (blocked && !m->blocked) m->epoch++;
    m->blocked=blocked;
    LeaveCriticalSection(&m->lock);
}
bool win_clip_valid(WinClipItem *i)
{
    WinClipMailbox *m=i->mailbox;
    EnterCriticalSection(&m->lock);
    bool valid=!m->closed && !m->blocked && i->paste_epoch == m->epoch;
    LeaveCriticalSection(&m->lock); return valid;
}
WinClipItem *win_clip_decode(WinClipMailbox *m,HGLOBAL h,bool unicode,
                             uint64_t id,uint64_t gen,uint64_t activation,uint64_t epoch)
{
    size_t bytes=GlobalSize(h), len=0, charge;
    /* Unicode must contain a complete, aligned terminating code unit. ANSI
     * input is also bounded before scanning or doing a counting conversion. */
    if (!bytes || bytes > CLIP_ITEM_MAX || (unicode && bytes % sizeof(wchar_t))) return NULL;
    const void *p=GlobalLock(h);
    if (!p) return NULL;
    int wide=0;
    size_t ansi_len=0;
    if (unicode) {
        const wchar_t *w=p;
        size_t units=bytes/sizeof(wchar_t);
        while (len < units && w[len]) len++;
        if (len == units) { GlobalUnlock(h); return NULL; }
    } else {
        const char *a=p;
        size_t n=0; while (n < bytes && a[n]) n++;
        if (n == bytes) { GlobalUnlock(h); return NULL; }
        if (n) {
            wide=MultiByteToWideChar(CP_ACP,0,a,(int)n,NULL,0);
            if (wide <= 0) { GlobalUnlock(h); return NULL; }
        }
        ansi_len=n;
        len=(size_t)wide;
    }
    if (len >= CLIP_ITEM_MAX/sizeof(wchar_t)) { GlobalUnlock(h); return NULL; }
    charge=(len+1)*sizeof(wchar_t); /* includes the NUL, for either input format */
    EnterCriticalSection(&m->lock);
    bool admitted=!m->closed && !m->blocked && m->epoch == epoch &&
        m->items < 64 && m->bytes <= CLIP_TOTAL_MAX-charge;
    if (admitted) { m->bytes+=charge; m->items++; InterlockedIncrement(&m->refs); }
    LeaveCriticalSection(&m->lock);
    if (!admitted) { GlobalUnlock(h); return NULL; }
    WinClipItem *i=snew(WinClipItem); memset(i,0,sizeof(*i));
    i->mailbox=m; i->charge=charge; i->len=len; i->tab_id=id; i->generation=gen;
    i->activation_epoch=activation; i->paste_epoch=epoch; i->text=snewn(len+1,wchar_t);
    if (unicode) memcpy(i->text,p,len*sizeof(wchar_t));
    else if (wide && MultiByteToWideChar(CP_ACP,0,p,(int)ansi_len,i->text,wide) != wide) {
        GlobalUnlock(h); win_clip_free(i); return NULL;
    }
    i->text[len]=0; GlobalUnlock(h); return i;
}
static DWORD WINAPI clip_thread(void *v)
{
    struct ClipJob *j=v; WinClipMailbox *m=j->mailbox; WinClipItem *i=NULL;
    bool unicode=true, opened=false;
    HGLOBAL h=NULL;
    if (j->provider) h=j->provider(&unicode);
    else if ((opened=OpenClipboard(NULL))) {
        h=GetClipboardData(CF_UNICODETEXT);
        if (!h) { unicode=false; h=GetClipboardData(CF_TEXT); }
    }
    if (h) i=win_clip_decode(m,h,unicode,j->id,j->generation,j->activation,j->paste_epoch);
    if (opened) CloseClipboard();
    EnterCriticalSection(&m->lock);
    if (i && !m->closed && !m->blocked && m->epoch == j->paste_epoch) {
        if (m->tail) m->tail->next=i; else m->head=i;
        m->tail=i; i=NULL;
        if (m->notify) PostMessageW(m->notify,WM_NULL,0,0);
    }
    m->workers--;
    LeaveCriticalSection(&m->lock);
    win_clip_free(i); sfree(j); release(m); return 0;
}
bool win_clip_start_provider(WinClipMailbox *m,uint64_t id,uint64_t gen,uint64_t activation,WinClipProvider provider)
{
    if (!m) return false;
    struct ClipJob *j=snew(struct ClipJob);
    EnterCriticalSection(&m->lock);
    bool allowed=!m->closed && !m->blocked && m->workers < 4 && m->items < 64;
    if (allowed) { m->workers++; InterlockedIncrement(&m->refs); }
    j->paste_epoch=m->epoch;
    LeaveCriticalSection(&m->lock);
    if (!allowed) { sfree(j); return false; }
    j->mailbox=m; j->id=id; j->generation=gen; j->activation=activation; j->provider=provider;
    HANDLE thread=CreateThread(NULL,0,clip_thread,j,0,NULL);
    if (!thread) {
        EnterCriticalSection(&m->lock); m->workers--; LeaveCriticalSection(&m->lock);
        sfree(j); release(m); return false;
    }
    CloseHandle(thread); return true;
}
bool win_clip_start(WinClipMailbox *m,uint64_t id,uint64_t gen,uint64_t activation)
{ return win_clip_start_provider(m,id,gen,activation,NULL); }
WinClipItem *win_clip_collect(WinClipMailbox *m)
{
    EnterCriticalSection(&m->lock);
    WinClipItem *i=m->head;
    if (i) { m->head=i->next; if (!m->head) m->tail=NULL; i->next=NULL; }
    LeaveCriticalSection(&m->lock);
    return i; /* charge deliberately stays with item through APP_OP */
}
size_t win_clip_bytes(WinClipMailbox *m)
{ EnterCriticalSection(&m->lock); size_t n=m->bytes; LeaveCriticalSection(&m->lock); return n; }
size_t win_clip_workers(WinClipMailbox *m)
{ EnterCriticalSection(&m->lock); size_t n=m->workers; LeaveCriticalSection(&m->lock); return n; }
uint64_t win_clip_epoch(WinClipMailbox *m)
{ EnterCriticalSection(&m->lock); uint64_t n=m->epoch; LeaveCriticalSection(&m->lock); return n; }
