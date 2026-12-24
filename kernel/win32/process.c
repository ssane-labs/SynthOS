#include <synth/codepage.h>
#include <synth/command.h>
#include <synth/config.h>
#include <synth/console.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/gd.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/input.h>
#include <synth/log.h>
#include <synth/net.h>
#include <synth/ntk.h>
#include <synth/shell.h>
#include <synth/stream.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/vmm.h>
#include <synth/wfp.h>
#include <synth/winpath.h>

#include "win32.h"

#define ARENA_BASE 0x20000000u
#define ARENA_MAX (512u * 1024 * 1024)
#define ARENA_MIN (1024u * 1024)
#define ARENA_HIGH_MAX (1024u * 1024 * 1024)
#define STACK_SIZE (1024u * 1024)
#define HANDLE_BASE 0x100u

struct w32_process *w32;

bool w32_is_pe(const uint8_t *file, size_t size);
struct w32_image *w32_load_main(const char *path, int *error);

static bool log_errors;

bool w32_logging_errors(void)
{
    return log_errors;
}

void w32_set_error(DWORD error)
{
    if (log_errors && error && w32 && w32->current) {
        const char *api = w32->current->recent[(w32->current->recent_pos + 7) % 8];
        klog("win32: pid %u tid %u %s failed with %u", w32->child ? w32->child->pid : 0, w32->current->id, api ? api : "?",
             (unsigned)error);
    }
    if (w32 && w32->teb)
        memcpy(w32->teb + 0x34, &error, 4);
    if (w32 && w32->teb64)
        memcpy(w32->teb64 + 0x68, &error, 4);
}

DWORD w32_error(void)
{
    DWORD e = 0;
    if (w32 && w32->teb)
        memcpy(&e, w32->teb + 0x34, 4);
    return e;
}

DWORD w32_error_from_vfs(int err)
{
    switch (err) {
    case 0: return ERROR_SUCCESS;
    case E_NOENT: return ERROR_FILE_NOT_FOUND;
    case E_NOTDIR: return ERROR_PATH_NOT_FOUND;
    case E_EXIST: return ERROR_ALREADY_EXISTS;
    case E_NOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case E_NOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    case E_NAMETOOLONG: return ERROR_INVALID_NAME;
    case E_INVAL: return ERROR_INVALID_PARAMETER;
    case E_BADF: return ERROR_INVALID_HANDLE;
    case E_MFILE: return ERROR_TOO_MANY_OPEN_FILES;
    default: return ERROR_ACCESS_DENIED;
    }
}

#define FRESH_ZERO (64u * 1024)
#define BIG_ALLOC (1024u * 1024) /* from this size on, the memory behind a block is checked first */
#define KERNEL_RESERVE (4u * 1024 * 1024)

/* The process heap is address space whose pages arrive on first touch, so it hands out far more than there is
   memory for, and the program then faults in the middle of its own memset. A big request that cannot be backed
   fails instead, as malloc and HeapAlloc do on Windows. */
static bool memory_for(size_t size)
{
    if (size < BIG_ALLOC)
        return true;
    uint64_t have = (uint64_t)heap_free_bytes() + (uint64_t)vmm_high_pages() * 4096u;
    return have > KERNEL_RESERVE && size <= have - KERNEL_RESERVE;
}

void *w32_alloc(size_t size)
{
    if (!memory_for(size))
        return NULL;
    void *p = heap_alloc(&w32->heap, size);
    if (p && size >= FRESH_ZERO)
        memset(p, 0, size);
    return p;
}

/* a pointer into the process heap (where GDI objects, icons and windows live): handles a program made up are not */
bool w32_heap_owns(const void *p, size_t size)
{
    const uint8_t *b = p;
    return b >= w32->heap.start && b + size <= w32->heap.end && b + size >= b;
}

void *w32_zalloc(size_t size)
{
    if (!memory_for(size))
        return NULL;
    void *p = heap_alloc(&w32->heap, size);
    if (p)
        memset(p, 0, size);
    return p;
}

void *w32_realloc(void *ptr, size_t size)
{
    /* the whole new size: a block that cannot grow where it is gets copied into fresh pages */
    if (size > (ptr ? heap_size_of(&w32->heap, ptr) : 0) && !memory_for(size))
        return NULL;
    return heap_realloc(&w32->heap, ptr, size);
}

void w32_free(void *ptr)
{
    heap_free(&w32->heap, ptr);
}

size_t w32_msize(void *ptr)
{
    return heap_size_of(&w32->heap, ptr);
}

char *w32_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = w32_alloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

HANDLE w32_handle_new(enum w32_object_type type)
{
    for (int i = 3; i < W32_MAX_HANDLES; i++) {
        if (w32->handles[i].type == WH_FREE) {
            memset(&w32->handles[i], 0, sizeof(w32->handles[i]));
            w32->handles[i].type = type;
            w32->handles[i].refs = 1;
            return (HANDLE)(uintptr_t)(HANDLE_BASE + i * 4);
        }
    }
    w32_set_error(ERROR_TOO_MANY_OPEN_FILES);
    return NULL;
}

struct w32_object *w32_handle_get(HANDLE h)
{
    uintptr_t v = (uintptr_t)h;
    if (v < HANDLE_BASE || (v - HANDLE_BASE) % 4)
        return NULL;
    uintptr_t i = (v - HANDLE_BASE) / 4;
    if (i >= W32_MAX_HANDLES || w32->handles[i].type == WH_FREE)
        return NULL;
    return &w32->handles[i];
}

size_t w32_handle_list(struct w32_process *p, uint32_t *out, size_t max)
{
    size_t n = 0;
    for (size_t i = 3; i < W32_MAX_HANDLES; i++)
        if (p->handles[i].type != WH_FREE) {
            if (n < max)
                out[n] = HANDLE_BASE + (uint32_t)i * 4;
            n++;
        }
    return n;
}

HANDLE w32_std_handle(int which)
{
    return (HANDLE)(uintptr_t)(HANDLE_BASE + (uintptr_t)which * 4);
}

/* GetStdHandle: a windowed program started without redirection has no standard handles, as on Windows (some
   programs take a handle there as a sign they run on a console, without windows) */
HANDLE w32_program_std_handle(int which)
{
    if (w32->gui_app && w32->handles[which].type == (enum w32_object_type)(WH_STDIN + which)) {
        struct stream *s = which == 0 ? w32->ctx->in : which == 1 ? w32->ctx->out : w32->ctx->err;
        if (!s || s == stream_null() || stream_is_console(s))
            return NULL;
    }
    return w32_std_handle(which);
}

void w32_object_release(struct w32_object *o)
{
#ifdef __x86_64__
    if (o->flt_file)
        w32_flt_close(o); /* the minifilters' cleanup and close, before the file goes */
    if (o->type == WH_FLTPORT)
        ntk_port_close((int)o->value);
#endif
    if (o->type == WH_WFP)
        wfp_session_close(o->value); /* a dynamic session's filters go with it */
    if (o->file)
        vfs_close(o->file);
    if (o->delete_on_close && o->path) {
        w32_fcache_forget(o->path);
        vfs_unlink(o->path);
    }
    o->delete_on_close = false;
    if (o->find)
        w32_find_free(o->find);
    kfree(o->path);
    o->path = NULL;
    if (o->type == WH_PIPE)
        w32_pipe_release(o);
#ifdef __x86_64__
    if (o->type == WH_KDEV)
        ntk_close((int)o->value);
#endif
    if (o->section)
        w32_section_release(o->section);
    o->section = NULL;
    if (o->child)
        w32_child_release(o->child);
    o->child = NULL;
    kfree(o->port);
    o->port = NULL;
    if (o->sync && --o->sync->refs == 0)
        kfree(o->sync);
    o->sync = NULL;
    w32_reg_key_unref(o->key);
    o->key = NULL;
    o->due = 0;
    o->type = WH_FREE;
    o->file = NULL;
    o->find = NULL;
}

bool w32_handle_close(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o)
        return false;
    if (--o->refs > 0)
        return true;
    if (o->type == WH_PIPE || o->type == WH_KDEV)
        w32_io_drop(h);
#ifdef __x86_64__
    if (o->type == WH_FLTPORT)
        w32_fltport_closed(h);
#endif
    w32_object_release(o);
    return true;
}

bool w32_object_clone(struct w32_object *dst, struct w32_object *src)
{
    if (src->type == WH_FIND || src->type == WH_PORT || src->type == WH_THREAD || src->type == WH_FREE ||
        src->type == WH_WFP ||
        src->type <= WH_STDERR)
        return false;
    bool sync = src->type == WH_EVENT || src->type == WH_MUTEX || src->type == WH_SEMAPHORE;
    if (sync && !src->sync) {
        if (!(src->sync = kzalloc(sizeof(*src->sync))))
            return false;
        *src->sync = (struct w32_sync){1, src->value, src->owner};
    }
    if (sync)
        src->sync->refs++;
    *dst = *src;
    dst->refs = 1;
    w32_reg_key_ref(dst->key);
    dst->name_serial = 0;
    dst->delete_on_close = false;
    dst->path = src->path ? kstrdup(src->path) : NULL;
    dst->file = NULL;
    dst->flt_file = 0;
    if (src->file) {
        if (!src->path || vfs_open(src->path, src->file->flags & ~(unsigned)(VFS_CREATE | VFS_TRUNC), &dst->file)) {
            kfree(dst->path);
            return false;
        }
        vfs_seek(dst->file, (long)src->file->pos, VFS_SEEK_SET);
    }
    if (src->type == WH_PIPE && !w32_pipe_clone(dst)) {
        if (dst->file)
            vfs_close(dst->file);
        kfree(dst->path);
        return false;
    }
    if (dst->section)
        w32_section_retain(dst->section);
    if (dst->child)
        dst->child->refs++;
    return true;
}

