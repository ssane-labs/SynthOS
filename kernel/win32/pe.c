#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/path.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vmm.h>
#include <synth/winpath.h>

#include "pe_parse.h"
#include "win32.h"
#include "win64.h"

SYNTH_TABLE_DECLARE(synth_win32, struct w32_module_def);

static W32_STATE struct w32_image *init_order[128];
static W32_STATE int init_count;
static W32_STATE int init_depth;

bool w32_is_pe(const uint8_t *file, size_t size)
{
    struct pe_info pe;
    return parse_headers(file, size, &pe);
}

bool w32_is_pe64(const uint8_t *file, size_t size)
{
    struct pe_info pe;
    return parse_headers(file, size, &pe) && pe.pe64;
}

static void normalize(const char *name, char *out, size_t cap)
{
    str_copy(out, path_basename(name), cap);
    for (char *p = out; *p; p++)
        if (*p == '\\')
            *p = '/';
    str_copy(out, path_basename(out), cap);
    str_lower(out);
    if (!strchr(out, '.'))
        str_append(out, ".dll", cap);
}

static const char *builtin_alias(const char *name)
{
    if (str_starts(name, "api-ms-win-crt-") || strcmp(name, "ucrtbase.dll") == 0)
        return "msvcrt.dll";
    if (str_starts(name, "api-ms-win-core-") || strcmp(name, "kernelbase.dll") == 0)
        return "kernel32.dll";
    if (str_starts(name, "msvcr") || str_starts(name, "vcruntime") || strcmp(name, "crtdll.dll") == 0)
        return "msvcrt.dll";
    static const char *const sets[][2] = {{"api-ms-win-shcore-", "shcore.dll"},
                                          {"api-ms-win-downlevel-shell32-", "shell32.dll"},
                                          {"api-ms-win-downlevel-shlwapi-", "shlwapi.dll"},
                                          {"api-ms-win-downlevel-user32-", "user32.dll"},
                                          {"api-ms-win-downlevel-advapi32-", "advapi32.dll"},
                                          {"api-ms-win-security-", "advapi32.dll"},
                                          {"api-ms-win-power-", "powrprof.dll"},
                                          {"api-ms-win-appmodel-", "kernel32.dll"},
                                          {"combase.dll", "ole32.dll"},
                                          {"api-ms-win-core-com-", "ole32.dll"},
                                          {"psapi.dll", "kernel32.dll"},
                                          {"msftedit.dll", "riched20.dll"},
                                          {"riched32.dll", "riched20.dll"}};
    for (size_t i = 0; i < ARRAY_SIZE(sets); i++)
        if (str_starts(name, sets[i][0]))
            return sets[i][1];
    return name;
}

static const struct w32_module_def *builtin_find(const char *name)
{
    SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, def)
        if (strcmp(def->name, name) == 0)
            return def;
    return NULL;
}

/* Functions Windows exports from more than one DLL under the same contract: ntdll's Rtl names of kernel32
   functions, the C runtime's memory functions in ntdll. */
static const char *const forwards[][4] = {
    {"ntdll.dll", "RtlAllocateHeap", "kernel32.dll", "HeapAlloc"},
    {"ntdll.dll", "RtlFreeHeap", "kernel32.dll", "HeapFree"},
    {"ntdll.dll", "RtlReAllocateHeap", "kernel32.dll", "HeapReAlloc"},
    {"ntdll.dll", "RtlSizeHeap", "kernel32.dll", "HeapSize"},
    {"ntdll.dll", "RtlAcquireSRWLockExclusive", "kernel32.dll", "AcquireSRWLockExclusive"},
    {"ntdll.dll", "RtlAcquireSRWLockShared", "kernel32.dll", "AcquireSRWLockShared"},
    {"ntdll.dll", "RtlReleaseSRWLockExclusive", "kernel32.dll", "ReleaseSRWLockExclusive"},
    {"ntdll.dll", "RtlReleaseSRWLockShared", "kernel32.dll", "ReleaseSRWLockShared"},
    {"ntdll.dll", "RtlTryAcquireSRWLockExclusive", "kernel32.dll", "TryAcquireSRWLockExclusive"},
    {"ntdll.dll", "RtlTryAcquireSRWLockShared", "kernel32.dll", "TryAcquireSRWLockShared"},
    {"ntdll.dll", "RtlInitializeSRWLock", "kernel32.dll", "InitializeSRWLock"},
    {"ntdll.dll", "RtlWakeAllConditionVariable", "kernel32.dll", "WakeAllConditionVariable"},
    {"ntdll.dll", "RtlWakeConditionVariable", "kernel32.dll", "WakeConditionVariable"},
    {"ntdll.dll", "RtlInitializeConditionVariable", "kernel32.dll", "InitializeConditionVariable"},
    {"ntdll.dll", "RtlGetLastWin32Error", "kernel32.dll", "GetLastError"},
    {"ntdll.dll", "RtlSetLastWin32Error", "kernel32.dll", "SetLastError"},
    {"ntdll.dll", "RtlRestoreLastWin32Error", "kernel32.dll", "SetLastError"},
    {"ntdll.dll", "RtlQueryPerformanceCounter", "kernel32.dll", "QueryPerformanceCounter"},
    {"ntdll.dll", "RtlQueryPerformanceFrequency", "kernel32.dll", "QueryPerformanceFrequency"},
    {"ntdll.dll", "RtlEnterCriticalSection", "kernel32.dll", "EnterCriticalSection"},
    {"ntdll.dll", "RtlLeaveCriticalSection", "kernel32.dll", "LeaveCriticalSection"},
    {"ntdll.dll", "RtlInitializeCriticalSection", "kernel32.dll", "InitializeCriticalSection"},
    {"ntdll.dll", "RtlDeleteCriticalSection", "kernel32.dll", "DeleteCriticalSection"},
    {"ntdll.dll", "RtlCaptureContext", "kernel32.dll", "RtlCaptureContext"},
    {"ntdll.dll", "RtlCaptureStackBackTrace", "kernel32.dll", "RtlCaptureStackBackTrace"},
    {"ntdll.dll", "RtlUnwind", "kernel32.dll", "RtlUnwind"},
    {"ntdll.dll", "VerSetConditionMask", "kernel32.dll", "VerSetConditionMask"},
    {"ntdll.dll", "RtlMoveMemory", "kernel32.dll", "RtlMoveMemory"},
    {"ntdll.dll", "RtlZeroMemory", "kernel32.dll", "RtlZeroMemory"},
    {"ntdll.dll", "RtlFillMemory", "kernel32.dll", "RtlFillMemory"},
    {"ntdll.dll", "memcpy", "msvcrt.dll", "memcpy"},
    {"ntdll.dll", "memmove", "msvcrt.dll", "memmove"},
    {"ntdll.dll", "memset", "msvcrt.dll", "memset"},
    {"ntdll.dll", "memcmp", "msvcrt.dll", "memcmp"},
    {"ntdll.dll", "strlen", "msvcrt.dll", "strlen"},
    {"ntdll.dll", "wcslen", "msvcrt.dll", "wcslen"},
    {"ntdll.dll", "_wcsicmp", "msvcrt.dll", "_wcsicmp"},
    {"ntdll.dll", "_stricmp", "msvcrt.dll", "_stricmp"},
    {"ntdll.dll", "strchr", "msvcrt.dll", "strchr"},
    {"ntdll.dll", "wcschr", "msvcrt.dll", "wcschr"},
    {"ntdll.dll", "_snprintf", "msvcrt.dll", "_snprintf"},
    {"ntdll.dll", "_snwprintf", "msvcrt.dll", "_snwprintf"},
    {"ntdll.dll", "sprintf", "msvcrt.dll", "sprintf"},
    {"ntdll.dll", "swprintf", "msvcrt.dll", "swprintf"},
    {"ntdll.dll", "qsort", "msvcrt.dll", "qsort"},
    {"ntdll.dll", "_aulldiv", "msvcrt.dll", "_aulldiv"},
    {"ntdll.dll", "_alldiv", "msvcrt.dll", "_alldiv"},
    {"ntdll.dll", "_aullrem", "msvcrt.dll", "_aullrem"},
    {"ntdll.dll", "_allrem", "msvcrt.dll", "_allrem"},
    {"ntdll.dll", "_allmul", "msvcrt.dll", "_allmul"},
    {"ntdll.dll", "_allshl", "msvcrt.dll", "_allshl"},
    {"ntdll.dll", "_allshr", "msvcrt.dll", "_allshr"},
    {"ntdll.dll", "_aullshr", "msvcrt.dll", "_aullshr"},
};

