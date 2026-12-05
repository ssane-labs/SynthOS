#include <synth/string.h>

#include "crt.h"

#define PRINTF_STANDARD_SNPRINTF 2ull

struct onexit_table {
    GADDR *GPTR first;
    GADDR *GPTR last;
    GADDR *GPTR end;
};

static uint32_t exception_object;

int crt_setjmp3(void *buf);
void crt_longjmp(void *buf, int value);

static void *lookup(const char *name)
{
    return w32_builtin_lookup("msvcrt.dll", name);
}

static int set_new_mode(int mode)
{
    UNUSED(mode);
    return 0;
}

static int configure_argv(int mode)
{
    UNUSED(mode);
    return 0;
}

static int initialize_environment(void)
{
    return 0;
}

static char **initial_environment(void)
{
    return w32->environ;
}

static WCHAR **initial_wide_environment(void)
{
    return w32->wenviron;
}

static int at_quick_exit(void (*fn)(void))
{
    UNUSED(fn);
    return 0;
}

static int initialize_onexit_table(struct onexit_table *t)
{
    if (!t)
        return -1;
    t->first = t->last = t->end = NULL;
    return 0;
}

static int register_onexit_function(struct onexit_table *t, void (*fn)(void))
{
    if (!t)
        return -1;
    if (t->last == t->end) {
        size_t used = (size_t)(t->last - t->first), cap = used ? used * 2 : 16;
        GADDR *grown = w32_realloc(t->first, cap * sizeof(*grown));
        if (!grown)
            return -1;
        t->first = grown;
        t->last = grown + used;
        t->end = grown + cap;
    }
    *t->last++ = (GADDR)(uintptr_t)fn;
    return 0;
}

static int execute_onexit_table(struct onexit_table *t)
{
    if (!t)
        return -1;
    while (t->last > t->first && !w32->exiting) {
        GADDR fn = *--t->last;
        if (fn)
            W32_CALL(void (*)(void), fn);
    }
    w32_free(t->first);
    t->first = t->last = t->end = NULL;
    return 0;
}

static int seh_filter(DWORD code, void *pointers)
{
    UNUSED(code);
    UNUSED(pointers);
    return 0;
}

static void type_info_destroy_list(void *list)
{
    UNUSED(list);
}

static void *current_exception(void)
{
    return &exception_object;
}

static void register_tls_atexit(void *fn)
{
    UNUSED(fn);
}

static void terminate(void)
{
    ((void (*)(void))lookup("abort"))();
}

static void *time_value(const char *name)
{
    void *(*fn)(void) = lookup(name);
    return fn ? fn() : NULL;
}

static int *daylight(void) { return time_value("__p__daylight"); }
static long *timezone(void) { return time_value("__p__timezone"); }
static char **tzname(void) { return time_value("__p__tzname"); }

static int ucrt_exponent(int format)
{
    return ((int (*)(int))lookup("_set_output_format"))(format);
}

#define UCRT_FORMAT(call)                                                                                     \
    do {                                                                                                       \
        int old_format = ucrt_exponent(1), result = (call);                                                    \
        ucrt_exponent(old_format);                                                                             \
        return result;                                                                                         \
    } while (0)

typedef int (*file_fmt)(void *, const void *, w32_va_list);
typedef int (*buf_fmt)(void *, size_t, const void *, w32_va_list);
typedef int (*buf3_fmt)(void *, size_t, size_t, const void *, w32_va_list);

static int common_vfprintf(uint64_t options, void *f, const char *fmt, void *locale, w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    UCRT_FORMAT(((file_fmt)lookup("vfprintf"))(f, fmt, ap));
}

static int common_vfwprintf(uint64_t options, void *f, const WCHAR *fmt, void *locale, w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    UCRT_FORMAT(((file_fmt)lookup("vfwprintf"))(f, fmt, ap));
}

