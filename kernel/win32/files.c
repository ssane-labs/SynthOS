#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/ntk.h>
#include <synth/string.h>
#include <synth/winpath.h>

#include "win32.h"

#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define GENERIC_ALL 0x10000000u
#define CREATE_NEW 1
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define OPEN_ALWAYS 4
#define TRUNCATE_EXISTING 5
#define ATTR_DIRECTORY 0x10
#define ATTR_ARCHIVE 0x20
#define ATTR_NORMAL 0x80
#define INVALID_ATTRIBUTES 0xffffffffu
#define INVALID_SET_FILE_POINTER 0xffffffffu
#define MOVEFILE_DELAY_UNTIL_REBOOT 4

static char *narrow(LPCWSTR w)
{
    return w32_narrow(w);
}

static DWORD to_wide_buffer(const char *s, LPWSTR buf, DWORD size)
{
    size_t need = w32_cp_to_wide(s, -1, NULL, 0, 1);
    if (!buf || need > size)
        return (DWORD)need;
    w32_cp_to_wide(s, -1, buf, size, 1);
    return (DWORD)(need - 1);
}

static DWORD to_ansi_buffer(const char *s, LPSTR buf, DWORD size)
{
    size_t n = strlen(s);
    if (!buf || n + 1 > size)
        return (DWORD)n + 1;
    memcpy(buf, s, n + 1);
    return (DWORD)n;
}

static uint64_t filetime_of(uint32_t epoch)
{
    return ((uint64_t)epoch + 11644473600ull) * 10000000ull;
}

static void put_filetime(uint8_t *p, uint32_t epoch)
{
    uint64_t t = filetime_of(epoch);
    memcpy(p, &t, 8);
}

static bool is_device(const char *name, const char *device)
{
    const char *base = name;
    for (const char *p = name; *p; p++)
        if (*p == '\\' || *p == '/')
            base = p + 1;
    if (str_starts(name, "\\\\.\\"))
        base = name + 4;
    return str_casecmp(base, device) == 0;
}

static HANDLE std_dup(int which)
{
    struct w32_object *o = w32_handle_get(w32_std_handle(which));
    if (o)
        o->refs++;
    return w32_std_handle(which);
}

DWORD w32_file_access(DWORD access)
{
    DWORD granted = access & 0x01ffffffu;
    if (access & 0x80000000u)
        granted |= 0x120089u;
    if (access & 0x40000000u)
        granted |= 0x120116u;
    if (access & 0x20000000u)
        granted |= 0x1200a0u;
    if (access & 0x10000000u)
        granted |= 0x1f01ffu;
    return granted ? granted : 0x100080u;
}

#ifdef __x86_64__
/* the Win32 error for an NTSTATUS a kernel driver returned */
DWORD w32_kdev_error(int status)
{
    switch ((uint32_t)status) {
    case 0xc0000034u: /* object name not found */
    case 0xc000000fu:
        return ERROR_FILE_NOT_FOUND;
    case 0xc0000022u:
        return 5; /* access denied */
    case 0xc000000du:
    case 0xc00000efu:
        return 87; /* invalid parameter */
    case 0xc0000023u:
        return 122; /* buffer too small */
    case 0x80000005u:
        return 234; /* more data */
    case 0xc0000010u:
    case 0xc0000002u:
        return 1; /* invalid function */
    case 0xc00000bbu:
        return 50; /* not supported */
    case 0xc0000008u:
        return ERROR_INVALID_HANDLE;
    case 0xc000009au:
        return 1450; /* no system resources */
    case 0xc0000120u:
        return 995; /* cancelled */
    case 0x00000102u:
        return 1460; /* timeout */
    default:
        return 31; /* a device attached to the system is not functioning */
    }
}

