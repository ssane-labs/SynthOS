#include <synth/heap.h>
#include <synth/log.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "win32.h"
#include "win64.h"

#ifdef __x86_64__

/* The 64-bit kernel's call gate for 32-bit programs. Every built-in function a program can reach has a 10-byte
   stub (push its index; jmp w32_gate32); the gate switches to 64-bit mode and w32_gate_dispatch moves the
   arguments from the program's stack into System V registers as the signature (tools/w32sig.py) says, calls the
   function and hands the result back in eax, edx:eax or st0. */

enum { K_ZX32 = 1, K_I64, K_F32, K_F64, K_SX8, K_ZX8, K_SX16, K_ZX16, K_MEM, K_PIECE, K_PIECE_F64, K_F80, K_VARARGS };
enum { R_VOID, R_I32, R_I64, R_F32, R_F64, R_F80, R_SRET, R_PAIR };

struct gate_ret {
    uint64_t rax, rdx;
    uint8_t fp[16];
    uint8_t kind;
};

extern const struct w32_sig __start_w32sigs[], __stop_w32sigs[];
extern uint32_t __start_w32vtbl[], __stop_w32vtbl[];
extern char __start_text32[], __stop_text32[], __text_start[], w32_gate32[];
uint32_t crt_cxx_frame_gate;
const void *w32_gate_current;

void w32_native_call(const void *fn, const uint64_t ints[6], const uint64_t sse[8], const uint64_t *stack,
                     size_t words, struct gate_ret *out);
uint32_t w32_gate_dispatch(uint32_t index, uint32_t args, struct gate_ret *r);

static const struct w32_sig **sigs;
static size_t sig_count;
static uint8_t *stubs, *simple;

#define STUB 10

static const struct w32_sig *sig_of(const void *fn, size_t *index);

bool w32_native_code(const void *fn)
{
    return (const char *)fn >= __start_text32 && (const char *)fn < __stop_text32;
}

static void sort_by_address(const struct w32_sig **a, size_t n)
{
    for (size_t gap = n / 2; gap; gap /= 2)
        for (size_t i = gap; i < n; i++) {
            const struct w32_sig *v = a[i];
            size_t j = i;
            for (; j >= gap && (const char *)a[j - gap]->fn > (const char *)v->fn; j -= gap)
                a[j] = a[j - gap];
            a[j] = v;
        }
}

void w32_gate_init(void)
{
    if (sigs)
        return;
    size_t n = (size_t)(__stop_w32sigs - __start_w32sigs);
    sigs = kmalloc(sizeof(*sigs) * (n ? n : 1));
#ifdef __x86_64__
    extern uint8_t w32_stub_area[], w32_stub_area_end[];
    stubs = n * STUB <= (size_t)(w32_stub_area_end - w32_stub_area) ? w32_stub_area : NULL;
#else
    stubs = kmalloc_pages(ALIGN_UP(n * STUB, 4096u));
#endif
    if (!sigs || !stubs)
        panic("win32: no memory for the call gate");
    for (size_t i = 0; i < n; i++)
        sigs[i] = &__start_w32sigs[i];
    sort_by_address(sigs, n);
    /* the same function may be described by several sources (a shared header); keep one */
    size_t out = 0;
    for (size_t i = 0; i < n; i++)
        if (!out || sigs[out - 1]->fn != sigs[i]->fn)
            sigs[out++] = sigs[i];
    sig_count = out;
    /* most calls take only integers and pointers and give back one: those skip the general argument shuffle */
    simple = kzalloc(sig_count ? sig_count : 1);
    for (size_t i = 0; simple && i < sig_count; i++) {
        const struct w32_sig *s = sigs[i];
        bool ok = s->nargs <= 6 && (s->ret == R_VOID || s->ret == R_I32 || s->ret == R_I64 || s->ret == R_SRET);
        for (int k = 0; ok && k < s->nargs; k++) {
            uint8_t kind = (uint8_t)s->args[k * 3];
            ok = kind == K_ZX32 || kind == K_VARARGS || (kind >= K_SX8 && kind <= K_ZX16);
        }
        simple[i] = ok;
    }
    for (size_t i = 0; i < sig_count; i++) {
        uint8_t *s = stubs + i * STUB;
        uint32_t index = (uint32_t)i;
        int32_t rel = (int32_t)((uintptr_t)w32_gate32 - (uintptr_t)(s + STUB));
        s[0] = 0x68;
        memcpy(s + 1, &index, 4);
        s[5] = 0xe9;
        memcpy(s + 6, &rel, 4);
    }
    /* the tiniest, most frequent functions are 32-bit code of their own (win32.asm) */
    static const char *const fast[][2] = {
        {"kernel32.dll", "GetLastError"}, {"kernel32.dll", "SetLastError"},  {"kernel32.dll", "GetCurrentThreadId"},
        {"kernel32.dll", "TlsGetValue"},  {"kernel32.dll", "TlsSetValue"},   {"kernel32.dll", "EnterCriticalSection"},
        {"kernel32.dll", "LeaveCriticalSection"}, {"msvcrt.dll", "memmove"}, {"msvcrt.dll", "memset"},
        {"msvcrt.dll", "strlen"}, {"msvcrt.dll", "strcmp"}, {"msvcrt.dll", "memcpy"},
        {"kernel32.dll", "TryEnterCriticalSection"}, {"kernel32.dll", "GetTickCount"},
        {"kernel32.dll", "GetTickCount64"}, {"winmm.dll", "timeGetTime"}, {"kernel32.dll", "QueryPerformanceCounter"},
        {"kernel32.dll", "FlsGetValue"}, {"kernel32.dll", "AcquireSRWLockExclusive"},
        {"kernel32.dll", "TryAcquireSRWLockExclusive"}, {"kernel32.dll", "ReleaseSRWLockExclusive"},
        {"kernel32.dll", "AcquireSRWLockShared"}, {"kernel32.dll", "TryAcquireSRWLockShared"},
        {"kernel32.dll", "ReleaseSRWLockShared"}};
    extern uint32_t w32_fast_index[];
    extern const uint32_t w32_fast_code[];
    for (size_t k = 0; k < ARRAY_SIZE(fast); k++) {
        size_t i;
        if (!sig_of(w32_builtin_lookup(fast[k][0], fast[k][1]), &i))
            panic("win32: no call gate entry for %s", fast[k][1]);
        w32_fast_index[k] = (uint32_t)i;
        uint8_t *s = stubs + i * STUB;
        int32_t rel = (int32_t)(w32_fast_code[k] - (uint32_t)(uintptr_t)(s + 5));
        s[0] = 0xe9;
        memcpy(s + 1, &rel, 4);
    }
    for (uint32_t *e = __start_w32vtbl; e < __stop_w32vtbl; e++)
        if (*e)
            *e = (uint32_t)(uintptr_t)w32_guest_addr((const void *)(uintptr_t)*e);
    extern int cxx_frame_handler();
    extern void w32_math_gates(void);
    crt_cxx_frame_gate = (uint32_t)(uintptr_t)w32_guest_addr((const void *)cxx_frame_handler);
    w32_math_gates();
    klog("win32: call gate for %u functions", (unsigned)sig_count);
}