static int common_vsprintf(uint64_t options, char *buf, size_t count, const char *fmt, void *locale, w32_va_list ap)
{
    UNUSED(locale);
    if (!buf || !count)
        UCRT_FORMAT(((int (*)(const void *, w32_va_list))lookup("_vscprintf"))(fmt, ap));
    UCRT_FORMAT(((buf_fmt)lookup(options & PRINTF_STANDARD_SNPRINTF ? "vsnprintf" : "_vsnprintf"))(buf, count, fmt, ap));
}

static int common_vswprintf(uint64_t options, WCHAR *buf, size_t count, const WCHAR *fmt, void *locale, w32_va_list ap)
{
    UNUSED(locale);
    if (!buf || !count)
        return ((int (*)(const void *, w32_va_list))lookup("_vscwprintf"))(fmt, ap);
    int n = ((buf_fmt)lookup("_vsnwprintf"))(buf, count, fmt, ap);
    if (n < 0 && (options & PRINTF_STANDARD_SNPRINTF)) {
        buf[count - 1] = 0;
        return ((int (*)(const void *, w32_va_list))lookup("_vscwprintf"))(fmt, ap);
    }
    return n;
}

static int common_vsprintf_s(uint64_t options, char *buf, size_t count, const char *fmt, void *locale, w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    UCRT_FORMAT(((buf_fmt)lookup("vsprintf_s"))(buf, count, fmt, ap));
}

static int common_vswprintf_s(uint64_t options, WCHAR *buf, size_t count, const WCHAR *fmt, void *locale,
                              w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    return ((buf_fmt)lookup("vswprintf_s"))(buf, count, fmt, ap);
}

static int common_vsnprintf_s(uint64_t options, char *buf, size_t size, size_t count, const char *fmt, void *locale,
                              w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    UCRT_FORMAT(((buf3_fmt)lookup("_vsnprintf_s"))(buf, size, count, fmt, ap));
}

static int scan_limited(const char *scanner, const void *text, size_t count, size_t unit, const void *fmt, w32_va_list ap)
{
    if (count == (size_t)-1)
        return ((file_fmt)lookup(scanner))((void *)text, fmt, ap);
    uint8_t *copy = w32_zalloc((count + 1) * unit);
    if (!copy)
        return -1;
    memcpy(copy, text, count * unit);
    int n = ((file_fmt)lookup(scanner))(copy, fmt, ap);
    w32_free(copy);
    return n;
}

static int common_vsscanf(uint64_t options, const char *text, size_t count, const char *fmt, void *locale, w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    return scan_limited("vsscanf", text, count, 1, fmt, ap);
}

static int common_vswscanf(uint64_t options, const WCHAR *text, size_t count, const WCHAR *fmt, void *locale,
                           w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    return scan_limited("vswscanf", text, count, 2, fmt, ap);
}

static int common_vfscanf(uint64_t options, void *f, const char *fmt, void *locale, w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    return ((file_fmt)lookup("vfscanf"))(f, fmt, ap);
}

static int common_vfwscanf(uint64_t options, void *f, const WCHAR *fmt, void *locale, w32_va_list ap)
{
    UNUSED(options);
    UNUSED(locale);
    return ((file_fmt)lookup("vfwscanf"))(f, fmt, ap);
}

static int fpe_flt_rounds(void)
{
    return 1;
}

static void *k32(const char *name)
{
    return w32_builtin_lookup("kernel32.dll", name);
}

/* _cwait: waits for a program _spawn started with _P_NOWAIT; the handle is its process */
static intptr_t cwait(int *status, intptr_t pid, int action)
{
    UNUSED(action);
    HANDLE h = (HANDLE)pid;
    DWORD code = 0;
    if (((DWORD(WINAPI *)(HANDLE, DWORD))k32("WaitForSingleObject"))(h, INFINITE) != 0 ||
        !((BOOL(WINAPI *)(HANDLE, DWORD *))k32("GetExitCodeProcess"))(h, &code)) {
        crt_set_errno(10);
        return -1;
    }
    if (status)
        *status = (int)code;
    ((BOOL(WINAPI *)(HANDLE))k32("CloseHandle"))(h);
    return pid;
}

