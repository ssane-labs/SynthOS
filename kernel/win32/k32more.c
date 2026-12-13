/* Less common kernel32 functions that forward to the existing ones: the Ex and A variants of the object and
   file calls, the NUMA family (one node holding every processor), duration and currency formats,
   GetBinaryType, OpenFile and the calls that have no meaning here (packages, large pages). */

#include <synth/hal.h>
#include <synth/string.h>

#include "win32.h"

#define ERROR_BAD_EXE_FORMAT 193
#define APPMODEL_ERROR_NO_PACKAGE 15700
#define HFILE_ERROR (-1)

enum {
    OF_WRITE = 1,
    OF_READWRITE = 2,
    OF_SHARE_DENY_WRITE = 0x20,
    OF_SHARE_DENY_READ = 0x30,
    OF_PARSE = 0x100,
    OF_DELETE = 0x200,
    OF_CREATE = 0x1000,
    OF_EXIST = 0x4000,
    OF_REOPEN = 0x8000,
};

static void *k32(const char *name)
{
    return w32_builtin_lookup("kernel32.dll", name);
}

/* Objects: the A and Ex forms of the creation calls */

static HANDLE WINAPI CreateEventExA(void *sa, LPCSTR name, DWORD flags, DWORD access)
{
    UNUSED(access);
    HANDLE(WINAPI * create)(void *, BOOL, BOOL, LPCSTR) = k32("CreateEventA");
    return create(sa, (flags & 1) != 0, (flags & 2) != 0, name);
}

static HANDLE WINAPI CreateMutexExA(void *sa, LPCSTR name, DWORD flags, DWORD access)
{
    UNUSED(access);
    HANDLE(WINAPI * create)(void *, BOOL, LPCSTR) = k32("CreateMutexA");
    return create(sa, (flags & 1) != 0, name);
}

static HANDLE WINAPI CreateSemaphoreExA(void *sa, LONG initial, LONG max, LPCSTR name, DWORD flags,
                                        DWORD access)
{
    UNUSED(flags);
    UNUSED(access);
    HANDLE(WINAPI * create)(void *, LONG, LONG, LPCSTR) = k32("CreateSemaphoreA");
    return create(sa, initial, max, name);
}

/* waitable timers and jobs are never named here, so there is nothing to open */
static HANDLE WINAPI OpenWaitableTimerW(DWORD access, BOOL inherit, LPCWSTR name)
{
    UNUSED(access);
    UNUSED(inherit);
    UNUSED(name);
    w32_set_error(ERROR_FILE_NOT_FOUND);
    return NULL;
}

static HANDLE WINAPI OpenWaitableTimerA(DWORD access, BOOL inherit, LPCSTR name)
{
    UNUSED(name);
    return OpenWaitableTimerW(access, inherit, NULL);
}

static HANDLE WINAPI OpenJobObjectW(DWORD access, BOOL inherit, LPCWSTR name)
{
    UNUSED(access);
    UNUSED(inherit);
    UNUSED(name);
    w32_set_error(ERROR_FILE_NOT_FOUND);
    return NULL;
}

static HANDLE WINAPI OpenJobObjectA(DWORD access, BOOL inherit, LPCSTR name)
{
    UNUSED(name);
    return OpenJobObjectW(access, inherit, NULL);
}

/* Timer queue: the old SetTimerQueueTimer and CancelTimerQueueTimer over the newer calls */

static HANDLE WINAPI SetTimerQueueTimer(HANDLE queue, void *callback, void *param, DWORD due, DWORD period,
                                        BOOL prefer_io)
{
    BOOL(WINAPI * create)
    (HANDLE *, HANDLE, void *, void *, DWORD, DWORD, ULONG) = k32("CreateTimerQueueTimer");
    HANDLE timer = NULL;
    if (!create(&timer, queue, callback, param, due, period, prefer_io ? 1 : 0))
        return NULL;
    return timer;
}

