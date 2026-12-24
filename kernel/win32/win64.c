#include <synth/fmt.h>
#include <synth/log.h>
#include <synth/heap.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "crt/crt.h"
#include "win64.h"

SYNTH_TABLE_DECLARE(synth_win64, struct w64_module);

#define MAX_ARGS 16
#define ONEXIT_MAX 128
#define SIGNALS 32
#define TEB64_SIZE 8192
#define TEB64_TEB32 0x1f00 /* past what Windows keeps there: the 32-bit TEB, for the fast functions (w64.asm) */
#define TLS_SLOTS 64
#define FILES 64

extern void *w64_dispatch_fn;
extern char w64_gate[], w64_setjmp[], w64_longjmp[], w64_memcpy[], w64_memmove[], w64_memset[], w64_strlen[];
uint64_t w64_strtod(uint64_t *a, const uint64_t *f, void *target, bool wide, bool single);
uint64_t w64_atof(void *target, uint64_t s);

struct w64_stub {
    uint8_t code[16];
    w64_handler fn;
    void *target;
    uint32_t flags, ints;
    const char *module;
    const char *name;
    struct w64_stub *next;
};

struct lconv64 {
    uint64_t text[10];
    char values[8];
    uint64_t wide[8];
};

struct file64 {
    uint8_t file[48];
    uint8_t lock[40];
    uint32_t real;
    uint32_t used;
};

struct w64_state {
    struct w64_stub *stubs;
    uint8_t iob[3][48];
    struct file64 files[FILES];
    uint64_t argv, wargv, environ, wenviron, initenv, winitenv, acmdln, wcmdln, pgmptr, wpgmptr, pctype, pwctype;
    uint64_t tzname[2];
    uint64_t onexit[ONEXIT_MAX];
    int onexit_count;
    uint64_t signals[SIGNALS];
    uint64_t filter;
    struct lconv64 lconv;
    struct tls64_module {
        uint64_t start, end, callbacks, base;
        uint32_t zero;
    } tls[TLS_SLOTS];
    int tls_count;
    uint64_t image_base;
};

struct thread_start {
    uint64_t fn;
    uint64_t param;
    bool void_result;
};

#define S ((struct w64_state *)w32->w64)
#define P(v) w64_ptr(v)
#define U(v) ((uint32_t)(uintptr_t)(v))