/* one argument of a command line, quoted the way CommandLineToArgvW reads it back */
static void quote_arg(char *out, size_t cap, size_t *at, const char *a)
{
    bool plain = *a && !strchr(a, ' ') && !strchr(a, '\t') && !strchr(a, '"');
    size_t n = *at;
    if (n && n + 1 < cap)
        out[n++] = ' ';
    if (!plain && n + 1 < cap)
        out[n++] = '"';
    for (const char *p = a; *p; p++) {
        size_t slashes = 0;
        while (p[slashes] == '\\')
            slashes++;
        bool before_quote = !plain && (p[slashes] == '"' || !p[slashes]);
        for (size_t k = 0; k < (before_quote ? slashes * 2 : slashes) && n + 1 < cap; k++)
            out[n++] = '\\';
        p += slashes;
        if (!*p)
            break;
        if (*p == '"' && n + 2 < cap)
            out[n++] = '\\';
        if (n + 1 < cap)
            out[n++] = *p;
    }
    if (!plain && n + 1 < cap)
        out[n++] = '"';
    out[n] = 0;
    *at = n;
}

enum { P_WAIT, P_NOWAIT, P_OVERLAY, P_NOWAITO, P_DETACH };

/* _spawnv and its kin: argv is the program's array of narrow or wide strings (pointers as wide as the program's);
   the environment the caller passes is not applied, the child inherits this one */
static intptr_t spawn_list(int mode, const void *path, const void *argv, bool wide, size_t step)
{
    size_t cap = 32768, at = 0;
    char *line = w32_alloc(cap);
    if (!line || !path) {
        w32_free(line);
        crt_set_errno(CRT_EINVAL);
        return -1;
    }
    line[0] = 0;
    char *prog = wide ? w32_narrow(path) : (char *)path;
    quote_arg(line, cap, &at, prog ? prog : "");
    for (size_t i = 1; argv; i++) {
        uint64_t ptr = 0;
        memcpy(&ptr, (const uint8_t *)argv + i * step, step);
        if (!ptr)
            break;
        const void *arg = (const void *)(uintptr_t)ptr;
        char *a = wide ? w32_narrow(arg) : (char *)arg;
        quote_arg(line, cap, &at, a ? a : "");
        if (wide)
            w32_free(a);
    }
    if (wide)
        w32_free(prog);
    uint32_t si[17] = {68}, pi[4] = {0};
    BOOL ok = ((BOOL(WINAPI *)(const char *, char *, void *, void *, BOOL, DWORD, void *, const char *, void *,
                               void *))k32("CreateProcessA"))(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, si, pi);
    w32_free(line);
    if (!ok) {
        crt_set_errno(2);
        return -1;
    }
    HANDLE process = (HANDLE)(uintptr_t)pi[0];
    ((BOOL(WINAPI *)(HANDLE))k32("CloseHandle"))((HANDLE)(uintptr_t)pi[1]);
    if (mode == P_NOWAIT)
        return (intptr_t)process;
    if (mode == P_NOWAITO || mode == P_DETACH) {
        ((BOOL(WINAPI *)(HANDLE))k32("CloseHandle"))(process);
        return 0;
    }
    int code = 0;
    cwait(&code, (intptr_t)process, 0);
    if (mode == P_OVERLAY)
        w32_exit((uint32_t)code);
    return code;
}

static intptr_t spawn(int mode, const void *path, const void *argv, bool wide)
{
    return spawn_list(mode, path, argv, wide, w32->win64 ? 8 : 4);
}

/* _spawnl and its kin: the arguments after the path, up to a null one, are the argv (in the i386 layout the
   gate gives variadic arguments); the environment after them is not applied */