static BOOL WINAPI CancelTimerQueueTimer(HANDLE queue, HANDLE timer)
{
    BOOL(WINAPI * del)(HANDLE, HANDLE, HANDLE) = k32("DeleteTimerQueueTimer");
    return del(queue, timer, NULL);
}

/* Processors and NUMA: one node 0 that owns every processor */

static DWORD cpu_count(void)
{
    int n = hal_cpu_count();
    return n > 0 ? (DWORD)n : 1;
}

static BOOL WINAPI GetCurrentProcessorNumberEx(uint8_t *number)
{
    memset(number, 0, 4);
    return TRUE;
}

static BOOL WINAPI GetNumaNodeProcessorMask(DWORD node, uint64_t *mask)
{
    if ((node & 0xff) != 0) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD n = cpu_count();
    *mask = n >= 64 ? ~0ull : (1ull << n) - 1;
    return TRUE;
}

/* GROUP_AFFINITY: a 32-bit mask, the group and three reserved words */
static BOOL WINAPI GetNumaNodeProcessorMaskEx(DWORD node, uint8_t *affinity)
{
    if ((node & 0xffff) != 0) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD n = cpu_count();
    DWORD mask = n >= 32 ? 0xffffffffu : (1u << n) - 1;
    memset(affinity, 0, w32->win64 ? 16 : 12); /* GROUP_AFFINITY: a KAFFINITY mask, then group 0 */
    memcpy(affinity, &mask, 4);
    return TRUE;
}