static void *builtin_find_export(const char *module, const char *symbol)
{
    SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, def) {
        if (strcmp(def->name, module) != 0)
            continue;
        for (size_t i = 0; i < def->count; i++)
            if (strcmp(def->exports[i].name, symbol) == 0)
                return def->exports[i].address;
    }
    return NULL;
}

static void *builtin_lookup(const char *module, const char *symbol)
{
    void *fn = builtin_find_export(module, symbol);
    if (fn)
        return fn;
    for (size_t i = 0; i < ARRAY_SIZE(forwards); i++)
        if (!strcmp(forwards[i][0], module) && !strcmp(forwards[i][1], symbol))
            return builtin_find_export(forwards[i][2], forwards[i][3]);
    if (!strcmp(module, "msvcrt.dll") && str_starts(symbol, "_o_"))
        return builtin_find_export(module, symbol + 3);
    /* api-ms-win-core-* sets are kernelbase, which also carries the registry, tokens and version resources */
    if (!strcmp(module, "kernel32.dll") && !(fn = builtin_find_export("advapi32.dll", symbol)))
        fn = builtin_find_export("version.dll", symbol);
    return fn;
}

static void *builtin_ordinal(const char *module, uint32_t ordinal)
{
    SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, def)
        if (!strcmp(def->name, module) && def->ordinals && ordinal < def->ordinal_count && def->ordinals[ordinal])
            return builtin_lookup(module, def->ordinals[ordinal]);
    return NULL;
}

/* A 32-bit process's ntdll system calls (Nt* and Zw*) are entered through stubs shaped like those of 32-bit ntdll on
   64-bit Windows 10: mov eax, N; mov edx, dispatcher; call edx; ret. Sandboxes (Chromium's broker) read a child's stub
   to check it is a system call and patch it to their interceptor; the patched copy still calls the dispatcher. N is the
   address of the built-in function; the dispatcher drops the stub's return address and jumps there, so the function
   returns straight to the caller. The stubs sit at the same address in every process, as ntdll does on Windows. */
#define NT_STUBS 0x7ffa0000u
#define NT_STUB_SIZE 16
#define NT_STUBS_MAX ((0x20000u - NT_STUB_SIZE) / NT_STUB_SIZE)

static const char **nt_names;
static uint32_t nt_count;

static bool nt_syscall_name(const char *name)
{
    return (name[0] == 'N' && name[1] == 't') || (name[0] == 'Z' && name[1] == 'w');
}

static void nt_collect(const char *name, void *arg)
{
    UNUSED(arg);
    if (!nt_syscall_name(name) || nt_count >= NT_STUBS_MAX || !builtin_find_export("ntdll.dll", name))
        return;
    for (uint32_t i = 0; i < nt_count; i++)
        if (!strcmp(nt_names[i], name))
            return;
    nt_names[nt_count++] = name;
}

static void *nt_stub(const char *module, const char *symbol)
{
    if (w32->win64 || !w32->nt_stubs || !symbol || !nt_syscall_name(symbol) || strcmp(module, "ntdll.dll"))
        return NULL;
    for (uint32_t i = 0; i < nt_count; i++)
        if (!strcmp(nt_names[i], symbol))
            return (void *)(uintptr_t)(NT_STUBS + NT_STUB_SIZE * (i + 1));
    return NULL;
}

void w32_nt_stubs_map(void)
{
    if (w32->win64)
        return;
    if (!nt_names) {
        if (!(nt_names = kzalloc(NT_STUBS_MAX * sizeof(*nt_names))))
            return;
        w32_builtin_names("ntdll.dll", nt_collect, NULL);
    }
    uint32_t size = (NT_STUB_SIZE * (nt_count + 1) + 4095) & ~4095u;
    uint8_t *code = (uint8_t *)(uintptr_t)w32_vm_alloc_at(NT_STUBS, size);
    if (!code || (uint32_t)(uintptr_t)code != NT_STUBS || vmm_commit_range(NT_STUBS, size))
        return;
    static const uint8_t dispatcher[] = {0x83, 0xc4, 0x04, 0xff, 0xe0}; /* add esp, 4; jmp eax */
    memcpy(code, dispatcher, sizeof(dispatcher));
    for (uint32_t i = 0; i < nt_count; i++) {
        uint8_t *s = code + NT_STUB_SIZE * (i + 1);
        uint32_t fn = (uint32_t)(uintptr_t)w32_guest_addr(builtin_find_export("ntdll.dll", nt_names[i])), at = NT_STUBS;
        s[0] = 0xb8;
        memcpy(s + 1, &fn, 4);
        s[5] = 0xba;
        memcpy(s + 6, &at, 4);
        s[10] = 0xff;
        s[11] = 0xd2;
        s[12] = 0xc2;
        s[13] = s[14] = 0;
        s[15] = 0x90;
    }
    w32->nt_stubs = true;
}

void *w32_builtin_lookup(const char *module, const char *symbol)
{
    return builtin_lookup(module, symbol);
}

/* every name a built-in DLL exports, its own and those it shares with another DLL */
void w32_builtin_names(const char *module, void (*fn)(const char *name, void *arg), void *arg)
{
    SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, def)
        if (!strcmp(def->name, module))
            for (size_t i = 0; i < def->count; i++)
                fn(def->exports[i].name, arg);
    for (size_t i = 0; i < ARRAY_SIZE(forwards); i++)
        if (!strcmp(forwards[i][0], module))
            fn(forwards[i][1], arg);
}

const char *w32_builtin_ordinal_name(const char *module, uint32_t ordinal)
{
    SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, def)
        if (!strcmp(def->name, module) && def->ordinals && ordinal < def->ordinal_count && def->ordinals[ordinal])
            return def->ordinals[ordinal];
    return NULL;
}

static void w32_missing(const char *what)
{
    ksnprintf(w32->message, sizeof(w32->message), "%s is not supported yet", what);
    w32_exit(0xc0000139u);
}
W32_GATE(w32_missing);

/* what a function this system lacks gives back: the caller sees a failure it can handle, as from a Windows stub */
uint32_t w32_missing_result(const char *module, const char *symbol)
{
    static const char *const hresult[] = {"Co", "Ole", "Ro", "Windows", "Dll", "SHCreate", "Stg", "SafeArray",
                                          "Var", "D3D", "DXGI", "DWrite", "MF", "CreateDXGI", "Wic"};
    w32_set_error(ERROR_CALL_NOT_IMPLEMENTED);
    if (!str_ncasecmp(module, "ntdll", 5) && (!strncmp(symbol, "Nt", 2) || !strncmp(symbol, "Zw", 2)))
        return 0xc0000002u; /* STATUS_NOT_IMPLEMENTED */
    if (!strncmp(symbol, "Reg", 3) || !strncmp(symbol, "Net", 3) || !strncmp(symbol, "SHReg", 5) ||
        !strncmp(symbol, "SHDelete", 8))
        return ERROR_CALL_NOT_IMPLEMENTED;
    for (size_t i = 0; i < ARRAY_SIZE(hresult); i++)
        if (!strncmp(symbol, hresult[i], strlen(hresult[i])))
            return 0x80004001u; /* E_NOTIMPL */
    return 0;
}

/* a missing C runtime function returns to a caller that pops its own arguments, a stdcall one of known size pops
   them in its stub (missing_stub): either can just fail */
static uint32_t w32_missing_soft(const char *what)
{
    const char *bang = strchr(what, '!');
    char module[64];
    size_t n = bang ? MIN((size_t)(bang - what), sizeof(module) - 1) : 0;
    memcpy(module, what, n);
    module[n] = 0;
    klog("win32: %s is missing, the call fails", what);
    return w32_missing_result(module, bang ? bang + 1 : what);
}
W32_GATE(w32_missing_soft);