static uint32_t rd32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint64_t rd64(const void *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

/* a pointer field of a 64-bit structure, as the 32-bit code reaches it */
static uint32_t rdp(const void *p)
{
    return U(P(rd64(p)));
}

static void put16(void *p, uint16_t v)
{
    memcpy(p, &v, 2);
}

static void put32(void *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void put64(void *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

static void out64(uint64_t addr, uint64_t v)
{
    if (addr)
        put64(P(addr), v);
}

static uint32_t narrow(uint64_t v)
{
    uintptr_t base = (uintptr_t)S->iob;
    if (v >= base && v < base + sizeof(S->iob))
        return U(&crt_iob[(v - base) / 48]);
    base = (uintptr_t)S->files;
    if (v >= base && v < base + sizeof(S->files))
        return S->files[(v - base) / sizeof(struct file64)].real;
    return U(P(v));
}

static uint64_t wrap_file(uint32_t real)
{
    if (!real)
        return 0;
    for (int i = 0; i < 3; i++)
        if (real == U(&crt_iob[i]))
            return U(S->iob[i]);
    struct file64 *free_slot = NULL;
    for (int i = 0; i < FILES; i++) {
        if (S->files[i].used && S->files[i].real == real)
            return U(&S->files[i]);
        if (!S->files[i].used && !free_slot)
            free_slot = &S->files[i];
    }
    if (!free_slot)
        return real;
    const CRT_FILE *f = w64_ptr(real);
    memset(free_slot, 0, sizeof(*free_slot));
    put32(free_slot->file + 0x18, (uint32_t)f->flag);
    put32(free_slot->file + 0x1c, (uint32_t)f->file);
    free_slot->real = real;
    free_slot->used = 1;
    return U(free_slot);
}

static void release_file(uint64_t v)
{
    uintptr_t base = (uintptr_t)S->files;
    if (v >= base && v < base + sizeof(S->files))
        S->files[(v - base) / sizeof(struct file64)].used = 0;
}

#define OUT_UNSET 0xfeedf00du

/* every 64-bit caller pops its own arguments, so a function this system lacks just fails, the way a stub does */
static uint64_t missing(struct w64_stub *s)
{
    if (!(s->flags & W64F_LOGGED)) {
        s->flags |= W64F_LOGGED;
        klog("win64: %s!%s is missing, the call fails", s->module, s->name);
    }
    uint32_t r = w32_missing_result(s->module, s->name);
    return r & 0x80000000u ? w64_sx(r) : r;
}

static uint64_t dispatch(struct w64_stub *s, uint64_t *a, const uint64_t *f)
{
    if (w32->current)
        w32->current->recent[w32->current->recent_pos++ % 8] = s->name;
    if (s->fn)
        return s->fn(a, f, s->target);
    if (!s->target)
        return missing(s);
    if (s->flags & W64F_MATH)
        return w64_math(s->target, (int)(s->flags >> 8 & 0xff), a, f);
    uint32_t args[MAX_ARGS];
    int count = MAX_ARGS;
    for (int i = 0; i < MAX_ARGS; i++)
        args[i] = s->ints >> i & 1 ? (uint32_t)a[i] : narrow(a[i]);
    if (s->flags & W64F_SPLIT0) {
        args[0] = (uint32_t)a[0];
        args[1] = (uint32_t)(a[0] >> 32);
        for (int i = 1; i < MAX_ARGS - 1; i++)
            args[i + 1] = narrow(a[i]);
    }
    if (s->flags & W64F_VA) {
        int fmt = (int)(s->flags >> 8 & 0xff);
        args[fmt + 1] = U(&a[fmt + 1]);
        count = fmt + 2;
    }
    uint32_t outs = s->flags >> W64_OUT_SHIFT, slot[12];
    for (int i = 0; outs && i < 12; i++)
        if ((outs >> i & 1) && a[i]) {
            slot[i] = s->flags & W64F_INOUT ? rd32(P(a[i])) : OUT_UNSET;
            args[i] = U(&slot[i]);
        }
    int saved = crt_slots64;
    if (s->flags & (W64F_VA | W64F_FMT))
        crt_slots64 = 1;
    uint64_t r = w64_call32(s->target, args, count);
    crt_slots64 = saved;
    for (int i = 0; outs && i < 12; i++)
        if ((outs >> i & 1) && a[i] && slot[i] != (s->flags & W64F_INOUT ? rd32(P(a[i])) : OUT_UNSET))
            put64(P(a[i]), w64_high_back(slot[i]));
    if (s->flags & W64F_FILE)
        return wrap_file((uint32_t)r);
    /* bit 31 of ints: the built-in returns a number, not a pointer that may stand for high memory */
    if (s->flags & W64F_RET64)
        return r;
    return s->ints >> 31 ? w64_ret((uint32_t)r) : w64_high_back(w64_ret((uint32_t)r));
}

static const struct w64_export *find_export(const char *module, const char *name)
{
    SYNTH_TABLE_FOREACH(synth_win64, struct w64_module, m) {
        if (strcmp(m->name, module) != 0)
            continue;
        for (size_t i = 0; i < m->count; i++)
            if (strcmp(m->exports[i].name, name) == 0)
                return &m->exports[i];
    }
    return strcmp(module, "*") ? find_export("*", name) : NULL;
}

/* for the compatibility report: whether a 64-bit program finds the function, and the DLL at all */
bool w64_provides(const char *module, const char *symbol)
{
    const struct w64_export *e = find_export(module, symbol);
    if (e && (e->fn || (e->flags & (W64F_NATIVE | W64F_DATA | W64F_INTDATA))))
        return true;
    return w32_builtin_lookup(module, e && e->target ? e->target : symbol) != NULL;
}

bool w64_module_known(const char *module)
{
    SYNTH_TABLE_FOREACH(synth_win64, struct w64_module, m)
    if (!strcmp(m->name, module))
        return true;
    return false;
}

static uint32_t int_args(const void *fn)
{
#ifdef __x86_64__
    return w32_int_args(fn);
#else
    (void)fn;
    return 0;
#endif
}

#ifdef __x86_64__
/* The ones that have code of their own running wherever the thread runs (w64.asm): their stubs go there, not to the
   gate, which that code falls back to. */
static uint32_t fast_code(const void *target)
{
    extern char w64_fast_get_last_error[], w64_fast_set_last_error[], w64_fast_thread_id[], w64_fast_tls_get[],
        w64_fast_tls_set[], w64_fast_enter_cs[], w64_fast_try_enter_cs[], w64_fast_leave_cs[], w64_fast_tick_count[],
        w64_fast_performance_counter[], w64_fast_fls_get[], w64_fast_srw_acquire[], w64_fast_srw_try[],
        w64_fast_srw_release[], w64_fast_srw_acquire_shared[], w64_fast_srw_try_shared[],
        w64_fast_srw_release_shared[];
    static const struct {
        const char *dll, *name, *code;
    } fast[] = {
        {"kernel32.dll", "GetLastError", w64_fast_get_last_error},
        {"kernel32.dll", "SetLastError", w64_fast_set_last_error},
        {"kernel32.dll", "GetCurrentThreadId", w64_fast_thread_id},
        {"kernel32.dll", "TlsGetValue", w64_fast_tls_get},
        {"kernel32.dll", "TlsSetValue", w64_fast_tls_set},
        {"kernel32.dll", "FlsGetValue", w64_fast_fls_get},
        {"kernel32.dll", "EnterCriticalSection", w64_fast_enter_cs},
        {"kernel32.dll", "TryEnterCriticalSection", w64_fast_try_enter_cs},
        {"kernel32.dll", "LeaveCriticalSection", w64_fast_leave_cs},
        {"kernel32.dll", "GetTickCount", w64_fast_tick_count},
        {"kernel32.dll", "GetTickCount64", w64_fast_tick_count},
        {"winmm.dll", "timeGetTime", w64_fast_tick_count},
        {"kernel32.dll", "QueryPerformanceCounter", w64_fast_performance_counter},
        {"kernel32.dll", "AcquireSRWLockExclusive", w64_fast_srw_acquire},
        {"kernel32.dll", "TryAcquireSRWLockExclusive", w64_fast_srw_try},
        {"kernel32.dll", "ReleaseSRWLockExclusive", w64_fast_srw_release},
        {"kernel32.dll", "AcquireSRWLockShared", w64_fast_srw_acquire_shared},
        {"kernel32.dll", "TryAcquireSRWLockShared", w64_fast_srw_try_shared},
        {"kernel32.dll", "ReleaseSRWLockShared", w64_fast_srw_release_shared}};
    for (size_t i = 0; target && i < ARRAY_SIZE(fast); i++)
        if (w32_builtin_lookup(fast[i].dll, fast[i].name) == target)
            return U(fast[i].code);
    return 0;
}
#endif

static struct w64_stub *new_stub(const char *module, const char *name, const struct w64_export *e, void *target)
{
    struct w64_stub *s = heap_alloc_aligned(&w32->heap, sizeof(*s), 16);
    if (!s)
        return NULL;
    memset(s, 0, sizeof(*s));
    uint32_t self = U(s), gate = U(w64_gate);
#ifdef __x86_64__
    if ((!e || (!e->fn && e->flags == W64F_RET64)) && fast_code(target))
        gate = fast_code(target);
#endif
    s->code[0] = 0x41;
    s->code[1] = 0xbb;
    memcpy(s->code + 2, &self, 4);
    s->code[6] = 0xb8;
    memcpy(s->code + 7, &gate, 4);
    s->code[11] = 0xff;
    s->code[12] = 0xe0;
    s->fn = e ? e->fn : NULL;
    s->flags = e ? e->flags : 0;
    s->target = target;
    s->ints = target && !(s->flags & (W64F_SPLIT0 | W64F_MATH)) ? int_args(target) : 0;
    s->module = w32_strdup(module);
    s->name = w32_strdup(name);
    s->next = S->stubs;
    S->stubs = s;
    return s;
}

void *w64_lookup(const char *module, const char *symbol, uint32_t ordinal, bool create_missing)
{
    if (!w32 || !w32->w64)
        return NULL;
    char tmp[16];
    if (!symbol)
        symbol = w32_builtin_ordinal_name(module, ordinal);
    if (!symbol) {
        ksnprintf(tmp, sizeof(tmp), "#%u", ordinal);
        symbol = tmp;
    }
    for (struct w64_stub *s = S->stubs; s; s = s->next)
        if (strcmp(s->name, symbol) == 0 && strcmp(s->module, module) == 0)
            return s;
    const struct w64_export *e = find_export(module, symbol);
    void *target = w32_builtin_lookup(module, e && e->target ? e->target : symbol);
    if (e && (e->flags & W64F_NATIVE))
        return (void *)e->data;
    if (e && (e->flags & W64F_DATA))
        return ((void *(*)(void))e->data)();
    if (e && (e->flags & W64F_INTDATA))
        return target;
    if (!target && !(e && e->fn) && !create_missing)
        return NULL;
    return new_stub(module, symbol, e, target);
}

/* the address of a built-in export that is data, not a function; 0 for functions */
uint32_t w64_export_data(const char *module, const char *symbol)
{
    const struct w64_export *e = find_export(module, symbol);
    if (!e || !(e->flags & (W64F_DATA | W64F_INTDATA)))
        return 0;
    return U(w64_lookup(module, symbol, 0, false));
}

void *w64_target_stub(w64_handler fn, void *target)
{
    for (struct w64_stub *s = S->stubs; s; s = s->next)
        if (s->fn == fn && s->target == target)
            return s;
    struct w64_export e = {"callback", fn, 0, NULL, NULL};
    return new_stub("user32.dll", "callback", &e, target);
}

bool w64_stub_info(uint64_t addr, w64_handler fn, void **target)
{
    for (struct w64_stub *s = S->stubs; s; s = s->next) {
        if (U(s) != addr)
            continue;
        if (s->fn != fn)
            return false;
        *target = s->target;
        return true;
    }
    return false;
}

bool w64_is_code64(uint64_t addr)
{
    if (addr >> 32)
        return true;
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (img->pe64 && !img->builtin && addr >= img->base && addr < (uint64_t)img->base + img->size)
            return true;
    for (struct w64_stub *s = w32->w64 ? S->stubs : NULL; s; s = s->next)
        if (U(s) == addr)
            return true;
    return false;
}

void *w64_kernel_stub(w64_handler fn, const char *name)
{
    struct w64_stub *s = kmalloc(sizeof(*s) + 16);
    if (!s)
        return NULL;
    s = (struct w64_stub *)ALIGN_UP((uintptr_t)s, 16u);
    memset(s, 0, sizeof(*s));
    uint32_t self = U(s), gate = U(w64_gate);
    s->code[0] = 0x41;
    s->code[1] = 0xbb;
    memcpy(s->code + 2, &self, 4);
    s->code[6] = 0xb8;
    memcpy(s->code + 7, &gate, 4);
    s->code[11] = 0xff;
    s->code[12] = 0xe0;
    s->fn = fn;
    s->module = "kernel32.dll";
    s->name = name;
    return s;
}

void *w64_stub(const char *module, const char *symbol, uint32_t ordinal)
{
    return w64_lookup(module, symbol, ordinal, true);
}

struct call_request {
    uint64_t fn;
    int argc;
    const uint64_t *args;
    uint64_t result;
};

static uint32_t WINAPI call_on_program_stack(struct call_request *r)
{
    r->result = arch_w64_call((uint32_t)r->fn, r->argc, r->args);
    return (uint32_t)r->result;
}

uint64_t w64_call(uint64_t fn, int argc, const uint64_t *args)
{
    if (w32->jump.active)
        return arch_w64_call((uint32_t)fn, argc, args);
    struct call_request r = {fn, argc, args, 0};
    uint32_t arg = U(&r);
#ifdef __x86_64__
    arch_native_call((uint32_t(*)(uint32_t))call_on_program_stack, arg, w32->stack + w32->stack_size - 4096, &w32->jump);
#else
    w32_call((void *)call_on_program_stack, 1, &arg);
#endif
    return r.result;
}

uint32_t w64_run_main(uint32_t entry)
{
    return (uint32_t)w64_call(entry, 0, NULL);
}

static uint64_t ptr_array(void *const *v, int n)
{
    if (n < 0)
        for (n = 0; v && v[n]; n++)
            ;
    uint64_t *arr = w32_zalloc(sizeof(uint64_t) * (size_t)(n + 1));
    if (!arr)
        return 0;
    for (int i = 0; i < n; i++)
        arr[i] = U(v[i]);
    return U(arr);
}

static void refresh_environ(void)
{
    S->environ = S->initenv = ptr_array((void *const *)w32->environ, -1);
    S->wenviron = S->winitenv = ptr_array((void *const *)w32->wenviron, -1);
}

static void put_ustr(uint8_t *at, const WCHAR *s)
{
    uint16_t len = (uint16_t)(w32_wcslen(s) * 2);
    put16(at, len);
    put16(at + 2, (uint16_t)(len + 2));
    put64(at + 8, U(s));
}

/* Implicit TLS: every module with a TLS directory gets an index, and each thread a copy of its template in the
   ThreadLocalStoragePointer array (TEB+0x58), DLLs loaded later included, as since Windows Vista. */
static uint64_t *tls_slots(uint8_t *teb)
{
    uint64_t slots = rd64(teb + 0x58);
    if (slots)
        return P(slots);
    uint64_t *fresh = w32_zalloc(sizeof(uint64_t) * TLS_SLOTS);
    if (fresh)
        put64(teb + 0x58, U(fresh));
    return fresh;
}

static void tls_fill(uint8_t *teb, int index)
{
    const struct tls64_module *m = &S->tls[index];
    uint32_t size = (uint32_t)(m->end - m->start);
    uint64_t *slots = tls_slots(teb);
    uint8_t *block = w32_zalloc(size + m->zero + 16);
    if (!slots || !block)
        return;
    if (size)
        memcpy(block, P(m->start), size);
    slots[index] = U(block);
}

static void tls_block(uint8_t *teb)
{
    for (int i = 0; i < S->tls_count; i++)
        tls_fill(teb, i);
}

static int tls_add(struct w32_image *img)
{
    const uint8_t *mem = (const uint8_t *)img->base;
    uint32_t opt = rd32(mem + 0x3c) + 24;
    uint32_t rva = rd32(mem + opt + 112 + 9 * 8);
    if (!rva || S->tls_count >= TLS_SLOTS)
        return -1;
    const uint8_t *dir = mem + rva;
    int index = S->tls_count++;
    S->tls[index] = (struct tls64_module){rd64(dir), rd64(dir + 8), rd64(dir + 24), img->base, rd32(dir + 32)};
    if (rd64(dir + 16))
        put32(P(rd64(dir + 16)), (uint32_t)index);
    return index;
}

static void tls_run(const struct tls64_module *m, uint32_t reason)
{
    for (const uint64_t *cb = m->callbacks ? P(m->callbacks) : NULL; cb && *cb && !w32->exiting; cb++) {
        uint64_t args[3] = {m->base, reason, 0};
        w64_call(*cb, 3, args);
    }
}

void w64_tls_register(struct w32_image *img)
{
    if (!w32->w64)
        return;
    int index = tls_add(img);
    if (index < 0)
        return;
    struct w32_thread *t = w32->threads;
    do {
        if (t && t->teb64)
            tls_fill(t->teb64, index);
    } while (t && (t = t->next) != w32->threads);
}

void w64_tls_attach(uint32_t base)
{
    for (int i = 0; w32->w64 && i < S->tls_count; i++)
        if (S->tls[i].base == base)
            tls_run(&S->tls[i], 1);
}

uint8_t *w64_make_teb(uint32_t stack, uint32_t size, uint32_t tid, uint32_t teb32)
{
    uint8_t *teb = heap_alloc_aligned(&w32->heap, TEB64_SIZE, 4096);
    if (!teb)
        return NULL;
    memset(teb, 0, TEB64_SIZE);
    put64(teb + 0x08, stack + size);
    put64(teb + 0x10, stack);
    put64(teb + 0x30, U(teb));
    put64(teb + 0x40, 0x100);
    put64(teb + 0x48, tid);
    put64(teb + 0x60, U(w32->peb64));
    put64(teb + TEB64_TEB32, teb32);
    tls_block(teb);
    return teb;
}

static bool build_peb64(void)
{
    uint8_t *peb = heap_alloc_aligned(&w32->heap, 4096, 4096);
    uint8_t *params = w32_zalloc(0x400);
    uint8_t *ldr = w32_zalloc(0x60);
    if (!peb || !params || !ldr)
        return false;
    memset(peb, 0, 4096);
    put32(ldr, 0x58);
    ldr[4] = 1;
    for (uint32_t off = 0x10; off <= 0x30; off += 0x10) {
        put64(ldr + off, U(ldr + off));
        put64(ldr + off + 8, U(ldr + off));
    }
    put64(peb + 0x18, U(ldr));
    put64(peb + 0x20, U(params));
    put64(peb + 0x30, U(&w32->heap));
    /* the loader lock, free: programs compare its owner with their thread to see whether they run inside DllMain */
    uint8_t *lock = w32_zalloc(40);
    if (!lock)
        return false;
    put32(lock + 8, 0xffffffffu);
    put64(peb + 0x110, U(lock));
    put32(peb + 0xb8, w32_cpus());
    put32(peb + 0x118, 10);
    put16(peb + 0x120, 19045);
    put32(peb + 0x124, 2);
    put32(params, 0x400);
    put32(params + 4, 0x400);
    put32(params + 8, 1);
    for (int i = 0; i < 3; i++)
        put64(params + 0x20 + i * 8, U(w32_program_std_handle(i)));
    put_ustr(params + 0x60, w32->wargv[0]);
    put_ustr(params + 0x70, w32->cmdline_w);
    put64(params + 0x80, U(w32->env_block_w));
    w32->peb64 = peb;
    return true;
}

bool w64_setup(void)
{
    w64_dispatch_fn = (void *)dispatch;
    vmm_set_high_hook(w64_high_fault);
    w64_seh_setup();
    crt_slots64 = 0;
    struct w64_state *st = w32_zalloc(sizeof(*st));
    if (!st)
        return false;
    w32->w64 = st;
    for (int i = 0; i < 3; i++) {
        put32(st->iob[i] + 0x18, i == 0 ? 1 : 2);
        put32(st->iob[i] + 0x1c, (uint32_t)i);
    }
    st->argv = ptr_array((void *const *)w32->argv, w32->argc);
    st->wargv = ptr_array((void *const *)w32->wargv, w32->argc);
    refresh_environ();
    st->acmdln = U(w32->cmdline);
    st->wcmdln = U(w32->cmdline_w);
    st->pgmptr = U(w32->argv[0]);
    st->wpgmptr = U(w32->wargv[0]);
    static const char dot[] = ".", empty[] = "";
    st->lconv.text[0] = U(dot);
    for (int i = 1; i < 10; i++)
        st->lconv.text[i] = U(empty);
    memset(st->lconv.values, 127, sizeof(st->lconv.values));
    if (!build_peb64())
        return false;
    w32->teb64 = w64_make_teb(U(w32->stack), w32->stack_size, w32_thread_id(), U(w32->teb));
    if (!w32->teb64)
        return false;
    w32->threads->teb64 = w32->teb64;
    arch_w64_set_teb(U(w32->teb64));
    return true;
}

void w64_set_image(uint32_t base)
{
    S->image_base = base;
    put64(w32->peb64 + 0x10, base);
}

void w64_setup_tls(struct w32_image *img)
{
    w64_tls_register(img);
    w64_tls_attach(img->base);
}

/* thread attach (2) and detach (3) go to every module */
void w64_tls_callbacks(uint32_t reason)
{
    for (int i = 0; w32->w64 && i < S->tls_count && !w32->exiting; i++)
        tls_run(&S->tls[i], reason);
}

void w64_cleanup(void)
{
    crt_slots64 = 0;
    w64_audio_cleanup();
    w64_mem_cleanup();
}

static uint64_t h_zero(uint64_t *a, const uint64_t *f, void *t)
{
    return 0;
}

static uint64_t h_one(uint64_t *a, const uint64_t *f, void *t)
{
    return 1;
}

/* I/O completion ports with whole 64-bit keys and OVERLAPPED addresses; OVERLAPPED_ENTRY is 32 bytes here. */
#define H64(v) ((HANDLE)(uintptr_t)(uint32_t)(v))

static uint64_t h_iocp_create(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_ret((uint32_t)(uintptr_t)w32_iocp_create(H64(a[0]), H64(a[1]), a[2]));
}

static uint64_t h_iocp_post(uint64_t *a, const uint64_t *f, void *t)
{
    return w32_iocp_post(H64(a[0]), (DWORD)a[1], a[2], a[3]);
}

static uint64_t h_iocp_get(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t c[3];
    uint64_t *ov = a[3] ? w64_ptr(a[3]) : NULL;
    if (ov)
        *ov = 0;
    if (w32_iocp_take(H64(a[0]), (DWORD)a[4], c, 1) < 1)
        return 0;
    if (a[1])
        *(uint32_t *)w64_ptr(a[1]) = (uint32_t)c[2];
    if (a[2])
        *(uint64_t *)w64_ptr(a[2]) = c[0];
    if (ov)
        *ov = w64_high_back(c[1]);
    return 1;
}

static uint64_t h_iocp_get_ex(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t c[3 * 16];
    uint32_t *removed = a[3] ? w64_ptr(a[3]) : NULL;
    if (removed)
        *removed = 0;
    int n = w32_iocp_take(H64(a[0]), (DWORD)a[4], c, (ULONG)MIN(a[2], 16u));
    if (n < 0)
        return 0;
    uint64_t *e = w64_ptr(a[1]);
    for (int i = 0; i < n; i++) {
        e[i * 4] = c[i * 3];
        e[i * 4 + 1] = w64_high_back(c[i * 3 + 1]);
        e[i * 4 + 2] = 0;
        e[i * 4 + 3] = c[i * 3 + 2];
    }
    if (removed)
        *removed = (uint32_t)n;
    return 1;
}

static uint64_t h_logical_processors(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *out = P(a[0]);
    uint32_t *len = P(a[1]), n = 6 * 4 * (4 * w32_cpus() + 3), *tmp = w32_alloc(n);
    if (!tmp || !len || !T32(t, U(tmp), U(&n))) {
        w32_free(tmp);
        return T32(t, 0, U(len));
    }
    uint32_t count = n / 24, need = count * 32;
    if (!out || *len < need) {
        w32_free(tmp);
        *len = need;
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *o = out + i * 32;
        memset(o, 0, 32);
        put64(o, tmp[i * 6]);
        put32(o + 8, tmp[i * 6 + 1]);
        memcpy(o + 16, tmp + i * 6 + 2, 16);
    }
    w32_free(tmp);
    *len = need;
    return 1;
}

static uint64_t h_get_system_info(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *o = P(a[0]);
    memset(o, 0, 48);
    put16(o, 9);
    put32(o + 4, 4096);
    put64(o + 8, 0x10000);
    put64(o + 16, 0x7ffffffeffffull);
    put64(o + 24, w32_cpu_mask());
    put32(o + 32, w32_cpus());
    put32(o + 36, 8664);
    put32(o + 40, 0x10000);
    put16(o + 44, 6);
    return 0;
}

static void startup_to64(const uint8_t *s, uint8_t *o)
{
    memset(o, 0, 104);
    put32(o, 104);
    for (int i = 0; i < 3; i++)
        put64(o + 8 + i * 8, rd32(s + 4 + i * 4));
    memcpy(o + 32, s + 16, 32);
    memcpy(o + 64, s + 48, 4);
    put64(o + 72, rd32(s + 52));
    for (int i = 0; i < 3; i++)
        put64(o + 80 + i * 8, w64_sx(rd32(s + 56 + i * 4)));
}

/* STARTUPINFOEX (cb 112) adds the attribute list after the 104-byte STARTUPINFO: it goes to the 32-bit slot 17 */
static void startup_to32(const uint8_t *o, uint8_t *s)
{
    memset(s, 0, 72);
    if (rd32(o) >= 112)
        put32(s + 68, U(P(rd64(o + 104))));
    put32(s, 68);
    for (int i = 0; i < 3; i++)
        put32(s + 4 + i * 4, rdp(o + 8 + i * 8));
    memcpy(s + 16, o + 32, 32);
    memcpy(s + 48, o + 64, 4);
    put32(s + 52, rdp(o + 72));
    for (int i = 0; i < 3; i++)
        put32(s + 56 + i * 4, rdp(o + 80 + i * 8));
}

static uint64_t h_get_startup_info(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t s[68];
    T32(t, U(s));
    startup_to64(s, P(a[0]));
    return 0;
}

static uint64_t create_process(const uint64_t *a, void *t, int token)
{
    uint8_t si[72], pi[16] = {0};
    const uint64_t *b = a + token;
    if (b[8])
        startup_to32(P(b[8]), si);
    uint32_t r;
    if (token)
        r = (uint32_t)T32(t, narrow(a[0]), narrow(b[0]), narrow(b[1]), narrow(b[2]), narrow(b[3]), (uint32_t)b[4],
                          (uint32_t)b[5], narrow(b[6]), narrow(b[7]), b[8] ? U(si) : 0, U(pi));
    else
        r = (uint32_t)T32(t, narrow(b[0]), narrow(b[1]), narrow(b[2]), narrow(b[3]), (uint32_t)b[4], (uint32_t)b[5],
                          narrow(b[6]), narrow(b[7]), b[8] ? U(si) : 0, U(pi));
    if (r && b[9]) {
        uint8_t *o = P(b[9]);
        put64(o, rd32(pi));
        put64(o + 8, rd32(pi + 4));
        put32(o + 16, rd32(pi + 8));
        put32(o + 20, rd32(pi + 12));
    }
    return r;
}

static uint64_t h_create_process(uint64_t *a, const uint64_t *f, void *t)
{
    return create_process(a, t, 0);
}

static uint64_t h_create_process_user(uint64_t *a, const uint64_t *f, void *t)
{
    return create_process(a, t, 1);
}

uint64_t w64_get_proc(uint64_t *a)
{
    const char *name = a[1] >> 16 ? P(a[1]) : NULL;
    uint32_t ordinal = a[1] >> 16 ? 0 : (uint32_t)a[1];
    for (struct w32_image *img = w32->images; img; img = img->next) {
        if (img->base != (uint32_t)a[0])
            continue;
        void *fn = img->builtin ? w64_lookup(img->name, name, ordinal, false) : w32_get_proc(img, name, ordinal);
        if (!fn) {
            if (img->builtin && name)
                klog("win32: GetProcAddress(%s, %s) not found", img->name, name);
            w32_set_error(ERROR_PROC_NOT_FOUND);
        }
        return U(fn);
    }
    w32_set_error(ERROR_MOD_NOT_FOUND);
    return 0;
}

static uint64_t h_get_proc_address(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return w64_get_proc(a);
}

static uint64_t h_module_handle_ex(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t h = 0;
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), narrow(a[1]), U(&h));
    out64(a[2], h);
    return r;
}

static DWORD WINAPI thread_main(void *p)
{
    struct thread_start *s = p;
    w64_tls_callbacks(2);
    uint64_t arg = s->param;
    uint64_t r = arch_w64_call((uint32_t)s->fn, 1, &arg);
    return s->void_result ? 0 : (DWORD)r;
}

static uint64_t start_thread(uint64_t stack, uint64_t fn, uint64_t param, uint64_t flags, uint64_t id_out,
                             bool void_result)
{
    struct thread_start *s = w32_alloc(sizeof(*s));
    if (!s)
        return 0;
    s->fn = fn;
    s->param = param;
    s->void_result = void_result;
    DWORD id = 0;
    HANDLE h = w32_create_thread((SIZE_T)stack, (void *)thread_main, s, (DWORD)flags, &id);
    if (id_out)
        put32(P(id_out), id);
    return U(h);
}

static uint64_t h_create_thread(uint64_t *a, const uint64_t *f, void *t)
{
    return start_thread(a[1], a[2], a[3], a[4], a[5], false);
}

static uint64_t h_beginthreadex(uint64_t *a, const uint64_t *f, void *t)
{
    return start_thread(a[1], a[2], a[3], a[4], a[5], false);
}

static uint64_t h_beginthread(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t h = start_thread(a[1], a[0], a[2], 0, 0, true);
    return h ? h : (uint64_t)-1;
}

static uint64_t h_set_filter(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t old = S->filter;
    S->filter = a[0];
    return old;
}

static uint64_t h_wait_multiple(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t n = (uint32_t)MIN(a[0], 64u), handles[64];
    const uint64_t *src = P(a[1]);
    for (uint32_t i = 0; i < n; i++)
        handles[i] = (uint32_t)src[i];
    return w64_sx((uint32_t)T32(t, n, U(handles), (uint32_t)a[2], (uint32_t)a[3], (uint32_t)a[4]));
}

static uint64_t h_duplicate_handle(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t h = 0;
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), narrow(a[1]), narrow(a[2]), a[3] ? U(&h) : 0,
                               (uint32_t)a[4], (uint32_t)a[5], (uint32_t)a[6]);
    out64(a[3], h);
    return r;
}