/* \\.\Name of a device a loaded kernel driver created, or \\?\ and a device interface it turned on */
static HANDLE open_kdev(const char *name)
{
    ntk_caller(w32_current_pid(), w32_thread_id(), !w32->win64);
    int k = ntk_open(name);
    if (k < 0) {
        w32_set_error(w32_kdev_error(k));
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = w32_handle_new(WH_KDEV);
    struct w32_object *o = w32_handle_get(h);
    if (!o) {
        ntk_close(k);
        w32_set_error(4); /* too many open files */
        return INVALID_HANDLE_VALUE;
    }
    o->value = (uint32_t)k;
    w32_set_error(0);
    return h;
}
#endif

HANDLE w32_create_file(const char *name, DWORD access, DWORD disposition)
{
#ifdef __x86_64__
    if (name && (name[0] == '\\' || name[0] == '/') && (name[1] == '\\' || name[1] == '/') &&
        (name[2] == '.' || name[2] == '?') && (name[3] == '\\' || name[3] == '/') && ntk_device_exists(name))
        return open_kdev(name);
#endif
    if (is_device(name, "CONOUT$") || is_device(name, "CON"))
        return std_dup(access & GENERIC_READ && !(access & GENERIC_WRITE) ? 0 : 1);
    if (is_device(name, "CONIN$"))
        return std_dup(0);
    if (is_device(name, "NUL"))
        return w32_handle_new(WH_NULL);
    if (w32_is_pipe_name(name))
        return w32_npipe_open(name);
    char path[PATH_MAX_LEN];
    if (w32_path(name, path, sizeof(path)) != 0) {
        w32_set_error(ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (strchr(path_basename(path), ':')) {
        /* Alternate data streams (file:Zone.Identifier) are not stored: writes vanish, reads find nothing. */
        if (disposition == OPEN_EXISTING || disposition == TRUNCATE_EXISTING) {
            w32_set_error(ERROR_FILE_NOT_FOUND);
            return INVALID_HANDLE_VALUE;
        }
        w32_set_error(0);
        return w32_handle_new(WH_NULL);
    }
    bool exists = vfs_exists(path);
    bool dir = exists && vfs_is_dir(path);
    unsigned flags = 0;
    if (access & (GENERIC_READ | GENERIC_ALL | 0x1 | 0x02000000u))
        flags |= VFS_READ;
    if (access & (GENERIC_WRITE | GENERIC_ALL | 0x2 | 0x4))
        flags |= VFS_WRITE;
    if (!flags)
        flags = VFS_READ;
    bool append = (access & 0x4) && !(access & (GENERIC_WRITE | 0x2));
    switch (disposition) {
    case CREATE_NEW:
        if (exists) {
            w32_set_error(ERROR_FILE_EXISTS);
            return INVALID_HANDLE_VALUE;
        }
        flags |= VFS_CREATE | VFS_WRITE;
        break;
    case CREATE_ALWAYS:
        flags |= VFS_CREATE | VFS_TRUNC | VFS_WRITE;
        break;
    case OPEN_EXISTING:
        break;
    case OPEN_ALWAYS:
        flags |= VFS_CREATE;
        if (!exists)
            flags |= VFS_WRITE;
        break;
    case TRUNCATE_EXISTING:
        flags |= VFS_TRUNC | VFS_WRITE;
        break;
    default:
        w32_set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (!exists && (disposition == OPEN_EXISTING || disposition == TRUNCATE_EXISTING)) {
        if (w32_logging_errors())
            klog("win32: open %s: missing", path);
        char parent[PATH_MAX_LEN];
        path_dirname(path, parent, sizeof(parent));
        w32_set_error(vfs_is_dir(parent) ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
#ifdef __x86_64__
    struct w32_flt flt;
    if (!w32_flt_open_pre(&flt, path, access, disposition, 0))
        return INVALID_HANDLE_VALUE; /* a minifilter refused it */
#endif
    if (dir)
        flags = VFS_READ;
    if (exists && (flags & VFS_WRITE))
        w32_image_detach(path);
    struct file *f;
    int err = vfs_open(path, flags, &f);
    if (err && w32_logging_errors())
        klog("win32: open %s flags %x disposition %u: %d", path, flags, (unsigned)disposition, err);
    if (err) {
#ifdef __x86_64__
        w32_flt_open_post(&flt, err, NULL);
#endif
        w32_set_error(w32_error_from_vfs(err));
        return INVALID_HANDLE_VALUE;
    }
    if (flags & VFS_TRUNC)
        w32_fcache_truncate(path, 0);
    HANDLE h = w32_handle_new(WH_FILE);
    struct w32_object *o = w32_handle_get(h);
    if (!o) {
#ifdef __x86_64__
        w32_flt_open_post(&flt, E_NOMEM, NULL);
#endif
        vfs_close(f);
        return INVALID_HANDLE_VALUE;
    }
    o->file = f;
    o->access = w32_file_access(access);
    o->append = append;
    o->path = kstrdup(path);
#ifdef __x86_64__
    if (!w32_flt_open_post(&flt, 0, o)) { /* an antivirus that cancels the open once it has looked */
        DWORD e = w32_error();
        w32_handle_close(h);
        w32_set_error(e);
        return INVALID_HANDLE_VALUE;
    }
#endif
    w32_set_error(exists && (disposition == CREATE_ALWAYS || disposition == OPEN_ALWAYS) ? ERROR_ALREADY_EXISTS : 0);
    return h;
}

/* a folder opens only with FILE_FLAG_BACKUP_SEMANTICS; without it Windows refuses, which is how fopen and the C
   runtimes learn that a name is a folder */
static bool folder_without_backup(const char *name, DWORD flags)
{
    char path[PATH_MAX_LEN];
    if ((flags & 0x02000000u) || !name || w32_is_pipe_name(name) || str_starts(name, "\\\\.\\") ||
        w32_path(name, path, sizeof(path)) != 0 ||
        !vfs_is_dir(path)) /* \\.\C: is the volume, not the folder */
        return false;
    w32_set_error(ERROR_ACCESS_DENIED);
    return true;
}

static HANDLE WINAPI CreateFileA(LPCSTR name, DWORD access, DWORD share, void *sa, DWORD disposition, DWORD flags,
                                 HANDLE tmpl)
{
    UNUSED(share);
    UNUSED(tmpl);
    if (folder_without_backup(name, flags))
        return INVALID_HANDLE_VALUE;
    return w32_inheritable(w32_create_file(name, access, disposition), sa);
}

static HANDLE WINAPI CreateFileW(LPCWSTR name, DWORD access, DWORD share, void *sa, DWORD disposition, DWORD flags,
                                 HANDLE tmpl)
{
    UNUSED(share);
    UNUSED(tmpl);
    char *n = narrow(name);
    HANDLE h = folder_without_backup(n, flags) ? INVALID_HANDLE_VALUE
                                               : w32_inheritable(w32_create_file(n, access, disposition), sa);
    w32_free(n);
    return h;
}

/* CREATEFILE2_EXTENDED_PARAMETERS: dwSize, dwFileAttributes, dwFileFlags, dwSecurityQosFlags, lpSecurityAttributes,
   hTemplateFile */
static HANDLE WINAPI CreateFile2(LPCWSTR name, DWORD access, DWORD share, DWORD disposition, const DWORD *params)
{
    DWORD flags = params ? params[1] | params[2] | params[3] : 0;
    return CreateFileW(name, access, share, params ? (void *)(uintptr_t)params[4] : NULL, disposition, flags, NULL);
}

long w32_handle_read(HANDLE h, void *buf, size_t n)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o)
        return E_BADF;
    switch (o->type) {
    case WH_STDIN:
        return w32_console_read(buf, n);
    case WH_FILE:
        return vfs_read(o->file, buf, n);
    case WH_PIPE:
        return o->pipe && o->value != 1 ? w32_pipe_read(o->pipe, buf, n, true) : E_BADF;
    case WH_NULL:
        return 0;
    default:
        return E_BADF;
    }
}

long w32_handle_write(HANDLE h, const void *buf, size_t n)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o)
        return E_BADF;
    switch (o->type) {
    case WH_STDOUT:
    case WH_STDERR:
        w32_console_write(o->type, buf, n);
        return (long)n;
    case WH_FILE: {
        if (o->append)
            vfs_seek(o->file, 0, VFS_SEEK_END);
        uint32_t at = o->file->pos;
        long put = vfs_write(o->file, buf, n);
        if (put > 0 && o->path)
            w32_fcache_write(o->path, at, buf, (uint32_t)put);
        return put;
    }
    case WH_PIPE:
        if (o->value == 2)
            return o->pipe_out ? w32_pipe_write(o->pipe_out, buf, n) : E_PIPE;
        return o->pipe && o->value ? w32_pipe_write(o->pipe, buf, n) : E_BADF;
    case WH_NULL:
        return (long)n;
    default:
        return E_BADF;
    }
}

/* what GetProcessIoCounters reports: reads and writes through handles, with their bytes */
static W32_STATE uint64_t io_reads, io_writes, io_read_bytes, io_write_bytes;

static BOOL WINAPI GetProcessIoCounters(HANDLE process, uint64_t *io)
{
    if (!io) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    struct w32_object *o = w32_handle_get(process);
    bool self = process == (HANDLE)(intptr_t)-1 || !o || o->type != WH_PROCESS || !o->max;
    memset(io, 0, 6 * sizeof(uint64_t));
    if (self) {
        io[0] = io_reads;
        io[1] = io_writes;
        io[3] = io_read_bytes;
        io[4] = io_write_bytes;
    }
    return TRUE;
}

#ifdef __x86_64__
/* a driver's read or write; an OVERLAPPED one the driver keeps (a gamepad's next report) goes on while the
   program works, and its event or completion port says when it ends */
static BOOL kdev_rw(HANDLE h, struct w32_object *o, void *buf, DWORD n, DWORD *done, uint32_t *ov, bool write)
{
    uint32_t got = 0;
    uint64_t kio = 0;
    int st = ov ? ntk_rw_start((int)o->value, write, (uint64_t)(uintptr_t)buf, n, &got, &kio)
                : ntk_rw((int)o->value, write, (uint64_t)(uintptr_t)buf, n, &got);
    if (kio) {
        w32_kdev_pending(h, kio, ov);
        w32_set_error(997); /* ERROR_IO_PENDING */
        return FALSE;
    }
    if (done)
        *done = got;
    if (ov)
        w32_ov_set(ov, (uint32_t)st, got);
    if (st < 0) {
        w32_set_error(w32_kdev_error(st));
        return FALSE;
    }
    if (ov)
        w32_io_complete(o, ov, (uint32_t)st, got, true);
    return TRUE;
}

static BOOL WINAPI DeviceIoControl(HANDLE h, DWORD code, void *in, DWORD in_len, void *out, DWORD out_len,
                                   DWORD *returned, uint32_t *ov)
{
    struct w32_object *o = w32_handle_get(h);
    if (returned)
        *returned = 0;
    if (!o) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (o->type != WH_KDEV) {
        w32_set_error(50); /* not supported */
        return FALSE;
    }
    ntk_caller(w32_current_pid(), w32_thread_id(), !w32->win64);
    uint32_t got = 0;
    int st = ntk_ioctl((int)o->value, code, (uint64_t)(uintptr_t)in, in_len, (uint64_t)(uintptr_t)out,
                       out_len, &got);
    if (returned)
        *returned = got;
    if (ov)
        w32_ov_set(ov, (uint32_t)st, got);
    if (st < 0 && (uint32_t)st != 0x80000005u) {
        w32_set_error(w32_kdev_error(st));
        return FALSE;
    }
    if (ov)
        w32_io_complete(o, ov, (uint32_t)st, got, true);
    if (st < 0) { /* STATUS_BUFFER_OVERFLOW: the data that fits, and an error */
        w32_set_error(234);
        return FALSE;
    }
    return TRUE;
}
#else
static BOOL WINAPI DeviceIoControl(HANDLE h, DWORD code, void *in, DWORD in_len, void *out, DWORD out_len,
                                   DWORD *returned, void *ov)
{
    UNUSED(h), UNUSED(code), UNUSED(in), UNUSED(in_len), UNUSED(out), UNUSED(out_len), UNUSED(ov);
    if (returned)
        *returned = 0;
    w32_set_error(50);
    return FALSE;
}
#endif

static BOOL WINAPI ReadFile(HANDLE h, void *buf, DWORD n, DWORD *read, void *overlapped)
{
    uint32_t *ov = overlapped;
    struct w32_object *o = w32_handle_get(h);
    if (read)
        *read = 0;
#ifdef __x86_64__
    if (o && o->type == WH_KDEV)
        return kdev_rw(h, o, buf, n, read, ov, false);
#endif
    if (ov && o && o->type == WH_PIPE) {
        int e = w32_pipe_overlapped(h, o, buf, n, read, ov, false);
        if (e)
            w32_set_error((DWORD)e);
        return e == 0;
    }
    if (ov && o && o->type == WH_FILE)
        vfs_seek(o->file, (long)w32_ov_offset(ov), VFS_SEEK_SET);
#ifdef __x86_64__
    struct w32_flt flt;
    DWORD by_filter = 0;
    if (!w32_flt_rw_pre(&flt, o, false, &buf, &n, &by_filter)) { /* a minifilter answered the read itself */
        if (flt.op.status < 0)
            return FALSE;
        if (read)
            *read = by_filter;
        if (ov)
            w32_io_complete(o, ov, 0, by_filter, true);
        return TRUE;
    }
    long got = w32_flt_rw_post(&flt, w32_handle_read(h, buf, n));
#else
    long got = w32_handle_read(h, buf, n);
#endif
    if (got < 0) {
        w32_set_error(got == E_BADF ? ERROR_INVALID_HANDLE : w32_error_from_vfs((int)got));
        return FALSE;
    }
    if (read)
        *read = (DWORD)got;
    io_reads++;
    io_read_bytes += (uint64_t)got;
    if (ov) {
        if (!got && n && o && o->type == WH_FILE) {
            w32_ov_set(ov, 0xc0000011u, 0);
            w32_set_error(38);
            return FALSE;
        }
        w32_io_complete(o, ov, 0, (uint32_t)got, true);
    }
    return TRUE;
}

static BOOL WINAPI WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped)
{
    uint32_t *ov = overlapped;
    struct w32_object *o = w32_handle_get(h);
    if (written)
        *written = 0;
#ifdef __x86_64__
    if (o && o->type == WH_KDEV)
        return kdev_rw(h, o, (void *)buf, n, written, ov, true);
#endif
    if (ov && o && o->type == WH_PIPE) {
        int e = w32_pipe_overlapped(h, o, (void *)buf, n, written, ov, true);
        if (e)
            w32_set_error((DWORD)e);
        return e == 0;
    }
    if (ov && o && o->type == WH_FILE && !o->append)
        vfs_seek(o->file, (long)w32_ov_offset(ov), VFS_SEEK_SET);
#ifdef __x86_64__
    struct w32_flt flt;
    DWORD by_filter = 0;
    if (!w32_flt_rw_pre(&flt, o, true, (void **)&buf, &n, &by_filter)) { /* a minifilter refused or did it */
        if (flt.op.status < 0)
            return FALSE;
        if (written)
            *written = by_filter;
        if (ov)
            w32_io_complete(o, ov, 0, by_filter, true);
        return TRUE;
    }
    long put = w32_flt_rw_post(&flt, w32_handle_write(h, buf, n));
#else
    long put = w32_handle_write(h, buf, n);
#endif
    if (put < 0) {
        w32_set_error(put == E_BADF ? ERROR_INVALID_HANDLE : w32_error_from_vfs((int)put));
        return FALSE;
    }
    if (written)
        *written = (DWORD)put;
    io_writes++;
    io_write_bytes += (uint64_t)put;
    if (ov)
        w32_io_complete(o, ov, 0, (uint32_t)put, true);
    return TRUE;
}

static struct w32_object *file_object(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != WH_FILE) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return o;
}