static bool caller_pops(const char *module)
{
    static const char *const crt[] = {"msvcr", "msvcp", "ucrtbase", "api-ms-win-crt-", "vcruntime", "libwinpthread",
                                      "libgcc", "libstdc++", "concrt"};
    for (size_t i = 0; i < ARRAY_SIZE(crt); i++)
        if (!str_ncasecmp(module, crt[i], strlen(crt[i])))
            return true;
    return false;
}

static void *missing_stub(const char *module, const char *symbol)
{
    char name[128];
    ksnprintf(name, sizeof(name), "%s!%s", module, symbol);
    char *saved = w32_strdup(name);
    uint8_t *code = w32_alloc(20);
    if (!saved || !code)
        return NULL;
    bool soft = caller_pops(module);
    /* a stdcall function pops its own arguments: one whose size is known can fail softly as well */
    int words = -1;
#ifdef SYNTH_X32
    if (!soft && (words = w32_stdcall_words(symbol)) >= 0)
        soft = true;
#endif
    uint32_t text = (uint32_t)(uintptr_t)saved;
    code[0] = 0x68;
    memcpy(code + 1, &text, 4);
#ifdef __x86_64__
    /* call [gate]: w32_missing is 64-bit code, the program reaches it through its call gate stub */
    static uint32_t gates[2];
    if (!gates[soft])
        gates[soft] = (uint32_t)(uintptr_t)w32_guest_addr(soft ? (const void *)w32_missing_soft
                                                                : (const void *)w32_missing);
    uint32_t at = (uint32_t)(uintptr_t)&gates[soft];
    code[5] = 0xff;
    code[6] = 0x15;
    memcpy(code + 7, &at, 4);
    size_t end = 11;
#else
    code[5] = 0xe8;
    int32_t rel = (int32_t)((uintptr_t)(soft ? (void *)w32_missing_soft : (void *)w32_missing) -
                            (uintptr_t)(code + 10));
    memcpy(code + 6, &rel, 4);
    size_t end = 10;
#endif
    if (soft) { /* add esp, 4; ret (or ret N for stdcall) */
        code[end++] = 0x83;
        code[end++] = 0xc4;
        code[end++] = 0x04;
        if (words > 0) {
            code[end++] = 0xc2;
            code[end++] = (uint8_t)(words * 4);
            code[end] = (uint8_t)(words * 4 >> 8);
        } else
            code[end] = 0xc3;
    } else
        code[end] = 0xcc;
    return code;
}

struct w32_image *w32_find_module(const char *name)
{
    char norm[64];
    normalize(name, norm, sizeof(norm));
    const char *alias = builtin_alias(norm);
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (str_casecmp(img->name, norm) == 0 || str_casecmp(img->name, alias) == 0)
            return img;
    return NULL;
}

static struct w32_image *image_new(const char *name)
{
    struct w32_image *img = kzalloc(sizeof(*img));
    if (!img)
        return NULL;
    str_copy(img->name, name, sizeof(img->name));
    img->refs = 1;
    img->next = w32->images;
    w32->images = img;
    return img;
}

/* A built-in DLL gets a real export directory, as some programs walk kernel32's exports themselves (the Unicode layer
   for Windows 9x looks for FindResourceW there to tell it runs on NT). */
struct export_list {
    const char **names;
    uint32_t count, cap, chars;
};

static void export_add(const char *name, void *arg)
{
    struct export_list *l = arg;
    if (l->count == l->cap) {
        uint32_t cap = l->cap ? l->cap * 2 : 256;
        const char **grown = krealloc(l->names, cap * sizeof(*grown));
        if (!grown)
            return;
        l->names = grown;
        l->cap = cap;
    }
    l->names[l->count++] = name;
}

static void export_collect(const char *module, struct export_list *l)
{
    w32_builtin_names(module, export_add, l);
    for (uint32_t gap = l->count / 2; gap; gap /= 2)
        for (uint32_t i = gap; i < l->count; i++)
            for (uint32_t j = i; j >= gap && strcmp(l->names[j - gap], l->names[j]) > 0; j -= gap) {
                const char *t = l->names[j];
                l->names[j] = l->names[j - gap];
                l->names[j - gap] = t;
            }
    uint32_t n = 0;
    for (uint32_t i = 0; i < l->count; i++)
        if (!n || strcmp(l->names[n - 1], l->names[i]))
            l->names[n++] = l->names[i];
    l->count = n;
    l->chars = 0;
    for (uint32_t i = 0; i < n; i++)
        l->chars += strlen(l->names[i]) + 1;
}

static void export_write(uint8_t *header, const char *module, const struct export_list *l)
{
    uint32_t dir = 4096, funcs = dir + 40, names = funcs + l->count * 4, ords = names + l->count * 4;
    uint32_t text = ords + l->count * 2, base = (uint32_t)(uintptr_t)header;
    uint32_t *dirs = (uint32_t *)(header + 0x58 + 96);
    uint32_t *d = (uint32_t *)(header + dir);
    str_copy((char *)header + text, module, 64);
    d[3] = text;
    text += strlen(module) + 1;
    d[4] = 1;
    d[5] = d[6] = l->count;
    d[7] = funcs;
    d[8] = names;
    d[9] = ords;
    for (uint32_t i = 0; i < l->count; i++) {
        void *fn = nt_stub(module, l->names[i]);
        if (!fn)
            fn = w32_guest_addr(builtin_lookup(module, l->names[i]));
        ((uint32_t *)(header + funcs))[i] = fn ? (uint32_t)(uintptr_t)fn - base : 0;
        ((uint32_t *)(header + names))[i] = text;
        ((uint16_t *)(header + ords))[i] = (uint16_t)i;
        size_t len = strlen(l->names[i]) + 1;
        memcpy(header + text, l->names[i], len);
        text += len;
    }
    dirs[0] = dir;
    dirs[1] = text - dir;
}

static struct w32_image *load_builtin(const char *name)
{
    struct w32_image *img = image_new(name);
    if (!img)
        return NULL;
#ifdef __x86_64__
    if (w32->win64 && (img->base = w64_builtin_image(name, &img->size))) {
        img->dll = true;
        img->initialized = true;
        ksnprintf(img->path, sizeof(img->path), "/system/win32/%s", name);
        return img;
    }
#endif
    struct export_list list = {0};
    if (!w32->win64)
        export_collect(name, &list);
    uint32_t total = 4096 + (list.count ? 40 + list.count * 10 + list.chars + 64 : 0);
    total = (total + 4095) & ~4095u;
    uint8_t *header = heap_alloc_aligned(&w32->heap, total, 4096);
    if (!header) {
        kfree(list.names);
        return img;
    }
    memset(header, 0, total);
    header[0] = 'M';
    header[1] = 'Z';
    header[0x3c] = 0x40;
    memcpy(header + 0x40, "PE\0\0", 4);
    header[0x44] = 0x4c;
    header[0x45] = 0x01;
    header[0x54] = 0xe0;
    header[0x56] = 0x02;
    header[0x57] = 0x21;
    header[0x58] = 0x0b;
    header[0x59] = 0x01;
    if (w32->win64) {
        /* a 64-bit process sees AMD64 images (a sandbox checks ntdll's header before it starts a child) */
        header[0x44] = 0x64;
        header[0x45] = 0x86;
        header[0x54] = 0xf0;
        header[0x56] = 0x22;
        header[0x57] = 0x20;
        header[0x58] = 0x0b;
        header[0x59] = 0x02;
    }
    uint32_t size = total;
    memcpy(header + 0x58 + 56, &size, 4);
    if (list.count) {
        header[0x58 + 92] = 16;
        export_write(header, name, &list);
    }
    kfree(list.names);
    img->base = (uint32_t)header;
    img->size = total;
    img->dll = true;
    img->initialized = true;
    ksnprintf(img->path, sizeof(img->path), "/system/win32/%s", name);
    return img;
}

static bool image_space_free(uint32_t base, uint32_t size);
#ifdef __x86_64__
static void guess_relocations(const struct pe_info *pe, uint8_t *mem, uint64_t delta);
#endif