static uint64_t h_format_message(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t flags = (uint32_t)a[0] & ~0x2000u, buf = 0;
    bool alloc = flags & 0x100;
    uint32_t r = (uint32_t)T32(t, flags | 0x200, narrow(a[1]), narrow(a[2]), narrow(a[3]),
                               alloc ? U(&buf) : narrow(a[4]), (uint32_t)a[5], 0);
    if (alloc)
        out64(a[4], buf);
    return r;
}

static uint64_t h_full_path(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t part = 0;
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), narrow(a[1]), narrow(a[2]), a[3] ? U(&part) : 0);
    out64(a[3], w64_high_back(part));
    return r;
}

static uint64_t h_init_once(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t *once = P(a[0]);
    if (*once == 0) {
        *once = 1;
        uint64_t args[3] = {a[0], a[2], a[3]};
        uint32_t ok = (uint32_t)w64_call(a[1], 3, args);
        *once = ok ? 2 : 0;
        return ok != 0;
    }
    return 1;
}

static uint64_t h_fls_alloc(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_sx((uint32_t)T32(t, 0));
}

static uint64_t h_set_file_pointer_ex(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, narrow(a[0]), (uint32_t)a[1], (uint32_t)(a[1] >> 32), narrow(a[2]), (uint32_t)a[3]);
}