struct w32_inherit *w32_inherit_collect(const HANDLE *list, int count)
{
    int n = 0;
    for (int i = 3; i < W32_MAX_HANDLES; i++)
        if (w32->handles[i].type != WH_FREE)
            n++;
    struct w32_inherit *in = kzalloc(sizeof(*in) + (size_t)n * sizeof(in->items[0]));
    if (!in)
        return NULL;
    for (int i = 3; i < W32_MAX_HANDLES && in->count < n; i++) {
        HANDLE h = (HANDLE)(uintptr_t)(HANDLE_BASE + (uintptr_t)i * 4);
        struct w32_object *o = &w32->handles[i];
        bool wanted = list ? false : o->inherit;
        for (int k = 0; list && k < count; k++)
            wanted |= list[k] == h;
        if (wanted && o->type != WH_FREE && w32_object_clone(&in->items[in->count].object, o))
            in->items[in->count++].index = (uint32_t)i;
    }
    return in;
}

HANDLE w32_inheritable(HANDLE h, const void *sa)
{
    struct w32_object *o = w32_handle_get(h);
    if (o && sa)
        o->inherit = ((const uint32_t *)sa)[w32->win64 ? 4 : 2] != 0;
    return h;
}

void w32_inherit_free(struct w32_inherit *in)
{
    for (int i = 0; in && i < in->count; i++)
        if (in->items[i].object.type != WH_FREE)
            w32_object_release(&in->items[i].object);
    kfree(in);
}

static void install_inherited(struct w32_inherit *in)
{
    for (int i = 0; in && i < in->count; i++) {
        uint32_t index = in->items[i].index;
        if (index < W32_MAX_HANDLES && w32->handles[index].type == WH_FREE) {
            w32->handles[index] = in->items[i].object;
            memset(&in->items[i].object, 0, sizeof(in->items[i].object));
        }
    }
    w32_inherit_free(in);
}

HANDLE w32_handle_put(struct w32_process *p, struct w32_object *o)
{
    for (int i = 3; i < W32_MAX_HANDLES; i++)
        if (p->handles[i].type == WH_FREE) {
            if (!w32_object_clone(&p->handles[i], o))
                return NULL;
            return (HANDLE)(uintptr_t)(HANDLE_BASE + i * 4);
        }
    return NULL;
}

int w32_path(const char *win, char *out, size_t cap)
{
    return winpath_to_vfs(w32->cwd, win, out, cap);
}

void w32_path_to_win(const char *vfs_path, char *out, size_t cap)
{
    winpath_from_vfs(vfs_path, out, cap);
}

void w32_console_write_raw(int kind, const char *s, size_t n)
{
    struct stream *out = kind == WH_STDERR ? w32->ctx->err : w32->ctx->out;
    if (stream_is_console(out)) {
        w32_console_scan(s, n);
        uint8_t saved = con_attr();
        con_set_attr(w32->console_attr);
        con_write(s, n);
        con_set_attr(saved);
        return;
    }
    size_t start = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\r') {
            stream_write(out, s + start, i - start);
            start = i + 1;
        }
    }
    stream_write(out, s + start, n - start);
}

void w32_console_write(int kind, const char *s, size_t n)
{
    struct stream *out = kind == WH_STDERR ? w32->ctx->err : w32->ctx->out;
    int cp = w32->output_cp;
    if (cp == codepage_current() || !stream_is_console(out)) {
        w32_console_write_raw(kind, s, n);
        return;
    }
    char buf[256];
    WCHAR wide[128];
    while (n) {
        size_t chunk = MIN(n, ARRAY_SIZE(wide));
        if (cp == 65001)
            while (chunk < n && chunk > 1 && ((uint8_t)s[chunk] & 0xc0) == 0x80)
                chunk--;
        size_t wn = w32_cp_to_wide(s, (int)chunk, wide, ARRAY_SIZE(wide), cp);
        size_t bn = w32_wide_to_cp(wide, (int)MIN(wn, ARRAY_SIZE(wide)), buf, sizeof(buf), 1);
        w32_console_write_raw(kind, buf, MIN(bn, sizeof(buf)));
        s += chunk;
        n -= chunk;
    }
}

static W32_STATE char line_buffer[1024];
static W32_STATE size_t line_len, line_pos;

long w32_console_read(char *buf, size_t n)
{
    struct stream *in = w32->ctx->in;
    if (!stream_is_console(in))
        return stream_read(in, buf, n);
    size_t answered = w32_console_reply_take(buf, n);
    if (answered)
        return (long)answered;
    if (!(w32->input_mode & 0x2)) /* ENABLE_LINE_INPUT off */
        return (long)w32_console_read_raw(buf, (DWORD)n);
    if (line_pos >= line_len) {
        long got = stream_getline(in, line_buffer, sizeof(line_buffer) - 2);
        if (input_break_pending() && !w32->detached) {
            w32->exiting = true;
            w32_exit(STATUS_CONTROL_C_EXIT);
        }
        if (got < 0)
            return 0;
        line_buffer[got++] = '\r';
        line_buffer[got++] = '\n';
        line_len = (size_t)got;
        line_pos = 0;
    }
    size_t k = MIN(n, line_len - line_pos);
    memcpy(buf, line_buffer + line_pos, k);
    line_pos += k;
    return (long)k;
}

#ifndef __x86_64__
uint32_t w32_call(void *fn, int argc, const uint32_t *args)
{
    if (!w32->jump.active)
        return arch_w32_call(fn, argc, args, w32->stack + w32->stack_size - (w32->win64 ? 4096 : 16), &w32->jump);
    typedef uint32_t WINAPI (*f0)(void);
    typedef uint32_t WINAPI (*f1)(uint32_t);
    typedef uint32_t WINAPI (*f2)(uint32_t, uint32_t);
    typedef uint32_t WINAPI (*f3)(uint32_t, uint32_t, uint32_t);
    typedef uint32_t WINAPI (*f4)(uint32_t, uint32_t, uint32_t, uint32_t);
    switch (argc) {
    case 0: return ((f0)fn)();
    case 1: return ((f1)fn)(args[0]);
    case 2: return ((f2)fn)(args[0], args[1]);
    case 3: return ((f3)fn)(args[0], args[1], args[2]);
    default: return ((f4)fn)(args[0], args[1], args[2], args[3]);
    }
}
#endif

void w32_run_atexit(void)
{
    while (w32->atexit_count > 0) {
        void (*fn)(void) = w32->atexit_fns[--w32->atexit_count];
        W32_CALL(void (*)(void), fn);
    }
}

bool w32_in_program(void)
{
    return w32 && w32->jump.active;
}

void w32_exit(uint32_t code)
{
    if (code && !w32->exiting)
        w32_trace_dump();
    w32->exiting = true;
    w32->exit_code = code;
#ifdef __x86_64__
    w32_cpu_recall_process(w32); /* a process that ends stops its other threads at once */
#endif
    if (w32->jump.active)
        arch_w32_abort(&w32->jump, code);
    panic("win32: exit outside of program context");
}

static const char *fault_name(int vector)
{
    switch (vector) {
    case 0: return "integer division by zero";
    case 3: return "breakpoint";
    case 6: return "illegal instruction";
    case 13: return "general protection fault";
    case 14: return "access violation";
    case 16: return "floating point error";
    case 19: return "SIMD floating point error";
    default: return "CPU exception";
    }
}

static void where(struct w32_process *p, uint32_t a, char *out, size_t cap);