static uint32_t pick_base(uint64_t preferred, uint32_t size, bool relocatable)
{
    bool clear = preferred + size <= w32->arena_base || preferred >= (uint64_t)w32->arena_base + w32->arena_size;
    if (clear && preferred >= VMM_USER_START && preferred + size <= VMM_USER_END &&
        image_space_free((uint32_t)preferred, size))
        return (uint32_t)preferred;
    if (!relocatable)
        return 0;
    for (uint32_t base = 0x10000000u; base < 0xb0000000u; base += 0x10000u)
        if ((base + size <= w32->arena_base || base >= w32->arena_base + w32->arena_size) &&
            image_space_free(base, size))
            return base;
    return 0;
}

static void *export_lookup(struct w32_image *img, const char *name, uint32_t ordinal, int depth);

bool w32_trace;

#define TRACE_RING 160

static char (*trace_ring)[48];
static unsigned trace_pos;

static void trace_record(const char *name)
{
    if (!trace_ring && !(trace_ring = kzalloc(TRACE_RING * sizeof(*trace_ring))))
        return;
    ksnprintf(trace_ring[trace_pos++ % TRACE_RING], sizeof(*trace_ring), "%s%s", w32 && w32->parent ? "child " : "",
              name);
}

static void trace_call(const char *name)
{
    trace_record(name);
    if (w32 && w32->current)
        w32->current->recent[w32->current->recent_pos++ % 8] = name;
}

/* the 64-bit kernel's gate has no relay stubs: it names the built-in function by its export entry */
const char *w32_builtin_name(const void *fn)
{
    SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, def)
        for (size_t i = 0; i < def->count; i++)
            if (def->exports[i].address == fn)
                return def->exports[i].name;
    return NULL;
}

void w32_trace_api(const char *name)
{
    trace_call(name);
}

void w32_trace_note(const char *module, const char *name)
{
    char label[64];
    if (!w32_trace)
        return;
    ksnprintf(label, sizeof(label), "GetProcAddress %s!%s", module, name);
    trace_record(label);
    if (w32_logging_errors())
        klog("win32: %s", label);
}

void w32_trace_dump(void)
{
    if (!w32_trace || !trace_ring)
        return;
    klog("win32: last API calls, oldest first:");
    for (unsigned i = 0; i < TRACE_RING; i++) {
        const char *name = trace_ring[(trace_pos + i) % TRACE_RING];
        if (*name)
            klog("  %s", name);
    }
}

static void *relay(void *fn, const char *module, const char *symbol)
{
    static const char *const noisy[] = {"SRWLock", "CriticalSection", "LastError", "TlsGetValue", "TlsSetValue",
                                        "FlsGetValue", "Interlocked", "HeapAlloc", "HeapFree", "HeapReAlloc"};
#ifdef __x86_64__
    UNUSED(noisy);
    UNUSED(module);
    UNUSED(symbol);
    return fn;
#endif
    extern const uint8_t __text_end[];
    /* data exports (_acmdln, _environ) are variables, not code to wrap */
    if (!w32_trace || !fn || (const uint8_t *)fn >= __text_end)
        return fn;
    for (size_t i = 0; i < ARRAY_SIZE(noisy); i++)
        if (strstr(symbol, noisy[i]))
            return fn;
    char label[96];
    ksnprintf(label, sizeof(label), "%s!%s", module, symbol);
    char *name = kstrdup(label);
    uint8_t *code = w32_alloc(24);
    if (!name || !code)
        return fn;
    code[0] = 0x60;
    code[1] = 0x9c;
    code[2] = 0x68;
    memcpy(code + 3, &name, 4);
    code[7] = 0xe8;
    int32_t rel = (int32_t)((uintptr_t)trace_call - (uintptr_t)(code + 12));
    memcpy(code + 8, &rel, 4);
    code[12] = 0x83;
    code[13] = 0xc4;
    code[14] = 0x04;
    code[15] = 0x9d;
    code[16] = 0x61;
    code[17] = 0xe9;
    rel = (int32_t)((uintptr_t)fn - (uintptr_t)(code + 22));
    memcpy(code + 18, &rel, 4);
    return code;
}

static void *resolve(struct w32_image *dll, const char *module, const char *symbol, uint32_t ordinal, bool pe64)
{
    void *fn = NULL;
    if (pe64 && dll->builtin)
        return w64_stub(dll->name, symbol, ordinal);
    if (pe64 != dll->pe64 && !dll->builtin)
        return pe64 ? w64_stub(module, symbol, ordinal) : missing_stub(module, symbol ? symbol : "?");
    if (dll->builtin) {
        const char *name = symbol ? symbol : w32_builtin_ordinal_name(dll->name, ordinal);
        void *stub = nt_stub(dll->name, name);
        if (stub)
            return stub;
        fn = w32_guest_addr(symbol ? builtin_lookup(dll->name, symbol) : builtin_ordinal(dll->name, ordinal));
        if (fn && name)
            return relay(fn, dll->name, name);
    } else {
        fn = export_lookup(dll, symbol, ordinal, 0);
    }
    if (fn)
        return fn;
    char sym[32];
    if (!symbol && dll->builtin) /* named, its stub can fail softly when its size is known */
        symbol = w32_builtin_ordinal_name(dll->name, ordinal);
    if (!symbol) {
        ksnprintf(sym, sizeof(sym), "#%u", ordinal);
        symbol = sym;
    }
    klog("win32: unresolved %s!%s", module, symbol);
    return missing_stub(module, symbol);
}

static void *export_lookup(struct w32_image *img, const char *name, uint32_t ordinal, int depth)
{
    if (img->builtin) {
        void *stub = name ? nt_stub(img->name, name) : NULL;
        return stub ? stub : w32_guest_addr(name ? builtin_lookup(img->name, name) : builtin_ordinal(img->name, ordinal));
    }
    const char *fwd;
    uint32_t fn = pe_export((const uint8_t *)img->base, img->size, img->pe64, name, ordinal, &fwd);
    if (!fn)
        return NULL;
    if (fwd) {
        if (depth >= 4)
            return NULL;
        char forward[128];
        str_copy(forward, fwd, sizeof(forward));
        char *dot = strchr(forward, '.');
        if (!dot)
            return NULL;
        *dot = 0;
        int err;
        struct w32_image *target = w32_load(forward, NULL, &err);
        if (!target)
            return NULL;
        if (img->pe64 && target->builtin)
            return w64_stub(target->name, dot[1] == '#' ? NULL : dot + 1,
                            dot[1] == '#' ? (uint32_t)str_to_long(dot + 2, NULL, 10) : 0);
        return dot[1] == '#' ? export_lookup(target, NULL, (uint32_t)str_to_long(dot + 2, NULL, 10), depth + 1)
                             : (target->builtin ? w32_guest_addr(builtin_lookup(target->name, dot + 1))
                                                : export_lookup(target, dot + 1, 0, depth + 1));
    }
    return (void *)(img->base + fn);
}

static bool system_dll(const char *name)
{
    static const char *const known =
        "cfgmgr32.dll,comctl32.dll,comdlg32.dll,cryptui.dll,dwrite.dll,esent.dll,hid.dll,imm32.dll,mf.dll,"
        "mfplat.dll,mfreadwrite.dll,mmdevapi.dll,ndfapi.dll,netapi32.dll,propsys.dll,setupapi.dll,"
        "shlwapi.dll,userenv.dll,uxtheme.dll,winmm.dll,winspool.drv,wintrust.dll,winusb.dll,"
        "wtsapi32.dll,bcryptprimitives.dll,bthprops.cpl,credui.dll,d3d11.dll,d3d12.dll,d3d9.dll,dbghelp.dll,"
        "dcomp.dll,dhcpcsvc.dll,dwmapi.dll,dxgi.dll,ncrypt.dll,pdh.dll,tbs.dll,wevtapi.dll,"
        "shcore.dll,dinput8.dll,xinput1_3.dll,xinput1_4.dll,xinput9_1_0.dll,dsound.dll,opengl32.dll,glu32.dll,"
        "msimg32.dll,version.dll,psapi.dll,mpr.dll,urlmon.dll,wininet.dll,winhttp.dll,crypt32.dll,secur32.dll,"
        "dnsapi.dll,mswsock.dll,fontsub.dll,usp10.dll,msvcp140.dll,d2d1.dll,windowscodecs.dll,dxva2.dll,"
        "avrt.dll,ksuser.dll,mscms.dll,sensapi.dll,wlanapi.dll,dbgcore.dll,ntdsapi.dll,authz.dll";
    char norm[64];
    normalize(name, norm, sizeof(norm));
    return str_starts(norm, "api-ms-win-") || str_starts(norm, "ext-ms-") || str_in_list(norm, known);
}