static DWORD WINAPI SetFilePointer(HANDLE h, LONG distance, LONG *high, DWORD method)
{
    struct w32_object *o = w32_handle_get(h);
#ifdef __x86_64__
    if (o && o->type == WH_KDEV) { /* a disk: positions past 4 GiB through high */
        int64_t d = high ? (int64_t)((uint64_t)(uint32_t)*high << 32 | (uint32_t)distance) : distance;
        uint64_t pos = 0;
        int st = ntk_seek((int)o->value, d, method, &pos);
        if (st < 0) {
            w32_set_error(w32_kdev_error(st));
            return INVALID_SET_FILE_POINTER;
        }
        if (high)
            *high = (LONG)(pos >> 32);
        w32_set_error(0);
        return (DWORD)pos;
    }
#endif
    if (o && o->type != WH_FILE)
        return 0;
    if (!(o = file_object(h)))
        return INVALID_SET_FILE_POINTER;
    long off = distance;
    if (high && *high && *high != -1) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return INVALID_SET_FILE_POINTER;
    }
    long pos = vfs_seek(o->file, off, (int)method);
    if (pos < 0) {
        w32_set_error(131);
        return INVALID_SET_FILE_POINTER;
    }
    if (high)
        *high = 0;
    w32_set_error(0);
    return (DWORD)pos;
}

static BOOL WINAPI SetFilePointerEx(HANDLE h, LONGLONG distance, LONGLONG *out, DWORD method)
{
#ifdef __x86_64__
    struct w32_object *k = w32_handle_get(h);
    if (k && k->type == WH_KDEV) {
        uint64_t pos = 0;
        int st = ntk_seek((int)k->value, distance, method, &pos);
        if (st < 0) {
            w32_set_error(w32_kdev_error(st));
            return FALSE;
        }
        if (out)
            *out = (LONGLONG)pos;
        return TRUE;
    }
#endif
    struct w32_object *o = file_object(h);
    if (!o)
        return FALSE;
    long pos = vfs_seek(o->file, (long)distance, (int)method);
    if (pos < 0) {
        w32_set_error(131);
        return FALSE;
    }
    if (out)
        *out = pos;
    return TRUE;
}

static DWORD WINAPI GetFileSize(HANDLE h, DWORD *high)
{
    struct w32_object *o = file_object(h);
    struct vstat st;
    if (high)
        *high = 0;
    if (!o || vfs_fstat(o->file, &st) != 0)
        return 0xffffffffu;
    return st.size;
}

static BOOL WINAPI GetFileSizeEx(HANDLE h, LONGLONG *size)
{
    struct w32_object *o = file_object(h);
    struct vstat st;
    if (!o || vfs_fstat(o->file, &st) != 0)
        return FALSE;
    *size = st.size;
    return TRUE;
}

static DWORD WINAPI GetFileType(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o)
        return 0;
    switch (o->type) {
    case WH_STDIN:
        return stream_is_console(w32->ctx->in) ? 2 : 3;
    case WH_STDOUT:
        return stream_is_console(w32->ctx->out) ? 2 : 3;
    case WH_STDERR:
        return stream_is_console(w32->ctx->err) ? 2 : 3;
    case WH_NULL:
        return 2;
    case WH_PIPE:
        return 3;
    default:
        return 1;
    }
}

/* Done at once; the completion routine runs in the caller's next alertable wait. */
static BOOL file_ex(HANDLE h, void *buf, DWORD n, uint32_t *ov, void *done, bool write)
{
    struct w32_object *o = w32_handle_get(h);
    if (!ov || !done) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD moved = 0;
    void *use = o && o->type == WH_FILE ? ov : NULL;
    BOOL ok = write ? WriteFile(h, buf, n, &moved, use) : ReadFile(h, buf, n, &moved, use);
    if (!ok)
        return FALSE;
    ov[0] = 0;
    ov[1] = moved;
    if (!w32_apc_queue_io(done, ov, 0, moved)) {
        w32_set_error(8);
        return FALSE;
    }
    return TRUE;
}

static BOOL WINAPI ReadFileEx(HANDLE h, void *buf, DWORD n, void *ov, void *done)
{
    return file_ex(h, buf, n, ov, done, false);
}

static BOOL WINAPI WriteFileEx(HANDLE h, const void *buf, DWORD n, void *ov, void *done)
{
    return file_ex(h, (void *)buf, n, ov, done, true);
}

static BOOL WINAPI SetEndOfFile(HANDLE h)
{
    struct w32_object *o = file_object(h);
    if (!o || !o->file->vn->ops->truncate || o->file->vn->ops->truncate(o->file->vn, o->file->pos) != 0)
        return FALSE;
    if (o->path)
        w32_fcache_truncate(o->path, o->file->pos);
    return TRUE;
}

static BOOL WINAPI FlushFileBuffers(HANDLE h)
{
    UNUSED(h);
    return TRUE;
}

static BOOL fs_result(int err)
{
    if (err) {
        w32_set_error(w32_error_from_vfs(err));
        return FALSE;
    }
    return TRUE;
}

static BOOL delete_file(const char *name)
{
    char path[PATH_MAX_LEN];
    int err = w32_path(name, path, sizeof(path));
    if (!err && vfs_is_dir(path))
        err = E_PERM;
    if (err)
        return fs_result(err);
#ifdef __x86_64__
    struct w32_flt flt;
    if (!w32_flt_change_pre(&flt, path, NULL, false))
        return FALSE; /* a minifilter refused the delete */
#endif
    w32_fcache_forget(path);
    err = vfs_unlink(path);
#ifdef __x86_64__
    w32_flt_change_post(&flt, err);
#endif
    return fs_result(err);
}

static BOOL WINAPI DeleteFileA(LPCSTR name)
{
    return delete_file(name);
}

static BOOL WINAPI DeleteFileW(LPCWSTR name)
{
    char *n = narrow(name);
    BOOL ok = delete_file(n);
    w32_free(n);
    return ok;
}