static void on_fault(int vector, uint32_t eip, uint32_t address)
{
    if (!w32 || !w32->jump.active)
        return;
    w32_trace_dump();
    uint32_t r[8];
    arch_fault_registers(r);
    klog("win32: fault %d in %s thread %u at %08x eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x",
         vector, w32->parent ? "child" : "main", w32->current ? w32->current->id : 0, eip, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
#ifdef __x86_64__
    extern const void *w32_gate_current;
    if (w32_gate_current)
        klog("win32:   inside built-in %08x", (uint32_t)(uintptr_t)w32_gate_current);
#endif
    uint32_t fp = r[6];
    for (int i = 0; i < 16 && fp >= VMM_USER_START && (fp >= 0xc0000000u ? fp < 0xfff00000u : vmm_mapped(fp + 4)); i++) {
        char at[96];
        where(w32, ((uint32_t *)fp)[1], at, sizeof(at));
        klog("win32:   called from %s", at);
        fp = ((uint32_t *)fp)[0];
    }
    char where[96] = "";
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (!img->builtin && eip >= img->base && eip - img->base < img->size)
            ksnprintf(where, sizeof(where), " (%s+0x%x)", img->name, eip - img->base);
    /* a jump to nowhere left no frame chain: the return addresses still on the stack tell where it came from */
    for (uint32_t sp = r[7] - 16, i = 0; i < (w32->win64 ? 600u : 24u) && (sp >= 0xc0000000u ? sp < 0xfff00000u : vmm_mapped(sp)); i++, sp += 4) {
        uint32_t v = *(uint32_t *)sp;
        for (struct w32_image *img = w32->images; img; img = img->next)
            if (!img->builtin && v >= img->base && v - img->base < img->size)
                klog("win32:   stack %08x: %s+0x%x", sp, img->name, v - img->base);
    }
    if (eip < 0x10000 && (r[7] >= 0xc0000000u ? r[7] < 0xfff00000u - 32 : vmm_mapped(r[7] - 48) && vmm_mapped(r[7] + 28))) {
        for (int row = -12; row < 8; row += 4) {
            const uint32_t *s = (const uint32_t *)(uintptr_t)(r[7] + row * 4);
            klog("win32:   stack %08x: %08x %08x %08x %08x", r[7] + row * 4, s[0], s[1], s[2], s[3]);
        }
    }
    uint64_t pc = (uint64_t)arch_fault_rip_high() << 32 | eip, at = (uint64_t)arch_fault_address_high() << 32 | address;
    if (vector == 14)
        ksnprintf(w32->message, sizeof(w32->message), "crashed: %s at 0x%08llx%s (address 0x%08llx)", fault_name(vector),
                  pc, where, at);
    else
        ksnprintf(w32->message, sizeof(w32->message), "crashed: %s at 0x%08llx%s", fault_name(vector), pc, where);
    uint32_t code = vector == 0 ? 0xc0000094u : vector == 6 ? 0xc000001du : vector == 3 ? 0x80000003u
                  : vector == 16 || vector == 19 ? 0xc0000090u : STATUS_ACCESS_VIOLATION;
    w32->exiting = true;
    w32->exit_code = code;
    arch_w32_abort(&w32->jump, code);
}

static void on_tick(uint32_t eip)
{
    static unsigned ticks;
    if (!w32 || !w32->jump.active || eip < VMM_USER_START || eip >= VMM_USER_END)
        return;
    ticks++;
    if (w32->current)
        w32->current->user_eip = eip;
    if (ticks % 32 == 0) {
        input_poll();
        if (input_break_pending()) {
            w32->exiting = true;
            w32->exit_code = STATUS_CONTROL_C_EXIT;
            arch_w32_abort(&w32->jump, STATUS_CONTROL_C_EXIT);
        }
        if (input_info_take())
            w32_dump_status();
    }
    w32_kuser_update();
    if (ticks % 4 == 0)
        w32_signal_tick();
    /* Packets are picked up here too while a program computes (only program code is interrupted, so the network
       code is never in the middle of something); the thread waiting for them runs next. */
    uint32_t seen = net_activity();
    net_poll();
#ifdef __x86_64__
    if (ticks % 10 == 0)
        w32_cpu_rotate();
    if (w32_cpu_offload())
        return; /* the current thread's code goes on on another processor */
#endif
    if (ticks % 10 == 0 || net_activity() != seen)
        w32_preempt();
    else if (ticks % 2 == 0 && hal_input_pending())
        w32_input_boost();
    else
        w32_urgent_turn();
}

#ifdef __x86_64__
static void on_cpu_back(uint32_t eip)
{
    if (w32 && w32->jump.active && eip >= VMM_USER_START && eip < VMM_USER_END)
        w32_cpu_back();
}
#endif

static bool needs_quotes(const char *s)
{
    if (!*s)
        return true;
    for (; *s; s++)
        if (*s == ' ' || *s == '\t' || *s == '"')
            return true;
    return false;
}

/* Chromium's GPU process needs Direct3D: a Chromium-family browser (and Steam's CEF browser, steamwebhelper.exe)
   started as a browser gets the switches that keep the GPU work in the browser process. Its sandbox runs as on
   Windows: restricted and AppContainer tokens, job objects and the broker patching the child's ntdll stubs. */
static const char *const chromium_switches[] = {"--test-type", "--in-process-gpu", "--disable-gpu",
                                                "--disable-software-rasterizer", "--no-first-run",
                                                "--no-default-browser-check"};

/* Its child processes quit when the browser has not connected to them within 15 seconds; a busy machine (or one
   without hardware virtualization) needs longer, or the network service dies and pages never load. */
static const char *const chromium_child_switches[] = {"--ipc-connection-timeout=600"};

static bool has_arg(struct exec_ctx *ctx, const char *arg, size_t n)
{
    for (int i = 1; i < ctx->argc; i++)
        if (!strncmp((const char *)(uintptr_t)ctx->argv[i], arg, n))
            return true;
    return false;
}

static int command_args(struct exec_ctx *ctx, const char **list)
{
    int n = 0;
    const char *exe = path_basename(ctx->path);
    UNUSED(exe);
    bool chrome = w32->engine == W32_ENGINE_CHROMIUM;
    bool child = has_arg(ctx, "--type=", 7);
    if (chrome && !child)
        for (size_t i = 0; i < ARRAY_SIZE(chromium_switches); i++) {
            /* with "w32d3d11 on" it draws through ANGLE on Direct3D 11 */
            if (w32_d3d11_chromium() && !strncmp(chromium_switches[i], "--disable-", 10))
                continue;
            if (!has_arg(ctx, chromium_switches[i], strlen(chromium_switches[i]) + 1))
                list[n++] = chromium_switches[i];
        }
    if (chrome && child && !has_arg(ctx, "--ipc-connection-timeout", 24))
        for (size_t i = 0; i < ARRAY_SIZE(chromium_child_switches); i++)
            list[n++] = chromium_child_switches[i];
    for (int i = 1; i < ctx->argc; i++)
        list[n++] = (const char *)(uintptr_t)ctx->argv[i];
    return n;
}

static void build_command_line(struct exec_ctx *ctx)
{
    const char **list = w32_zalloc(sizeof(char *) * (size_t)(ctx->argc + ARRAY_SIZE(chromium_switches) + 1));
    int count = list ? command_args(ctx, list) : 0;
    size_t cap = PATH_MAX_LEN + 16;
    for (int i = 0; i < count; i++)
        cap += strlen(list[i]) * 2 + 3;
    char *line = w32_alloc(cap);
    char exe[PATH_MAX_LEN];
    w32_path_to_win(ctx->path, exe, sizeof(exe));
    w32->argc = count + 1;
    w32->argv = w32_zalloc(sizeof(char *) * (size_t)(w32->argc + 1));
    w32->argv[0] = w32_strdup(exe);
    ksnprintf(line, cap, "\"%s\"", exe);
    for (int i = 0; i < count; i++) {
        const char *arg = list[i];
        w32->argv[i + 1] = w32_strdup(arg);
        str_append(line, " ", cap);
        if (!needs_quotes(arg)) {
            str_append(line, arg, cap);
            continue;
        }
        str_append(line, "\"", cap);
        for (const char *p = arg; *p; p++) {
            if (*p == '"')
                str_append(line, "\\", cap);
            char ch[2] = {*p, 0};
            str_append(line, ch, cap);
        }
        str_append(line, "\"", cap);
    }
    w32_free(list);
    w32->cmdline = line;
    w32->cmdline_w = w32_widen(line);
    const char *type = strstr(line, "--type=");
    if (type) {
        str_copy(w32->tag, type + 7, sizeof(w32->tag));
        char *end = strchr(w32->tag, ' ');
        if (end)
            *end = 0;
    }
    w32->wargv = w32_zalloc(sizeof(WCHAR *) * (size_t)(w32->argc + 1));
    for (int i = 0; i < w32->argc; i++)
        w32->wargv[i] = w32_widen(w32->argv[i]);
}

static bool env_has(const char *block, const char *line)
{
    size_t key = (size_t)(strchr(line, '=') - line) + 1;
    for (const char *p = block; *p; p += strlen(p) + 1)
        if (!strncmp(p, line, key))
            return true;
    return false;
}

/* extra: "NAME=value\n" lines the engine needs, added unless the parent already set them */
static void inherit_environment(const char *src, const char *extra)
{
    size_t len = 0;
    int count = 0;
    while (src[len]) {
        len += strlen(src + len) + 1;
        count++;
    }
    char *block = w32_zalloc(len + strlen(extra) + 2);
    memcpy(block, src, len);
    for (const char *p = extra; *p;) {
        const char *nl = strchr(p, '\n');
        char line[96];
        str_copy(line, p, MIN((size_t)(nl - p) + 1, sizeof(line)));
        if (!env_has(block, line)) {
            memcpy(block + len, line, strlen(line) + 1);
            len += strlen(line) + 1;
            count++;
        }
        p = nl + 1;
    }
    w32->env_block = block;
    w32->environ = w32_zalloc(sizeof(char *) * (size_t)(count + 1));
    w32->wenviron = w32_zalloc(sizeof(WCHAR *) * (size_t)(count + 1));
    int n = 0;
    for (char *p = block; *p && n < count; p += strlen(p) + 1, n++) {
        w32->environ[n] = p;
        w32->wenviron[n] = w32_widen(p);
    }
    size_t wn = w32_cp_to_wide(block, (int)len + 1, NULL, 0, 1);
    w32->env_block_w = w32_alloc((wn + 1) * sizeof(WCHAR));
    w32_cp_to_wide(block, (int)len + 1, w32->env_block_w, wn, 1);
    w32->env_block_w[wn] = 0;
}

static void build_environment(struct exec_ctx *ctx)
{
    const char *extra = w32_engine_environment(w32->engine);
    if (ctx->env && ctx->env[0]) {
        inherit_environment(ctx->env, extra);
        return;
    }
    struct shell *sh = ctx->sh;
    const char *user = sh_get(sh, "USER") ? sh_get(sh, "USER") : "root";
    const char *host = sh_get(sh, "HOSTNAME") ? sh_get(sh, "HOSTNAME") : "synth";
    char defaults[1536];
    ksnprintf(defaults, sizeof(defaults),
              "ALLUSERSPROFILE=C:\\ProgramData\n"
              "APPDATA=C:\\Users\\%s\\AppData\\Roaming\n"
              "COMPUTERNAME=%s\n"
              "ComSpec=C:\\Windows\\System32\\cmd.exe\n"
              "HOMEDRIVE=C:\n"
              "HOMEPATH=\\Users\\%s\n"
              "LOCALAPPDATA=C:\\Users\\%s\\AppData\\Local\n"
              "NUMBER_OF_PROCESSORS=%u\n"
              "OS=Windows_NT\n"
              "PATH=C:\\Windows\\System32;C:\\Windows;C:\\Program Files\n"
              "PATHEXT=.COM;.EXE;.BAT;.CMD\n"
              "PROCESSOR_ARCHITECTURE=x86\n"
              "ProgramData=C:\\ProgramData\n"
              "ProgramFiles=C:\\Program Files\n"
              "SystemDrive=C:\n"
              "SystemRoot=C:\\Windows\n"
              "GOOGLE_API_KEY=no\n"
              "GOOGLE_DEFAULT_CLIENT_ID=no\n"
              "GOOGLE_DEFAULT_CLIENT_SECRET=no\n"
              "TEMP=C:\\Windows\\Temp\n"
              "TMP=C:\\Windows\\Temp\n"
              "USERNAME=%s\n"
              "USERPROFILE=C:\\Users\\%s\n"
              "windir=C:\\Windows\n"
              "SYNTHOS=%s\n%s%s",
              user, host, user, user, (unsigned)w32_cpus(), user, user, SYNTH_VERSION,
              w32_wow64() ? "PROCESSOR_ARCHITEW6432=AMD64\nProgramFiles(x86)=C:\\Program Files (x86)\n"
                            "ProgramW6432=C:\\Program Files\n"
                          : "",
              extra);
    size_t cap = strlen(defaults) + 2;
    for (size_t i = 0; i < sh->vars.count; i++)
        cap += strlen(sh->vars.items[i].key) + strlen(sh->vars.items[i].value) + 2;
    char *block = w32_zalloc(cap);
    size_t len = 0;
    int count = 0;
    for (const char *p = defaults; *p;) {
        const char *nl = strchr(p, '\n');
        memcpy(block + len, p, (size_t)(nl - p));
        len += (size_t)(nl - p) + 1;
        count++;
        p = nl + 1;
    }
    static const char *const skip = "PATH,PATHEXT,PROMPT,PROMPT2,HOME,USER,HOSTNAME,PWD,OLDPWD,SHELL,OS";
    for (size_t i = 0; i < sh->vars.count; i++) {
        const char *k = sh->vars.items[i].key;
        if (str_in_list(k, skip) || strchr(k, '='))
            continue;
        len += (size_t)ksnprintf(block + len, cap - len, "%s=%s", k, sh->vars.items[i].value) + 1;
        count++;
    }
    block[len] = 0;
    w32->env_block = block;
    w32->environ = w32_zalloc(sizeof(char *) * (size_t)(count + 1));
    w32->wenviron = w32_zalloc(sizeof(WCHAR *) * (size_t)(count + 1));
    int n = 0;
    for (char *p = block; *p && n < count; p += strlen(p) + 1, n++) {
        w32->environ[n] = p;
        w32->wenviron[n] = w32_widen(p);
    }
    size_t wn = w32_cp_to_wide(block, (int)len + 1, NULL, 0, 1);
    w32->env_block_w = w32_alloc((wn + 1) * sizeof(WCHAR));
    w32_cp_to_wide(block, (int)len + 1, w32->env_block_w, wn, 1);
    w32->env_block_w[wn] = 0;
}

static void put32(uint8_t *base, uint32_t off, uint32_t v)
{
    memcpy(base + off, &v, 4);
}

static void put_unicode_string(uint8_t *base, uint32_t off, const WCHAR *s)
{
    uint16_t len = (uint16_t)(w32_wcslen(s) * 2);
    memcpy(base + off, &len, 2);
    uint16_t max = (uint16_t)(len + 2);
    memcpy(base + off + 2, &max, 2);
    put32(base, off + 4, (uint32_t)s);
}

/* KUSER_SHARED_DATA: programs (Go's runtime, ntdll) read the clocks and the version straight from this page */
#define KUSER 0x7ffe0000u

static void ksystem_time(uint8_t *at, uint64_t v)
{
    volatile uint32_t *t = (volatile uint32_t *)at;
    t[2] = (uint32_t)(v >> 32);
    t[0] = (uint32_t)v;
    t[1] = (uint32_t)(v >> 32);
}

void w32_kuser_update(void)
{
    uint8_t *k = w32 ? w32->kuser : NULL;
    if (!k)
        return;
    uint64_t ms = hal_ticks_ms();
    ksystem_time(k + 0x08, ms * 10000ull);
    ksystem_time(k + 0x14, ((uint64_t)time_now() + 11644473600ull) * 10000000ull + ms % 1000 * 10000ull);
    ksystem_time(k + 0x320, ms);
    put32(k, 0x00, (uint32_t)ms);
}

static void kuser_map(void)
{
    uint8_t *k = (uint8_t *)(uintptr_t)w32_vm_alloc_at(KUSER, 4096);
    if (!k || vmm_commit_range(KUSER, 4096))
        return;
    put32(k, 0x04, 1u << 24);
    put32(k, 0x26c, 10);
    put32(k, 0x270, 0);
    put32(k, 0x260, 19045);
    k[0x274 + 6] = 1;
    k[0x274 + 10] = 1;
    k[0x274 + 13] = 1;
    w32->kuser = k;
    w32_kuser_update();
}

static bool build_teb_peb(void)
{
    w32->teb = heap_alloc_aligned(&w32->heap, 4096, 4096);
    w32->peb = heap_alloc_aligned(&w32->heap, 4096, 4096);
    uint8_t *params = w32_zalloc(0x300);
    uint8_t *ldr = w32_zalloc(0x40);
    uint8_t *loader_lock = w32_zalloc(0x18);
    uint32_t *heaps = w32_zalloc(16 * 4);
    if (!w32->teb || !w32->peb || !params || !ldr || !loader_lock || !heaps)
        return false;
    memset(w32->teb, 0, 4096);
    memset(w32->peb, 0, 4096);
    put32(loader_lock, 0x04, 0xffffffffu);
    heaps[0] = (uint32_t)&w32->heap;
    uint32_t stack_top = (uint32_t)w32->stack + w32->stack_size;
    put32(w32->teb, 0x00, 0xffffffffu);
    put32(w32->teb, 0x04, stack_top);
    put32(w32->teb, 0x08, (uint32_t)w32->stack);
    put32(w32->teb, 0x18, (uint32_t)w32->teb);
    put32(w32->teb, 0x20, w32_current_pid());
    put32(w32->teb, 0x24, 0x104);
    put32(w32->teb, 0x30, (uint32_t)w32->peb);

    for (uint32_t off = 0x0c; off <= 0x1c; off += 8) {
        put32(ldr, off, (uint32_t)(ldr + off));
        put32(ldr, off + 4, (uint32_t)(ldr + off));
    }
    put32(ldr, 0x00, 0x30);
    put32(ldr, 0x04, 1);
    put32(w32->peb, 0x0c, (uint32_t)ldr);
    put32(w32->peb, 0x10, (uint32_t)params);
    put32(w32->peb, 0x18, (uint32_t)&w32->heap);
    put32(w32->peb, 0x64, w32_cpus());
    put32(w32->peb, 0x88, 1);
    put32(w32->peb, 0x8c, 16);
    put32(w32->peb, 0x90, (uint32_t)heaps);
    put32(w32->peb, 0xa0, (uint32_t)loader_lock);
    put32(w32->peb, 0xa4, 10);
    put32(w32->peb, 0xa8, 0);
    put32(w32->peb, 0xac, 19045);
    put32(w32->peb, 0xb0, 2);

    put32(params, 0x00, 0x300);
    put32(params, 0x04, 0x300);
    put32(params, 0x08, 1);
    char exe[PATH_MAX_LEN];
    w32_path_to_win(w32->ctx->path, exe, sizeof(exe));
    put_unicode_string(params, 0x38, w32_widen(exe));
    put_unicode_string(params, 0x40, w32->cmdline_w);
    put32(params, 0x48, (uint32_t)w32->env_block_w);
    arch_w32_set_teb((uint32_t)w32->teb);
    return true;
}


static bool image_win64;
static int long_users;

static bool file_is_pe64(const char *path)
{
    struct file *f;
    if (vfs_open(path, VFS_READ, &f) != 0)
        return false;
    uint8_t *head = kmalloc(4096);
    long n = head ? vfs_read(f, head, 4096) : -1;
    vfs_close(f);
    bool pe64 = n > 0 && w32_is_pe64(head, (size_t)n);
    kfree(head);
    return pe64;
}

static void cleanup(void)
{
#ifdef __x86_64__
    w32_cpu_recall_process(w32);
#endif
    w32_winsock_cleanup();
    w32_inet_cleanup();
#if CONFIG_GUI
    w32_gui_cleanup();
#endif
    for (int i = 0; i < W32_MAX_HANDLES; i++)
        if (w32->handles[i].type != WH_FREE)
            w32_handle_close((HANDLE)(uintptr_t)(HANDLE_BASE + i * 4));
    w32_registry_flush();
#ifdef SYNTH_X32
    w32_d3d_cleanup();
#endif
    w32_vm_cleanup();
    w32_unload_all();
    vmm_release(w32->arena_base, w32->arena_size);
    vmm_space_set_commit(0, 0);
    kfree_pages(w32->stack);
    w32->stack = NULL;
}

static long read_head(const char *path, uint8_t *head, size_t cap);

static bool gui_subsystem(const char *path)
{
    uint8_t head[512];
    long n = read_head(path, head, sizeof(head));
    uint32_t pe = n >= 64 ? (uint32_t)head[0x3c] | (uint32_t)head[0x3d] << 8 : 0;
    return pe && pe + 24 + 70 <= (uint32_t)n && head[pe + 24 + 68] == 2;
}

static int run(struct exec_ctx *ctx)
{
    w32->ctx = ctx;
    w32->win64 = image_win64;
    w32->gui_app = gui_subsystem(ctx->path);
    if (w32->win64 && !arch_long_supported()) {
        ksnprintf(w32->message, sizeof(w32->message), "is a 64-bit program and this processor has no 64-bit mode");
        return 1;
    }
    str_copy(w32->cwd, ctx->cwd ? ctx->cwd : ctx->sh->cwd, sizeof(w32->cwd));
    w32->default_attr = theme_attr(ROLE_TEXT);
    w32->console_attr = w32->default_attr;
    w32->output_cp = w32->input_cp = codepage_current();
    w32->input_mode = 0x1f7;
    w32->output_mode = 0x7;
    w32->arena_base = ARENA_BASE;
    w32->arena_size = ARENA_HIGH_MAX;
    vmm_space_set_commit(ARENA_BASE, w32->arena_size);
    heap_create(&w32->heap, (void *)ARENA_BASE, w32->arena_size, false);

    w32->stack_size = STACK_SIZE;
    w32->stack = kmalloc_pages_uninit(w32->stack_size);
    for (int i = 0; i < 3; i++) {
        w32->handles[i].type = (enum w32_object_type)(WH_STDIN + i);
        w32->handles[i].refs = 1 << 20;
    }
    install_inherited(ctx->handles);
    ctx->handles = NULL;
    w32->engine = w32_browser_engine(ctx->path);
    build_command_line(ctx);
    build_environment(ctx);
    if (!w32->stack || !build_teb_peb() || (kuser_map(), w32_nt_stubs_map(), false) || !w32_threads_start() || (w32->win64 && !w64_setup()))
        return E_NOMEM;

    /* the loader reads the pages of cached images it maps, so they have to come in from the start */
    vmm_set_commit_hook(w32_vm_committed);
    vmm_set_map_hook(w32_vm_fault);
    int error = 0;
    struct w32_image *main = w32_load_main(ctx->path, &error);
    if (!main) {
        if (!w32->message[0])
            ksnprintf(w32->message, sizeof(w32->message), "cannot load program (Windows error %d)", error);
        return 1;
    }
    w32->main = main;
    put32(w32->peb, 0x08, main->base);
    bool entered_long = false;
    if (w32->win64) {
        if (!main->pe64) {
            ksnprintf(w32->message, sizeof(w32->message), "cannot mix 32-bit and 64-bit code");
            return 1;
        }
        w64_set_image(main->base);
        entered_long = true;
        if (!arch_long_enter()) {
            ksnprintf(w32->message, sizeof(w32->message), "cannot switch the processor to 64-bit mode");
            return 1;
        }
        long_users++;
    }

    arch_set_fault_handler(on_fault);
    arch_set_tick_hook(on_tick);
#ifdef __x86_64__
    arch_set_ap_hook(on_cpu_back);
    arch_set_break_hook(w32_cpu_call_done);
#endif
    /* CREATE_SUSPENDED: the image is mapped, nothing of it has run until the parent resumes the thread */
    if (w32->start_suspended && w32->current) {
        w32->current->suspended++;
        w32->parked = true;
        w32_block();
    }
    if (w32_init_modules() == 0 && !w32->exiting) {
        if (w32->win64)
            w64_setup_tls(main);
        else
            w32_tls_callbacks(main->base, 1);
    }
    uint32_t code = w32->exit_code;
    if (!w32->exiting) {
        code = w32->win64 ? w64_run_main(main->entry) : w32_call((void *)main->entry, 0, NULL);
        if (!w32->exiting)
            w32->exit_code = code;
    }
#ifdef __x86_64__
    w32_cpu_recall_process(w32);
#endif
    if (!w32->ring_next || w32->ring_next == w32) {
#ifdef __x86_64__
        arch_set_ap_hook(NULL);
        arch_set_break_hook(NULL);
#endif
        arch_set_tick_hook(NULL);
        arch_set_fault_handler(NULL);
    }
    if (w32->win64)
        w64_cleanup();
    /* 64-bit processes run side by side: long mode ends with the last of them */
    if (entered_long && --long_users == 0)
        arch_long_leave();
    if (w32->threads)
        arch_w32_set_teb((uint32_t)w32->threads->teb);
    w32_threads_end();
    return (int)w32->exit_code;
}

static bool pe_probe(const char *path, const uint8_t *head, size_t n)
{
    UNUSED(path);
    return w32_is_pe(head, n);
}

extern uint8_t __start_w32state[], __stop_w32state[];

#define KERNEL_STACK (64u * 1024)

struct kernel_call {
    uint32_t (*fn)(void *);
    void *arg;
};

uint32_t w32_kernel_call(uint32_t (*fn)(void *), void *arg)
{
    uint8_t *stack = kmalloc(KERNEL_STACK);
    if (!stack)
        return (uint32_t)E_NOMEM;
    uint32_t r = arch_call_on_stack(fn, arg, stack + KERNEL_STACK);
    kfree(stack);
    return r;
}

/* Programs started by the shell see it as their parent process. */
#define SHELL_PID 0x1000

static struct w32_process *ring;
static uint32_t next_pid = 0x2000;

static size_t state_size(void)
{
    return (size_t)(__stop_w32state - __start_w32state);
}

struct w32_object *w32_handle_get_in(struct w32_process *p, HANDLE h)
{
    uintptr_t v = (uintptr_t)h;
    if (!p || v < HANDLE_BASE || (v - HANDLE_BASE) % 4)
        return NULL;
    uintptr_t i = (v - HANDLE_BASE) / 4;
    if (i >= W32_MAX_HANDLES || p->handles[i].type == WH_FREE)
        return NULL;
    return &p->handles[i];
}

struct w32_process *w32_process_by_pid(uint32_t pid)
{
    struct w32_process *p = w32;
    do {
        if (p->child && p->child->pid == pid)
            return p;
        p = p->ring_next;
    } while (p && p != w32);
    return NULL;
}

uint32_t w32_current_pid(void)
{
    return w32 && w32->child ? w32->child->pid : 0x100;
}

static void where(struct w32_process *p, uint32_t a, char *out, size_t cap)
{
    for (struct w32_image *img = p->images; img; img = img->next)
        if (a >= img->base && a < img->base + img->size) {
            ksnprintf(out, cap, "%s+0x%x", img->name, a - img->base);
            return;
        }
    ksnprintf(out, cap, "0x%08x", a);
}

static const struct w32_image *code_image(struct w32_process *p, uint32_t a)
{
    for (const struct w32_image *img = p->images; img; img = img->next)
        if (!img->builtin && a >= img->base + 8 && a < img->base + img->size)
            return img;
    return NULL;
}

static bool after_call(struct w32_process *p, uint32_t a)
{
    if (!code_image(p, a) || !vmm_mapped(a - 8) || !vmm_mapped(a - 1))
        return false;
    const uint8_t *c = (const uint8_t *)(uintptr_t)a;
    return c[-5] == 0xe8 || (c[-6] == 0xff && (c[-5] & 0x38) == 0x10) || (c[-2] == 0xff && (c[-1] & 0xf8) == 0xd0) ||
           (c[-3] == 0xff && (c[-2] & 0x38) == 0x10);
}

/* Likely return addresses above where a waiting thread left program code: its call chain, read on demand. */
static int call_trail(struct w32_process *p, const struct w32_thread *t, uint32_t *out, int cap)
{
    if (!t->wait_caller || !t->wait_sp || t->done)
        return 0;
    struct vmm_space *old = vmm_space_current();
    if (p->space && p->space != old)
        vmm_space_switch(p->space);
    const uint32_t *sp = (const uint32_t *)(uintptr_t)t->wait_sp;
    const uint32_t *end = t->stack ? (const uint32_t *)(t->stack + t->stack_size) : sp + 4096;
    int k = 0;
    for (int n = 0; n < 4096 && sp < end && k < cap; n++, sp++)
        if (after_call(p, *sp))
            out[k++] = *sp;
    if (vmm_space_current() != old)
        vmm_space_switch(old);
    return k;
}

static struct shell *dump_sh;

static void dump_line(const char *line)
{
    if (dump_sh) {
        sh_puts(dump_sh, line);
        size_t n = strlen(line);
        klog("w32ps: %.*s", (int)(n && line[n - 1] == '\n' ? n - 1 : n), line);
    }
    else if (w32 && w32->ctx)
        w32_console_write(WH_STDERR, line, strlen(line));
    if (!dump_sh) {
        size_t n = strlen(line);
        klog("w32ps: %.*s", (int)(n && line[n - 1] == '\n' ? n - 1 : n), line);
    }
}

void w32_dump_status(void)
{
    char line[160], at[96];
    struct w32_process *p = ring;
    if (!p)
        return;
    struct vmm_space *old = vmm_space_current();
    do {
        /* names of recent calls can live in the process's own memory */
        if (p->space && vmm_space_current() != p->space)
            vmm_space_switch(p->space);
        ksnprintf(line, sizeof(line), "pid %u %s %s: %d live threads%s%s\n", p->child ? p->child->pid : 0,
                  p->main ? p->main->name : "?", p->tag, p->live_threads, p->frozen ? " frozen" : "",
                  p->dead ? " dead" : "");
        dump_line(line);
        struct w32_thread *t = p->threads;
        if (t)
            do {
                where(p, t->wait_caller, at, sizeof(at));
                char on[40] = "";
                if (t->wait.on && !t->done)
                    ksnprintf(on, sizeof(on), " on %p", (const void *)t->wait.on);
                ksnprintf(line, sizeof(line), "  tid %u %s%s from %s%s\n", t->id,
                          t->done ? "done" : t->waiting ? "waiting" : "running", t->suspended ? " suspended" : "", at,
                          on);
                dump_line(line);
                if (!t->waiting && t->user_eip) {
                    where(p, t->user_eip, at, sizeof(at));
                    ksnprintf(line, sizeof(line), "      at %s\n", at);
                    dump_line(line);
                }
                uint32_t trail[16];
                int n = !t->done ? call_trail(p, t, trail, 16) : 0;
                for (int k = 0; k < n; k++) {
                    where(p, trail[k], at, sizeof(at));
                    ksnprintf(line, sizeof(line), "      <- %s\n", at);
                    dump_line(line);
                }
                for (unsigned r = 0; r < 8; r++) {
                    const char *name = t->recent[(t->recent_pos + r) % 8];
                    if (name && !t->done) {
                        ksnprintf(line, sizeof(line), "      %s\n", name);
                        dump_line(line);
                    }
                }
            } while ((t = t->next) != p->threads);
    } while ((p = p->ring_next) && p != ring);
    if (vmm_space_current() != old)
        vmm_space_switch(old);
    w32_pipe_dump();
}

COMMAND(w32ps, NULL, "system", "w32ps", "list the running Windows processes and what each thread waits for")
{
    UNUSED(argc);
    UNUSED(argv);
    if (!ring) {
        sh_puts(sh, "no Windows programs are running\n");
        return 0;
    }
    dump_sh = sh;
    w32_dump_status();
    dump_sh = NULL;
    return 0;
}

struct w32_process *w32_ring_next(struct w32_process *p)
{
    return p ? p->ring_next : NULL;
}

static void ring_add(struct w32_process *p)
{
    if (!ring) {
        p->ring_next = p;
        ring = p;
        return;
    }
    p->ring_next = ring->ring_next;
    ring->ring_next = p;
}

static void ring_remove(struct w32_process *p)
{
    if (!ring || !p->ring_next)
        return;
    if (p->ring_next == p) {
        ring = NULL;
    } else {
        struct w32_process *q = ring;
        while (q->ring_next != p)
            q = q->ring_next;
        q->ring_next = p->ring_next;
        if (ring == p)
            ring = q;
    }
    p->ring_next = NULL;
}

void w32_process_enter(struct w32_process *p)
{
    if (p == w32)
        return;
    if (w32) {
        if (!w32->state)
            w32->state = kmalloc(state_size());
        if (w32->state)
            memcpy(w32->state, __start_w32state, state_size());
    }
    vmm_space_switch(p->space);
    if (p->state)
        memcpy(__start_w32state, p->state, state_size());
    w32 = p;
}

void w32_child_release(struct w32_child *c)
{
    if (c && --c->refs <= 0)
        kfree(c);
}

static void finish_child(struct w32_process *p, uint32_t code)
{
    w32_kick_all();
    if (p->child)
        klog("win32: pid %u %s exited with 0x%08x%s%s", p->child->pid, p->tag, code, p->message[0] ? ": " : "",
             p->message);
    if (p->child) {
        p->child->done = true;
        p->child->exit_code = code;
        p->child->proc = NULL;
        w32_child_release(p->child);
        p->child = NULL;
    }
    if (p->spawn_ctx) {
        struct exec_ctx *c = p->spawn_ctx;
        if (p->own_streams & 1)
            stream_close(c->in);
        if (p->own_streams & 2)
            stream_close(c->out);
        if (p->own_streams & 4)
            stream_close(c->err);
        p->own_streams = 0;
    }
    p->dead = true;
}

static void free_process(struct w32_process *p)
{
    w32_io_forget(p);
    ring_remove(p);
    vmm_space_destroy(p->space);
    kfree(p->boot_stack);
    kfree(p->boot);
    kfree(p->state);
    if (p->spawn_ctx) {
        for (int i = 0; i < p->spawn_ctx->argc; i++)
            kfree((void *)(uintptr_t)p->spawn_ctx->argv[i]);
        kfree(p->spawn_ctx->argv);
        kfree((char *)p->spawn_ctx->path);
        kfree((char *)p->spawn_ctx->env);
        kfree((char *)p->spawn_ctx->cwd);
        kfree(p->spawn_ctx);
    }
    kfree(p);
}

void w32_reap(void)
{
    bool again = true;
    while (again && ring) {
        again = false;
        struct w32_process *p = ring;
        do {
            if (p->dead && p != w32) {
                free_process(p);
                again = true;
                break;
            }
            p = p->ring_next;
        } while (p != ring);
    }
}

static void kill_process(struct w32_process *p, uint32_t code)
{
    struct w32_process *self = w32;
    w32_process_enter(p);
    w32->exiting = true;
    cleanup();
    w32_threads_end();
    finish_child(p, code);
    w32_process_enter(self);
}

static void kill_children(struct w32_process *parent)
{
    bool again = true;
    while (again) {
        again = false;
        for (struct w32_process *p = ring; p; p = p->ring_next) {
            if (p != parent && !p->dead && p->parent == parent) {
                kill_children(p);
                kill_process(p, 1);
                again = true;
                break;
            }
            if (p->ring_next == ring)
                break;
        }
    }
}

/* A program started from the desktop leaves its children running when it exits, as on Windows: browsers restart
   themselves and installers hand over to the installed program that way. */
static void orphan_children(struct w32_process *parent)
{
    for (struct w32_process *p = ring; p; p = p->ring_next) {
        if (p != parent && p->parent == parent)
            p->parent = NULL;
        if (p->ring_next == ring)
            break;
    }
}

void w32_terminate_child(struct w32_child *c, uint32_t code)
{
    if (!c || c->done || !c->proc)
        return;
    struct w32_process *p = c->proc;
    if (p == w32) {
        w32_exit(code);
        return;
    }
    kill_children(p);
    kill_process(p, code);
}

static int exit_status(int rc, bool started)
{
    if (!started)
        return rc;
    uint32_t code = (uint32_t)rc;
    return code <= 255 ? (int)code : (code & 0xff) ? (int)(code & 0xff) : 255;
}

static uint8_t *pristine_state;

static int run_process(struct exec_ctx *ctx)
{
    struct w32_process *parent = w32;
    struct w32_process *p = kzalloc(sizeof(*p));
    if (!p)
        return E_NOMEM;
    if (pristine_state)
        memcpy(__start_w32state, pristine_state, state_size());
    p->space = vmm_space_create();
    if (!p->space) {
        kfree(p);
        return E_NOMEM;
    }
    struct vmm_space *outer = vmm_space_current();
    p->parent = parent;
    p->parent_pid = parent && parent->child ? parent->child->pid : SHELL_PID;
    if ((p->child = kzalloc(sizeof(*p->child)))) {
        next_pid += 8;
        p->child->refs = 1;
        p->child->pid = next_pid;
        p->child->proc = p;
    }
    w32 = p;
    ring_add(p);
    vmm_space_switch(p->space);
    uint8_t saved_attr = con_attr();
    int rc = run(ctx);
    bool started = w32->main != NULL;
    con_set_attr(saved_attr);
    con_show_cursor(true);
    con_flush();
    if (w32->message[0])
        sh_error(ctx->sh, path_basename(ctx->path), "%s", w32->message);
    cleanup();
    kill_children(p);
    if (p->child) {
        p->child->done = true;
        p->child->exit_code = (uint32_t)w32->exit_code;
        p->child->proc = NULL;
        w32_child_release(p->child);
        p->child = NULL;
    }
    vmm_space_switch(outer);
    w32_io_forget(p);
    ring_remove(p);
    w32 = parent;
    w32_reap();
    vmm_space_destroy(p->space);
    kfree(p->state);
    kfree(p);
    line_len = line_pos = 0;
    return exit_status(rc, started);
}

static int run_nested(struct exec_ctx *ctx)
{
    struct w32_process *parent = w32;
    uint8_t *state = kmalloc(state_size());
    if (!state)
        return E_NOMEM;
    memcpy(state, __start_w32state, state_size());
    uint16_t fpu_cw;
    __asm__ volatile("fnstcw %0" : "=m"(fpu_cw));
#ifdef __x86_64__
    w32_cpu_recall_process(parent);
#endif
    parent->frozen = true;
    int rc = run_process(ctx);
    parent->frozen = false;
    memcpy(__start_w32state, state, state_size());
    kfree(state);
    __asm__ volatile("fldcw %0" : : "m"(fpu_cw));
    w32 = parent;
    arch_w32_set_teb((uint32_t)parent->teb);
    if (parent->teb64)
        arch_w64_set_teb((uint32_t)parent->teb64);
    arch_set_fault_handler(on_fault);
    arch_set_tick_hook(on_tick);
#ifdef __x86_64__
    arch_set_ap_hook(on_cpu_back);
    arch_set_break_hook(w32_cpu_call_done);
#endif
    return rc;
}

#define BOOT_STACK (64u * 1024)

static void child_entry(void)
{
    struct w32_process *p = w32;
    arch_set_irq_depth(0);
    image_win64 = file_is_pe64(p->spawn_ctx->path);
    int rc = run(p->spawn_ctx);
    bool started = w32->main != NULL;
    if (w32->message[0])
        stream_printf(p->spawn_ctx->err, "%s: %s\n", path_basename(p->spawn_ctx->path), w32->message);
    cleanup();
    if (p->detached)
        orphan_children(p);
    else
        kill_children(p);
    /* the parent reads the whole 32-bit code (GetExitCodeProcess), not a shell status */
    finish_child(p, started ? (uint32_t)rc : (uint32_t)exit_status(rc, started));
    w32_leave_forever();
}

bool w32_spawn_suspended;

struct w32_child *w32_spawn_async(struct exec_ctx *ctx, unsigned own)
{
    struct w32_process *p = kzalloc(sizeof(*p));
    struct w32_child *c = kzalloc(sizeof(*c));
    struct w32_thread *boot = kzalloc(sizeof(*boot));
    uint8_t *stack = kmalloc(BOOT_STACK);
    uint8_t *state = kmalloc(state_size());
    struct vmm_space *space = vmm_space_create();
    if (!p || !c || !boot || !stack || !state || !space) {
        kfree(p);
        kfree(c);
        kfree(boot);
        kfree(stack);
        kfree(state);
        vmm_space_destroy(space);
        return NULL;
    }
    memcpy(state, pristine_state ? pristine_state : __start_w32state, state_size());
    next_pid += 8;
    c->refs = 2;
    c->pid = next_pid;
    c->proc = p;
    p->space = space;
    p->state = state;
    p->boot_stack = stack;
    p->boot = boot;
    p->child = c;
    p->parent = w32;
    p->spawn_ctx = ctx;
    p->own_streams = own;
    p->start_suspended = w32_spawn_suspended;
    w32_spawn_suspended = false;
    p->detached = w32 && (w32_is_host(w32) || w32->detached);
    p->parent_pid = w32 && w32->child ? w32->child->pid : SHELL_PID;
    boot->proc = p;
    boot->boot = true;
    boot->id = 0x104;
    boot->next = boot;
    w32_thread_frame(boot, child_entry, stack + BOOT_STACK);
    p->threads = p->current = boot;
    p->live_threads = 1;
    ring_add(p);
    w32_switch_thread(boot);
    return c;
}

/* Programs started from the desktop run without a terminal: the shell lends them its idle time through a host
   process that sits in the ring only while it waits for them. */
static struct w32_process *host;
static struct w32_thread host_thread;

bool w32_is_host(const struct w32_process *p)
{
    return p && p == host;
}

struct w32_thread *w32_host_thread(void)
{
    return host && host->ring_next && w32 != host ? &host_thread : NULL;
}

static bool host_enter(void)
{
    if (!host && !(host = kzalloc(sizeof(*host))))
        return false;
    host->space = vmm_space_current();
    host->threads = host->current = &host_thread;
    host->live_threads = 1;
    host_thread.next = &host_thread;
    host_thread.proc = host;
    host_thread.boot = true;
    host_thread.id = 0x100;
    host_thread.waiting = false;
    w32 = host;
    ring_add(host);
    return true;
}

static void host_leave(void)
{
    ring_remove(host);
    w32 = NULL;
}

/* config w32watch <seconds>: what every Windows program is doing, into the kernel log now and then (for programs
   whose windows keep the keyboard, where Ctrl+T cannot reach) */
static uint32_t watch_seconds;
static uint64_t watched_at;

static void get_watch(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%u", watch_seconds);
}

static int set_watch(struct shell *sh, const char *value)
{
    UNUSED(sh);
    long v;
    if (!str_parse_long(value, &v) || v < 0 || v > 3600)
        return E_INVAL;
    watch_seconds = (uint32_t)v;
    watched_at = hal_ticks_ms();
    return 0;
}

static const struct setting s_watch = {"w32watch", "<seconds>|0",
                                       "log the state of all Windows programs every so many seconds", get_watch,
                                       set_watch};
SETTING(s_watch);

void w32_background(void)
{
    if (watch_seconds && !w32 && ring && hal_ticks_ms() - watched_at >= watch_seconds * 1000ull) {
        watched_at = hal_ticks_ms();
        w32_dump_status();
    }
    if (w32 || !ring || hal_in_interrupt() || !host_enter())
        return;
    w32_signal_tick();
    w32_yield();
    host_leave();
}

static bool runnable(void)
{
    struct w32_process *p = ring;
    if (!p)
        return false;
    do {
        if (p->dead || p->frozen || !p->current || w32_is_host(p))
            continue;
        struct w32_thread *t = p->current;
        do {
            if (w32_thread_ready(t))
                return true;
        } while ((t = t->next) != p->current);
    } while ((p = p->ring_next) && p != ring);
    return false;
}

/* The desktop's idle wait: a Windows thread whose timer ran out, or whose data arrived, runs at once instead of
   after the desktop's next frame. */
void w32_host_sleep(uint32_t ms)
{
    uint64_t end = hal_ticks_ms() + ms;
    do {
        if (!w32 && ring) {
            net_poll();
            if (runnable()) {
                w32_background();
                return;
            }
        }
        hal_sleep_ms(1);
    } while (hal_ticks_ms() < end);
}

static struct w32_child *start_async(struct shell *sh, const char *path, int argc, char **argv, const char *cwd,
                                     struct stream *in, struct stream *out, unsigned own)
{
    if (!pristine_state && (pristine_state = kmalloc(state_size())))
        memcpy(pristine_state, __start_w32state, state_size());
    struct exec_ctx *c = kzalloc(sizeof(*c));
    KARR(char *) *copy = kzalloc(sizeof(*copy) * (size_t)(argc + 1));
    if (!c || !copy) {
        kfree(c);
        kfree(copy);
        return NULL;
    }
    for (int i = 0; i < argc; i++)
        copy[i] = (KARR(char *))(uintptr_t)kstrdup(argv[i]);
    *c = (struct exec_ctx){sh, kstrdup(path), argc, copy, in, out, stream_log(), NULL,
                           kstrdup(cwd ? cwd : sh->cwd), NULL};
    struct w32_child *child = NULL;
    if (host_enter()) {
        child = w32_spawn_async(c, own);
        host_leave();
    }
    if (!child) {
        for (int i = 0; i < argc; i++)
            kfree((void *)(uintptr_t)copy[i]);
        kfree(copy);
        kfree((char *)c->path);
        kfree((char *)c->cwd);
        kfree(c);
    }
    return child;
}

static long read_head(const char *path, uint8_t *head, size_t cap)
{
    struct file *f;
    long n = vfs_open(path, VFS_READ, &f) == 0 ? vfs_read(f, head, cap) : -1;
    if (n >= 0)
        vfs_close(f);
    return n;
}

int w32_start(struct shell *sh, const char *path, int argc, char **argv, const char *cwd)
{
    if (w32)
        return E_BUSY;
    if (!vmm_available())
        return E_NOSYS;
    uint8_t head[512];
    long n = read_head(path, head, sizeof(head));
    if (n < 64 || !w32_is_pe(head, (size_t)n) || (w32_is_pe64(head, (size_t)n) && !arch_long_supported()))
        return E_NOEXEC;
    /* the subsystem field sits at the same offset in the 32-bit and the 64-bit optional header */
    uint32_t pe = (uint32_t)head[0x3c] | (uint32_t)head[0x3d] << 8;
    if (pe + 24 + 70 > (uint32_t)n || head[pe + 24 + 68] != 2)
        return E_NOEXEC;
    struct w32_child *child = start_async(sh, path, argc, argv, cwd, stream_null(), stream_null(), 0);
    if (!child)
        return E_NOMEM;
    w32_child_release(child);
    return 0;
}

/* A program the desktop talks to: its standard input and output are pipes to the kernel (a browser engine, say). */
struct w32_link {
    struct w32_child *child;
    struct stream *to, *from;
};

int w32_link_start(struct shell *sh, const char *path, int argc, char **argv, const char *cwd, struct w32_link **out)
{
    if (w32)
        return E_BUSY;
    if (!vmm_available())
        return E_NOSYS;
    uint8_t head[512];
    long n = read_head(path, head, sizeof(head));
    if (n < 64 || !w32_is_pe(head, (size_t)n))
        return E_NOEXEC;
    struct w32_link *l = kzalloc(sizeof(*l));
    struct stream *in_rd = NULL, *out_wr = NULL;
    if (!l || !w32_pipe_streams(&in_rd, &l->to)) {
        kfree(l);
        return E_NOMEM;
    }
    if (!w32_pipe_streams(&l->from, &out_wr)) {
        stream_close(in_rd);
        stream_close(l->to);
        kfree(l);
        return E_NOMEM;
    }
    l->child = start_async(sh, path, argc, argv, cwd, in_rd, out_wr, 3);
    if (!l->child) {
        stream_close(in_rd);
        stream_close(out_wr);
        w32_link_close(l);
        return E_NOMEM;
    }
    *out = l;
    return 0;
}

int w32_link_write(struct w32_link *l, const void *buf, size_t n)
{
    return l->child->done ? E_PIPE : (int)stream_write(l->to, buf, n);
}

int w32_link_read(struct w32_link *l, void *buf, size_t n)
{
    return (int)w32_pipe_poll(l->from, buf, n);
}

void w32_link_close(struct w32_link *l)
{
    if (!l)
        return;
    if (l->child) {
        if (!l->child->done && host_enter()) {
            w32_terminate_child(l->child, 1);
            host_leave();
        }
        w32_child_release(l->child);
    }
    stream_close(l->to);
    stream_close(l->from);
    kfree(l);
}

/* talk: what the desktop does with a browser engine, from the shell - a file in, the answer out */
COMMAND(talk, NULL, "dev", "talk [-t seconds] <input file> <program> [args...]",
        "run a Windows program with its input from a file through a pipe and show what it writes")
{
    long secs = 10;
    int i = 1;
    if (argc > 2 && !strcmp(argv[1], "-t") && str_parse_long(argv[2], &secs))
        i = 3;
    if (argc - i < 2)
        return E_INVAL;
    char *input = NULL;
    size_t len = 0;
    int err = vfs_read_all(argv[i], &input, &len);
    if (err < 0)
        return err;
    char path[PATH_MAX_LEN];
    struct w32_link *l = NULL;
    int rc = exec_find(sh, argv[i + 1], path, sizeof(path));
    if (rc == 0)
        rc = w32_link_start(sh, path, argc - i - 1, argv + i + 1, NULL, &l);
    if (rc == 0 && w32_link_write(l, input, len) < 0)
        rc = E_PIPE;
    kfree(input);
    uint64_t end = hal_ticks_ms() + (uint64_t)secs * 1000;
    char buf[512];
    while (rc == 0 && hal_ticks_ms() < end && !input_break_pending()) {
        long n = w32_link_read(l, buf, sizeof(buf));
        if (n < 0)
            break;
        if (n)
            stream_write(sh->out, buf, (size_t)n);
        else
            w32_host_sleep(5);
    }
    w32_link_close(l);
    return rc;
}

/* .NET programs (a CLI header in data directory 14) need a runtime SynthOS does not have; the Visual C++ runtime
   installers have nothing to do, the C runtime is built in */
static int not_native(struct exec_ctx *ctx, const uint8_t *image, size_t size)
{
    const char *name = path_basename(ctx->path);
    if (!str_ncasecmp(name, "vc_redist", 9) || !str_ncasecmp(name, "vcredist", 8)) {
        sh_printf(ctx->sh, "%s: the Visual C++ runtime is built into SynthOS, nothing to install\n", name);
        return 1;
    }
    uint32_t pe = size > 0x40 ? (uint32_t)image[0x3c] | (uint32_t)image[0x3d] << 8 : 0;
    if (!pe || pe + 26 > size)
        return 0;
    uint32_t dir = pe + 24 + (image[pe + 24] == 0x0b && image[pe + 25] == 2 ? 112 : 96) + 14 * 8;
    if (dir + 8 > size || !(image[dir] | image[dir + 1] | image[dir + 2] | image[dir + 3]))
        return 0;
    static const char text[] = "is a .NET program. SynthOS cannot run .NET programs yet.";
    sh_error(ctx->sh, name, "%s", text);
#if CONFIG_GUI
    bool gui_active(void);
    if (gui_active()) {
        int w32_gui_message_box(const char *text, const char *caption, UINT type);
        char msg[160];
        ksnprintf(msg, sizeof(msg), "%s %s", name, text);
        w32_gui_message_box(msg, name, 0x30);
    }
#endif
    return E_NOEXEC;
}

static int pe_run(struct exec_ctx *ctx, uint8_t *image, size_t size)
{
    if (!vmm_available())
        return E_NOSYS;
    int odd = not_native(ctx, image, size);
    if (odd)
        return odd > 0 ? 0 : odd;
    if (!pristine_state && !w32 && (pristine_state = kmalloc(state_size())))
        memcpy(pristine_state, __start_w32state, state_size());
    image_win64 = w32_is_pe64(image, size);
    return w32 ? run_nested(ctx) : run_process(ctx);
}

static const struct binfmt pe_format = {
    .name = "pe",
    .description = "Windows program (Win32/Win64 PE)",
    .extensions = ".exe",
    .probe = pe_probe,
    .run = pe_run,
};
BINFMT(pe_format);

static void get_trace(char *buf, size_t cap)
{
    str_copy(buf, w32_trace ? "on" : "off", cap);
}

static int set_trace(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    w32_trace = !strcmp(value, "on");
    return 0;
}

static const struct setting s_trace = {"w32trace", "on|off",
                                       "remember the last Windows API calls and log them when a program crashes",
                                       get_trace, set_trace};
SETTING(s_trace);

/* config w32errors on: every API call that sets an error code is logged with its name (it turns w32trace on). */
static void get_errors(char *buf, size_t cap)
{
    str_copy(buf, log_errors ? "on" : "off", cap);
}

static int set_errors(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    static bool traced;
    bool on = !strcmp(value, "on");
    if (on && !log_errors)
        traced = w32_trace;
    if (log_errors && !on)
        w32_trace = traced;
    log_errors = on;
    if (on)
        w32_trace = true;
    return 0;
}

static const struct setting s_errors = {"w32errors", "on|off", "log every Windows API call that fails, with its name",
                                        get_errors, set_errors};
SETTING(s_errors);

/* config w32wow64 on: on a processor with 64-bit mode, 32-bit programs see 64-bit Windows (WOW64), as they would on
   a 64-bit PC; SynthOS runs the 64-bit programs they install or start. Steam needs it since 2026. */
static bool wow64_on = true;

bool w32_wow64(void)
{
    return wow64_on && arch_long_supported() && !(w32 && w32->win64);
}

static void get_wow64(char *buf, size_t cap)
{
    str_copy(buf, wow64_on ? "on" : "off", cap);
}

static int set_wow64(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    wow64_on = !strcmp(value, "on");
    return 0;
}

static const struct setting s_wow64 = {"w32wow64", "on|off",
                                       "32-bit Windows programs see 64-bit Windows (WOW64) when the processor has it",
                                       get_wow64, set_wow64};
SETTING(s_wow64);

#ifdef __x86_64__
/* config w32smp on: a program's threads run on the other processors too (thread.c, arch/x86/64/apthread.c) */
static bool smp_on = true;

bool w32_smp_on(void)
{
    return smp_on && arch_ap_runners() > 0;
}

static void get_smp(char *buf, size_t cap)
{
    str_copy(buf, smp_on ? "on" : "off", cap);
}

static int set_smp(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    smp_on = !strcmp(value, "on");
    return 0;
}

static const struct setting s_smp = {"w32smp", "on|off", "Windows programs' threads run on all processors", get_smp,
                                     set_smp};
SETTING(s_smp);
#endif

bool w32_headless;

static void get_headless(char *buf, size_t cap)
{
    str_copy(buf, w32_headless ? "on" : "off", cap);
}

static int set_headless(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    w32_headless = !strcmp(value, "on");
    return 0;
}

int w32_d3d11_for;

/* Chromium draws through ANGLE on our Direct3D 11 when asked to, or by itself when the host's card does the work */
bool w32_d3d11_chromium(void)
{
#ifdef __x86_64__
    return w32_d3d11_for == 1 || (!w32_d3d11_for && gd_host_gpu());
#else
    return w32_d3d11_for == 1; /* no host graphics card here */
#endif
}

static void get_d3d11_for(char *buf, size_t cap)
{
    str_copy(buf, w32_d3d11_for == 1 ? "on" : w32_d3d11_for == 2 ? "off" : "auto", cap);
}

static int set_d3d11_for(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int v = !strcmp(value, "auto") ? 0 : !strcmp(value, "on") ? 1 : !strcmp(value, "off") ? 2 : -1;
    if (v < 0)
        return E_INVAL;
    w32_d3d11_for = v;
    return 0;
}

static const struct setting s_d3d11 = {"w32d3d11", "auto|on|off",
                                       "which Windows programs get a Direct3D 11 device (auto: not Chromium's)",
                                       get_d3d11_for, set_d3d11_for};
SETTING(s_d3d11);

static const struct setting s_headless = {"w32headless", "on|off",
                                          "let Windows programs create windows without the desktop (headless mode)",
                                          get_headless, set_headless};
SETTING(s_headless);