bool w32_is_system_dll(const char *name)
{
    char norm[64];
    normalize(name, norm, sizeof(norm));
    return builtin_find(builtin_alias(norm)) || system_dll(norm) || !strcmp(norm, "kernelbase.dll");
}

static struct w32_image *load_phantom(const char *name)
{
    static const struct w32_module_def phantom = {.name = "phantom"};
    char norm[64];
    normalize(name, norm, sizeof(norm));
    struct w32_image *img = load_builtin(norm);
    if (img)
        img->builtin = &phantom;
    klog("win32: %s is not available, its functions will report themselves when called", norm);
    return img;
}

static int resolve_imports(struct w32_image *img, const struct pe_info *pe, const char *search_dir)
{
    uint8_t *mem = (uint8_t *)img->base;
    struct pe_import imp = {0};
    int more;
    while ((more = pe_import_next(pe, mem, img->size, &imp)) > 0) {
        const char *dll_name = imp.dll;
        int err = 0;
        struct w32_image *dll = w32_load(dll_name, search_dir, &err);
        if (!dll && system_dll(dll_name))
            dll = load_phantom(dll_name);
        if (!dll) {
            if (!w32->message[0])
                ksnprintf(w32->message, sizeof(w32->message), "required library %s was not found", dll_name);
            return ERROR_MOD_NOT_FOUND;
        }
        const char *symbol;
        uint32_t ordinal, i = 0;
        int got;
        while ((got = pe_thunk(mem, img->size, &imp, pe->pe64, i, &symbol, &ordinal)) > 0) {
            void *fn = resolve(dll, dll_name, symbol, ordinal, pe->pe64);
            pe_thunk_set(mem, &imp, pe->pe64, i++, (uint32_t)fn);
        }
        if (got < 0)
            return ERROR_INVALID_DATA;
    }
    if (more < 0)
        return ERROR_INVALID_DATA;
    return 0;
}

#define CACHE_MIN (4u * 1024 * 1024)
/* The cache lives on the kernel heap: shared DLLs belong there, a huge program (an installer) does not. */
#define CACHE_EXE_MAX (64u * 1024 * 1024)

/* Big DLLs are shared by every process that loads them at the same address. Their pages are read and relocated
   when first touched, so a program starts without reading all of a 200 MB DLL, and they stay after the last user
   exits while memory allows, so starting it again reads nothing. */
struct cache_section {
    uint32_t va, size, ptr;
};

struct image_cache {
    char path[PATH_MAX_LEN];
    uint32_t base, size, file_size, mtime;
    void **pages;
    int users;
    struct image_cache *next;
    struct file *file;
    uint8_t *headers;
    uint32_t headers_size;
    struct cache_section *sections;
    uint16_t section_count;
    uint8_t *relocs;
    uint32_t reloc_size;
    uint32_t *reloc_at;
    uint64_t delta;
    uint32_t loaded;
};

static struct image_cache *image_caches;

#define CACHE_KEEP_FREE (256u * 1024 * 1024)

static struct image_cache *cache_find(const char *path, uint32_t base, uint32_t size, const struct vstat *st)
{
    for (struct image_cache *c = image_caches; c; c = c->next)
        if (c->base == base && c->size == size && c->file_size == st->size && c->mtime == st->mtime &&
            !strcmp(c->path, path))
            return c;
    return NULL;
}

static void cache_free(struct image_cache *c)
{
    for (uint32_t i = 0; c->pages && i < c->size / 4096u; i++)
        if (c->pages[i])
            kfree_pages(c->pages[i]);
    if (c->file)
        vfs_close(c->file);
    kfree(c->pages);
    kfree(c->headers);
    kfree(c->sections);
    kfree(c->relocs);
    kfree(c->reloc_at);
    kfree(c);
}

static void cache_unlink(struct image_cache *c)
{
    for (struct image_cache **pp = &image_caches; *pp; pp = &(*pp)->next)
        if (*pp == c) {
            *pp = c->next;
            break;
        }
}

/* Unused caches go first when memory gets short. */
static void cache_trim(size_t want)
{
    struct image_cache *c = image_caches;
    while (c && heap_free_bytes() < want + CACHE_KEEP_FREE) {
        struct image_cache *next = c->next;
        if (!c->users) {
            cache_unlink(c);
            cache_free(c);
        }
        c = next;
    }
}

/* The image bytes at [rva, rva + n) as the file has them, before relocation. */
static bool cache_raw(struct image_cache *c, uint32_t rva, uint8_t *out, uint32_t n)
{
    memset(out, 0, n);
    if (rva < c->headers_size)
        memcpy(out, c->headers + rva, MIN(n, c->headers_size - rva));
    for (uint16_t i = 0; i < c->section_count; i++) {
        const struct cache_section *s = &c->sections[i];
        uint32_t from = MAX(rva, s->va), to = MIN(rva + n, s->va + s->size);
        if (from >= to)
            continue;
        vfs_seek(c->file, (long)(s->ptr + from - s->va), VFS_SEEK_SET);
        if (vfs_read(c->file, out + from - rva, to - from) != (long)(to - from))
            return false;
    }
    return true;
}

static void cache_relocate(struct image_cache *c, uint32_t page, uint8_t *buf, uint32_t lo, uint32_t hi)
{
    if (page >= c->size / 4096u || !c->reloc_at[page])
        return;
    for (uint32_t off = c->reloc_at[page] - 1; off + 8 <= c->reloc_size;) {
        uint32_t rva = rd32(c->relocs + off), block = rd32(c->relocs + off + 4);
        if (block < 8 || rva != page * 4096u)
            break;
        for (uint32_t i = 8; i + 2 <= block && off + i + 2 <= c->reloc_size; i += 2) {
            uint16_t entry = rd16(c->relocs + off + i);
            uint32_t target = rva + (entry & 0xfff), width = 0;
            switch (entry >> 12) {
            case 1:
            case 2: width = 2; break;
            case 3: width = 4; break;
            case 10: width = 8; break;
            }
            if (!width || target < lo || target + width > hi)
                continue;
            uint8_t *at = buf + (target - lo);
            if (width == 8) {
                uint64_t v = rd64(at) + c->delta;
                memcpy(at, &v, 8);
            } else if (width == 4) {
                uint32_t v = rd32(at) + (uint32_t)c->delta;
                memcpy(at, &v, 4);
            } else {
                uint16_t v = (uint16_t)(rd16(at) + (entry >> 12 == 2 ? (c->delta & 0xffff) : (c->delta >> 16 & 0xffff)));
                memcpy(at, &v, 2);
            }
        }
        off += block;
    }
}

static void *cache_page(struct image_cache *c, uint32_t index)
{
    if (index >= c->size / 4096u)
        return NULL;
    if (c->pages[index])
        return c->pages[index];
    cache_trim(4096);
    uint8_t *page = kmalloc_pages_uninit(4096), *buf = page ? kmalloc(4096 + 16) : NULL;
    if (!buf) {
        if (page)
            kfree_pages(page);
        return NULL;
    }
    uint32_t start = index * 4096u, lo = start >= 8 ? start - 8 : 0, hi = MIN(start + 4096u + 8, c->size);
    if (!cache_raw(c, lo, buf, hi - lo)) {
        kfree(buf);
        kfree_pages(page);
        return NULL;
    }
    if (c->delta) {
        if (index)
            cache_relocate(c, index - 1, buf, lo, hi);
        cache_relocate(c, index, buf, lo, hi);
    }
    memcpy(page, buf + (start - lo), 4096);
    kfree(buf);
    c->pages[index] = page;
    c->loaded++;
    return page;
}