static intptr_t spawnl(int mode, const char *path, ...)
{
    w32_va_list ap;
    w32_va_start(ap, path);
    intptr_t r = spawn_list(mode, path, (const void *)(uintptr_t)ap, false, 4);
    w32_va_end(ap);
    return r;
}

static intptr_t wspawnl(int mode, const WCHAR *path, ...)
{
    w32_va_list ap;
    w32_va_start(ap, path);
    intptr_t r = spawn_list(mode, path, (const void *)(uintptr_t)ap, true, 4);
    w32_va_end(ap);
    return r;
}

static intptr_t execl(const char *path, ...)
{
    w32_va_list ap;
    w32_va_start(ap, path);
    intptr_t r = spawn_list(P_OVERLAY, path, (const void *)(uintptr_t)ap, false, 4);
    w32_va_end(ap);
    return r;
}

static intptr_t wexecl(const WCHAR *path, ...)
{
    w32_va_list ap;
    w32_va_start(ap, path);
    intptr_t r = spawn_list(P_OVERLAY, path, (const void *)(uintptr_t)ap, true, 4);
    w32_va_end(ap);
    return r;
}

static intptr_t spawnv(int mode, const char *path, const void *argv)
{
    return spawn(mode, path, argv, false);
}

static intptr_t spawnve(int mode, const char *path, const void *argv, const void *envp)
{
    UNUSED(envp);
    return spawn(mode, path, argv, false);
}

static intptr_t wspawnv(int mode, const WCHAR *path, const void *argv)
{
    return spawn(mode, path, argv, true);
}

static intptr_t wspawnve(int mode, const WCHAR *path, const void *argv, const void *envp)
{
    UNUSED(envp);
    return spawn(mode, path, argv, true);
}

static intptr_t execv(const char *path, const void *argv)
{
    return spawn(P_OVERLAY, path, argv, false);
}

static intptr_t execve(const char *path, const void *argv, const void *envp)
{
    UNUSED(envp);
    return spawn(P_OVERLAY, path, argv, false);
}

static intptr_t wexecv(const WCHAR *path, const void *argv)
{
    return spawn(P_OVERLAY, path, argv, true);
}

static intptr_t wexecve(const WCHAR *path, const void *argv, const void *envp)
{
    UNUSED(envp);
    return spawn(P_OVERLAY, path, argv, true);
}

static unsigned set_abort_behavior(unsigned flags, unsigned mask)
{
    UNUSED(flags);
    UNUSED(mask);
    return 0;
}

static W32_STATE int fpecode;
static W32_STATE int lc_codepage;
static W32_STATE void *xcptinfo;

static int *crt_fpecode(void)
{
    return &fpecode;
}

static void **crt_pxcptinfoptrs(void)
{
    return &xcptinfo;
}

static int crt_isleadbyte(int c)
{
    UNUSED(c);
    return 0;
}

static int except_handler4_common(void *cookie, void *check, void *record, void *frame, void *context, void *dc)
{
    UNUSED(cookie);
    UNUSED(check);
    UNUSED(record);
    UNUSED(frame);
    UNUSED(context);
    UNUSED(dc);
    return 1;
}

