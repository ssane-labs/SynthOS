/* File-system minifilters, the Windows programs' side. Every file a 64-bit-kernel Windows program opens,
   reads, writes, renames, deletes and closes is shown to the minifilter drivers loaded in kernel/ntk
   (ntflt.inc), the way NTFS shows it to an antivirus or a backup tool: an open becomes IRP_MJ_CREATE,
   ReadFile and WriteFile IRP_MJ_READ and IRP_MJ_WRITE, DeleteFile and MoveFile an open for DELETE then
   IRP_MJ_SET_INFORMATION, the last CloseHandle IRP_MJ_CLEANUP and IRP_MJ_CLOSE. And fltlib.dll: the user-mode
   half of a filter (FilterLoad, FilterConnectCommunicationPort, FilterSendMessage, FilterGetMessage,
   FilterReplyMessage). */

#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/ntk.h>
#include <synth/string.h>

#include "win32.h"

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 64-bit kernel only */

typedef int32_t HRESULT;
#define S_OK 0
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define E_OUTOFMEMORY ((HRESULT)0x8007000eu)
#define OPEN_EXISTING 3

#define HRESULT_W32(e) ((HRESULT)(0x80070000u | ((e) & 0xffffu)))
#define ERROR_IO_PENDING_ 997

static DWORD error_of(int32_t status)
{
    DWORD(WINAPI * map)
    (DWORD) = (DWORD(WINAPI *)(DWORD))w32_builtin_lookup("ntdll.dll", "RtlNtStatusToDosError");
    DWORD e = map ? map((DWORD)status) : ERROR_ACCESS_DENIED;
    return e ? e : ERROR_ACCESS_DENIED;
}

static HRESULT hresult_of(int32_t status)
{
    return status >= 0 ? S_OK : HRESULT_W32(error_of(status));
}

static void begin(struct w32_flt *f, uint8_t major)
{
    memset(&f->op, 0, sizeof(f->op));
    f->op.major = major;
    f->op.pid = w32_current_pid();
    f->op.tid = w32_thread_id();
    f->op.is32 = !w32->win64;
    f->active = false;
}

/* ---- opens */

/* false: a filter refused the open, its error set */
bool w32_flt_open_pre(struct w32_flt *f, const char *vfs, DWORD access, DWORD disposition, DWORD flags)
{
    f->active = false;
    if (!ntk_filtering())
        return true;
    begin(f, 0);
    w32_path_to_win(vfs, f->win, sizeof(f->win));
    f->op.path = (uint64_t)(uintptr_t)f->win;
    f->op.vfs = (uint64_t)(uintptr_t)vfs;
    f->op.access = access;
    f->op.disposition = disposition;
    f->op.options = vfs_is_dir(vfs) ? 0x1u : 0x40u; /* FILE_DIRECTORY_FILE, FILE_NON_DIRECTORY_FILE */
    if (flags & 0x04000000u)                        /* FILE_FLAG_DELETE_ON_CLOSE */
        f->op.options |= 0x1000u;
    f->op.share = 7;
    f->op.attributes = flags & 0xffffu;
    if (!ntk_filter_pre(&f->op)) {
        if (f->op.status < 0) {
            w32_set_error(error_of(f->op.status));
            return false;
        }
        return true; /* finished by the filter with success: the open goes ahead below it all the same */
    }
    f->active = true;
    return true;
}

/* the open's result: false when a filter cancelled it afterwards (the file is then to be closed) */
bool w32_flt_open_post(struct w32_flt *f, int err, struct w32_object *o)
{
    if (!f->active && !f->op.file)
        return true;
    f->op.status = err ? (int32_t)0xc0000034u : 0; /* STATUS_OBJECT_NAME_NOT_FOUND */
    f->op.info = err ? 0 : 1;                      /* FILE_OPENED */
    if (f->active)
        ntk_filter_post(&f->op);
    f->active = false;
    if (err)
        return true;
    if (f->op.status < 0 || !f->op.file) {
        w32_set_error(f->op.status < 0 ? error_of(f->op.status) : ERROR_ACCESS_DENIED);
        return false;
    }
    if (o) /* without an object the caller keeps it in f->op.file */
        o->flt_file = f->op.file;
    return true;
}

/* ---- reads and writes */

/* false: a filter finished the read or write itself (*done and the error say how) */
bool w32_flt_rw_pre(struct w32_flt *f, struct w32_object *o, bool write, void **buf, DWORD *n, DWORD *done)
{
    f->active = false;
    if (!o || o->type != WH_FILE || !o->flt_file || !ntk_filtering())
        return true;
    begin(f, write ? 4 : 3);
    f->op.file = o->flt_file;
    f->op.buf = (uint64_t)(uintptr_t)*buf;
    f->op.len = *n;
    f->op.offset = o->file ? o->file->pos : 0;
    if (!ntk_filter_pre(&f->op)) {
        if (done)
            *done = (DWORD)f->op.info;
        if (f->op.status < 0)
            w32_set_error(error_of(f->op.status));
        return false;
    }
    *buf = (void *)(uintptr_t)f->op.buf;
    *n = f->op.len;
    if (o->file && f->op.offset != o->file->pos)
        vfs_seek(o->file, (long)f->op.offset, VFS_SEEK_SET);
    f->active = true;
    return true;
}