static BOOL move_file(const char *from, const char *to, DWORD flags)
{
    char a[PATH_MAX_LEN], b[PATH_MAX_LEN];
    if (!to) {
        /* no target: delete, at the next boot on Windows; nothing here keeps a file in use, so it goes now */
        if (!(flags & MOVEFILE_DELAY_UNTIL_REBOOT)) {
            w32_set_error(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        int err = w32_path(from, a, sizeof(a));
        if (!err)
            w32_fcache_forget(a);
        return fs_result(err ? err : vfs_unlink(a));
    }
    int err = w32_path(from, a, sizeof(a));
    if (!err)
        err = w32_path(to, b, sizeof(b));
    if (err)
        return fs_result(err);
    if (vfs_exists(b) && !(flags & 1)) {
        w32_set_error(ERROR_ALREADY_EXISTS);
        return FALSE;
    }
#ifdef __x86_64__
    struct w32_flt flt;
    if (!w32_flt_change_pre(&flt, a, b, flags & 1))
        return FALSE; /* a minifilter refused the rename */
#endif
    if (vfs_exists(b))
        vfs_unlink(b);
    w32_fcache_forget(a);
    w32_fcache_forget(b);
    err = vfs_rename(a, b);
    if (err == E_XDEV && (err = vfs_copy(a, b)) == 0)
        err = vfs_unlink(a);
#ifdef __x86_64__
    w32_flt_change_post(&flt, err);
#endif
    if (err && w32_logging_errors())
        klog("win32: move %s -> %s: %d", a, b, err);
    return fs_result(err);
}

static BOOL WINAPI MoveFileA(LPCSTR from, LPCSTR to)
{
    return move_file(from, to, 0);
}

static BOOL WINAPI MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags)
{
    return move_file(from, to, flags);
}

static BOOL WINAPI MoveFileW(LPCWSTR from, LPCWSTR to)
{
    char *a = narrow(from), *b = narrow(to);
    BOOL ok = move_file(a, b, 0);
    w32_free(a);
    w32_free(b);
    return ok;
}

static BOOL WINAPI MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags)
{
    char *a = narrow(from), *b = narrow(to);
    BOOL ok = move_file(a, b, flags);
    w32_free(a);
    w32_free(b);
    return ok;
}

static BOOL WINAPI MoveFileWithProgressW(LPCWSTR from, LPCWSTR to, void *progress, void *data, DWORD flags)
{
    UNUSED(progress);
    UNUSED(data);
    return MoveFileExW(from, to, flags);
}

static BOOL copy_file(const char *from, const char *to, BOOL fail_if_exists)
{
    char a[PATH_MAX_LEN], b[PATH_MAX_LEN];
    int err = w32_path(from, a, sizeof(a));
    if (!err)
        err = w32_path(to, b, sizeof(b));
    if (!err && fail_if_exists && vfs_exists(b)) {
        w32_set_error(ERROR_FILE_EXISTS);
        return FALSE;
    }
    return fs_result(err ? err : vfs_copy(a, b));
}

static BOOL WINAPI CopyFileA(LPCSTR from, LPCSTR to, BOOL fail)
{
    return copy_file(from, to, fail);
}

static BOOL WINAPI CopyFileW(LPCWSTR from, LPCWSTR to, BOOL fail)
{
    char *a = narrow(from), *b = narrow(to);
    BOOL ok = copy_file(a, b, fail);
    w32_free(a);
    w32_free(b);
    return ok;
}

/* the progress routine is not called: the copy is one step */
static BOOL WINAPI CopyFileExW(LPCWSTR from, LPCWSTR to, void *progress, void *data, BOOL *cancel, DWORD flags)
{
    UNUSED(progress);
    UNUSED(data);
    if (cancel && *cancel) {
        w32_set_error(1235);
        return FALSE;
    }
    return CopyFileW(from, to, (flags & 1) != 0);
}

static BOOL WINAPI CopyFileExA(LPCSTR from, LPCSTR to, void *progress, void *data, BOOL *cancel, DWORD flags)
{
    UNUSED(progress);
    UNUSED(data);
    if (cancel && *cancel) {
        w32_set_error(1235);
        return FALSE;
    }
    return copy_file(from, to, (flags & 1) != 0);
}

static BOOL make_dir(const char *name)
{
    char path[PATH_MAX_LEN];
    int err = w32_path(name, path, sizeof(path));
    return fs_result(err ? err : vfs_mkdir(path));
}

static BOOL WINAPI CreateDirectoryA(LPCSTR name, void *sa)
{
    UNUSED(sa);
    return make_dir(name);
}

static BOOL WINAPI CreateDirectoryW(LPCWSTR name, void *sa)
{
    UNUSED(sa);
    char *n = narrow(name);
    BOOL ok = make_dir(n);
    w32_free(n);
    return ok;
}

static BOOL remove_dir(const char *name)
{
    char path[PATH_MAX_LEN];
    int err = w32_path(name, path, sizeof(path));
    if (!err && !vfs_is_dir(path))
        err = vfs_exists(path) ? E_NOTDIR : E_NOENT;
    return fs_result(err ? err : vfs_unlink(path));
}

static BOOL WINAPI RemoveDirectoryA(LPCSTR name)
{
    return remove_dir(name);
}

static BOOL WINAPI RemoveDirectoryW(LPCWSTR name)
{
    char *n = narrow(name);
    BOOL ok = remove_dir(n);
    w32_free(n);
    return ok;
}

static DWORD attributes(const char *name, struct vstat *st)
{
    char path[PATH_MAX_LEN];
    if (w32_path(name, path, sizeof(path)) != 0 || vfs_stat(path, st) != 0) {
        if (w32_logging_errors())
            klog("win32: attributes %s: missing", name);
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return INVALID_ATTRIBUTES;
    }
    return st->type == VN_DIR ? ATTR_DIRECTORY : ATTR_ARCHIVE;
}

static DWORD WINAPI GetFileAttributesA(LPCSTR name)
{
    struct vstat st;
    return attributes(name, &st);
}

static DWORD WINAPI GetFileAttributesW(LPCWSTR name)
{
    char *n = narrow(name);
    struct vstat st;
    DWORD a = attributes(n, &st);
    w32_free(n);
    return a;
}

static BOOL attributes_ex(const char *name, uint8_t *data)
{
    struct vstat st;
    DWORD a = attributes(name, &st);
    if (a == INVALID_ATTRIBUTES)
        return FALSE;
    memset(data, 0, 36);
    memcpy(data, &a, 4);
    put_filetime(data + 4, st.mtime);
    put_filetime(data + 12, st.mtime);
    put_filetime(data + 20, st.mtime);
    memcpy(data + 32, &st.size, 4);
    return TRUE;
}

static BOOL WINAPI GetFileAttributesExA(LPCSTR name, int level, uint8_t *data)
{
    UNUSED(level);
    return attributes_ex(name, data);
}

static DWORD WINAPI GetCompressedFileSizeW(LPCWSTR name, DWORD *high)
{
    char *n = narrow(name);
    struct vstat st;
    DWORD a = attributes(n, &st);
    w32_free(n);
    if (high)
        *high = 0;
    return a == INVALID_ATTRIBUTES ? INVALID_ATTRIBUTES : st.size;
}

static BOOL WINAPI GetFileAttributesExW(LPCWSTR name, int level, uint8_t *data)
{
    UNUSED(level);
    char *n = narrow(name);
    BOOL ok = attributes_ex(n, data);
    w32_free(n);
    return ok;
}

static BOOL WINAPI SetFileAttributesA(LPCSTR name, DWORD attrs)
{
    UNUSED(attrs);
    struct vstat st;
    return attributes(name, &st) != INVALID_ATTRIBUTES;
}

static BOOL WINAPI SetFileAttributesW(LPCWSTR name, DWORD attrs)
{
    UNUSED(attrs);
    char *n = narrow(name);
    struct vstat st;
    BOOL ok = attributes(n, &st) != INVALID_ATTRIBUTES;
    w32_free(n);
    return ok;
}

static BOOL WINAPI GetFileInformationByHandle(HANDLE h, uint8_t *info)
{
    struct w32_object *o = w32_handle_get(h);
    memset(info, 0, 52);
    if (!o)
        return FALSE;
    if (o->type != WH_FILE) {
        memcpy(info, &(DWORD){ATTR_NORMAL}, 4);
        return TRUE;
    }
    struct vstat st;
    vfs_fstat(o->file, &st);
    DWORD a = st.type == VN_DIR ? ATTR_DIRECTORY : ATTR_ARCHIVE;
    memcpy(info, &a, 4);
    put_filetime(info + 4, st.mtime);
    put_filetime(info + 12, st.mtime);
    put_filetime(info + 20, st.mtime);
    memcpy(info + 28, &(DWORD){0x53594e54}, 4);
    memcpy(info + 36, &st.size, 4);
    memcpy(info + 40, &(DWORD){1}, 4);
    memcpy(info + 48, &st.inode, 4);
    return TRUE;
}