/* fwpuclnt.dll: a filter's id is a 64-bit argument, which takes two slots on the 32-bit stack */
static uint64_t h_fwpm_delete_by_id(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, narrow(a[0]), (uint32_t)a[1], (uint32_t)(a[1] >> 32));
}

static uint64_t h_fwpm_get_by_id(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t got = 0, st = (uint32_t)T32(t, narrow(a[0]), (uint32_t)a[1], (uint32_t)(a[1] >> 32), a[2] ? U(&got) : 0);
    if (!st)
        out64(a[2], got);
    return st;
}

static uint64_t h_c_specific_handler(uint64_t *a, const uint64_t *f, void *t)
{
    return 1;
}

static uint64_t h_getmainargs(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t argc, argv, env;
    T32(t, U(&argc), U(&argv), U(&env), (uint32_t)a[3], narrow(a[4]));
    put32(P(a[0]), (uint32_t)w32->argc);
    out64(a[1], S->argv);
    out64(a[2], S->environ);
    return 0;
}

static uint64_t h_wgetmainargs(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t argc, argv, env;
    T32(t, U(&argc), U(&argv), U(&env), (uint32_t)a[3], narrow(a[4]));
    put32(P(a[0]), (uint32_t)w32->argc);
    out64(a[1], S->wargv);
    out64(a[2], S->wenviron);
    return 0;
}

static void *d_argv(void) { return &S->argv; }
static void *d_wargv(void) { return &S->wargv; }
static void *d_environ(void) { return &S->environ; }
static void *d_wenviron(void) { return &S->wenviron; }
static void *d_initenv(void) { return &S->initenv; }
static void *d_winitenv(void) { return &S->winitenv; }
static void *d_acmdln(void) { return &S->acmdln; }
static void *d_wcmdln(void) { return &S->wcmdln; }
static void *d_pgmptr(void) { return &S->pgmptr; }
static void *d_wpgmptr(void) { return &S->wpgmptr; }
static void *d_iob(void) { return S->iob; }

static void *d_pctype(void)
{
    const uint32_t *p = w32_builtin_lookup("msvcrt.dll", "_pctype");
    S->pctype = p ? *p : 0;
    return &S->pctype;
}

static void *d_pwctype(void)
{
    const uint32_t *p = w32_builtin_lookup("msvcrt.dll", "_pwctype");
    S->pwctype = p ? *p : 0;
    return &S->pwctype;
}

static void *d_tzname(void)
{
    const uint32_t *p = w32_builtin_lookup("msvcrt.dll", "_tzname");
    for (int i = 0; i < 2; i++)
        S->tzname[i] = p ? p[i] : 0;
    return S->tzname;
}

static uint64_t h_p_argv(uint64_t *a, const uint64_t *f, void *t) { return U(d_argv()); }
static uint64_t h_p_wargv(uint64_t *a, const uint64_t *f, void *t) { return U(d_wargv()); }
static uint64_t h_p_environ(uint64_t *a, const uint64_t *f, void *t) { return U(d_environ()); }
static uint64_t h_p_wenviron(uint64_t *a, const uint64_t *f, void *t) { return U(d_wenviron()); }
static uint64_t h_p_initenv(uint64_t *a, const uint64_t *f, void *t) { return U(d_initenv()); }
static uint64_t h_p_winitenv(uint64_t *a, const uint64_t *f, void *t) { return U(d_winitenv()); }
static uint64_t h_p_acmdln(uint64_t *a, const uint64_t *f, void *t) { return U(d_acmdln()); }
static uint64_t h_p_wcmdln(uint64_t *a, const uint64_t *f, void *t) { return U(d_wcmdln()); }
static uint64_t h_p_pgmptr(uint64_t *a, const uint64_t *f, void *t) { return U(d_pgmptr()); }
static uint64_t h_p_wpgmptr(uint64_t *a, const uint64_t *f, void *t) { return U(d_wpgmptr()); }
static uint64_t h_p_pctype(uint64_t *a, const uint64_t *f, void *t) { return U(d_pctype()); }
static uint64_t h_p_pwctype(uint64_t *a, const uint64_t *f, void *t) { return U(d_pwctype()); }
static uint64_t h_p_tzname(uint64_t *a, const uint64_t *f, void *t) { return U(d_tzname()); }

/* the C runtime's error texts as a table of 8-byte pointers (Python reads it through strerror) */
static uint64_t sys_errlist64[64];

static uint64_t h_sys_errlist(uint64_t *a, const uint64_t *f, void *t)
{
    int n;
    char **list = w32_crt_errlist(&n);
    for (int i = 0; i < n && i < (int)ARRAY_SIZE(sys_errlist64); i++)
        sys_errlist64[i] = U(list[i]);
    return U(sys_errlist64);
}
static uint64_t h_iob_func(uint64_t *a, const uint64_t *f, void *t) { return U(S->iob); }

static uint64_t h_acrt_iob_func(uint64_t *a, const uint64_t *f, void *t)
{
    return U(S->iob[MIN((uint32_t)a[0], 2u)]);
}

static uint64_t h_get_pgmptr(uint64_t *a, const uint64_t *f, void *t)
{
    out64(a[0], S->pgmptr);
    return 0;
}

static uint64_t h_get_wpgmptr(uint64_t *a, const uint64_t *f, void *t)
{
    out64(a[0], S->wpgmptr);
    return 0;
}

static uint64_t h_putenv(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t r = w64_sx((uint32_t)T32(t, narrow(a[0]), narrow(a[1])));
    refresh_environ();
    return r;
}

static uint64_t h_fclose(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t r = w64_sx((uint32_t)T32(t, narrow(a[0])));
    release_file(a[0]);
    return r;
}

static uint64_t h_fcloseall(uint64_t *a, const uint64_t *f, void *t)
{
    for (int i = 0; i < FILES; i++)
        S->files[i].used = 0;
    return w64_sx((uint32_t)w64_call32(t, NULL, 0));
}

static uint64_t h_fopen_s(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t file = 0;
    uint32_t r = (uint32_t)T32(t, U(&file), narrow(a[1]), narrow(a[2]));
    out64(a[0], wrap_file(file));
    return r;
}

static uint64_t h_initterm(uint64_t *a, const uint64_t *f, void *t)
{
    for (uint64_t p = a[0]; p < a[1] && !w32->exiting; p += 8) {
        uint64_t fn = rd64(P(p));
        if (fn)
            w64_call(fn, 0, NULL);
    }
    return 0;
}

static uint64_t h_initterm_e(uint64_t *a, const uint64_t *f, void *t)
{
    for (uint64_t p = a[0]; p < a[1] && !w32->exiting; p += 8) {
        uint64_t fn = rd64(P(p));
        if (fn) {
            uint32_t r = (uint32_t)w64_call(fn, 0, NULL);
            if (r)
                return r;
        }
    }
    return 0;
}

static bool add_onexit(uint64_t fn)
{
    if (!fn || S->onexit_count >= ONEXIT_MAX)
        return false;
    S->onexit[S->onexit_count++] = fn;
    return true;
}

static void run_onexit(void)
{
    while (S->onexit_count > 0 && !w32->exiting) {
        uint64_t fn = S->onexit[--S->onexit_count];
        w64_call(fn, 0, NULL);
    }
}

static uint64_t h_onexit(uint64_t *a, const uint64_t *f, void *t)
{
    return add_onexit(a[0]) ? a[0] : 0;
}

static uint64_t h_atexit(uint64_t *a, const uint64_t *f, void *t)
{
    return add_onexit(a[0]) ? 0 : (uint64_t)-1;
}

static uint64_t h_exit(uint64_t *a, const uint64_t *f, void *t)
{
    run_onexit();
    T32(t, narrow(a[0]));
    return 0;
}

static uint64_t h_cexit(uint64_t *a, const uint64_t *f, void *t)
{
    run_onexit();
    w64_call32(t, NULL, 0);
    return 0;
}

static uint64_t h_init_onexit_table(uint64_t *a, const uint64_t *f, void *t)
{
    if (!a[0])
        return (uint64_t)-1;
    memset(P(a[0]), 0, 24);
    return 0;
}

static uint64_t h_register_onexit(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t *table = P(a[0]);
    if (!table)
        return (uint64_t)-1;
    if (table[1] == table[2]) {
        size_t used = (size_t)(table[1] - table[0]) / 8, cap = used ? used * 2 : 16;
        uint64_t *grown = w32_realloc(P(table[0]), cap * 8);
        if (!grown)
            return (uint64_t)-1;
        table[0] = U(grown);
        table[1] = U(grown + used);
        table[2] = U(grown + cap);
    }
    put64(P(table[1]), a[1]);
    table[1] += 8;
    return 0;
}

static uint64_t h_execute_onexit(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t *table = P(a[0]);
    if (!table)
        return (uint64_t)-1;
    while (table[1] > table[0] && !w32->exiting) {
        table[1] -= 8;
        uint64_t fn = rd64(P(table[1]));
        if (fn)
            w64_call(fn, 0, NULL);
    }
    w32_free(P(table[0]));
    memset(table, 0, 24);
    return 0;
}

static uint64_t h_initial_environment(uint64_t *a, const uint64_t *f, void *t)
{
    return S->environ;
}

static uint64_t h_initial_wide_environment(uint64_t *a, const uint64_t *f, void *t)
{
    return S->wenviron;
}

static uint64_t h_signal(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t sig = (uint32_t)a[0];
    if (sig >= SIGNALS)
        return (uint64_t)-1;
    uint64_t old = S->signals[sig];
    S->signals[sig] = a[1];
    return old;
}

static uint64_t h_raise(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t sig = (uint32_t)a[0];
    if (sig < SIGNALS && S->signals[sig] > 1) {
        uint64_t arg = sig;
        w64_call(S->signals[sig], 1, &arg);
        return 0;
    }
    return w64_sx((uint32_t)T32(t, sig));
}