/* got: the bytes done, or a negative error; the result may change */
long w32_flt_rw_post(struct w32_flt *f, long got)
{
    if (!f->active)
        return got;
    f->op.status = got < 0 ? (int32_t)0xc0000001u : 0;
    f->op.info = got < 0 ? 0 : (uint64_t)got;
    ntk_filter_post(&f->op);
    f->active = false;
    if (got >= 0 && f->op.status < 0) {
        w32_set_error(error_of(f->op.status));
        return E_PERM;
    }
    return got < 0 ? got : (long)f->op.info;
}

/* ---- delete and rename: an open for DELETE, then set information, then the handle closes */

/* false: refused, the error set */
bool w32_flt_change_pre(struct w32_flt *f, const char *vfs, const char *vfs_target, bool replace)
{
    f->active = false;
    f->op.file = 0;
    if (!ntk_filtering())
        return true;
    if (!w32_flt_open_pre(f, vfs, 0x10000u, OPEN_EXISTING, 0)) /* DELETE */
        return false;
    if (!w32_flt_open_post(f, vfs_exists(vfs) ? 0 : 2, NULL)) {
        if (f->op.file)
            ntk_filter_release(f->op.file, f->op.pid, f->op.tid, f->op.is32);
        f->op.file = 0;
        return false;
    }
    if (!f->op.file) /* not there: the change itself fails */
        return true;
    uint64_t file = f->op.file;
    begin(f, 6);
    f->op.file = file;
    if (vfs_target) {
        w32_path_to_win(vfs_target, f->target, sizeof(f->target));
        f->op.target = (uint64_t)(uintptr_t)f->target;
        f->op.info_class = 10; /* FileRenameInformation */
        f->op.replace = replace;
    } else {
        f->op.info_class = 13; /* FileDispositionInformation */
    }
    if (!ntk_filter_pre(&f->op)) {
        int32_t st = f->op.status;
        ntk_filter_release(file, f->op.pid, f->op.tid, f->op.is32);
        f->op.file = 0;
        if (st < 0) {
            w32_set_error(error_of(st));
            return false;
        }
        return true;
    }
    f->active = true;
    return true;
}

void w32_flt_change_post(struct w32_flt *f, int err)
{
    if (f->active) {
        f->op.status = err ? (int32_t)0xc0000001u : 0;
        ntk_filter_post(&f->op);
    }
    f->active = false;
    if (f->op.file)
        ntk_filter_release(f->op.file, f->op.pid, f->op.tid, f->op.is32);
    f->op.file = 0;
}

void w32_flt_close(struct w32_object *o)
{
    if (o->flt_file)
        ntk_filter_release(o->flt_file, w32_current_pid(), w32_thread_id(), !w32->win64);
    o->flt_file = 0;
}

/* ---- waiting inside a driver: other programs run */

static struct pending_get *pending;
static void kick_pending(void);

uint32_t w32_ntk_yield(void)
{
    kick_pending();
    if (!w32)
        return 0;
    struct w32_process *other = w32_ring_next(w32);
    if (w32->live_threads > 1 || (other && other != w32) || w32_host_thread()) {
        w32_block();
        return 1;
    }
    return 0;
}

/* ---- fltlib.dll */

struct pending_get {
    struct w32_process *proc;
    HANDLE h;
    uint8_t *buf;
    DWORD size;
    uint32_t *ov;
    struct pending_get *next;
};

static void kick_pending(void)
{
    for (struct pending_get *p = pending; p; p = p->next) {
        p->proc->io_gen++;
        p->proc->kicked = true;
    }
}

static int port_of(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    return o && o->type == WH_FLTPORT ? (int)o->value : 0;
}

/* FilterGetMessage reads that waited: finished when their message comes, from the process's own polls */
void w32_fltport_poll(void)
{
    for (struct pending_get **pp = &pending; *pp;) {
        struct pending_get *p = *pp;
        if (p->proc != w32) {
            pp = &p->next;
            continue;
        }
        struct w32_object *o = w32_handle_get(p->h);
        int port = o && o->type == WH_FLTPORT ? (int)o->value : 0;
        int st = port ? ntk_port_get(port, (uint64_t)(uintptr_t)p->buf, p->size) : (int)0xc0000120u;
        if (st == 0x103) { /* STATUS_PENDING */
            pp = &p->next;
            continue;
        }
        *pp = p->next;
        DWORD bytes = st >= 0 ? p->size : 0;
        w32_io_complete(o && o->type == WH_FLTPORT ? o : NULL, p->ov, (uint32_t)st, bytes, false);
        kfree(p);
    }
}