static const struct w32_sig *sig_of(const void *fn, size_t *index)
{
    size_t lo = 0, hi = sig_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (sigs[mid]->fn == fn) {
            *index = mid;
            return sigs[mid];
        }
        if ((const char *)sigs[mid]->fn < (const char *)fn)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NULL;
}

/* which arguments of a built-in are integers: a 64-bit program gives them in full registers or stack slots whose
   upper half is undefined, so they are cut to 32 bits instead of being treated as pointers */
uint32_t w32_int_args(const void *fn)
{
    size_t i;
    if (!sigs)
        w32_gate_init();
    const struct w32_sig *s = sig_of(fn, &i);
    return s ? s->ints : 0;
}

void *w32_guest_addr(const void *fn)
{
    size_t i;
    /* program code, 32-bit stubs and data stay as they are */
    if (!fn || w32_native_code(fn) || (const char *)fn < __text_start || (const char *)fn >= __start_text32 ||
        (stubs && (const uint8_t *)fn >= stubs && (const uint8_t *)fn < stubs + sig_count * STUB))
        return (void *)fn;
    if (!sigs)
        w32_gate_init();
    if (sig_of(fn, &i))
        return stubs + i * STUB;
    klog("win32: %p has no call gate entry", fn);
    return NULL;
}

/* a pointer a program may hold for a built-in function, back to the function (for the kernel's own calls) */
const void *w32_gate_target(uint32_t addr)
{
    uintptr_t a = addr;
    if (stubs && a >= (uintptr_t)stubs && a < (uintptr_t)stubs + sig_count * STUB && !((a - (uintptr_t)stubs) % STUB))
        return sigs[(a - (uintptr_t)stubs) / STUB]->fn;
    return NULL;
}