static uint64_t h_localeconv(uint64_t *a, const uint64_t *f, void *t)
{
    return U(&S->lconv);
}

static uint64_t h_strto(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t end = 0;
    uint64_t r = T32(t, narrow(a[0]), a[1] ? U(&end) : 0, narrow(a[2]));
    out64(a[1], w64_high_back(end));
    return w64_sx((uint32_t)r);
}

static uint64_t h_strto64(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t end = 0;
    uint64_t r = T32(t, narrow(a[0]), a[1] ? U(&end) : 0, narrow(a[2]));
    out64(a[1], w64_high_back(end));
    return r;
}

/* _locale_t for 64-bit code: {locinfo, mbcinfo}, locinfo starting with {pctype table, mb_cur_max, code page} as the
   UCRT headers inline them (_isctype_l and friends read it directly) */
static uint64_t h_create_locale(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *loc = w32_zalloc(16 + 0x200 + 0x200);
    if (!loc)
        return 0;
    uint8_t *info = loc + 16, *mbc = info + 0x200;
    put64(loc, U(info));
    put64(loc + 8, U(mbc));
    put64(info, (uint32_t)CALL("msvcrt.dll", "__pctype_func"));
    put32(info + 8, 1);
    put32(info + 12, 1252);
    return U(loc);
}

static uint64_t h_wcrtomb_s(uint64_t *a, const uint64_t *f, void *t)
{
    char buf[8];
    uint32_t n = (uint32_t)T32(t, U(buf), (uint32_t)(a[3] & 0xffff), 0);
    if (n > sizeof(buf))
        return 42; /* EILSEQ */
    if (a[1]) {
        if (n > a[2])
            return 34; /* ERANGE */
        memcpy(P(a[1]), buf, n);
    }
    out64(a[0], n);
    return 0;
}

static uint64_t h_strtod(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_strtod(a, f, t, false, false);
}

static uint64_t h_strtof(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_strtod(a, f, t, false, true);
}

static uint64_t h_wcstod(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_strtod(a, f, t, true, false);
}

static uint64_t h_wcstof(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_strtod(a, f, t, true, true);
}

static uint64_t h_wtof(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t b[2] = {a[0], 0}; /* _wtof is wcstod without the end */
    return w64_strtod(b, f, t, true, false);
}

static uint64_t h_atof(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_atof(t, a[0]);
}

static uint64_t h_i64to(uint64_t *a, const uint64_t *f, void *t)
{
    return T32(t, (uint32_t)a[0], (uint32_t)(a[0] >> 32), narrow(a[1]), narrow(a[2]));
}

static uint64_t h_lseek64(uint64_t *a, const uint64_t *f, void *t)
{
    return T32(t, narrow(a[0]), (uint32_t)a[1], (uint32_t)(a[1] >> 32), narrow(a[2]));
}

static uint64_t h_fseek64(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_sx((uint32_t)T32(t, narrow(a[0]), (uint32_t)a[1], (uint32_t)(a[1] >> 32), narrow(a[2])));
}

static uint64_t h_stat64i32(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t st[56];
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), U(st));
    if (r == 0) {
        uint8_t *o = P(a[1]);
        memset(o, 0, 48);
        memcpy(o, st, 20);
        memcpy(o + 20, st + 24, 4);
        memcpy(o + 24, st + 32, 24);
    }
    return w64_sx(r);
}

static uint64_t h_div(uint64_t *a, const uint64_t *f, void *t)
{
    int32_t x = (int32_t)a[0], y = (int32_t)a[1];
    return (uint32_t)(x / y) | (uint64_t)(uint32_t)(x % y) << 32;
}

static uint64_t h_lldiv(uint64_t *a, const uint64_t *f, void *t)
{
    int64_t x = (int64_t)a[1], y = (int64_t)a[2];
    put64(P(a[0]), (uint64_t)(x / y));
    put64(P(a[0]) + 8, (uint64_t)(x % y));
    return a[0];
}

static void swap_bytes(uint8_t *x, uint8_t *y, size_t n)
{
    while (n--) {
        uint8_t c = *x;
        *x++ = *y;
        *y++ = c;
    }
}

static int compare(uint64_t fn, uint64_t ctx, bool with_ctx, const void *x, const void *y)
{
    uint64_t args[3] = {ctx, U(x), U(y)};
    return (int)(uint32_t)w64_call(fn, with_ctx ? 3 : 2, with_ctx ? args : args + 1);
}

static void sift(uint8_t *base, size_t size, size_t root, size_t n, uint64_t fn, uint64_t ctx, bool with_ctx)
{
    for (;;) {
        size_t child = root * 2 + 1;
        if (child >= n)
            return;
        if (child + 1 < n && compare(fn, ctx, with_ctx, base + child * size, base + (child + 1) * size) < 0)
            child++;
        if (compare(fn, ctx, with_ctx, base + root * size, base + child * size) >= 0)
            return;
        swap_bytes(base + root * size, base + child * size, size);
        root = child;
    }
}

static void sort64(uint8_t *base, size_t n, size_t size, uint64_t fn, uint64_t ctx, bool with_ctx)
{
    if (n < 2 || !size)
        return;
    for (size_t i = n / 2; i-- > 0;)
        sift(base, size, i, n, fn, ctx, with_ctx);
    for (size_t end = n - 1; end > 0 && !w32->exiting; end--) {
        swap_bytes(base, base + end * size, size);
        sift(base, size, 0, end, fn, ctx, with_ctx);
    }
}

static uint64_t h_qsort(uint64_t *a, const uint64_t *f, void *t)
{
    sort64(P(a[0]), (size_t)a[1], (size_t)a[2], a[3], 0, false);
    return 0;
}

static uint64_t h_qsort_s(uint64_t *a, const uint64_t *f, void *t)
{
    sort64(P(a[0]), (size_t)a[1], (size_t)a[2], a[3], a[4], true);
    return 0;
}

static uint64_t h_bsearch(uint64_t *a, const uint64_t *f, void *t)
{
    const uint8_t *base = P(a[1]);
    size_t lo = 0, hi = (size_t)a[2], size = (size_t)a[3];
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = compare(a[4], 0, false, P(a[0]), base + mid * size);
        if (c == 0)
            return U(base + mid * size);
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return 0;
}

static const struct w64_export kernel32_exports[] = {
    W64_FN("GetSystemInfo", h_get_system_info),
    W64_FN("CreateIoCompletionPort", h_iocp_create),
    W64_FN("PostQueuedCompletionStatus", h_iocp_post),
    W64_FN("GetQueuedCompletionStatus", h_iocp_get),
    W64_FN("GetQueuedCompletionStatusEx", h_iocp_get_ex),
    W64_FN("GetLogicalProcessorInformation", h_logical_processors),
    W64_FN("GetNativeSystemInfo", h_get_system_info),
    W64_FN("GetStartupInfoA", h_get_startup_info),
    W64_FN("GetStartupInfoW", h_get_startup_info),
    W64_FN("CreateProcessA", h_create_process),
    W64_FN("CreateProcessW", h_create_process),
    W64_FN("GetProcAddress", h_get_proc_address),
    W64_OUT("ActivateActCtx", 1u << 1),
    W64_OUT("CreateTimerQueueTimer", 1u << 0),
    W64_OUT("GetCurrentActCtx", 1u << 0),
    W64_OUT("QueryActCtxW", 1u << 6),
    W64_FN("GetModuleHandleExA", h_module_handle_ex),
    W64_FN("GetModuleHandleExW", h_module_handle_ex),
    W64_FN("CreateThread", h_create_thread),
    W64_FN("SetUnhandledExceptionFilter", h_set_filter),
    W64_FN("AddVectoredExceptionHandler", h_one),
    W64_FN("RemoveVectoredExceptionHandler", h_one),
    W64_FN("AddVectoredContinueHandler", h_one),
    W64_FN("RemoveVectoredContinueHandler", h_one),
    W64_FN("RtlInstallFunctionTableCallback", h_one),
    W64_FN("SetConsoleCtrlHandler", h_one),
    W64_FN("WaitForMultipleObjects", h_wait_multiple),
    W64_FN("WaitForMultipleObjectsEx", h_wait_multiple),
    W64_FN("DuplicateHandle", h_duplicate_handle),
    W64_FN("FormatMessageA", h_format_message),
    W64_FN("FormatMessageW", h_format_message),
    W64_FN("GetFullPathNameA", h_full_path),
    W64_FN("GetFullPathNameW", h_full_path),
    W64_FN("InitOnceExecuteOnce", h_init_once),
    W64_FN("FlsAlloc", h_fls_alloc),
    W64_FN("SetFilePointerEx", h_set_file_pointer_ex),
    W64_FLAG("GetTickCount64", W64F_RET64),
};
W64_EXPORTS(kernel32_module, "kernel32.dll", kernel32_exports);

static const struct w64_export fwpuclnt_exports[] = {
    W64_FN("FwpmFilterDeleteById0", h_fwpm_delete_by_id),
    W64_FN("FwpmFilterGetById0", h_fwpm_get_by_id),
};
W64_EXPORTS(fwpuclnt64_module, "fwpuclnt.dll", fwpuclnt_exports);

/* one block, as LocalFree expects: 8-byte pointers, then the strings */
static uint64_t h_argv_w(uint64_t *a, const uint64_t *f, void *t)
{
    int n = 0;
    uint32_t *argv = (uint32_t *)(uintptr_t)T32(t, U(P(a[0])), U(&n));
    if (!argv)
        return 0;
    size_t chars = 0;
    for (int i = 0; i < n; i++)
        chars += w32_wcslen((WCHAR *)(uintptr_t)argv[i]) + 1;
    uint64_t *out = w32_alloc(sizeof(uint64_t) * (size_t)(n + 1) + chars * sizeof(WCHAR));
    if (out) {
        WCHAR *text = (WCHAR *)(out + n + 1);
        for (int i = 0; i < n; i++) {
            size_t len = w32_wcslen((WCHAR *)(uintptr_t)argv[i]) + 1;
            memcpy(text, (WCHAR *)(uintptr_t)argv[i], len * sizeof(WCHAR));
            out[i] = U(text);
            text += len;
        }
        out[n] = 0;
        if (a[1])
            put32(P(a[1]), (uint32_t)n);
    }
    w32_free(argv);
    return U(out);
}

/* UNICODE_STRING: lengths, then the buffer pointer at offset 8 */
static uint64_t h_init_unicode(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *s = P(a[0]);
    uint16_t len = (uint16_t)MIN((a[1] ? w32_wcslen(P(a[1])) : 0) * 2, 0xfffcu);
    memset(s, 0, 16);
    put16(s, len);
    put16(s + 2, a[1] ? (uint16_t)(len + 2) : 0);
    put64(s + 8, a[1]);
    return 0;
}

static uint64_t h_free_unicode(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *s = a[0] ? P(a[0]) : NULL;
    if (s && rd64(s + 8))
        w32_free(P(rd64(s + 8)));
    if (s)
        memset(s, 0, 16);
    return 0;
}

static uint64_t h_user_key_path(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t m[8];
    uint32_t status = (uint32_t)T32(t, U(m));
    uint8_t *o = P(a[0]);
    memset(o, 0, 16);
    if (!status) {
        memcpy(o, m, 4);
        put64(o + 8, rd32(m + 4));
    }
    return status;
}