static BOOL WINAPI GetNumaProcessorNode(DWORD processor, uint8_t *node)
{
    if ((processor & 0xff) >= cpu_count()) {
        *node = 0xff;
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *node = 0;
    return TRUE;
}

/* PROCESSOR_NUMBER: group (16 bits), number, reserved */
static BOOL WINAPI GetNumaProcessorNodeEx(const uint8_t *processor, uint16_t *node)
{
    uint16_t group = (uint16_t)(processor[0] | processor[1] << 8);
    if (group != 0 || processor[2] >= cpu_count()) {
        *node = 0xffff;
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *node = 0;
    return TRUE;
}

/* bytes of physical memory still free, from GlobalMemoryStatusEx */
static BOOL numa_available(DWORD node, uint64_t *bytes)
{
    BOOL(WINAPI * status)(uint32_t *) = k32("GlobalMemoryStatusEx");
    uint32_t st[16];
    if (node != 0) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    st[0] = 64;
    if (!status(st))
        return FALSE;
    *bytes = st[4] | (uint64_t)st[5] << 32;
    return TRUE;
}

static BOOL WINAPI GetNumaAvailableMemoryNode(DWORD node, uint64_t *bytes)
{
    return numa_available(node & 0xff, bytes);
}

static BOOL WINAPI GetNumaAvailableMemoryNodeEx(DWORD node, uint64_t *bytes)
{
    return numa_available(node & 0xffff, bytes);
}

static SIZE_T WINAPI GetLargePageMinimum(void)
{
    return 0x200000;
}

static void *WINAPI VirtualAllocExNuma(HANDLE process, void *addr, SIZE_T size, DWORD type, DWORD protect,
                                       DWORD node)
{
    UNUSED(node);
    void *(WINAPI * alloc)(HANDLE, void *, SIZE_T, DWORD, DWORD) = k32("VirtualAllocEx");
    return alloc(process, addr, size, type, protect);
}

static void *WINAPI MapViewOfFileExNuma(HANDLE map, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T bytes,
                                        void *base, DWORD node)
{
    UNUSED(node);
    void *(WINAPI * view)(HANDLE, DWORD, DWORD, DWORD, SIZE_T, void *) = k32("MapViewOfFileEx");
    return view(map, access, off_hi, off_lo, bytes, base);
}

static HANDLE WINAPI CreateFileMappingNumaA(HANDLE file, void *sa, DWORD protect, DWORD size_hi,
                                            DWORD size_lo, LPCSTR name, DWORD node)
{
    UNUSED(node);
    HANDLE(WINAPI * create)(HANDLE, void *, DWORD, DWORD, DWORD, LPCSTR) = k32("CreateFileMappingA");
    return create(file, sa, protect, size_hi, size_lo, name);
}

static HANDLE WINAPI CreateFileMappingNumaW(HANDLE file, void *sa, DWORD protect, DWORD size_hi,
                                            DWORD size_lo, LPCWSTR name, DWORD node)
{
    UNUSED(node);
    HANDLE(WINAPI * create)(HANDLE, void *, DWORD, DWORD, DWORD, LPCWSTR) = k32("CreateFileMappingW");
    return create(file, sa, protect, size_hi, size_lo, name);
}

static BOOL WINAPI UnmapViewOfFileEx(void *base, DWORD flags)
{
    UNUSED(flags);
    BOOL(WINAPI * unmap)(void *) = k32("UnmapViewOfFile");
    return unmap(base);
}

/* Extended CPU state: x87 and SSE only */

static uint64_t WINAPI GetEnabledXStateFeatures(void)
{
    return 3;
}

static BOOL WINAPI SetXStateFeaturesMask(void *context, uint64_t mask)
{
    UNUSED(context);
    if (mask & ~3ull) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

static BOOL WINAPI CheckTokenMembershipEx(HANDLE token, const void *sid, DWORD flags, BOOL *is_member)
{
    UNUSED(flags);
    BOOL(WINAPI * check)
    (HANDLE, const void *, BOOL *) = w32_builtin_lookup("advapi32.dll", "CheckTokenMembership");
    return check(token, sid, is_member);
}

/* Files and directories */

static DWORD WINAPI GetDllDirectoryA(DWORD size, LPSTR out)
{
    if (size && out)
        out[0] = 0;
    return 0;
}

static DWORD WINAPI GetDllDirectoryW(DWORD size, LPWSTR out)
{
    if (size && out)
        out[0] = 0;
    return 0;
}

static BOOL WINAPI CreateDirectoryExA(LPCSTR template, LPCSTR name, void *sa)
{
    UNUSED(template);
    BOOL(WINAPI * make)(LPCSTR, void *) = k32("CreateDirectoryA");
    return make(name, sa);
}

static BOOL WINAPI CreateDirectoryExW(LPCWSTR template, LPCWSTR name, void *sa)
{
    UNUSED(template);
    BOOL(WINAPI * make)(LPCWSTR, void *) = k32("CreateDirectoryW");
    return make(name, sa);
}

static BOOL WINAPI MoveFileWithProgressA(LPCSTR from, LPCSTR to, void *progress, void *data, DWORD flags)
{
    UNUSED(progress);
    UNUSED(data);
    BOOL(WINAPI * move)(LPCSTR, LPCSTR, DWORD) = k32("MoveFileExA");
    return move(from, to, flags);
}

static DWORD WINAPI GetCompressedFileSizeA(LPCSTR name, DWORD *high)
{
    DWORD(WINAPI * size)(LPCWSTR, DWORD *) = k32("GetCompressedFileSizeW");
    WCHAR *w = w32_widen(name);
    DWORD r = size(w, high);
    w32_free(w);
    return r;
}

/* Reads bytes at a file offset; false when the file is shorter */
static bool read_at(HANDLE h, DWORD offset, void *buf, DWORD len)
{
    DWORD(WINAPI * seek)(HANDLE, LONG, LONG *, DWORD) = k32("SetFilePointer");
    BOOL(WINAPI * read)(HANDLE, void *, DWORD, DWORD *, void *) = k32("ReadFile");
    DWORD got = 0;
    if (seek(h, (LONG)offset, NULL, 0) == 0xffffffffu)
        return false;
    return read(h, buf, len, &got, NULL) && got == len;
}

/* SCS_* type of an executable: 32 or 64 bit PE, DOS (MZ alone) or a 16-bit NE */
static BOOL WINAPI GetBinaryTypeW(LPCWSTR name, DWORD *type)
{
    HANDLE(WINAPI * open)(LPCWSTR, DWORD, DWORD, void *, DWORD, DWORD, HANDLE) = k32("CreateFileW");
    BOOL(WINAPI * close)(HANDLE) = k32("CloseHandle");
    uint8_t mz[64], pe[6];
    if (!name || !type) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    HANDLE h = open(name, 0x80000000u, 3, NULL, 3, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    BOOL ok = FALSE;
    if (!read_at(h, 0, mz, sizeof(mz)) || mz[0] != 'M' || mz[1] != 'Z') {
        w32_set_error(ERROR_BAD_EXE_FORMAT);
    } else {
        DWORD lfanew = mz[0x3c] | mz[0x3d] << 8 | mz[0x3e] << 16 | (DWORD)mz[0x3f] << 24;
        ok = TRUE;
        if (!read_at(h, lfanew, pe, sizeof(pe)))
            *type = 1;
        else if (pe[0] == 'N' && pe[1] == 'E')
            *type = 2;
        else if (pe[0] == 'P' && pe[1] == 'E' && !pe[2] && !pe[3])
            *type = (pe[4] | pe[5] << 8) == 0x8664 ? 6 : 0;
        else
            *type = 1;
    }
    close(h);
    return ok;
}

static BOOL WINAPI GetBinaryTypeA(LPCSTR name, DWORD *type)
{
    WCHAR *w = name ? w32_widen(name) : NULL;
    BOOL r = GetBinaryTypeW(w, type);
    w32_free(w);
    return r;
}

struct ofstruct {
    uint8_t bytes, fixed_disk;
    uint16_t error, reserved1, reserved2;
    char path[128];
};

/* The old 16-bit style open: the style bits choose the access, sharing and what to do with the file */
static int WINAPI OpenFile(LPCSTR name, struct ofstruct *of, UINT style)
{
    HANDLE(WINAPI * open)(LPCSTR, DWORD, DWORD, void *, DWORD, DWORD, HANDLE) = k32("CreateFileA");
    DWORD(WINAPI * full)(LPCSTR, DWORD, LPSTR, LPSTR *) = k32("GetFullPathNameA");
    BOOL(WINAPI * close)(HANDLE) = k32("CloseHandle");
    BOOL(WINAPI * remove)(LPCSTR) = k32("DeleteFileA");
    DWORD(WINAPI * last)(void) = k32("GetLastError");
    if (!name || !of) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return HFILE_ERROR;
    }
    of->bytes = sizeof(*of);
    of->fixed_disk = 1;
    of->error = 0;
    if (!(style & OF_REOPEN)) {
        DWORD n = full(name, sizeof(of->path), of->path, NULL);
        if (n == 0 || n >= sizeof(of->path)) {
            of->error = ERROR_INVALID_NAME;
            w32_set_error(ERROR_INVALID_NAME);
            return HFILE_ERROR;
        }
    }
    if (style & OF_PARSE)
        return 0;
    if (style & OF_DELETE) {
        if (remove(of->path))
            return 1;
        of->error = (uint16_t)last();
        return HFILE_ERROR;
    }
    DWORD access = (style & 3) == OF_WRITE       ? 0x40000000u
                   : (style & 3) == OF_READWRITE ? 0xc0000000u
                                                 : 0x80000000u;
    DWORD share = (style & 0x70) == OF_SHARE_DENY_WRITE ? 1 : (style & 0x70) == OF_SHARE_DENY_READ ? 2 : 3;
    HANDLE h = open(of->path, access, share, NULL, (style & OF_CREATE) ? 2 : 3, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        of->error = (uint16_t)last();
        return HFILE_ERROR;
    }
    if (style & OF_EXIST) {
        close(h);
        return 1;
    }
    return (int)(uintptr_t)h;
}

/* win.ini sections */

static BOOL WINAPI WriteProfileSectionA(LPCSTR app, LPCSTR list)
{
    BOOL(WINAPI * write)(LPCSTR, LPCSTR, LPCSTR) = k32("WritePrivateProfileSectionA");
    return write(app, list, "win.ini");
}

static BOOL WINAPI WriteProfileSectionW(LPCWSTR app, LPCWSTR list)
{
    static const WCHAR ini[] = {'w', 'i', 'n', '.', 'i', 'n', 'i', 0};
    BOOL(WINAPI * write)(LPCWSTR, LPCWSTR, LPCWSTR) = k32("WritePrivateProfileSectionW");
    return write(app, list, ini);
}

static DWORD WINAPI GetConsoleProcessList(DWORD *list, DWORD count)
{
    DWORD(WINAPI * pid)(void) = k32("GetCurrentProcessId");
    if (!list || count == 0) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    list[0] = pid();
    return 1;
}

/* Packaged apps do not exist here */

static HMODULE WINAPI LoadPackagedLibrary(LPCWSTR name, DWORD reserved)
{
    UNUSED(name);
    UNUSED(reserved);
    w32_set_error(APPMODEL_ERROR_NO_PACKAGE);
    return NULL;
}

static LONG WINAPI GetCurrentPackageInfo(DWORD flags, DWORD *length, void *buffer, DWORD *count)
{
    UNUSED(flags);
    UNUSED(length);
    UNUSED(buffer);
    if (count)
        *count = 0;
    return APPMODEL_ERROR_NO_PACKAGE;
}

/* Durations: a format string of d, h, m, s and f runs (and 'quoted' text) over a count of 100 ns units */

struct dur_out {
    WCHAR *buf;
    int cap, n;
};

static void dur_put(struct dur_out *o, WCHAR c)
{
    if (o->n < o->cap)
        o->buf[o->n] = c;
    o->n++;
}

static void dur_number(struct dur_out *o, uint64_t v, int width)
{
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && n < 20);
    for (int i = n; i < width; i++)
        dur_put(o, '0');
    while (n)
        dur_put(o, (WCHAR)digits[--n]);
}

/* the format letters outside quotes, so a larger unit is only split off when the format shows it */
static bool dur_has(const WCHAR *fmt, WCHAR letter)
{
    bool quoted = false;
    for (; *fmt; fmt++) {
        if (*fmt == '\'')
            quoted = !quoted;
        else if (!quoted && *fmt == letter)
            return true;
    }
    return false;
}

static int duration_format(const WCHAR *fmt, uint64_t dur, WCHAR *out, int cap)
{
    static const WCHAR def[] = {'h', 'h', ':', 'm', 'm', ':', 's', 's', 0};
    struct dur_out o = {out, cap, 0};
    if (!fmt)
        fmt = def;
    uint64_t secs = dur / 10000000, frac = dur % 10000000, rem = secs;
    uint64_t days = 0, hours = 0, mins = 0;
    if (dur_has(fmt, 'd')) {
        days = rem / 86400;
        rem %= 86400;
    }
    if (dur_has(fmt, 'h')) {
        hours = rem / 3600;
        rem %= 3600;
    }
    if (dur_has(fmt, 'm')) {
        mins = rem / 60;
        rem %= 60;
    }
    for (bool quoted = false; *fmt;) {
        WCHAR c = *fmt;
        int run = 1;
        if (c == '\'') {
            if (fmt[1] == '\'') {
                dur_put(&o, '\'');
                fmt++;
            } else {
                quoted = !quoted;
            }
            fmt++;
            continue;
        }
        while (!quoted && fmt[run] == c)
            run++;
        if (quoted || !(c == 'd' || c == 'h' || c == 'm' || c == 's' || c == 'f')) {
            dur_put(&o, c);
            fmt++;
            continue;
        }
        fmt += run;
        if (c == 'f') {
            uint64_t f = frac;
            for (int i = 0; i < run; i++) {
                dur_put(&o, (WCHAR)('0' + (i < 7 ? f / 1000000 : 0)));
                f = f % 1000000 * 10;
            }
            continue;
        }
        uint64_t v = c == 'd' ? days : c == 'h' ? hours : c == 'm' ? mins : rem;
        dur_number(&o, v, run > 1 ? 2 : 1);
    }
    if (cap == 0)
        return o.n + 1;
    if (o.n + 1 > cap) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    out[o.n] = 0;
    return o.n + 1;
}

/* a SYSTEMTIME duration counts its hour, minute, second and millisecond fields */
static uint64_t duration_value(const uint16_t *st, uint64_t dur)
{
    if (!st)
        return dur;
    return (((uint64_t)st[4] * 60 + st[5]) * 60 + st[6]) * 10000000 + (uint64_t)st[7] * 10000;
}

static int WINAPI GetDurationFormatEx(LPCWSTR locale, DWORD flags, const uint16_t *st, uint64_t dur,
                                      LPCWSTR fmt, LPWSTR out, int cap)
{
    UNUSED(locale);
    UNUSED(flags);
    if (cap < 0 || (cap > 0 && !out)) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    return duration_format(fmt, duration_value(st, dur), out, cap);
}

static int WINAPI GetDurationFormat(DWORD lcid, DWORD flags, const uint16_t *st, uint64_t dur, LPCWSTR fmt,
                                    LPWSTR out, int cap)
{
    UNUSED(lcid);
    return GetDurationFormatEx(NULL, flags, st, dur, fmt, out, cap);
}

/* currency text is built like a number, as the wide form does */
static int WINAPI GetCurrencyFormatA(DWORD lcid, DWORD flags, LPCSTR value, const void *fmt, LPSTR out,
                                     int cap)
{
    int(WINAPI * number)(DWORD, DWORD, LPCSTR, const void *, LPSTR, int) = k32("GetNumberFormatA");
    return number(lcid, flags, value, fmt, out, cap);
}

static const struct w32_export k32more_exports[] = {
    W32_FN(CreateEventExA),
    W32_FN(CreateMutexExA),
    W32_FN(CreateSemaphoreExA),
    W32_FN(OpenWaitableTimerA),
    W32_FN(OpenWaitableTimerW),
    W32_FN(GetCurrentProcessorNumberEx),
    W32_FN(GetDllDirectoryA),
    W32_FN(GetDllDirectoryW),
    W32_FN(CreateDirectoryExA),
    W32_FN(CreateDirectoryExW),
    W32_FN(MoveFileWithProgressA),
    W32_FN(GetBinaryTypeA),
    W32_FN(GetBinaryTypeW),
    W32_FN(OpenJobObjectA),
    W32_FN(OpenJobObjectW),
    W32_FN(GetNumaNodeProcessorMask),
    W32_FN(GetNumaNodeProcessorMaskEx),
    W32_FN(GetNumaProcessorNode),
    W32_FN(GetNumaProcessorNodeEx),
    W32_FN(GetNumaAvailableMemoryNode),
    W32_FN(GetNumaAvailableMemoryNodeEx),
    W32_FN(GetLargePageMinimum),
    W32_FN(GetCurrencyFormatA),
    W32_FN(GetDurationFormat),
    W32_FN(GetDurationFormatEx),
    W32_FN(GetCompressedFileSizeA),
    W32_FN(VirtualAllocExNuma),
    W32_FN(MapViewOfFileExNuma),
    W32_FN(CreateFileMappingNumaA),
    W32_FN(CreateFileMappingNumaW),
    W32_FN(UnmapViewOfFileEx),
    W32_FN(GetEnabledXStateFeatures),
    W32_FN(SetXStateFeaturesMask),
    W32_FN(CheckTokenMembershipEx),
    W32_FN(WriteProfileSectionA),
    W32_FN(WriteProfileSectionW),
    W32_FN(SetTimerQueueTimer),
    W32_FN(CancelTimerQueueTimer),
    W32_FN(GetConsoleProcessList),
    W32_FN(LoadPackagedLibrary),
    W32_FN(GetCurrentPackageInfo),
    W32_FN(OpenFile),
};

W32_EXPORTS(k32more_module, "kernel32.dll", k32more_exports);