typedef uint64_t (*simple_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static uint32_t dispatch_simple(const struct w32_sig *s, const uint8_t *g, struct gate_ret *r)
{
    uint64_t a[6] = {0};
    for (int k = 0; k < s->nargs; k++) {
        const uint8_t *p = g + (uint8_t)s->args[k * 3 + 1] * 4u;
        switch ((uint8_t)s->args[k * 3]) {
        case K_ZX32: a[k] = *(const uint32_t *)p; break;
        case K_SX8: a[k] = (uint64_t)(int64_t)(int8_t)p[0]; break;
        case K_ZX8: a[k] = p[0]; break;
        case K_SX16: a[k] = (uint64_t)(int64_t)*(const int16_t *)p; break;
        case K_ZX16: a[k] = *(const uint16_t *)p; break;
        default: a[k] = (uint32_t)(uintptr_t)p; break;
        }
    }
    const void *outer = w32_gate_current;
    w32_gate_current = s->fn;
    uint64_t v = ((simple_fn)s->fn)(a[0], a[1], a[2], a[3], a[4], a[5]);
    w32_gate_current = outer;
    r->rax = v;
    r->rdx = s->ret == R_I64 ? v >> 32 : 0;
    r->kind = 0;
    return s->pop;
}

/* config w32calls Token,Job: every call of a built-in whose name contains one of the words is logged with its first
   arguments and its result (it turns w32trace on) */
static char calls_filter[128];

static bool calls_match(const char *name)
{
    const char *w = calls_filter;
    if (!strcmp(w, "*"))
        return true;
    while (*w) {
        const char *end = strchr(w, ',');
        size_t n = end ? (size_t)(end - w) : strlen(w);
        for (const char *p = name; n && *p; p++)
            if (!strncmp(p, w, n))
                return true;
        w += n + (end ? 1 : 0);
    }
    return false;
}

static void get_calls(char *buf, size_t cap)
{
    str_copy(buf, calls_filter[0] ? calls_filter : "off", cap);
}

static int set_calls(struct shell *sh, const char *value)
{
    UNUSED(sh);
    str_copy(calls_filter, strcmp(value, "off") ? value : "", sizeof(calls_filter));
    if (calls_filter[0])
        w32_trace = true;
    return 0;
}

static const struct setting s_calls = {"w32calls", "<word,word...>|off",
                                       "log every call of a built-in function whose name contains one of the words",
                                       get_calls, set_calls};
SETTING(s_calls);

uint32_t w32_gate_dispatch(uint32_t index, uint32_t args, struct gate_ret *r)
{
    const struct w32_sig *s = sigs[index];
    const uint8_t *g = (const uint8_t *)(uintptr_t)args;
    if (simple && simple[index] && !w32_trace)
        return dispatch_simple(s, g, r);
    uint64_t ints[6] = {0}, sse[8] = {0}, stack[64];
    int ni = 0, nx = 0;
    size_t ns = 0;
    for (int k = 0; k < s->nargs; k++) {
        uint8_t kind = (uint8_t)s->args[k * 3];
        const uint8_t *p = g + (uint8_t)s->args[k * 3 + 1] * 4u;
        uint32_t words = (uint8_t)s->args[k * 3 + 2];
        uint64_t v = 0;
        bool fp = false;
        switch (kind) {
        case K_ZX32: v = *(const uint32_t *)p; break;
        case K_I64: memcpy(&v, p, 8); break;
        case K_F32: v = *(const uint32_t *)p; fp = true; break;
        case K_F64: memcpy(&v, p, 8); fp = true; break;
        case K_SX8: v = (uint64_t)(int64_t)(int8_t)p[0]; break;
        case K_ZX8: v = p[0]; break;
        case K_SX16: v = (uint64_t)(int64_t)*(const int16_t *)p; break;
        case K_ZX16: v = *(const uint16_t *)p; break;
        case K_PIECE: memcpy(&v, p, words * 4u); break;
        case K_PIECE_F64: memcpy(&v, p, 8); fp = true; break;
        case K_VARARGS: v = (uint32_t)(uintptr_t)p; break;
        case K_MEM:
        case K_F80: {
            size_t bytes = kind == K_F80 ? 16 : words * 4u, n = (bytes + 7) / 8;
            if (ns + n > ARRAY_SIZE(stack))
                panic("win32: call gate stack overflow");
            memset(&stack[ns], 0, n * 8);
            memcpy(&stack[ns], p, kind == K_F80 ? 10 : bytes);
            ns += n;
            continue;
        }
        default: panic("win32: bad call gate signature");
        }
        if (fp && nx < 8)
            sse[nx++] = v;
        else if (!fp && ni < 6)
            ints[ni++] = v;
        else if (ns < ARRAY_SIZE(stack))
            stack[ns++] = v;
    }
    memset(r, 0, sizeof(*r));
    r->kind = s->ret == R_F80 ? 2 : 0;
    if (w32_trace) {
        static const char **names;
        if (!names)
            names = kzalloc(sizeof(*names) * (sig_count ? sig_count : 1));
        if (names && index < sig_count) {
            if (!names[index])
                names[index] = w32_builtin_name(s->fn);
            if (names[index])
                w32_trace_api(names[index]);
        }
    }
    const char *logged = NULL;
    if (w32_trace && calls_filter[0] && index < sig_count && (logged = w32_builtin_name(s->fn)) &&
        !calls_match(logged))
        logged = NULL;
    const void *outer = w32_gate_current;
    w32_gate_current = s->fn;
    w32_native_call(s->fn, ints, sse, stack, ns, r);
    w32_gate_current = outer;
    if (logged)
        klog("win32: pid %u %s(%llx, %llx, %llx, %llx) = %llx (error %u)", w32_current_pid(), logged,
             (unsigned long long)ints[0], (unsigned long long)ints[1], (unsigned long long)ints[2],
             (unsigned long long)ints[3], (unsigned long long)r->rax, w32_error());
    switch (s->ret) {
    case R_VOID: r->kind = 0; break;
    case R_I32:
    case R_SRET: r->kind = 0; break;
    case R_I64:
        r->rdx = r->rax >> 32;
        r->kind = 0;
        break;
    case R_F32: r->kind = 3; break;
    case R_F64: r->kind = 1; break;
    case R_F80: r->kind = 2; break;
    case R_PAIR: {
        uint32_t out = *(const uint32_t *)g;
        memcpy((void *)(uintptr_t)out, &r->rax, 8);
        memcpy((void *)(uintptr_t)out + 8, &r->rdx, 8);
        r->rax = out;
        r->kind = 0;
        break;
    }
    }
    return s->pop;
}

bool w32_guest_code(const void *fn)
{
    return ((uintptr_t)fn >= VMM_USER_START && (uintptr_t)fn < VMM_USER_END) || w32_native_code(fn);
}

const void *w32_native_fn(const void *fn)
{
    const void *target = w32_gate_target((uint32_t)(uintptr_t)fn);
    return target ? target : fn;
}

/* a 64-bit program's code handed to a built-in that has no 64-bit translation for it: never run it in compatibility mode;
   a pointer the built-in kept as the low alias of high memory (a callback's context) goes back as the program's own */
static bool call_code64(const void *fn, int n, const uint32_t *w, uint64_t *r)
{
    if (!w32->win64 || !w64_is_code64((uintptr_t)fn))
        return false;
    uint64_t a[32];
    for (int i = 0; i < n && i < 32; i++)
        a[i] = w64_high_back(w[i]);
    *r = w64_call((uintptr_t)fn, n, a);
    return true;
}

uint64_t w32_call_guest(const void *fn, int argc, const uint64_t *args, const uint8_t *sizes)
{
    uint32_t words[32];
    int n = 0;
    for (int i = 0; i < argc && n < 31; i++) {
        words[n++] = (uint32_t)args[i];
        if (sizes[i] == 8)
            words[n++] = (uint32_t)(args[i] >> 32);
    }
    uint64_t r;
    if (w64_thunk_call(fn, words, n, &r) || call_code64(fn, n, words, &r))
        return r;
    if (!w32->jump.active)
        return arch_w32_call((void *)fn, n, words, w32->stack + w32->stack_size - 16, &w32->jump);
    return arch_w32_enter((uint32_t)(uintptr_t)fn, n, words, 0, 0, 0);
}

/* a built-in function called with its arguments laid out as a 32-bit program pushes them (64-bit programs' calls) */
uint64_t w64_call32(void *fn, const uint32_t *args, int count)
{
    UNUSED(count);
    size_t index;
    if (!sigs)
        w32_gate_init();
    const struct w32_sig *s = sig_of(fn, &index);
    if (!s) { /* a built-in the gate does not know: the program stops, the system goes on */
        klog("win64: %p has no call gate entry, the program stops", fn);
        w32_exit(0xc0000139u); /* STATUS_ENTRYPOINT_NOT_FOUND */
    }
    struct gate_ret r;
    w32_gate_dispatch((uint32_t)index, (uint32_t)(uintptr_t)args, &r);
    return s->ret == R_I64 ? r.rax : (uint32_t)r.rax;
}

/* calls from the kernel into a program's (or a stub's) code with 32-bit arguments */
uint32_t w32_call(void *fn, int argc, const uint32_t *args)
{
    uint64_t r;
    if (w64_thunk_call(fn, args, argc, &r) || call_code64(fn, argc, args, &r))
        return (uint32_t)r;
    if (!w32->jump.active)
        return arch_w32_call(fn, argc, args, w32->stack + w32->stack_size - (w32->win64 ? 4096 : 16), &w32->jump);
    return (uint32_t)arch_w32_enter((uint32_t)(uintptr_t)fn, argc, args, 0, 0, 0);
}

uint32_t arch_call_funclet(void *fn, uint32_t ebp)
{
    return (uint32_t)arch_w32_enter((uint32_t)(uintptr_t)fn, 0, NULL, 0, ebp, 0);
}

void arch_thiscall(void *fn, void *self, int argc, uint32_t a, uint32_t b)
{
    uint32_t args[2] = {a, b};
    arch_w32_enter((uint32_t)(uintptr_t)fn, argc, args, 0, 0, (uint32_t)(uintptr_t)self);
}

#endif