static struct image_cache *cache_new(const char *path, struct file *f, const struct vstat *st,
                                     const struct pe_info *pe, uint32_t base)
{
    uint32_t count = pe->image_size / 4096u, rva, size;
    cache_trim(count * sizeof(void *) + pe->headers_size);
    struct image_cache *c = kzalloc(sizeof(*c));
    if (!c)
        return NULL;
    str_copy(c->path, path, sizeof(c->path));
    c->base = base;
    c->size = pe->image_size;
    c->file_size = st->size;
    c->mtime = st->mtime;
    c->file = f;
    c->delta = base - pe->image_base;
    c->headers_size = MIN(pe->headers_size, MIN((uint32_t)pe->file_size, pe->image_size));
    c->section_count = pe->sections;
    c->pages = kzalloc(count * sizeof(*c->pages));
    c->headers = kmalloc(MAX(c->headers_size, 1u));
    c->sections = kzalloc(sizeof(*c->sections) * MAX(pe->sections, (uint16_t)1));
    c->reloc_at = kzalloc(count * sizeof(*c->reloc_at));
    if (!c->pages || !c->headers || !c->sections || !c->reloc_at)
        goto fail;
    memcpy(c->headers, pe->file, c->headers_size);
    if (c->delta) {
        uint64_t base64 = base;
        if (pe->pe64 && pe->opt + 32 <= c->headers_size)
            memcpy(c->headers + pe->opt + 24, &base64, 8);
        else if (!pe->pe64 && pe->opt + 32 <= c->headers_size)
            memcpy(c->headers + pe->opt + 28, &base, 4);
    }
    for (uint16_t i = 0; i < pe->sections; i++) {
        struct pe_section s;
        if (pe_section(pe, pe->file_size, st->size, i, &s))
            c->sections[i] = (struct cache_section){s.va, s.copy, s.ptr};
    }
    dir_of(pe, DIR_RELOC, &rva, &size);
    if (c->delta && rva && size && pe_fits(pe->image_size, rva, size)) {
        if (!(c->relocs = kmalloc(size)) || !cache_raw(c, rva, c->relocs, size))
            goto fail;
        c->reloc_size = size;
        for (uint32_t off = 0; off + 8 <= size;) {
            uint32_t page = rd32(c->relocs + off), block = rd32(c->relocs + off + 4);
            if (block < 8)
                break;
            if (page / 4096u < count && !c->reloc_at[page / 4096u])
                c->reloc_at[page / 4096u] = off + 1;
            off += block;
        }
    }
    return c;
fail:
    c->file = NULL;
    cache_free(c);
    return NULL;
}

/* Maps the pages this cache already holds; the rest come in through w32_image_fault. */
static void cache_map(struct image_cache *c)
{
    for (uint32_t i = 0; i < c->size / 4096u; i++)
        if (c->pages[i])
            vmm_map_pages(c->base + i * 4096u, &c->pages[i], 1, true);
}

/* The file of a loaded image is about to be replaced, deleted or rewritten. Windows lets a running program's file be
   renamed and replaced (updaters do), and the program keeps its old code: read in what is still missing now, while
   the file has it. A cache nobody uses just goes. */
void w32_image_detach(const char *path)
{
    for (struct image_cache *c = image_caches, *next; c; c = next) {
        next = c->next;
        if (strcmp(c->path, path) != 0 || !c->file)
            continue;
        cache_unlink(c);
        if (!c->users) {
            cache_free(c);
            continue;
        }
        for (uint32_t i = 0; i < c->size / 4096u; i++)
            if (!c->pages[i])
                cache_page(c, i);
        vfs_close(c->file);
        c->file = NULL;
        c->path[0] = 0;
        c->next = image_caches;
        image_caches = c;
    }
}

bool w32_image_fault(uint32_t address)
{
    for (struct w32_image *img = w32 ? w32->images : NULL; img; img = img->next) {
        struct image_cache *c = img->cache;
        if (!c || address < c->base || address - c->base >= c->size)
            continue;
        void *page = cache_page(c, (address - c->base) / 4096u);
        return page && vmm_map_pages(address & ~4095u, &page, 1, true) == 0;
    }
    return false;
}

static void cache_put(struct image_cache *c, uint32_t base)
{
    vmm_release(base, c->size);
    vmm_unmap(base, c->size);
    if (--c->users > 0)
        return;
    c->users = 0;
    cache_trim(0);
}

static bool image_space_free(uint32_t base, uint32_t size)
{
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (!img->builtin && base < img->base + img->size && img->base < base + size)
            return false;
    return !w32_vm_overlaps(base, size) && vmm_range_free(base, size);
}

static struct w32_image *load_file(const char *path, const char *name, int *error)
{
    struct file *f;
    struct vstat st;
    if (vfs_open(path, VFS_READ, &f) != 0) {
        *error = ERROR_FILE_NOT_FOUND;
        return NULL;
    }
    if (vfs_fstat(f, &st) != 0) {
        vfs_close(f);
        *error = ERROR_FILE_NOT_FOUND;
        return NULL;
    }
    size_t size = st.size, head_size = MIN(size, (size_t)65536);
    uint8_t *data = kmalloc(MAX(head_size, (size_t)1));
    if (!data || vfs_read(f, data, head_size) != (long)head_size) {
        kfree(data);
        vfs_close(f);
        *error = ERROR_FILE_NOT_FOUND;
        return NULL;
    }
    struct pe_info pe;
    /* as on Windows, a 64-bit process cannot load a 32-bit DLL or the other way round */
    if (!parse_headers(data, head_size, &pe) || ((pe.characteristics & 0x2000) && pe.pe64 != w32->win64)) {
        kfree(data);
        vfs_close(f);
        *error = 193;
        return NULL;
    }
    uint32_t reloc_rva, reloc_size;
    dir_of(&pe, DIR_RELOC, &reloc_rva, &reloc_size);
    /* a DLL without fixups (python3.dll forwards everything) moves anyway, as on Windows: only "relocations
       stripped" pins an image to its base */
    bool relocatable = !(pe.characteristics & 0x0001) && ((reloc_rva && reloc_size) || (pe.characteristics & 0x2000));
    bool guessed =
        pe.pe64 && (pe.characteristics & 0x0001) && pe.image_base >> 32 && !(reloc_rva && reloc_size);
    uint32_t base = pick_base(pe.image_base, pe.image_size, relocatable || guessed);
    struct image_cache *cache = NULL;
    if (base && !guessed && pe.image_size >= CACHE_MIN &&
        ((pe.characteristics & 0x2000) || pe.image_size < CACHE_EXE_MAX)) {
        if ((cache = cache_find(path, base, pe.image_size, &st))) {
            vfs_close(f);
        } else if ((cache = cache_new(path, f, &st, &pe, base))) {
            cache->next = image_caches;
            image_caches = cache;
        }
        if (cache) {
            f = NULL;
            cache->users++;
            cache_map(cache);
        }
    }
    if (!base || (!cache && vmm_commit_range(base, pe.image_size) != 0)) {
        kfree(data);
        if (f)
            vfs_close(f);
        *error = base ? ERROR_NOT_ENOUGH_MEMORY : 193;
        return NULL;
    }
    uint8_t *mem = (uint8_t *)base;
    if (!cache)
        memcpy(mem, data, MIN((size_t)pe.headers_size, MIN(head_size, (size_t)pe.image_size)));
    for (uint16_t i = 0; !cache && i < pe.sections; i++) {
        struct pe_section s;
        if (!pe_section(&pe, head_size, size, i, &s))
            continue;
        vfs_seek(f, (long)s.ptr, VFS_SEEK_SET);
        if (vfs_read(f, mem + s.va, s.copy) != (long)s.copy) {
            vmm_release(base, pe.image_size);
            kfree(data);
            vfs_close(f);
            *error = ERROR_FILE_NOT_FOUND;
            return NULL;
        }
    }
    kfree(data);
    if (f)
        vfs_close(f);
    pe.file = mem;
    uint8_t *memory = NULL;