/* The NT file calls: IO_STATUS_BLOCK is 16 bytes here (status, then the count at offset 8), UNICODE_STRING holds
   its pointer at offset 8, and the rename structure a handle before the name. */
struct iosb32 {
    uint32_t status, information;
};

static uint64_t iosb_back(uint64_t to, const struct iosb32 *io, uint32_t status)
{
    if (to) {
        uint8_t *o = P(to);
        put64(o, w64_sx(io->status));
        put64(o + 8, io->information);
    }
    return w64_sx(status);
}

static uint64_t h_nt_file_info(uint64_t *a, const uint64_t *f, void *t)
{
    struct iosb32 io = {0, 0};
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), U(&io), U(P(a[2])), (uint32_t)a[3], (uint32_t)a[4]);
    return iosb_back(a[1], &io, r);
}

static uint64_t h_nt_set_file_info(uint64_t *a, const uint64_t *f, void *t)
{
    struct iosb32 io = {0, 0};
    uint32_t cls = (uint32_t)a[4], size = (uint32_t)a[3], r;
    const uint8_t *in = P(a[2]);
    if ((cls == 10 || cls == 65) && size >= 20) {
        uint32_t len = rd32(in + 16);
        uint8_t *copy = w32_zalloc(12 + len + 2);
        if (!copy)
            return 0xc000009au;
        copy[0] = in[0];
        put32(copy + 8, len);
        memcpy(copy + 12, in + 20, MIN(len, size - 20));
        r = (uint32_t)T32(t, narrow(a[0]), U(&io), U(copy), 12 + len, cls);
        w32_free(copy);
    } else {
        r = (uint32_t)T32(t, narrow(a[0]), U(&io), U(in), size, cls);
    }
    return iosb_back(a[1], &io, r);
}

static uint64_t h_nt_flush(uint64_t *a, const uint64_t *f, void *t)
{
    struct iosb32 io = {0, 0};
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), U(&io));
    return iosb_back(a[1], &io, r);
}

static uint64_t h_nt_query_directory(uint64_t *a, const uint64_t *f, void *t)
{
    struct iosb32 io = {0, 0};
    struct {
        uint16_t length, max;
        uint32_t buffer;
    } mask = {0, 0, 0};
    const uint8_t *us = a[9] ? P(a[9]) : NULL;
    if (us && rd64(us + 8)) {
        mask.length = (uint16_t)(us[0] | us[1] << 8);
        mask.max = (uint16_t)(us[2] | us[3] << 8);
        mask.buffer = U(P(rd64(us + 8)));
    }
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), 0, 0, 0, U(&io), U(P(a[5])), (uint32_t)a[6], (uint32_t)a[7],
                               (uint32_t)a[8], us ? U(&mask) : 0, (uint32_t)a[10]);
    return iosb_back(a[4], &io, r);
}

/* NtOpenKey/NtCreateKey: OBJECT_ATTRIBUTES and its UNICODE_STRING have 64-bit layouts; the 32-bit functions get
   copies (the name stays where the program has it) */
static uint64_t h_nt_key(uint64_t *a, const uint64_t *f, void *t)
{
    const uint8_t *attr = a[2] ? P(a[2]) : NULL;
    struct {
        uint16_t length, max;
        uint32_t buffer;
    } name = {0, 0, 0};
    uint32_t attr32[6] = {24, 0, 0, 0, 0, 0};
    if (attr) {
        attr32[1] = narrow(rd64(attr + 8));
        const uint8_t *us = rd64(attr + 16) ? P(rd64(attr + 16)) : NULL;
        if (us) {
            name.length = (uint16_t)(us[0] | us[1] << 8);
            name.max = (uint16_t)(us[2] | us[3] << 8);
            name.buffer = U(P(rd64(us + 8)));
            attr32[2] = U(&name);
        }
        attr32[3] = (uint32_t)rd64(attr + 24);
    }
    uint32_t h = 0;
    uint32_t r = (uint32_t)T32(t, a[0] ? U(&h) : 0, (uint32_t)a[1], attr ? U(attr32) : 0, (uint32_t)a[3], narrow(a[4]),
                               (uint32_t)a[5], narrow(a[6]));
    out64(a[0], h);
    return r;
}

/* GetTokenInformation: TOKEN_USER, TOKEN_GROUPS, TOKEN_OWNER and TOKEN_MANDATORY_LABEL hold SID pointers, so their 64-bit
   layout differs; the 32-bit answer is rebuilt with 8-byte pointers into the program's own buffer. */
static uint64_t h_token_info(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t cls = (uint32_t)a[1], len = (uint32_t)a[3], need = 0;
    uint32_t head64;
    switch (cls) {
    case 1:
    case 25: head64 = 16; break;
    case 2: head64 = 24; break;
    case 4:
    case 5:
    case 6:
    case 31: head64 = 8; break;
    default: head64 = 0; break;
    }
    if (!head64)
        return (uint32_t)T32(t, narrow(a[0]), cls, narrow(a[2]), len, a[4] ? U(P(a[4])) : 0);
    uint8_t tmp[128];
    uint32_t ok = (uint32_t)T32(t, narrow(a[0]), cls, U(tmp), (uint32_t)sizeof(tmp), U(&need));
    uint32_t head32 = cls == 2 ? 12 : cls == 1 || cls == 25 ? 8 : 4;
    uint32_t sid = need > head32 ? need - head32 : 0, total = head64 + sid;
    if (a[4])
        put32(P(a[4]), total);
    if (!ok)
        return 0;
    if (!a[2] || len < total) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    uint8_t *o = P(a[2]);
    memset(o, 0, head64);
    memcpy(o + head64, tmp + head32, sid);
    uint64_t sid_at = sid ? a[2] + head64 : 0;
    if (cls == 2) {
        put32(o, rd32(tmp));
        put64(o + 8, sid_at);
        put32(o + 16, rd32(tmp + 8));
    } else {
        put64(o, sid_at);
        if (head64 == 16)
            put32(o + 8, rd32(tmp + 4));
    }
    return 1;
}

/* NtQueryObject: the name and type classes start with a UNICODE_STRING whose 64-bit form is 8 bytes longer */
static uint64_t h_query_object(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t cls = (uint32_t)a[1], len = (uint32_t)a[3], need = 0;
    if (cls != 1 && cls != 2)
        return w64_sx((uint32_t)T32(t, narrow(a[0]), cls, narrow(a[2]), len, a[4] ? U(P(a[4])) : 0));
    uint32_t head32 = cls == 1 ? 8 : 96, head64 = head32 + 8;
    uint8_t *tmp = w32_zalloc(1024);
    if (!tmp)
        return 0xc000009aull;
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), cls, U(tmp), 1024u, U(&need));
    uint32_t text = need > head32 ? need - head32 : 0, total = head64 + text;
    if (a[4])
        put32(P(a[4]), total);
    if (r == 0 && (!a[2] || len < total))
        r = 0xc0000004u;
    if (r == 0) {
        uint8_t *o = P(a[2]);
        memset(o, 0, head64);
        memcpy(o, tmp, 4);
        memcpy(o + 16, tmp + 8, head32 - 8);
        memcpy(o + head64, tmp + head32, text);
        put64(o + 8, text ? a[2] + head64 : 0);
    }
    w32_free(tmp);
    return w64_sx(r);
}

/* SetTokenInformation: TOKEN_MANDATORY_LABEL starts with an 8-byte SID pointer */
static uint64_t h_set_token_info(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t cls = (uint32_t)a[1], label[2];
    if (cls != 25 || !a[2] || (uint32_t)a[3] < 16)
        return (uint32_t)T32(t, narrow(a[0]), cls, narrow(a[2]), (uint32_t)a[3]);
    const uint8_t *b = P(a[2]);
    label[0] = U(P(rd64(b)));
    label[1] = rd32(b + 8);
    return (uint32_t)T32(t, narrow(a[0]), cls, U(label), 8u);
}

/* NtQueryInformationProcess(ProcessBasicInformation): 8-byte fields, and the PEB a 64-bit program reads is the
   64-bit one */
static uint64_t h_query_process(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t cls = (uint32_t)a[1], len = (uint32_t)a[3], tmp[6] = {0};
    if (cls != 0)
        return w64_sx((uint32_t)T32(t, narrow(a[0]), cls, narrow(a[2]), len, a[4] ? U(P(a[4])) : 0));
    if (len < 48)
        return 0xc0000004ull;
    uint32_t r = (uint32_t)T32(t, narrow(a[0]), 0u, U(tmp), 24u, 0u);
    if (r)
        return w64_sx(r);
    struct w32_process *p = w32_process_of((HANDLE)(uintptr_t)narrow(a[0]));
    uint8_t *o = P(a[2]);
    memset(o, 0, 48);
    put32(o, tmp[0]);
    put64(o + 8, p && p->peb64 ? U(p->peb64) : tmp[1]);
    put64(o + 16, tmp[2]);
    put32(o + 24, tmp[3]);
    put64(o + 32, tmp[4]);
    put64(o + 40, tmp[5]);
    if (a[4])
        put32(P(a[4]), 48);
    return 0;
}

/* (process, remote, local, size, &done): the remote address may be above 4 GB in the other process, so it is
   looked up there, a page at a time */
static bool process_copy(uint64_t *a, bool write)
{
    struct w32_process *p = w32_process_of((HANDLE)(uintptr_t)narrow(a[0])), *self = w32;
    uint64_t done = 0, n = a[3];
    bool ok = p != NULL;
    while (ok && done < n) {
        uint64_t r = a[1] + done, l = a[2] + done;
        size_t chunk = (size_t)MIN(n - done, 4096 - (r & 4095));
        chunk = MIN(chunk, 4096 - (size_t)(l & 4095));
        void *lp = P(l), *rp;
        if (p != self)
            w32_process_enter(p);
        rp = P(r);
        if (p != self)
            w32_process_enter(self);
        ok = w32_cross_copy(p, write ? rp : lp, write ? lp : rp, chunk, write);
        if (ok)
            done += chunk;
    }
    if (a[4])
        put64(P(a[4]), done);
    if (!ok)
        w32_set_error(p ? 299 : ERROR_INVALID_HANDLE);
    return ok;
}

static uint64_t h_read_process(uint64_t *a, const uint64_t *f, void *t)
{
    return process_copy(a, false);
}

static uint64_t h_write_process(uint64_t *a, const uint64_t *f, void *t)
{
    return process_copy(a, true);
}

static uint64_t h_nt_read_process(uint64_t *a, const uint64_t *f, void *t)
{
    return process_copy(a, false) ? 0 : 0xc000012bull;
}

static uint64_t h_nt_write_process(uint64_t *a, const uint64_t *f, void *t)
{
    return process_copy(a, true) ? 0 : 0xc000012bull;
}

static const struct w64_export process_copy_exports[] = {
    W64_FN("ReadProcessMemory", h_read_process),
    W64_FN("WriteProcessMemory", h_write_process),
};
W64_EXPORTS(process_copy_module, "kernel32.dll", process_copy_exports);