static BOOL WINAPI GetFileTime(HANDLE h, uint8_t *created, uint8_t *accessed, uint8_t *written)
{
    struct w32_object *o = file_object(h);
    struct vstat st;
    if (!o || vfs_fstat(o->file, &st) != 0)
        return FALSE;
    if (created)
        put_filetime(created, st.mtime);
    if (accessed)
        put_filetime(accessed, st.mtime);
    if (written)
        put_filetime(written, st.mtime);
    return TRUE;
}

static BOOL WINAPI SetFileTime(HANDLE h, const void *c, const void *a, const void *w)
{
    UNUSED(c);
    UNUSED(a);
    UNUSED(w);
    return file_object(h) != NULL;
}

void w32_find_free(struct w32_find *f)
{
    for (uint32_t i = 0; i < f->count; i++)
        kfree(f->names[i]);
    kfree(f->names);
    kfree(f);
}

static bool find_snapshot(struct w32_find *f)
{
    struct vdir d;
    if (vfs_opendir(f->dir, &d) != 0)
        return false;
    struct vfs_dirent ent;
    uint32_t cap = 0;
    bool ok = true;
    while (ok && vfs_readdir(&d, &ent) == 0) {
        if (f->count == cap) {
            cap = cap ? cap * 2 : 32;
            char **grown = krealloc(f->names, cap * sizeof(*grown));
            if (!grown) {
                ok = false;
                break;
            }
            f->names = grown;
        }
        ok = (f->names[f->count] = kstrdup(ent.name)) != NULL;
        f->count += ok;
    }
    vfs_closedir(&d);
    return ok;
}

static bool find_step(struct w32_find *f, struct w32_find_entry *out)
{
    bool root = strcmp(f->dir, "/") == 0;
    for (;;) {
        uint32_t i = f->index++;
        if (!root && i < 2) {
            str_copy(out->name, i == 0 ? "." : "..", sizeof(out->name));
            out->type = VN_DIR;
            out->size = 0;
            out->mtime = 0;
        } else {
            uint32_t at = root ? i : i - 2;
            if (at >= f->count)
                return false;
            char full[PATH_MAX_LEN];
            struct vstat st = {0};
            if (path_join(f->dir, f->names[at], full, sizeof(full)) != 0 || vfs_stat(full, &st) != 0)
                continue;
            str_copy(out->name, f->names[at], sizeof(out->name));
            out->type = st.type == VN_DIR ? VN_DIR : VN_FILE;
            out->size = st.size;
            out->mtime = st.mtime;
        }
        if (strcmp(f->pattern, "*") == 0 || strcmp(f->pattern, "*.*") == 0 ||
            wildcard_match(f->pattern, out->name, true))
            return true;
    }
}

static void fill_find_a(uint8_t *data, const struct w32_find_entry *e)
{
    memset(data, 0, 320);
    DWORD a = e->type == VN_DIR ? ATTR_DIRECTORY : ATTR_ARCHIVE;
    memcpy(data, &a, 4);
    put_filetime(data + 4, e->mtime);
    put_filetime(data + 12, e->mtime);
    put_filetime(data + 20, e->mtime);
    memcpy(data + 32, &e->size, 4);
    str_copy((char *)data + 44, e->name, 260);
}

static void fill_find_w(uint8_t *data, const struct w32_find_entry *e)
{
    memset(data, 0, 592);
    DWORD a = e->type == VN_DIR ? ATTR_DIRECTORY : ATTR_ARCHIVE;
    memcpy(data, &a, 4);
    put_filetime(data + 4, e->mtime);
    put_filetime(data + 12, e->mtime);
    put_filetime(data + 20, e->mtime);
    memcpy(data + 32, &e->size, 4);
    w32_cp_to_wide(e->name, -1, (WCHAR *)(data + 44), 259, 1);
}

HANDLE w32_find_first(const char *spec, struct w32_find_entry *e)
{
    char copy[PATH_MAX_LEN];
    str_copy(copy, spec, sizeof(copy));
    char *sep = NULL;
    for (char *p = copy; *p; p++)
        if (*p == '\\' || *p == '/')
            sep = p;
    const char *pattern = copy;
    char dir_part[PATH_MAX_LEN] = ".";
    if (sep) {
        *sep = 0;
        str_copy(dir_part, copy[0] ? copy : "\\", sizeof(dir_part));
        if (strlen(dir_part) == 2 && dir_part[1] == ':')
            str_append(dir_part, "\\", sizeof(dir_part));
        pattern = sep + 1;
    } else if (copy[0] && copy[1] == ':') {
        dir_part[0] = copy[0];
        dir_part[1] = ':';
        dir_part[2] = 0;
        pattern = copy + 2;
    }
    struct w32_find *f = kzalloc(sizeof(*f));
    if (!f)
        return INVALID_HANDLE_VALUE;
    /* a name without wildcards is looked up directly: C:\Program Files and the like are mapped, not listed */
    char whole[PATH_MAX_LEN];
    struct vstat st;
    if (*pattern && !strchr(pattern, '*') && !strchr(pattern, '?') &&
        w32_path(spec, whole, sizeof(whole)) == 0 && vfs_stat(whole, &st) == 0) {
        char parent[PATH_MAX_LEN], real[NAME_MAX_LEN];
        path_dirname(whole, parent, sizeof(parent));
        bool found = vfs_find_nocase(parent, pattern, real, sizeof(real));
        str_copy(e->name, found ? real : pattern, sizeof(e->name));
        e->type = st.type == VN_DIR ? VN_DIR : VN_FILE;
        e->size = st.size;
        e->mtime = st.mtime;
        str_copy(f->dir, "/", sizeof(f->dir));
        f->index = 0;
        HANDLE h = w32_handle_new(WH_FIND);
        struct w32_object *o = w32_handle_get(h);
        if (!o) {
            w32_find_free(f);
            return INVALID_HANDLE_VALUE;
        }
        o->find = f;
        return h;
    }
    if (w32_path(dir_part, f->dir, sizeof(f->dir)) != 0 || !vfs_is_dir(f->dir)) {
        kfree(f);
        w32_set_error(ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    str_copy(f->pattern, *pattern ? pattern : "*", sizeof(f->pattern));
    if (!find_snapshot(f) || !find_step(f, e)) {
        w32_find_free(f);
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = w32_handle_new(WH_FIND);
    struct w32_object *o = w32_handle_get(h);
    if (!o) {
        w32_find_free(f);
        return INVALID_HANDLE_VALUE;
    }
    o->find = f;
    return h;
}

bool w32_find_next(HANDLE h, struct w32_find_entry *e)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != WH_FIND) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return false;
    }
    if (!find_step(o->find, e)) {
        w32_set_error(ERROR_NO_MORE_FILES);
        return false;
    }
    return true;
}

static HANDLE find_first(const char *spec, uint8_t *data, bool wide)
{
    struct w32_find_entry e;
    HANDLE h = w32_find_first(spec, &e);
    if (h == INVALID_HANDLE_VALUE)
        return h;
    if (wide)
        fill_find_w(data, &e);
    else
        fill_find_a(data, &e);
    return h;
}

static BOOL find_next(HANDLE h, uint8_t *data, bool wide)
{
    struct w32_find_entry e;
    if (!w32_find_next(h, &e))
        return FALSE;
    if (wide)
        fill_find_w(data, &e);
    else
        fill_find_a(data, &e);
    return TRUE;
}

/* alternate data streams are not listed: a file has only its unnamed one */
static HANDLE WINAPI FindFirstStreamW(LPCWSTR name, int level, void *data, DWORD flags)
{
    UNUSED(name);
    UNUSED(level);
    UNUSED(data);
    UNUSED(flags);
    w32_set_error(38);
    return INVALID_HANDLE_VALUE;
}

static HANDLE WINAPI FindFirstFileA(LPCSTR spec, uint8_t *data)
{
    return find_first(spec, data, false);
}

static HANDLE WINAPI FindFirstFileW(LPCWSTR spec, uint8_t *data)
{
    char *n = narrow(spec);
    HANDLE h = find_first(n, data, true);
    w32_free(n);
    return h;
}