static const struct w32_export ucrt_exports[] = {
    W32_AS("__fpe_flt_rounds", fpe_flt_rounds),
    W32_AS("_cwait", cwait),
    W32_AS("_set_abort_behavior", set_abort_behavior),
    W32_AS("_spawnv", spawnv),
    W32_AS("_spawnvp", spawnv),
    W32_AS("_spawnve", spawnve),
    W32_AS("_spawnvpe", spawnve),
    W32_AS("_wspawnv", wspawnv),
    W32_AS("_wspawnvp", wspawnv),
    W32_AS("_wspawnve", wspawnve),
    W32_AS("_wspawnvpe", wspawnve),
    W32_AS("_execv", execv),
    W32_AS("_execvp", execv),
    W32_AS("_execve", execve),
    W32_AS("_execvpe", execve),
    W32_AS("_wexecv", wexecv),
    W32_AS("_wexecvp", wexecv),
    W32_AS("_spawnl", spawnl),
    W32_AS("_spawnlp", spawnl),
    W32_AS("_spawnle", spawnl),
    W32_AS("_spawnlpe", spawnl),
    W32_AS("_wspawnl", wspawnl),
    W32_AS("_wspawnlp", wspawnl),
    W32_AS("_wspawnle", wspawnl),
    W32_AS("_wspawnlpe", wspawnl),
    W32_AS("_execl", execl),
    W32_AS("_execlp", execl),
    W32_AS("_execle", execl),
    W32_AS("_execlpe", execl),
    W32_AS("_wexecl", wexecl),
    W32_AS("_wexeclp", wexecl),
    W32_AS("__fpecode", crt_fpecode),
    W32_AS("__pxcptinfoptrs", crt_pxcptinfoptrs),
    W32_AS("__lc_codepage", &lc_codepage),
    W32_AS("isleadbyte", crt_isleadbyte),
    W32_AS("_wexecve", wexecve),
    W32_AS("_except_handler4_common", except_handler4_common),
    W32_AS("_setjmp3", crt_setjmp3),
    W32_AS("_setjmp", crt_setjmp3),
    W32_AS("setjmp", crt_setjmp3),
    W32_AS("longjmp", crt_longjmp),
    W32_AS("_set_new_mode", set_new_mode),
    W32_AS("_configure_narrow_argv", configure_argv),
    W32_AS("_configure_wide_argv", configure_argv),
    W32_AS("_initialize_narrow_environment", initialize_environment),
    W32_AS("_initialize_wide_environment", initialize_environment),
    W32_AS("_get_initial_narrow_environment", initial_environment),
    W32_AS("_get_initial_wide_environment", initial_wide_environment),
    W32_AS("_crt_at_quick_exit", at_quick_exit),
    W32_AS("at_quick_exit", at_quick_exit),
    W32_AS("_initialize_onexit_table", initialize_onexit_table),
    W32_AS("_register_onexit_function", register_onexit_function),
    W32_AS("_execute_onexit_table", execute_onexit_table),
    W32_AS("_seh_filter_exe", seh_filter),
    W32_AS("_seh_filter_dll", seh_filter),
    W32_AS("__std_type_info_destroy_list", type_info_destroy_list),
    W32_AS("__current_exception", current_exception),
    W32_AS("__current_exception_context", current_exception),
    W32_AS("_register_thread_local_exe_atexit_callback", register_tls_atexit),
    W32_AS("terminate", terminate),
    W32_AS("?terminate@@YAXXZ", terminate),
    W32_AS("__daylight", daylight),
    W32_AS("__timezone", timezone),
    W32_AS("__tzname", tzname),
    W32_AS("__stdio_common_vfprintf", common_vfprintf),
    W32_AS("__stdio_common_vfprintf_s", common_vfprintf),
    W32_AS("__stdio_common_vfwprintf", common_vfwprintf),
    W32_AS("__stdio_common_vfwprintf_s", common_vfwprintf),
    W32_AS("__stdio_common_vsprintf", common_vsprintf),
    W32_AS("__stdio_common_vswprintf", common_vswprintf),
    W32_AS("__stdio_common_vsprintf_s", common_vsprintf_s),
    W32_AS("__stdio_common_vswprintf_s", common_vswprintf_s),
    W32_AS("__stdio_common_vsnprintf_s", common_vsnprintf_s),
    W32_AS("__stdio_common_vsscanf", common_vsscanf),
    W32_AS("__stdio_common_vswscanf", common_vswscanf),
    W32_AS("__stdio_common_vfscanf", common_vfscanf),
    W32_AS("__stdio_common_vfwscanf", common_vfwscanf),
};
CRT_EXPORTS(ucrt_module, ucrt_exports);