static const struct w64_export ntdll_query_exports[] = {
    W64_FN("NtQueryInformationProcess", h_query_process),
    W64_FN("ZwQueryInformationProcess", h_query_process),
    W64_FN("NtReadVirtualMemory", h_nt_read_process),
    W64_FN("ZwReadVirtualMemory", h_nt_read_process),
    W64_FN("NtWriteVirtualMemory", h_nt_write_process),
    W64_FN("ZwWriteVirtualMemory", h_nt_write_process),
};
W64_EXPORTS(ntdll_query_module, "ntdll.dll", ntdll_query_exports);

static const struct w64_export advapi32_exports[] = {
    W64_FN("GetTokenInformation", h_token_info),
    W64_FN("SetTokenInformation", h_set_token_info),
    W64_FN("CreateProcessAsUserW", h_create_process_user),
    W64_FN("CreateProcessAsUserA", h_create_process_user),
};
W64_EXPORTS(advapi32_module, "advapi32.dll", advapi32_exports);

static const struct w64_export shell32_exports[] = {
    W64_FN("CommandLineToArgvW", h_argv_w),
};
W64_EXPORTS(shell32_module, "shell32.dll", shell32_exports);

static uint64_t h_current_peb(uint64_t *a, const uint64_t *f, void *t)
{
    return U(w32->peb64);
}

static const struct w64_export ntdll_exports[] = {
    W64_FN("RtlGetCurrentPeb", h_current_peb),
    W64_FN("RtlInitUnicodeString", h_init_unicode),
    W64_FN("RtlFreeUnicodeString", h_free_unicode),
    W64_FN("RtlFormatCurrentUserKeyPath", h_user_key_path),
    W64_FN("NtQueryInformationFile", h_nt_file_info),
    W64_FN("ZwQueryInformationFile", h_nt_file_info),
    W64_FN("NtQueryVolumeInformationFile", h_nt_file_info),
    W64_FN("ZwQueryVolumeInformationFile", h_nt_file_info),
    W64_FN("NtSetInformationFile", h_nt_set_file_info),
    W64_FN("ZwSetInformationFile", h_nt_set_file_info),
    W64_FN("NtQueryDirectoryFile", h_nt_query_directory),
    W64_FN("NtQueryObject", h_query_object),
    W64_FN("ZwQueryObject", h_query_object),
    W64_FN("ZwQueryDirectoryFile", h_nt_query_directory),
    W64_FN("NtFlushBuffersFile", h_nt_flush),
    W64_FN("NtOpenKey", h_nt_key),
    W64_FN("NtOpenKeyEx", h_nt_key),
    W64_FN("NtCreateKey", h_nt_key),
    W64_NATIVE("memcpy", w64_memcpy),
    W64_NATIVE("memmove", w64_memmove),
    W64_NATIVE("memset", w64_memset),
    W64_NATIVE("strlen", w64_strlen),
};
W64_EXPORTS(ntdll_module, "ntdll.dll", ntdll_exports);