static HANDLE WINAPI FindFirstFileExA(LPCSTR spec, int level, uint8_t *data, int op, void *filter, DWORD flags)
{
    UNUSED(level);
    UNUSED(op);
    UNUSED(filter);
    UNUSED(flags);
    return find_first(spec, data, false);
}

static HANDLE WINAPI FindFirstFileExW(LPCWSTR spec, int level, uint8_t *data, int op, void *filter, DWORD flags)
{
    UNUSED(level);
    UNUSED(op);
    UNUSED(filter);
    UNUSED(flags);
    return FindFirstFileW(spec, data);
}

static BOOL WINAPI FindNextFileA(HANDLE h, uint8_t *data)
{
    return find_next(h, data, false);
}

static BOOL WINAPI FindNextFileW(HANDLE h, uint8_t *data)
{
    return find_next(h, data, true);
}

static BOOL WINAPI FindClose(HANDLE h)
{
    return w32_handle_close(h);
}

static DWORD WINAPI GetCurrentDirectoryA(DWORD size, LPSTR buf)
{
    char win[PATH_MAX_LEN];
    w32_path_to_win(w32->cwd, win, sizeof(win));
    return to_ansi_buffer(win, buf, size);
}

static DWORD WINAPI GetCurrentDirectoryW(DWORD size, LPWSTR buf)
{
    char win[PATH_MAX_LEN];
    w32_path_to_win(w32->cwd, win, sizeof(win));
    return to_wide_buffer(win, buf, size);
}

static BOOL set_cwd(const char *name)
{
    char path[PATH_MAX_LEN];
    if (w32_path(name, path, sizeof(path)) != 0 || !vfs_is_dir(path)) {
        w32_set_error(ERROR_PATH_NOT_FOUND);
        return FALSE;
    }
    str_copy(w32->cwd, path, sizeof(w32->cwd));
    return TRUE;
}

static BOOL WINAPI SetCurrentDirectoryA(LPCSTR name)
{
    return set_cwd(name);
}

static BOOL WINAPI SetCurrentDirectoryW(LPCWSTR name)
{
    char *n = narrow(name);
    BOOL ok = set_cwd(n);
    w32_free(n);
    return ok;
}

static void full_path(const char *name, char *out, size_t cap)
{
    char path[PATH_MAX_LEN];
    if (w32_path(name, path, sizeof(path)) != 0)
        str_copy(path, w32->cwd, sizeof(path));
    w32_path_to_win(path, out, cap);
}

static DWORD WINAPI GetFullPathNameA(LPCSTR name, DWORD size, LPSTR buf, LPSTR *file_part)
{
    char win[PATH_MAX_LEN];
    full_path(name, win, sizeof(win));
    DWORD n = to_ansi_buffer(win, buf, size);
    if (file_part && buf && n < size) {
        char *slash = strrchr(buf, '\\');
        *file_part = slash && slash[1] ? slash + 1 : NULL;
    }
    return n;
}

static DWORD WINAPI GetFullPathNameW(LPCWSTR name, DWORD size, LPWSTR buf, LPWSTR *file_part)
{
    char *n = narrow(name);
    char win[PATH_MAX_LEN];
    full_path(n, win, sizeof(win));
    w32_free(n);
    DWORD len = to_wide_buffer(win, buf, size);
    if (file_part && buf && len < size) {
        *file_part = NULL;
        for (DWORD i = 0; i < len; i++)
            if (buf[i] == '\\' && i + 1 < len)
                *file_part = buf + i + 1;
    }
    return len;
}

static bool search_in(const char *dir, const char *name, const char *ext, char *out, size_t cap)
{
    const char *base = strrchr(name, '\\');
    char win[PATH_MAX_LEN], path[PATH_MAX_LEN];
    ksnprintf(win, sizeof(win), "%s%s%s%s", dir, *dir && !str_ends(dir, "\\") ? "\\" : "", name,
              ext && !strchr(base ? base : name, '.') ? ext : "");
    if (w32_path(win, path, sizeof(path)) || !vfs_exists(path))
        return false;
    w32_path_to_win(path, out, cap);
    return true;
}

static bool search_list(const char *list, const char *name, const char *ext, char *out, size_t cap)
{
    while (list && *list) {
        const char *end = strchr(list, ';');
        size_t n = end ? (size_t)(end - list) : strlen(list);
        char dir[PATH_MAX_LEN];
        str_copy(dir, list, MIN(n + 1, sizeof(dir)));
        if (*dir && search_in(dir, name, ext, out, cap))
            return true;
        list = end ? end + 1 : NULL;
    }
    return false;
}

/* SearchPath: the given directories, else the program's directory, the current one, System32, Windows and PATH */
static bool search_path(const char *dirs, const char *name, const char *ext, char *out, size_t cap)
{
    if (strchr(name, '\\') || strchr(name, '/') || strchr(name, ':'))
        return search_in("", name, ext, out, cap);
    if (dirs)
        return search_list(dirs, name, ext, out, cap);
    char dir[PATH_MAX_LEN];
    w32_path_to_win(w32->main ? w32->main->path : w32->cwd, dir, sizeof(dir));
    char *slash = strrchr(dir, '\\');
    if (w32->main && slash)
        *slash = 0;
    if (search_in(dir, name, ext, out, cap) || search_in(".", name, ext, out, cap) ||
        search_in("C:\\Windows\\System32", name, ext, out, cap) || search_in("C:\\Windows", name, ext, out, cap) ||
        search_list(w32_getenv("PATH"), name, ext, out, cap))
        return true;
    char dll[PATH_MAX_LEN];
    ksnprintf(dll, sizeof(dll), "%s%s", name, ext && !strchr(name, '.') ? ext : "");
    if (!w32_is_system_dll(dll))
        return false;
    ksnprintf(out, cap, "C:\\Windows\\System32\\%s", dll);
    return true;
}

static DWORD WINAPI SearchPathA(LPCSTR dirs, LPCSTR name, LPCSTR ext, DWORD size, LPSTR buf, LPSTR *file_part)
{
    char win[PATH_MAX_LEN];
    if (!name || !search_path(dirs, name, ext, win, sizeof(win))) {
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return 0;
    }
    DWORD n = to_ansi_buffer(win, buf, size);
    if (file_part && buf && n < size)
        *file_part = strrchr(buf, '\\') ? strrchr(buf, '\\') + 1 : buf;
    return n;
}

static DWORD WINAPI SearchPathW(LPCWSTR dirs, LPCWSTR name, LPCWSTR ext, DWORD size, LPWSTR buf, LPWSTR *file_part)
{
    char *d = narrow(dirs), *n = narrow(name), *e = narrow(ext);
    char win[PATH_MAX_LEN];
    bool found = n && search_path(d, n, e, win, sizeof(win));
    w32_free(d);
    w32_free(n);
    w32_free(e);
    if (!found) {
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return 0;
    }
    DWORD len = to_wide_buffer(win, buf, size);
    if (file_part && buf && len < size) {
        *file_part = buf;
        for (DWORD i = 0; i < len; i++)
            if (buf[i] == '\\')
                *file_part = buf + i + 1;
    }
    return len;
}

static DWORD WINAPI GetTempPathA(DWORD size, LPSTR buf)
{
    return to_ansi_buffer("C:\\Windows\\Temp\\", buf, size);
}

static DWORD WINAPI GetTempPathW(DWORD size, LPWSTR buf)
{
    return to_wide_buffer("C:\\Windows\\Temp\\", buf, size);
}

static DWORD WINAPI GetTempPath2W(DWORD size, LPWSTR buf)
{
    return GetTempPathW(size, buf);
}

static UINT temp_name(const char *dir, const char *prefix, UINT unique, char *out)
{
    for (UINT n = unique ? unique : (hal_entropy() & 0xffff) | 1;; n++) {
        ksnprintf(out, PATH_MAX_LEN, "%s%s%.3s%04X.tmp", dir, str_ends(dir, "\\") ? "" : "\\", prefix,
                  n & 0xffff);
        if (unique)
            return unique;
        char path[PATH_MAX_LEN];
        if (w32_path(out, path, sizeof(path)) == 0 && !vfs_exists(path)) {
            vfs_write_all(path, "", 0);
            return n & 0xffff;
        }
    }
}

static UINT WINAPI GetTempFileNameA(LPCSTR dir, LPCSTR prefix, UINT unique, LPSTR out)
{
    return temp_name(dir, prefix, unique, out);
}

