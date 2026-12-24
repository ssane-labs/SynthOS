#include <synth/hal.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vfs.h>

#include "win32.h"

#define STATUS_SUCCESS 0u
#define STATUS_INVALID_INFO_CLASS 0xc0000003u
#define STATUS_INVALID_HANDLE 0xc0000008u
#define STATUS_OBJECT_NAME_NOT_FOUND 0xc0000034u
#define STATUS_NO_MEMORY 0xc0000017u
#define ERROR_INSUFFICIENT_BUFFER 122

struct unicode_string {
    uint16_t length, max_length;
    WCHAR *buffer;
};

static void WINAPI RtlInitUnicodeString(struct unicode_string *s, const WCHAR *text)
{
    size_t n = text ? w32_wcslen(text) : 0;
    s->length = (uint16_t)MIN(n * 2, 0xfffcu);
    s->max_length = text ? (uint16_t)(s->length + 2) : 0;
    s->buffer = (WCHAR *)text;
}

static void WINAPI RtlFreeUnicodeString(struct unicode_string *s)
{
    if (s && s->buffer)
        w32_free(s->buffer);
    if (s)
        *s = (struct unicode_string){0, 0, NULL};
}

static DWORD WINAPI RtlFormatCurrentUserKeyPath(struct unicode_string *out)
{
    static const char path[] = "\\Registry\\User\\S-1-5-21-1000-2000-3000-1001";
    WCHAR *w = w32_widen(path);
    if (!w)
        return STATUS_NO_MEMORY;
    out->buffer = w;
    out->length = (uint16_t)((sizeof(path) - 1) * 2);
    out->max_length = (uint16_t)(out->length + 2);
    return STATUS_SUCCESS;
}

static DWORD WINAPI RtlGetLastNtStatus(void)
{
    return 0;
}