static const struct w64_export msvcrt_exports[] = {
    W64_FN("__C_specific_handler", h_c_specific_handler),
    W64_FN("__getmainargs", h_getmainargs),
    W64_FN("__wgetmainargs", h_wgetmainargs),
    W64_FN("__p___argv", h_p_argv),
    W64_FN("__sys_errlist", h_sys_errlist),
    W64_FN("__p___wargv", h_p_wargv),
    W64_FN("__p__environ", h_p_environ),
    W64_FN("__p__wenviron", h_p_wenviron),
    W64_FN("__p___initenv", h_p_initenv),
    W64_FN("__p___winitenv", h_p_winitenv),
    W64_FN("__p__acmdln", h_p_acmdln),
    W64_FN("__p__wcmdln", h_p_wcmdln),
    W64_FN("__p__pgmptr", h_p_pgmptr),
    W64_FN("__p__wpgmptr", h_p_wpgmptr),
    W64_FN("__p__pctype", h_p_pctype),
    W64_FN("__p__pwctype", h_p_pwctype),
    W64_FN("__p__tzname", h_p_tzname),
    W64_FN("_get_pgmptr", h_get_pgmptr),
    W64_FN("_get_wpgmptr", h_get_wpgmptr),
    W64_FN("__iob_func", h_iob_func),
    W64_FN("__acrt_iob_func", h_acrt_iob_func),
    W64_FLAG("fopen", W64F_FILE),
    W64_FLAG("_wfopen", W64F_FILE),
    W64_FLAG("_fsopen", W64F_FILE),
    W64_FLAG("_wfsopen", W64F_FILE),
    W64_FLAG("_fdopen", W64F_FILE),
    W64_FLAG("_wfdopen", W64F_FILE),
    W64_FLAG("freopen", W64F_FILE),
    W64_FLAG("_wfreopen", W64F_FILE),
    W64_FLAG("tmpfile", W64F_FILE),
    W64_FLAG("_popen", W64F_FILE),
    W64_FLAG("_wpopen", W64F_FILE),
    W64_FN("fopen_s", h_fopen_s),
    W64_FN("_wfopen_s", h_fopen_s),
    W64_FN("fclose", h_fclose),
    W64_FN("_pclose", h_fclose),
    W64_FN("_fcloseall", h_fcloseall),
    W64_FN("_putenv", h_putenv),
    W64_FN("_wputenv", h_putenv),
    W64_FN("_putenv_s", h_putenv),
    W64_FN("_wputenv_s", h_putenv),
    W64_DATA("__argv", d_argv),
    W64_DATA("__wargv", d_wargv),
    W64_DATA("_environ", d_environ),
    W64_DATA("_wenviron", d_wenviron),
    W64_DATA("__initenv", d_initenv),
    W64_DATA("__winitenv", d_winitenv),
    W64_DATA("_acmdln", d_acmdln),
    W64_DATA("_wcmdln", d_wcmdln),
    W64_DATA("_pgmptr", d_pgmptr),
    W64_DATA("_wpgmptr", d_wpgmptr),
    W64_DATA("_pctype", d_pctype),
    W64_DATA("_pwctype", d_pwctype),
    W64_DATA("_tzname", d_tzname),
    W64_DATA("_iob", d_iob),
    W64_INTDATA("__argc"),
    W64_INTDATA("_fmode"),
    W64_INTDATA("_commode"),
    W64_INTDATA("__mb_cur_max"),
    W64_INTDATA("_osver"),
    W64_INTDATA("_winver"),
    W64_INTDATA("_winmajor"),
    W64_INTDATA("_winminor"),
    W64_INTDATA("_timezone"),
    W64_INTDATA("_daylight"),
    W64_INTDATA("_HUGE"),
    W64_FN("_initterm", h_initterm),
    W64_FN("_initterm_e", h_initterm_e),
    W64_FN("_onexit", h_onexit),
    W64_FN("__dllonexit", h_onexit),
    W64_FN("atexit", h_atexit),
    W64_FN("_crt_atexit", h_atexit),
    W64_FN("exit", h_exit),
    W64_FN("_cexit", h_cexit),
    W64_FN("_initialize_onexit_table", h_init_onexit_table),
    W64_FN("_register_onexit_function", h_register_onexit),
    W64_FN("_execute_onexit_table", h_execute_onexit),
    W64_FN("_get_initial_narrow_environment", h_initial_environment),
    W64_FN("_get_initial_wide_environment", h_initial_wide_environment),
    W64_FN("__tzname", h_p_tzname),
    W64_FLAG("__stdio_common_vfprintf", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vfprintf_s", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vfwprintf", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vfwprintf_s", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vsprintf", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vswprintf", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vsprintf_s", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vswprintf_s", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vsnprintf_s", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vsscanf", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vswscanf", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vfscanf", W64F_FMT | W64F_SPLIT0),
    W64_FLAG("__stdio_common_vfwscanf", W64F_FMT | W64F_SPLIT0),
    W64_FN("signal", h_signal),
    W64_FN("raise", h_raise),
    W64_FN("__setusermatherr", h_zero),
    W64_FN("_set_invalid_parameter_handler", h_zero),
    W64_FN("_set_purecall_handler", h_zero),
    W64_FN("localeconv", h_localeconv),
    W64_FN("_beginthreadex", h_beginthreadex),
    W64_FN("_beginthread", h_beginthread),
    W64_FN("strtol", h_strto),
    W64_FN("strtoul", h_strto),
    W64_FN("wcstol", h_strto),
    W64_FN("wcstoul", h_strto),
    W64_FN("strtoll", h_strto64),
    W64_FN("strtoull", h_strto64),
    W64_FN("_strtoi64", h_strto64),
    W64_FN("_strtoui64", h_strto64),
    W64_FN("strtoimax", h_strto64),
    W64_FN("strtoumax", h_strto64),
    W64_FN("wcstoll", h_strto64),
    W64_FN("wcstoull", h_strto64),
    W64_FN("_wcstoi64", h_strto64),
    W64_FN("_wcstoui64", h_strto64),
    W64_FN("strtod", h_strtod),
    W64_FN("strtof", h_strtof),
    W64_FNTO("_strtod_l", h_strtod, "strtod"),
    W64_FNTO("_strtold_l", h_strtod, "strtod"),
    W64_FNTO("_strtof_l", h_strtof, "strtof"),
    W64_FNTO("_strtoi64_l", h_strto64, "_strtoi64"),
    W64_FNTO("_strtoui64_l", h_strto64, "_strtoui64"),
    W64_FNTO("wcrtomb_s", h_wcrtomb_s, "wcrtomb"),
    W64_TO("_mbtowc_l", "mbtowc", 0),
    W64_FN("_create_locale", h_create_locale),
    W64_FN("_wcreate_locale", h_create_locale),
    W64_FN("_get_current_locale", h_create_locale),
    W64_FN("_free_locale", h_zero),
    W64_TO("_isctype_l", "_isctype", 0),
    W64_TO("_iswlower_l", "iswlower", 0),
    W64_TO("_strftime_l", "strftime", 0),
    W64_TO("___mb_cur_max_l_func", "___mb_cur_max_func", 0),
    W64_TO("__std_terminate", "abort", 0),
    /* C++ new and delete as msvcrt.dll exports them (MinGW's libstdc++ has its own) */
    W64_TO("??2@YAPEAX_K@Z", "malloc", 0),
    W64_TO("??_U@YAPEAX_K@Z", "malloc", 0),
    W64_TO("??2@YAPEAX_KAEBUnothrow_t@std@@@Z", "malloc", 0),
    W64_TO("??_U@YAPEAX_KAEBUnothrow_t@std@@@Z", "malloc", 0),
    W64_TO("??3@YAXPEAX@Z", "free", 0),
    W64_TO("??_V@YAXPEAX@Z", "free", 0),
    W64_TO("??3@YAXPEAX_K@Z", "free", 0),
    W64_TO("??_V@YAXPEAX_K@Z", "free", 0),
    W64_FN("wcstod", h_wcstod),
    W64_FN("atof", h_atof),
    W64_FNTO("wcstof", h_wcstof, "wcstod"),
    W64_FNTO("_wtof", h_wtof, "wcstod"),
    W64_FN("_i64toa", h_i64to),
    W64_FN("_ui64toa", h_i64to),
    W64_FN("_i64tow", h_i64to),
    W64_FN("_ui64tow", h_i64to),
    W64_FN("_lseeki64", h_lseek64),
    W64_FN("_fseeki64", h_fseek64),
    W64_FLAG("_telli64", W64F_RET64),
    W64_FLAG("_ftelli64", W64F_RET64),
    W64_FLAG("_atoi64", W64F_RET64),
    W64_FLAG("_wtoi64", W64F_RET64),
    W64_FLAG("atoll", W64F_RET64),
    W64_FLAG("_abs64", W64F_RET64),
    W64_FLAG("llabs", W64F_RET64),
    W64_FLAG("_time64", W64F_RET64),
    W64_FLAG("_mktime64", W64F_RET64),
    W64_TO("time", "_time64", W64F_RET64),
    W64_TO("mktime", "_mktime64", W64F_RET64),
    W64_TO("localtime", "_localtime64", 0),
    W64_TO("gmtime", "_gmtime64", 0),
    W64_TO("ctime", "_ctime64", 0),
    W64_TO("localtime_s", "_localtime64_s", 0),
    W64_TO("gmtime_s", "_gmtime64_s", 0),
    W64_TO("_ftime", "_ftime64", 0),
    W64_TO("_utime", "_utime64", 0),
    W64_TO("_findfirst", "_findfirst64i32", 0),
    W64_TO("_findnext", "_findnext64i32", 0),
    W64_TO("_findfirsti64", "_findfirst64", 0),
    W64_TO("_findnexti64", "_findnext64", 0),
    W64_TO("_stati64", "_stat64", 0),
    W64_TO("_wstati64", "_wstat64", 0),
    W64_TO("_fstati64", "_fstat64", 0),
    {"_stat", h_stat64i32, 0, NULL, "_stat64"},
    {"_wstat", h_stat64i32, 0, NULL, "_wstat64"},
    {"_fstat", h_stat64i32, 0, NULL, "_fstat64"},
    {"_stat64i32", h_stat64i32, 0, NULL, "_stat64"},
    {"_wstat64i32", h_stat64i32, 0, NULL, "_wstat64"},
    {"_fstat64i32", h_stat64i32, 0, NULL, "_fstat64"},
    {"difftime", NULL, W64F_MATH | M_D_LL << 8, NULL, "_difftime64"},
    W64_FN("div", h_div),
    W64_FN("ldiv", h_div),
    W64_FN("lldiv", h_lldiv),
    W64_FN("qsort", h_qsort),
    W64_FN("qsort_s", h_qsort_s),
    W64_FN("bsearch", h_bsearch),
    W64_NATIVE("_setjmp", w64_setjmp),
    W64_NATIVE("_setjmpex", w64_setjmp),
    W64_NATIVE("setjmp", w64_setjmp),
    W64_NATIVE("__intrinsic_setjmp", w64_setjmp),
    W64_NATIVE("__intrinsic_setjmpex", w64_setjmp),
    W64_NATIVE("longjmp", w64_longjmp),
    W64_NATIVE("memcpy", w64_memcpy),
    W64_NATIVE("memmove", w64_memmove),
    W64_NATIVE("memset", w64_memset),
    W64_NATIVE("strlen", w64_strlen),
    W64_VA("printf", 0, "vprintf"),
    W64_VA("wprintf", 0, "vwprintf"),
    W64_VA("fprintf", 1, "vfprintf"),
    W64_VA("fwprintf", 1, "vfwprintf"),
    W64_VA("sprintf", 1, "vsprintf"),
    W64_VA("swprintf", 1, "_vswprintf"),
    W64_VA("_swprintf", 1, "_vswprintf"),
    W64_VA("_snprintf", 2, "_vsnprintf"),
    W64_VA("snprintf", 2, "vsnprintf"),
    W64_VA("_snwprintf", 2, "_vsnwprintf"),
    W64_VA("sprintf_s", 2, "vsprintf_s"),
    W64_VA("swprintf_s", 2, "vswprintf_s"),
    W64_VA("_snprintf_s", 3, "_vsnprintf_s"),
    W64_VA("_scprintf", 0, "_vscprintf"),
    W64_VA("_scwprintf", 0, "_vscwprintf"),
    W64_VA("scanf", 0, "vscanf"),
    W64_VA("fscanf", 1, "vfscanf"),
    W64_VA("sscanf", 1, "vsscanf"),
    W64_VA("swscanf", 1, "vswscanf"),
    W64_VA("fwscanf", 1, "vfwscanf"),
    W64_FLAG("vprintf", W64F_FMT),
    W64_FLAG("vwprintf", W64F_FMT),
    W64_FLAG("vfprintf", W64F_FMT),
    W64_FLAG("vfwprintf", W64F_FMT),
    W64_FLAG("vsprintf", W64F_FMT),
    W64_FLAG("vswprintf", W64F_FMT),
    W64_FLAG("_vswprintf", W64F_FMT),
    W64_FLAG("_vsnprintf", W64F_FMT),
    W64_FLAG("vsnprintf", W64F_FMT),
    W64_FLAG("_vsnwprintf", W64F_FMT),
    W64_FLAG("vsprintf_s", W64F_FMT),
    W64_FLAG("vswprintf_s", W64F_FMT),
    W64_FLAG("_vsnprintf_s", W64F_FMT),
    W64_FLAG("_vscprintf", W64F_FMT),
    W64_FLAG("_vscwprintf", W64F_FMT),
    W64_FLAG("vscanf", W64F_FMT),
    W64_FLAG("vfscanf", W64F_FMT),
    W64_FLAG("vsscanf", W64F_FMT),
    W64_FLAG("vswscanf", W64F_FMT),
    W64_FLAG("vfwscanf", W64F_FMT),
    W64_MATH("sqrt", M_D_D),
    W64_MATH("sin", M_D_D),
    W64_MATH("cos", M_D_D),
    W64_MATH("tan", M_D_D),
    W64_MATH("atan", M_D_D),
    W64_MATH("asin", M_D_D),
    W64_MATH("acos", M_D_D),
    W64_MATH("exp", M_D_D),
    W64_MATH("log", M_D_D),
    W64_MATH("log10", M_D_D),
    W64_MATH("log2", M_D_D),
    W64_MATH("exp2", M_D_D),
    W64_MATH("floor", M_D_D),
    W64_MATH("ceil", M_D_D),
    W64_MATH("trunc", M_D_D),
    W64_MATH("round", M_D_D),
    W64_MATH("rint", M_D_D),
    W64_MATH("nearbyint", M_D_D),
    W64_MATH("fabs", M_D_D),
    W64_MATH("sinh", M_D_D),
    W64_MATH("cosh", M_D_D),
    W64_MATH("tanh", M_D_D),
    W64_MATH("cbrt", M_D_D),
    W64_MATH("_chgsign", M_D_D),
    W64_MATH("_logb", M_D_D),
    W64_MATH("atan2", M_D_DD),
    W64_MATH("pow", M_D_DD),
    W64_MATH("fmod", M_D_DD),
    W64_MATH("hypot", M_D_DD),
    W64_MATH("_hypot", M_D_DD),
    W64_MATH("copysign", M_D_DD),
    W64_MATH("_copysign", M_D_DD),
    W64_MATH("nextafter", M_D_DD),
    W64_MATH("_nextafter", M_D_DD),
    W64_MATH("ldexp", M_D_DI),
    W64_MATH("_scalb", M_D_DI),
    W64_MATH("frexp", M_D_DP),
    W64_MATH("modf", M_D_DP),
    W64_MATH("lround", M_I_D),
    W64_MATH("_finite", M_I_D),
    W64_MATH("_isnan", M_I_D),
    W64_MATH("_fpclass", M_I_D),
    W64_MATH("sqrtf", M_F_F),
    W64_MATH("sinf", M_F_F),
    W64_MATH("cosf", M_F_F),
    W64_MATH("tanf", M_F_F),
    W64_MATH("atanf", M_F_F),
    W64_MATH("expf", M_F_F),
    W64_MATH("logf", M_F_F),
    W64_MATH("log10f", M_F_F),
    W64_MATH("floorf", M_F_F),
    W64_MATH("ceilf", M_F_F),
    W64_MATH("fabsf", M_F_F),
    W64_MATH("atan2f", M_F_FF),
    W64_MATH("powf", M_F_FF),
    W64_MATH("fmodf", M_F_FF),
    W64_MATH("roundf", M_F_F),
    W64_MATH("truncf", M_F_F),
    W64_MATH("nearbyintf", M_F_F),
    W64_MATH("rintf", M_F_F),
    W64_MATH("asinf", M_F_F),
    W64_MATH("acosf", M_F_F),
    W64_MATH("sinhf", M_F_F),
    W64_MATH("coshf", M_F_F),
    W64_MATH("tanhf", M_F_F),
    W64_MATH("asinhf", M_F_F),
    W64_MATH("acoshf", M_F_F),
    W64_MATH("atanhf", M_F_F),
    W64_MATH("exp2f", M_F_F),
    W64_MATH("log2f", M_F_F),
    W64_MATH("log1pf", M_F_F),
    W64_MATH("expm1f", M_F_F),
    W64_MATH("cbrtf", M_F_F),
    W64_MATH("erff", M_F_F),
    W64_MATH("lgammaf", M_F_F),
    W64_MATH("hypotf", M_F_FF),
    W64_MATH("_hypotf", M_F_FF),
    W64_MATH("copysignf", M_F_FF),
    W64_MATH("_copysignf", M_F_FF),
    W64_MATH("nextafterf", M_F_FF),
    W64_MATH("remainderf", M_F_FF),
    W64_MATH("fmaxf", M_F_FF),
    W64_MATH("fminf", M_F_FF),
    W64_MATH("fmaf", M_F_FFF),
    W64_MATH("fma", M_D_DDD),
    W64_MATH("scalbnf", M_F_FI),
    W64_MATH("ldexpf", M_F_FI),
    W64_MATH("scalbn", M_D_DI),
    W64_MATH("remainder", M_D_DD),
    W64_MATH("fmax", M_D_DD),
    W64_MATH("fmin", M_D_DD),
    W64_MATH("log1p", M_D_D),
    W64_MATH("expm1", M_D_D),
    W64_MATH("asinh", M_D_D),
    W64_MATH("acosh", M_D_D),
    W64_MATH("atanh", M_D_D),
    W64_MATH("erf", M_D_D),
    W64_MATH("erfc", M_D_D),
    W64_MATH("lgamma", M_D_D),
    W64_MATH("_dsign", M_I_D),
    W64_MATH("_fdsign", M_I_F),
    W64_MATH("ilogb", M_I_D),
    W64_MATH("ilogbf", M_I_F),
    W64_MATH("lrint", M_I_D),
    W64_MATH("lrintf", M_I_F),
    W64_MATH("lroundf", M_I_F),
    W64_MATH("llround", M_L_D),
    W64_MATH("llrint", M_L_D),
    W64_MATH("llrintf", M_L_F),
    W64_MATH("jn", M_D_ID),
    W64_MATH("yn", M_D_ID),
    W64_MATH("_jn", M_D_ID),
    W64_MATH("_yn", M_D_ID),
    W64_TO("nexttoward", "nextafter", W64F_MATH | M_D_DD << 8), /* long double is double in 64-bit Windows */
    W64_TO("nexttowardf", "nextafterf", W64F_MATH | M_F_FF << 8),
};
W64_EXPORTS(msvcrt_module, "msvcrt.dll", msvcrt_exports);