static UINT WINAPI GetTempFileNameW(LPCWSTR dir, LPCWSTR prefix, UINT unique, LPWSTR out)
{
    char *d = narrow(dir), *p = narrow(prefix), tmp[PATH_MAX_LEN];
    UINT r = temp_name(d, p, unique, tmp);
    w32_free(d);
    w32_free(p);
    w32_cp_to_wide(tmp, -1, out, 260, 1);
    return r;
}

static UINT WINAPI GetWindowsDirectoryA(LPSTR buf, UINT size)
{
    return to_ansi_buffer("C:\\Windows", buf, size);
}

static UINT WINAPI GetWindowsDirectoryW(LPWSTR buf, UINT size)
{
    return to_wide_buffer("C:\\Windows", buf, size);
}

static UINT WINAPI GetSystemDirectoryA(LPSTR buf, UINT size)
{
    return to_ansi_buffer("C:\\Windows\\System32", buf, size);
}

static UINT WINAPI GetSystemDirectoryW(LPWSTR buf, UINT size)
{
    return to_wide_buffer("C:\\Windows\\System32", buf, size);
}

/* a 32-bit program on 64-bit Windows: SysWOW64 shares System32's files here */
static UINT WINAPI GetSystemWow64DirectoryA(LPSTR buf, UINT size)
{
    return to_ansi_buffer("C:\\Windows\\SysWOW64", buf, size);
}

static UINT WINAPI GetSystemWow64DirectoryW(LPWSTR buf, UINT size)
{
    return to_wide_buffer("C:\\Windows\\SysWOW64", buf, size);
}

/* C: is the system's tree; another letter is a drive when /mnt/<letter> is there (as winpath maps it) */
DWORD w32_drive_mask(void)
{
    DWORD mask = 1u << 2;
    char path[8] = "/mnt/d";
    for (int k = 3; k < 25; k++) {
        path[5] = (char)('a' + k);
        if (vfs_is_dir(path))
            mask |= 1u << k;
    }
    return mask;
}

static UINT drive_type(int letter)
{
    letter = to_upper(letter);
    return letter >= 'A' && letter <= 'Z' && (w32_drive_mask() >> (letter - 'A') & 1) ? 3 : 1;
}

static UINT WINAPI GetDriveTypeA(LPCSTR root)
{
    return !root || root[0] == '\\' ? 3 : drive_type((uint8_t)root[0]);
}

static UINT WINAPI GetDriveTypeW(LPCWSTR root)
{
    return !root || root[0] == '\\' ? 3 : root[0] < 128 ? drive_type(root[0]) : 1;
}

static DWORD WINAPI GetLogicalDrives(void)
{
    return w32_drive_mask();
}

static DWORD WINAPI GetLogicalDriveStringsA(DWORD size, LPSTR buf)
{
    DWORD mask = w32_drive_mask(), n = 0;
    for (int k = 0; k < 26; k++)
        n += (mask >> k & 1) * 4;
    if (size < n + 1 || !buf)
        return n + 1;
    for (int k = 0, at = 0; k < 26; k++)
        if (mask >> k & 1) {
            memcpy(buf + at, "C:\\", 4);
            buf[at] = (char)('A' + k);
            at += 4;
        }
    buf[n] = 0;
    return n;
}

static void disk_space(uint64_t *total, uint64_t *free)
{
    *total = 64ull << 20;
    *free = 32ull << 20;
    for (struct mount *m = vfs_mounts(); m; m = m->next)
        if ((strcmp(m->path, "/home") == 0 || strcmp(m->path, "/") == 0) && m->fs->statfs &&
            m->fs->statfs(m->root, total, free) == 0)
            break;
}

static BOOL WINAPI GetDiskFreeSpaceA(LPCSTR root, DWORD *spc, DWORD *bps, DWORD *free_clusters, DWORD *clusters)
{
    UNUSED(root);
    uint64_t total, free;
    disk_space(&total, &free);
    if (spc)
        *spc = 8;
    if (bps)
        *bps = 512;
    if (free_clusters)
        *free_clusters = (DWORD)(free / 4096);
    if (clusters)
        *clusters = (DWORD)(total / 4096);
    return TRUE;
}

static BOOL WINAPI GetDiskFreeSpaceW(LPCWSTR root, DWORD *spc, DWORD *bps, DWORD *free_clusters, DWORD *clusters)
{
    UNUSED(root);
    return GetDiskFreeSpaceA(NULL, spc, bps, free_clusters, clusters);
}

static BOOL WINAPI GetDiskFreeSpaceExA(LPCSTR dir, ULONGLONG *avail, ULONGLONG *total, ULONGLONG *free)
{
    UNUSED(dir);
    uint64_t t, f;
    disk_space(&t, &f);
    if (avail)
        *avail = f;
    if (total)
        *total = t;
    if (free)
        *free = f;
    return TRUE;
}

static BOOL WINAPI GetDiskFreeSpaceExW(LPCWSTR dir, ULONGLONG *avail, ULONGLONG *total, ULONGLONG *free)
{
    UNUSED(dir);
    return GetDiskFreeSpaceExA(NULL, avail, total, free);
}

static BOOL WINAPI GetVolumeInformationA(LPCSTR root, LPSTR name, DWORD name_size, DWORD *serial, DWORD *max_len,
                                         DWORD *flags, LPSTR fs, DWORD fs_size)
{
    UNUSED(root);
    if (name && name_size)
        str_copy(name, "SYNTHOS", name_size);
    if (serial)
        *serial = 0x53594e54;
    if (max_len)
        *max_len = 57;
    if (flags)
        *flags = 0x3;
    if (fs && fs_size)
        str_copy(fs, "SynthFS", fs_size);
    return TRUE;
}

static BOOL WINAPI GetVolumeInformationW(LPCWSTR root, LPWSTR name, DWORD name_size, DWORD *serial, DWORD *max_len,
                                         DWORD *flags, LPWSTR fs, DWORD fs_size)
{
    UNUSED(root);
    if (name && name_size)
        w32_cp_to_wide("SYNTHOS", -1, name, name_size, 1);
    if (fs && fs_size)
        w32_cp_to_wide("SynthFS", -1, fs, fs_size, 1);
    return GetVolumeInformationA(NULL, NULL, 0, serial, max_len, flags, NULL, 0);
}

static BOOL WINAPI GetVolumeInformationByHandleW(HANDLE file, LPWSTR name, DWORD name_size, DWORD *serial,
                                                 DWORD *max_len, DWORD *flags, LPWSTR fs, DWORD fs_size)
{
    UNUSED(file);
    return GetVolumeInformationW(NULL, name, name_size, serial, max_len, flags, fs, fs_size);
}

static DWORD WINAPI GetShortPathNameA(LPCSTR in, LPSTR out, DWORD size)
{
    return to_ansi_buffer(in, out, size);
}

static DWORD WINAPI GetShortPathNameW(LPCWSTR in, LPWSTR out, DWORD size)
{
    size_t n = w32_wcslen(in);
    if (!out || n + 1 > size)
        return (DWORD)n + 1;
    memmove(out, in, (n + 1) * sizeof(WCHAR));
    return (DWORD)n;
}

static BOOL WINAPI AreFileApisANSI(void)
{
    return TRUE;
}

static void WINAPI SetFileApisNop(void)
{
}

static char **env_find(const char *name)
{
    size_t n = strlen(name);
    for (char **e = w32->environ; *e; e++)
        if (str_ncasecmp(*e, name, n) == 0 && (*e)[n] == '=')
            return e;
    return NULL;
}

static const char *env_get(const char *name)
{
    char **e = env_find(name);
    return e ? *e + strlen(name) + 1 : NULL;
}

static void env_rebuild(void)
{
    size_t len = 1, count = 0;
    for (char **e = w32->environ; *e; e++, count++)
        len += strlen(*e) + 1;
    char *block = w32_alloc(len);
    size_t pos = 0;
    for (char **e = w32->environ; *e; e++) {
        size_t n = strlen(*e) + 1;
        memcpy(block + pos, *e, n);
        pos += n;
    }
    block[pos] = 0;
    w32->env_block = block;
    size_t wn = w32_cp_to_wide(block, (int)pos + 1, NULL, 0, 1);
    w32->env_block_w = w32_alloc((wn + 1) * sizeof(WCHAR));
    w32_cp_to_wide(block, (int)pos + 1, w32->env_block_w, wn, 1);
    w32->env_block_w[wn] = 0;
    UNUSED(count);
}