static HRESULT WINAPI FilterConnectCommunicationPort(LPCWSTR name, DWORD options, const void *ctx,
                                                     DWORD ctx_size_, void *sa, HANDLE *port)
{
    WORD ctx_size = (WORD)ctx_size_;
    if (!name || !port)
        return E_INVALIDARG;
    *port = INVALID_HANDLE_VALUE;
    char *n = w32_narrow(name);
    if (!n)
        return E_OUTOFMEMORY;
    int h = ntk_port_connect(n, (uint64_t)(uintptr_t)ctx, ctx_size, w32_current_pid());
    w32_free(n);
    if (h < 0)
        return hresult_of(h);
    HANDLE wh = w32_handle_new(WH_FLTPORT);
    struct w32_object *o = w32_handle_get(wh);
    if (!o) {
        ntk_port_close(h);
        return E_OUTOFMEMORY;
    }
    o->value = (uint32_t)h;
    *port = wh;
    return S_OK;
}

static HRESULT WINAPI FilterSendMessage(HANDLE port, void *in, DWORD in_size, void *out, DWORD out_size,
                                        DWORD *returned)
{
    int h = port_of(port);
    if (!h)
        return HRESULT_W32(ERROR_INVALID_HANDLE);
    uint32_t got = 0;
    int st = ntk_port_send(h, (uint64_t)(uintptr_t)in, in_size, (uint64_t)(uintptr_t)out, out_size, &got);
    if (returned)
        *returned = got;
    return hresult_of(st);
}

/* FILTER_MESSAGE_HEADER, then the message; synchronous, or with an OVERLAPPED that completes later */
static HRESULT WINAPI FilterGetMessage(HANDLE port, void *buf, DWORD size, void *overlapped)
{
    int h = port_of(port);
    if (!h)
        return HRESULT_W32(ERROR_INVALID_HANDLE);
    uint32_t *ov = overlapped;
    if (ov) { /* always pending, as on Windows: the next poll of this process finishes it */
        struct pending_get *p = kzalloc(sizeof(*p));
        if (!p)
            return E_OUTOFMEMORY;
        *p = (struct pending_get){w32, port, buf, size, ov, NULL};
        struct pending_get **tail = &pending;
        while (*tail)
            tail = &(*tail)->next;
        *tail = p;
        w32_ov_set(ov, 0x103, 0);
        w32->io_gen++;
        w32->kicked = true;
        return HRESULT_W32(ERROR_IO_PENDING_);
    }
    for (;;) {
        int st = ntk_port_get(h, (uint64_t)(uintptr_t)buf, size);
        if (st != 0x103)
            return st == (int)0x80000005u ? HRESULT_W32(234) /* ERROR_MORE_DATA */ : hresult_of(st);
        w32_sleep(1);
        if (!port_of(port))
            return HRESULT_W32(ERROR_INVALID_HANDLE);
    }
}

static HRESULT WINAPI FilterReplyMessage(HANDLE port, void *reply, DWORD size)
{
    int h = port_of(port);
    if (!h)
        return HRESULT_W32(ERROR_INVALID_HANDLE);
    return hresult_of(ntk_port_reply(h, (uint64_t)(uintptr_t)reply, size));
}

/* a pending FilterGetMessage ends with the port */
void w32_fltport_closed(HANDLE h)
{
    for (struct pending_get **pp = &pending; *pp;) {
        struct pending_get *p = *pp;
        if (p->proc != w32 || p->h != h) {
            pp = &p->next;
            continue;
        }
        *pp = p->next;
        w32_io_complete(NULL, p->ov, 0xc0000120u, 0, false); /* STATUS_CANCELLED */
        kfree(p);
    }
}

static HRESULT WINAPI FilterLoad(LPCWSTR name)
{
    char *n = w32_narrow(name), key[160];
    if (!n)
        return E_OUTOFMEMORY;
    ksnprintf(key, sizeof(key), "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\%s", n);
    w32_free(n);
    return hresult_of((int32_t)w32_nt_load_driver(key, true));
}

static HRESULT WINAPI FilterUnload(LPCWSTR name)
{
    char *n = w32_narrow(name), key[160];
    if (!n)
        return E_OUTOFMEMORY;
    ksnprintf(key, sizeof(key), "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\%s", n);
    w32_free(n);
    return hresult_of((int32_t)w32_nt_load_driver(key, false));
}

static const struct w32_export fltlib_exports[] = {
    W32_FN(FilterConnectCommunicationPort),
    W32_FN(FilterSendMessage),
    W32_FN(FilterGetMessage),
    W32_FN(FilterReplyMessage),
    W32_FN(FilterLoad),
    W32_FN(FilterUnload),
};

W32_EXPORTS(fltlib_module, "fltlib.dll", fltlib_exports);

#endif