    struct w32_image *img = image_new(name);
    if (!img) {
        if (cache)
            cache_put(cache, base);
        else
            vmm_release(base, pe.image_size);
        *error = ERROR_NOT_ENOUGH_MEMORY;
        return NULL;
    }
    str_copy(img->path, path, sizeof(img->path));
    img->pe64 = pe.pe64;
    img->base = base;
    img->size = pe.image_size;
    img->memory = memory;
    img->entry = pe.entry ? base + pe.entry : 0;
    img->dll = pe.characteristics & 0x2000;
    img->cache = cache;
    if (base != pe.image_base && !cache) {
        uint64_t delta = base - pe.image_base, base64 = base;
        if (pe.pe64)
            memcpy(mem + pe.opt + 24, &base64, 8);
        else
            memcpy(mem + pe.opt + 28, &base, 4);
#ifdef __x86_64__
        if (guessed)
            guess_relocations(&pe, mem, delta);
        else
#endif
            apply_relocations(&pe, mem, delta);
    }
    if (base != pe.image_base && (!cache || cache->users == 1))
        klog("win32: %s relocated to 0x%08x", name, base);
    char dir[PATH_MAX_LEN];
    path_dirname(path, dir, sizeof(dir));
    int err2 = resolve_imports(img, &pe, dir);
    if (err2) {
        *error = err2;
        return NULL;
    }
    if (!pe.pe64)
        w32_tls_register(img);
    else if (img->dll)
        w64_tls_register(img);
    if (img->dll && init_count < (int)ARRAY_SIZE(init_order))
        init_order[init_count++] = img;
    else if (img->dll)
        klog("win32: too many DLLs at once, %s is not initialized", img->name);
    else if (!img->dll)
        img->initialized = true;
    return img;
}

#ifdef __x86_64__
/* A 64-bit program linked at a fixed base above 4 GB without fixups (AutoHotkey, /FIXED builds) loads low
   anyway: such code cannot hold an address of itself in a 32-bit displacement, so it reaches its own data
   RIP-relative and the only absolute addresses are 64-bit pointers in data, aligned or not, (vtables, pointer
   tables, TLS and load-config entries) and movabs immediates in code. Each value inside the image's range
   moves by delta; resources and unwind data, which hold only offsets, are left alone. */
static void guess_relocations(const struct pe_info *pe, uint8_t *mem, uint64_t delta)
{
    uint64_t lo = pe->image_base, hi = pe->image_base + pe->image_size;
    const uint8_t *sec = mem + pe->opt + rd16(mem + pe->coff + 16);
    for (uint16_t i = 0; i < pe->sections; i++, sec += 40) {
        uint32_t va = rd32(sec + 12), vsize = MAX(rd32(sec + 8), rd32(sec + 16)), flags = rd32(sec + 36);
        if (va >= pe->image_size || !memcmp(sec, ".rsrc", 6) || !memcmp(sec, ".pdata", 7) ||
            !memcmp(sec, ".reloc", 7))
            continue;
        uint32_t end = (uint32_t)MIN((uint64_t)va + vsize, (uint64_t)pe->image_size);
        uint64_t v;
        if (flags & 0x20000000u) { /* code: REX.W B8+r imm64 */
            for (uint32_t a = va; a + 10 <= end; a++) {
                if ((mem[a] & 0xf8) != 0x48 || (mem[a + 1] & 0xf8) != 0xb8)
                    continue;
                memcpy(&v, mem + a + 2, 8);
                if (v >= lo && v <= hi) {
                    v += delta;
                    memcpy(mem + a + 2, &v, 8);
                    a += 9;
                }
            }
            continue;
        }
        /* packed structures hold pointers at any offset; a real pointer seen a few bytes early or late is far
           outside the range, so a byte-by-byte scan finds each one once */
        for (uint32_t a = va; a + 8 <= end; a++) {
            if (mem[a + 4] != (uint8_t)(lo >> 32) || mem[a + 5] || mem[a + 6] || mem[a + 7])
                continue;
            memcpy(&v, mem + a, 8);
            if (v >= lo && v <= hi) {
                v += delta;
                memcpy(mem + a, &v, 8);
                a += 7;
            }
        }
    }
}

#endif

static bool find_in_assemblies(const char *name, const char *dir, char *out)
{
    struct vdir d;
    if (!dir || vfs_opendir(dir, &d) != 0)
        return false;
    struct vfs_dirent ent;
    bool found = false;
    while (!found && vfs_readdir(&d, &ent) == 0) {
        if (ent.type != VN_DIR || ent.name[0] == '.')
            continue;
        char manifest[PATH_MAX_LEN], file[NAME_MAX_LEN + 16], candidate[PATH_MAX_LEN];
        ksnprintf(file, sizeof(file), "%s/%s.manifest", ent.name, ent.name);
        if (path_join(dir, file, manifest, sizeof(manifest)) != 0 || !vfs_exists(manifest))
            continue;
        ksnprintf(file, sizeof(file), "%s/%s", ent.name, name);
        if (path_join(dir, file, candidate, sizeof(candidate)) == 0 &&
            vfs_resolve_nocase(candidate, out, PATH_MAX_LEN) == 0 && vfs_exists(out) && !vfs_is_dir(out))
            found = true;
    }
    vfs_closedir(&d);
    return found;
}

static bool find_on_disk(const char *name, const char *search_dir, char *out)
{
    const char *dirs[4] = {search_dir, w32->cwd, "/system/win32", "/apps"};
    for (int i = 0; i < 4; i++) {
        if (!dirs[i])
            continue;
        char candidate[PATH_MAX_LEN];
        if (path_join(dirs[i], name, candidate, sizeof(candidate)) != 0)
            continue;
        if (vfs_resolve_nocase(candidate, out, PATH_MAX_LEN) == 0 && vfs_exists(out) && !vfs_is_dir(out))
            return true;
    }
    return find_in_assemblies(name, search_dir, out);
}

/* The C++ runtime a program brings (vcruntime140.dll) is used as it is: its exception handling runs on our SEH. */
static bool own_cxx_runtime(const char *norm, const char *search_dir, char *path)
{
    if (!str_starts(norm, "vcruntime") || !find_on_disk(norm, search_dir, path))
        return false;
    struct file *f;
    uint8_t head[512];
    if (vfs_open(path, VFS_READ, &f) != 0)
        return false;
    long n = vfs_read(f, head, sizeof(head));
    vfs_close(f);
    uint32_t pe;
    if (n < 0x40)
        return false;
    memcpy(&pe, head + 0x3c, 4);
    return pe + 6 <= (uint32_t)n && head[pe + 4] == 0x4c && head[pe + 5] == 0x01;
}

/* A shader compiler a program ships next to itself is real; our builtin only stubs it. */
static bool own_copy(const char *norm, const char *search_dir, char *path)
{
    if (!search_dir || strcmp(norm, "d3dcompiler_47.dll") != 0)
        return false;
    char candidate[PATH_MAX_LEN];
    return path_join(search_dir, norm, candidate, sizeof(candidate)) == 0 &&
           vfs_resolve_nocase(candidate, path, PATH_MAX_LEN) == 0 && vfs_exists(path) && !vfs_is_dir(path);
}

struct w32_image *w32_load(const char *name, const char *search_dir, int *error)
{
    char own[64], own_path[PATH_MAX_LEN];
    normalize(name, own, sizeof(own));
    if (str_starts(own, "vcruntime")) {
        for (struct w32_image *i = w32->images; i; i = i->next)
            if (!str_casecmp(i->name, own)) {
                i->refs++;
                return i;
            }
        if (own_cxx_runtime(own, search_dir, own_path))
            return load_file(own_path, own, error);
    }
    struct w32_image *img = w32_find_module(name);
    if (img) {
        img->refs++;
        return img;
    }
    char norm[64];
    normalize(name, norm, sizeof(norm));
    char path[PATH_MAX_LEN];
    const char *alias = builtin_alias(norm);
    const struct w32_module_def *def = builtin_find(alias);
    if (!def && (strchr(name, '\\') || strchr(name, '/') || (name[0] && name[1] == ':'))) {
        if (w32_path(name, path, sizeof(path)) == 0 && vfs_exists(path))
            return load_file(path, norm, error);
    }
    if (def && own_copy(norm, search_dir, path))
        return load_file(path, norm, error);
    if (def) {
        img = load_builtin(alias);
        if (img) {
            img->builtin = def;
            SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, d)
                if (d->attach && strcmp(d->name, alias) == 0)
                    d->attach();
        }
        return img;
    }