static DWORD WINAPI NtClose(HANDLE h)
{
    return w32_handle_close(h) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

static DWORD WINAPI NtQueryInformationProcess(HANDLE process, int cls, void *info, DWORD len, DWORD *result)
{
    struct w32_object *o = process == W32_PSEUDO_PROCESS ? NULL : w32_handle_get(process);
    struct w32_process *target = o && o->type == WH_PROCESS && o->child ? o->child->proc : w32;
    if (cls == 0 && len >= 24) {
        uint32_t *p = info;
        memset(p, 0, 24);
        p[0] = o && o->child && o->child->done ? o->child->exit_code : 0x103;
        p[1] = target ? (uint32_t)target->peb : 0;
        p[2] = 1;
        p[3] = 8;
        p[4] = o && o->child ? o->child->pid : w32_current_pid();
        p[5] = target ? target->parent_pid : 0;
        if (result)
            *result = 24;
        return STATUS_SUCCESS;
    }
    if (cls == 58 && target) {
        size_t n = w32_handle_list(target, info, len / 4);
        if (result)
            *result = (DWORD)(n * 4);
        return n * 4 > len ? 0xc0000004u : STATUS_SUCCESS;
    }
    return STATUS_INVALID_INFO_CLASS;
}

/* Processors: one package and NUMA node with a shared L3 cache; each processor a core with its own L1 data and
   instruction caches and L2 */
struct cpu_record {
    uint32_t relation;
    uint8_t level, assoc;
    uint16_t line;
    uint32_t size, type;
    uint64_t mask;
};

static const struct cpu_record per_core[] = {
    {0, 1, 0, 0, 0, 0, 0}, {2, 1, 8, 64, 32768, 2, 0}, {2, 1, 8, 64, 32768, 1, 0}, {2, 2, 8, 64, 262144, 0, 0},
};
static const struct cpu_record shared[] = {
    {3, 0, 0, 0, 0, 0, 0}, {1, 0, 0, 0, 0, 0, 0}, {2, 3, 16, 64, 8388608, 0, 0},
};

static int cpu_records(void)
{
    return (int)(w32_cpus() * ARRAY_SIZE(per_core) + ARRAY_SIZE(shared));
}

static struct cpu_record cpu_record_at(int i)
{
    int cores = (int)(w32_cpus() * ARRAY_SIZE(per_core));
    struct cpu_record r = i < cores ? per_core[i % (int)ARRAY_SIZE(per_core)] : shared[i - cores];
    r.mask = i < cores ? 1ull << (i / (int)ARRAY_SIZE(per_core)) : w32_cpu_mask();
    return r;
}

static int cpu_record(int i, uint32_t *relation, uint32_t *u)
{
    if (i < 0 || i >= cpu_records())
        return 0;
    struct cpu_record c = cpu_record_at(i);
    *relation = c.relation;
    memset(u, 0, 16);
    if (c.relation == 2) {
        u[0] = c.level | (uint32_t)c.assoc << 8 | (uint32_t)c.line << 16;
        u[1] = c.size;
        u[2] = c.type;
    }
    return 1;
}

static BOOL WINAPI GetLogicalProcessorInformation(uint32_t *buf, DWORD *len)
{
    if (!len) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD need = (DWORD)cpu_records() * 24;
    if (!buf || *len < need) {
        *len = need;
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    for (int i = 0; i < cpu_records(); i++) {
        uint32_t *e = buf + i * 6;
        e[0] = (uint32_t)cpu_record_at(i).mask;
        cpu_record(i, &e[1], e + 2);
    }
    *len = need;
    return TRUE;
}

/* GetLogicalProcessorInformationEx: the same records as variable-size entries, plus the processor group; the
   affinity masks are pointer-sized, so the sizes follow the calling program */
static uint32_t cpu_record_ex(uint32_t relation, uint64_t affinity, uint8_t *e, bool pe64)
{
    uint32_t mask = pe64 ? 16 : 12, size;
    switch (relation) {
    case 2:
        size = 8 + 32 + mask;
        break;
    case 4:
        size = 8 + 24 + (pe64 ? 48 : 44);
        break;
    default:
        size = 8 + 24 + mask;
        break;
    }
    if (!e)
        return size;
    memset(e, 0, size);
    memcpy(e, &relation, 4);
    memcpy(e + 4, &size, 4);
    uint8_t *u = e + 8;
    if (relation == 4) {
        u[0] = u[2] = 1; /* one group of all the processors */
        u[24] = u[25] = (uint8_t)w32_cpus();
        memcpy(u + 24 + 40, &affinity, pe64 ? 8 : 4);
    } else {
        uint32_t at = relation == 2 ? 30 : 22;
        u[at] = 1;
        memcpy(u + at + 2, &affinity, pe64 ? 8 : 4);
    }
    return size;
}

static BOOL WINAPI GetLogicalProcessorInformationEx(DWORD relation, uint8_t *buf, DWORD *len)
{
    if (!len) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    bool pe64 = w32->win64;
    DWORD need = 0;
    for (int pass = 0; pass < 2; pass++) {
        DWORD at = 0;
        for (int i = 0; i <= cpu_records(); i++) {
            struct cpu_record c = {4, 0, 0, 0, 0, 0, w32_cpu_mask()}; /* the last: the processor group */
            if (i < cpu_records())
                c = cpu_record_at(i);
            if (relation != 0xffff && relation != c.relation)
                continue;
            uint8_t *e = pass ? buf + at : NULL;
            at += cpu_record_ex(c.relation, c.mask, e, pe64);
            if (e && c.relation == 2) {
                e[8] = c.level;
                e[9] = c.assoc;
                memcpy(e + 10, &c.line, 2);
                memcpy(e + 12, &c.size, 4);
                memcpy(e + 16, &c.type, 4);
            }
        }
        need = at;
        if (!pass && (!buf || *len < need)) {
            *len = need;
            w32_set_error(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
    }
    *len = need;
    return TRUE;
}

static BOOL WINAPI GetProductInfo(DWORD major, DWORD minor, DWORD sp_major, DWORD sp_minor, DWORD *type)
{
    UNUSED(major);
    UNUSED(minor);
    UNUSED(sp_major);
    UNUSED(sp_minor);
    *type = 0x30;
    return TRUE;
}

static BOOL WINAPI K32GetModuleInformation(HANDLE process, HANDLE module, uint32_t *info, DWORD size)
{
    UNUSED(process);
    if (size < 12)
        return FALSE;
    uint32_t base = module ? (uint32_t)module : w32->main->base;
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (img->base == base) {
            info[0] = img->base;
            info[1] = img->size;
            info[2] = img->entry;
            return TRUE;
        }
    w32_set_error(ERROR_INVALID_HANDLE);
    return FALSE;
}

static BOOL WINAPI QueryThreadCycleTime(HANDLE thread, uint64_t *cycles)
{
    UNUSED(thread);
    *cycles = hal_ticks_ms() * 1000000ull;
    return TRUE;
}

static BOOL WINAPI copy_memory(HANDLE process, void *a, const void *b, SIZE_T n, SIZE_T *done,
                               DWORD write_arg)
{
    bool write = (bool)write_arg;
    struct w32_process *p = w32_process_of(process);
    if (!p) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!w32_cross_copy(p, a, b, n, write)) {
        if (w32_logging_errors())
            klog("win32: %s pid %u at %p (%u bytes) failed", write ? "WriteProcessMemory" : "ReadProcessMemory",
             p->child ? p->child->pid : 0, write ? a : b, (unsigned)n);
        if (done)
            *done = 0;
        w32_set_error(299);
        return FALSE;
    }
    if (done)
        *done = n;
    return TRUE;
}

static BOOL WINAPI ReadProcessMemory(HANDLE process, const void *from, void *to, SIZE_T n, SIZE_T *done)
{
    return copy_memory(process, to, from, n, done, false);
}

static BOOL WINAPI WriteProcessMemory(HANDLE process, void *to, const void *from, SIZE_T n, SIZE_T *done)
{
    return copy_memory(process, to, from, n, done, true);
}

/* jobs set no limits: a query answers with no limits set and no accounting yet */
static BOOL WINAPI QueryInformationJobObject(HANDLE job, int cls, void *info, DWORD len, DWORD *ret)
{
    UNUSED(job);
    UNUSED(cls);
    if (info)
        memset(info, 0, len);
    if (ret)
        *ret = len;
    return TRUE;
}

static HANDLE WINAPI CreateJobObjectW(void *sa, const WCHAR *name)
{
    UNUSED(sa);
    UNUSED(name);
    return w32_handle_new(WH_JOB);
}

static BOOL WINAPI GetProcessMitigationPolicy(HANDLE process, int policy, void *buf, SIZE_T len)
{
    UNUSED(process);
    UNUSED(policy);
    memset(buf, 0, len);
    return TRUE;
}

static DWORD WINAPI GetCurrentProcessorNumber(void)
{
    return 0;
}

static BOOL WINAPI GetProcessHandleCount(HANDLE process, DWORD *count)
{
    UNUSED(process);
    DWORD n = 0;
    for (int i = 0; i < W32_MAX_HANDLES; i++)
        n += w32->handles[i].type != WH_FREE;
    *count = n;
    return TRUE;
}

static DWORD WINAPI GetProcessHeaps(DWORD count, HANDLE *heaps)
{
    if (count >= 1 && heaps)
        heaps[0] = &w32->heap;
    return 1;
}

static BOOL WINAPI K32GetPerformanceInfo(uint32_t *info, DWORD size)
{
    if (size < 56)
        return FALSE;
    memset(info, 0, size);
    info[0] = 56;
    info[1] = info[2] = info[3] = 65536;
    info[4] = 65536;
    info[5] = 32768;
    info[10] = 4096;
    info[11] = 256;
    info[12] = 4;
    info[13] = 16;
    return TRUE;
}

/* PROCESS_MEMORY_COUNTERS(_EX): the sizes after the page fault count all give what the process holds */
static BOOL WINAPI K32GetProcessMemoryInfo(HANDLE process, uint32_t *counters, DWORD size)
{
    struct w32_process *p = w32_process_of(process);
    if (size < 40 || !p)
        return FALSE;
    memset(counters, 0, size);
    counters[0] = size;
    uint64_t bytes = w32_process_bytes(p);
    int word = w32->win64 ? 8 : 4;
    for (DWORD at = 8; at + (DWORD)word <= size && at < 80; at += (DWORD)word)
        memcpy((uint8_t *)counters + at, &bytes, (size_t)word);
    return TRUE;
}

static BOOL WINAPI ReplaceFileW(const WCHAR *replaced, const WCHAR *replacement, const WCHAR *backup, DWORD flags,
                                void *exclude, void *reserved)
{
    UNUSED(backup);
    UNUSED(flags);
    UNUSED(exclude);
    UNUSED(reserved);
    BOOL(WINAPI * move)(const WCHAR *, const WCHAR *, DWORD) =
        (BOOL(WINAPI *)(const WCHAR *, const WCHAR *, DWORD))w32_builtin_lookup("kernel32.dll", "MoveFileExW");
    return move && move(replacement, replaced, 1);
}

static DWORD WINAPI zero_frames(DWORD skip, DWORD count, void **frames, DWORD *hash)
{
    UNUSED(skip);
    UNUSED(count);
    UNUSED(frames);
    if (hash)
        *hash = 0;
    return 0;
}

static const struct w32_export ntapi_ntdll[] = {
    W32_FN(RtlInitUnicodeString),
    W32_FN(RtlFreeUnicodeString),
    W32_FN(RtlFormatCurrentUserKeyPath),
    W32_FN(RtlGetLastNtStatus),
    W32_FN(NtClose),
    W32_FN(NtQueryInformationProcess),
    W32_AS("RtlCaptureStackBackTrace", zero_frames),
};

static const struct w32_export ntapi_kernel32[] = {
    W32_FN(GetLogicalProcessorInformation),
    W32_FN(GetLogicalProcessorInformationEx),
    W32_FN(GetProductInfo),
    W32_FN(K32GetModuleInformation),
    W32_AS("GetModuleInformation", K32GetModuleInformation),
    W32_AS("K32GetMappedFileNameW", w32_zero4),
    W32_AS("K32QueryWorkingSetEx", w32_fail3),
    W32_FN(QueryThreadCycleTime),
    W32_FN(ReadProcessMemory),
    W32_FN(WriteProcessMemory),
    W32_AS("RtlCaptureStackBackTrace", zero_frames),
    W32_FN(CreateJobObjectW),
    W32_AS("CreateJobObjectA", CreateJobObjectW),
    W32_AS("SetInformationJobObject", w32_one4),
    W32_AS("AssignProcessToJobObject", w32_one2),
    W32_AS("TerminateJobObject", w32_one2),
    W32_FN(QueryInformationJobObject),
    W32_AS("SetProcessMitigationPolicy", w32_one3),
    W32_FN(GetProcessMitigationPolicy),
    W32_AS("SetThreadInformation", w32_one4),
    W32_AS("SetThreadAffinityMask", w32_one2),
    W32_AS("WerRegisterRuntimeExceptionModule", w32_zero2),
    W32_AS("WerUnregisterRuntimeExceptionModule", w32_zero2),
    W32_AS("EnumSystemLocalesEx", w32_one4),
    W32_FN(GetCurrentProcessorNumber),
    W32_FN(GetProcessHandleCount),
    W32_FN(GetProcessHeaps),
    W32_FN(K32GetPerformanceInfo),
    W32_FN(K32GetProcessMemoryInfo),
    W32_AS("GetProcessMemoryInfo", K32GetProcessMemoryInfo),
    W32_AS("PrefetchVirtualMemory", w32_one4),
    W32_FN(ReplaceFileW),
    W32_AS("SetDefaultDllDirectories", w32_one1),
    W32_AS("SetProcessDEPPolicy", w32_one1),
    W32_AS("SetProcessShutdownParameters", w32_one2),
};

W32_EXPORTS(ntapi_ntdll_module, "ntdll.dll", ntapi_ntdll);
W32_EXPORTS(ntapi_kernel32_module, "kernel32.dll", ntapi_kernel32);