static BOOL env_set(const char *name, const char *value)
{
    char **slot = env_find(name);
    if (!value) {
        if (slot)
            for (; *slot; slot++)
                slot[0] = slot[1];
        env_rebuild();
        return TRUE;
    }
    size_t n = strlen(name) + strlen(value) + 2;
    char *entry = w32_alloc(n);
    ksnprintf(entry, n, "%s=%s", name, value);
    if (slot) {
        *slot = entry;
    } else {
        size_t count = 0;
        while (w32->environ[count])
            count++;
        char **grown = w32_alloc(sizeof(char *) * (count + 2));
        memcpy(grown, w32->environ, sizeof(char *) * count);
        grown[count] = entry;
        grown[count + 1] = NULL;
        w32->environ = grown;
    }
    env_rebuild();
    return TRUE;
}

const char *w32_getenv(const char *name)
{
    return env_get(name);
}

int w32_putenv(const char *name, const char *value)
{
    return env_set(name, value) ? 0 : -1;
}

static DWORD WINAPI GetEnvironmentVariableA(LPCSTR name, LPSTR buf, DWORD size)
{
    const char *v = env_get(name);
    if (!v) {
        w32_set_error(ERROR_ENVVAR_NOT_FOUND);
        return 0;
    }
    return to_ansi_buffer(v, buf, size);
}

static DWORD WINAPI GetEnvironmentVariableW(LPCWSTR name, LPWSTR buf, DWORD size)
{
    char *n = narrow(name);
    const char *v = env_get(n);
    w32_free(n);
    if (!v) {
        w32_set_error(ERROR_ENVVAR_NOT_FOUND);
        return 0;
    }
    return to_wide_buffer(v, buf, size);
}

static BOOL WINAPI SetEnvironmentVariableA(LPCSTR name, LPCSTR value)
{
    return env_set(name, value);
}

static BOOL WINAPI SetEnvironmentVariableW(LPCWSTR name, LPCWSTR value)
{
    char *n = narrow(name), *v = value ? narrow(value) : NULL;
    BOOL ok = env_set(n, v);
    w32_free(n);
    w32_free(v);
    return ok;
}

static LPSTR WINAPI GetEnvironmentStringsA(void)
{
    return w32->env_block;
}

static LPWSTR WINAPI GetEnvironmentStringsW(void)
{
    return w32->env_block_w;
}

static BOOL WINAPI FreeEnvironmentStrings(void *block)
{
    UNUSED(block);
    return TRUE;
}

static void expand(const char *in, char *out, size_t cap)
{
    size_t len = 0;
    out[0] = 0;
    for (const char *p = in; *p && len + 1 < cap;) {
        const char *end = *p == '%' ? strchr(p + 1, '%') : NULL;
        if (end && end > p + 1) {
            char name[64];
            size_t n = MIN((size_t)(end - p - 1), sizeof(name) - 1);
            memcpy(name, p + 1, n);
            name[n] = 0;
            const char *v = env_get(name);
            if (v) {
                len = str_append(out, v, cap);
                p = end + 1;
                continue;
            }
        }
        out[len++] = *p++;
        out[len] = 0;
    }
}

static DWORD WINAPI ExpandEnvironmentStringsA(LPCSTR in, LPSTR out, DWORD size)
{
    char tmp[1024];
    expand(in, tmp, sizeof(tmp));
    DWORD n = to_ansi_buffer(tmp, out, size);
    return out && n < size ? n + 1 : n;
}

static DWORD WINAPI ExpandEnvironmentStringsW(LPCWSTR in, LPWSTR out, DWORD size)
{
    char *n = narrow(in), tmp[1024];
    expand(n, tmp, sizeof(tmp));
    w32_free(n);
    DWORD len = to_wide_buffer(tmp, out, size);
    return out && len < size ? len + 1 : len;
}

static const struct w32_export kernel32_files[] = {
    W32_FN(CreateFileA),
    W32_FN(CreateFileW),
    W32_FN(CreateFile2),
    W32_FN(ReadFile),
    W32_FN(WriteFile),
    W32_FN(DeviceIoControl),
    W32_FN(GetProcessIoCounters),
    W32_FN(SetFilePointer),
    W32_FN(SetFilePointerEx),
    W32_FN(GetFileSize),
    W32_FN(GetFileSizeEx),
    W32_FN(GetFileType),
    W32_FN(ReadFileEx),
    W32_FN(WriteFileEx),
    W32_FN(SetEndOfFile),
    W32_FN(FlushFileBuffers),
    W32_FN(DeleteFileA),
    W32_FN(DeleteFileW),
    W32_FN(MoveFileA),
    W32_FN(MoveFileW),
    W32_FN(MoveFileExA),
    W32_FN(MoveFileExW),
    W32_FN(MoveFileWithProgressW),
    W32_FN(GetCompressedFileSizeW),
    W32_FN(CopyFileA),
    W32_FN(CopyFileW),
    W32_FN(CopyFileExA),
    W32_FN(CopyFileExW),
    W32_FN(CreateDirectoryA),
    W32_FN(CreateDirectoryW),
    W32_FN(RemoveDirectoryA),
    W32_FN(RemoveDirectoryW),
    W32_FN(GetFileAttributesA),
    W32_FN(GetFileAttributesW),
    W32_FN(GetFileAttributesExA),
    W32_FN(GetFileAttributesExW),
    W32_FN(SetFileAttributesA),
    W32_FN(SetFileAttributesW),
    W32_FN(GetFileInformationByHandle),
    W32_FN(GetFileTime),
    W32_FN(SetFileTime),
    W32_FN(FindFirstFileA),
    W32_FN(FindFirstFileW),
    W32_FN(FindFirstFileExA),
    W32_FN(FindFirstFileExW),
    W32_FN(FindNextFileA),
    W32_FN(FindNextFileW),
    W32_FN(FindClose),
    W32_FN(FindFirstStreamW),
    W32_AS("FindNextStreamW", w32_fail2),
    W32_FN(GetCurrentDirectoryA),
    W32_FN(GetCurrentDirectoryW),
    W32_FN(SetCurrentDirectoryA),
    W32_FN(SetCurrentDirectoryW),
    W32_FN(GetFullPathNameA),
    W32_FN(GetFullPathNameW),
    W32_FN(SearchPathA),
    W32_FN(SearchPathW),
    W32_FN(GetTempPathA),
    W32_FN(GetTempPathW),
    W32_FN(GetTempPath2W),
    W32_FN(GetTempFileNameA),
    W32_FN(GetTempFileNameW),
    W32_FN(GetWindowsDirectoryA),
    W32_FN(GetWindowsDirectoryW),
    W32_AS("GetSystemWindowsDirectoryA", GetWindowsDirectoryA),
    W32_AS("GetSystemWindowsDirectoryW", GetWindowsDirectoryW),
    W32_FN(GetSystemDirectoryA),
    W32_FN(GetSystemDirectoryW),
    W32_FN(GetSystemWow64DirectoryA),
    W32_FN(GetSystemWow64DirectoryW),
    W32_FN(GetDriveTypeA),
    W32_FN(GetDriveTypeW),
    W32_FN(GetLogicalDrives),
    W32_FN(GetLogicalDriveStringsA),
    W32_FN(GetDiskFreeSpaceA),
    W32_FN(GetDiskFreeSpaceW),
    W32_FN(GetDiskFreeSpaceExA),
    W32_FN(GetDiskFreeSpaceExW),
    W32_FN(GetVolumeInformationA),
    W32_FN(GetVolumeInformationW),
    W32_FN(GetVolumeInformationByHandleW),
    W32_FN(GetShortPathNameA),
    W32_FN(GetShortPathNameW),
    W32_AS("GetLongPathNameA", GetShortPathNameA),
    W32_AS("GetLongPathNameW", GetShortPathNameW),
    W32_FN(AreFileApisANSI),
    W32_AS("SetFileApisToOEM", SetFileApisNop),
    W32_AS("SetFileApisToANSI", SetFileApisNop),
    W32_FN(GetEnvironmentVariableA),
    W32_FN(GetEnvironmentVariableW),
    W32_FN(SetEnvironmentVariableA),
    W32_FN(SetEnvironmentVariableW),
    W32_FN(GetEnvironmentStringsA),
    W32_FN(GetEnvironmentStringsW),
    W32_AS("GetEnvironmentStrings", GetEnvironmentStringsA),
    W32_AS("FreeEnvironmentStringsA", FreeEnvironmentStrings),
    W32_AS("FreeEnvironmentStringsW", FreeEnvironmentStrings),
    W32_FN(ExpandEnvironmentStringsA),
    W32_FN(ExpandEnvironmentStringsW),
};

W32_EXPORTS(kernel32_files_module, "kernel32.dll", kernel32_files);