#ifdef __x86_64__
    /* a DLL only the 64-bit layer has (DirectInput, XInput, Media Foundation): its exports, no 32-bit side */
    if (w32->win64 && w64_has_module(norm)) {
        static const struct w32_module_def only64 = {.name = "only64"};
        img = load_builtin(norm);
        if (img)
            img->builtin = &only64;
        return img;
    }
#endif
    if (find_on_disk(norm, search_dir, path))
        return load_file(path, norm, error);
    *error = ERROR_MOD_NOT_FOUND;
    return NULL;
}

void win32_install(void)
{
    static const char marker[] = "SynthOS built-in Windows module\n";
    SYNTH_TABLE_FOREACH(synth_win32, struct w32_module_def, def) {
        char path[PATH_MAX_LEN];
        ksnprintf(path, sizeof(path), "/system/win32/%s", def->name);
        if (!vfs_exists(path))
            vfs_write_all(path, marker, sizeof(marker) - 1);
    }
}

struct w32_image *w32_load_main(const char *path, int *error)
{
    init_count = 0;
    struct w32_image *img = load_file(path, path_basename(path), error);
    if (img)
        img->dll = false;
    return img;
}

void *w32_get_proc(struct w32_image *image, const char *name, uint32_t ordinal)
{
    return export_lookup(image, name, ordinal, 0);
}

/* inside a DllMain only what the new load brings in is started; otherwise everything still waiting */
int w32_init_mark(void)
{
    return init_depth ? init_count : 0;
}

/* Runs the DllMains of the DLLs loaded since mark. A DllMain that loads a library only starts the libraries that load
   brought in: the rest of the outer batch waits, as on Windows, so a DLL never runs before its dependencies are done. */
int w32_init_modules_from(int mark)
{
    for (int i = mark; i < init_count; i++) {
        struct w32_image *img = init_order[i];
        if (img->initialized)
            continue;
        img->initialized = true;
        if (!img->pe64)
            w32_tls_callbacks(img->base, 1);
        else
            w64_tls_attach(img->base);
        if (!img->entry || w32->exiting)
            continue;
        if (w32_trace)
            klog("win32: DllMain %s", img->name);
        uint32_t ok;
        init_depth++;
        if (img->pe64) {
            uint64_t args[3] = {img->base, 1, 0};
            ok = (uint32_t)w64_call(img->entry, 3, args);
        } else {
            uint32_t args[3] = {img->base, 1, 0};
            ok = w32_call((void *)img->entry, 3, args);
        }
        init_depth--;
        if (w32->exiting)
            return -1;
        if (!ok) {
            ksnprintf(w32->message, sizeof(w32->message), "%s failed to initialize", img->name);
            init_count = mark;
            return -1;
        }
    }
    init_count = mark;
    return 0;
}

int w32_init_modules(void)
{
    return w32_init_modules_from(0);
}

void w32_unload_all(void)
{
    struct w32_image *img = w32->images;
    while (img) {
        struct w32_image *next = img->next;
        if (img->memory) {
            vmm_unmap(img->base, img->size);
            kfree_pages(img->memory);
        } else if (img->cache) {
            cache_put(img->cache, img->base);
        } else if (!img->builtin && img->base) {
            vmm_release(img->base, img->size);
        }
        kfree(img);
        img = next;
    }
    w32->images = NULL;
}

#ifdef SYNTH_X32
/* ---- the compatibility report: what a Windows program imports that SynthOS does not have ---- */

static void report_dll(struct shell *sh, const struct pe_info *pe, const uint8_t *mem,
                       const struct pe_import *imp, const char *dir, int *missing_dlls, int *missing_fns,
                       int *total)
{
    char name[64], alias[64], path[PATH_MAX_LEN];
    normalize(imp->dll, name, sizeof(name));
    str_copy(alias, builtin_alias(name), sizeof(alias));
    ksnprintf(path, sizeof(path), "%s/%s", dir, imp->dll);
    bool local = vfs_exists(path), known = builtin_find(alias) || (pe->pe64 && w64_module_known(alias));
    int count = 0, lacks = 0;
    char list[200] = "";
    const char *symbol;
    uint32_t ordinal;
    for (uint32_t i = 0; pe_thunk(mem, pe->image_size, imp, pe->pe64, i, &symbol, &ordinal) > 0 && i < 20000;
         i++) {
        count++;
        if (local || !known)
            continue;
        const char *fn = symbol ? symbol : w32_builtin_ordinal_name(alias, ordinal);
        bool have = fn && (nt_syscall_name(fn) ||
                           (pe->pe64 ? w64_provides(alias, fn) : builtin_lookup(alias, fn) != NULL));
        if (!have) {
            lacks++;
            if (strlen(list) + 40 < sizeof(list)) {
                char one[48];
                if (fn)
                    ksnprintf(one, sizeof(one), "%s%s", list[0] ? ", " : "", fn);
                else
                    ksnprintf(one, sizeof(one), "%s#%u", list[0] ? ", " : "", ordinal);
                str_append(list, one, sizeof(list));
            } else if (!strstr(list, "…")) {
                str_append(list, ", …", sizeof(list));
            }
        }
    }
    *total += count;
    if (local)
        sh_printf(sh, "  %-24s comes with the program (%d functions)\n", imp->dll, count);
    else if (!known) {
        sh_printf(sh, "  %-24s MISSING: the program cannot start without it\n", imp->dll);
        (*missing_dlls)++;
    } else if (lacks) {
        sh_printf(sh, "  %-24s %d of %d functions missing: %s\n", imp->dll, lacks, count, list);
        *missing_fns += lacks;
    } else {
        sh_printf(sh, "  %-24s all %d functions\n", imp->dll, count);
    }
}

COMMAND(w32check, NULL, "system", "w32check <program.exe|dll>",
        "a compatibility report: what a Windows program needs that SynthOS does not have yet")
{
    if (argc != 2)
        return command_usage(sh, command_find("w32check"));
    char path[PATH_MAX_LEN], dir[PATH_MAX_LEN];
    if (path_resolve(sh->cwd, argv[1], path, sizeof(path)) != 0 &&
        winpath_to_vfs(sh->cwd, argv[1], path, sizeof(path)) != 0)
        return sh_error(sh, "w32check", "bad path %s", argv[1]);
    char *file = NULL;
    size_t size = 0;
    struct pe_info pe;
    if (vfs_read_all(path, &file, &size) != 0)
        return sh_error(sh, "w32check", "cannot read %s", argv[1]);
    if (!parse_headers((uint8_t *)file, size, &pe)) {
        kfree(file);
        return sh_error(sh, "w32check", "%s is not a Windows program", argv[1]);
    }
    uint8_t *mem = kzalloc(pe.image_size);
    if (!mem) {
        kfree(file);
        return sh_error(sh, "w32check", "out of memory");
    }
    memcpy(mem, file, MIN(size, (size_t)MIN(pe.headers_size, pe.image_size)));
    for (uint16_t i = 0; i < pe.sections; i++) {
        struct pe_section s;
        if (pe_section(&pe, size, size, i, &s))
            memcpy(mem + s.va, file + s.ptr,
                   MIN((size_t)s.copy, MIN(size - s.ptr, (size_t)(pe.image_size - s.va))));
    }
    str_copy(dir, path, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (slash)
        *slash = 0;
    sh_printf(sh, "%s: %s Windows program\n", path_basename(path), pe.pe64 ? "64-bit" : "32-bit");
    struct pe_import imp = {0};
    int dlls = 0, fns = 0, total = 0;
    while (pe_import_next(&pe, mem, pe.image_size, &imp) > 0)
        report_dll(sh, &pe, mem, &imp, dir, &dlls, &fns, &total);
    if (dlls)
        sh_printf(sh, "Will not start: %d librar%s missing\n", dlls, dlls == 1 ? "y is" : "ies are");
    else if (!fns)
        sh_printf(sh, "Should run: all %d functions it uses are there\n", total);
    else
        sh_printf(sh, "May run: %d of %d functions are missing and fail when it calls them\n", fns, total);
    kfree(mem);
    kfree(file);
    return 0;
}
#endif
