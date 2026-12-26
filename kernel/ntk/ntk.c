/* Windows kernel drivers (.sys, x64). A driver is a PE32+ image linked against ntoskrnl.exe and hal.dll; it
   runs in ring 0 like the rest of the kernel, so loading one is the program loader's work done in kernel
   memory, its imports bound to ntk_exports (below: the parts of the NT kernel interface that software drivers
   use, written with the Microsoft calling convention), and DriverEntry called with a DRIVER_OBJECT. Programs
   then reach the devices it creates as Windows does: CreateFile("\\.\Name") through the symbolic link it
   made, and DeviceIoControl, ReadFile, WriteFile and CloseHandle become IRPs sent to its dispatch routines,
   with the buffers of the request's method (buffered, direct with an MDL, or neither). Started from the
   service control manager (a service of type kernel driver) or NtLoadDriver; stopped by unloading it.

   A driver's own system threads and work items take turns with each other on stacks of their own (below).

   Graphics: a WDDM display miniport loads and registers its entry points with \\Device\\DxgKrnl (ntdxg.inc),
   but nothing calls them yet, so it starts no card. A driver that imports dxgkrnl.sys or VIDEOPRT.SYS is refused
   with a message naming what it imports. Every import with no implementation here is bound to a stub that logs
   its name and returns STATUS_NOT_IMPLEMENTED. */
#ifdef __x86_64__
#include <synth/arch_win32.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/net.h>
#include <synth/ntk.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/vfs.h>
#include <synth/vmm.h>
#include <synth/winpath.h>
#include <synth/error.h>

#include "../../arch/x86/io.h"
#include "../../arch/x86/usb.h"
#include "../win32/pe_parse.h"
#include "rawdisk.h"

#define MS __attribute__((ms_abi))
typedef int32_t NTSTATUS;

#define STATUS_SUCCESS 0
#define STATUS_PENDING 0x103
#define STATUS_TIMEOUT 0x102
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120u)
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xc0000002u)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xc0000008u)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000du)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xc0000022u)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xc0000010u)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034u)
#define STATUS_OBJECT_NAME_COLLISION ((NTSTATUS)0xc0000035u)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009au)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bbu)
#define STATUS_IMAGE_ALREADY_LOADED ((NTSTATUS)0xc000010eu)
#define STATUS_DRIVER_ENTRYPOINT_NOT_FOUND ((NTSTATUS)0xc0000263u)
#define STATUS_INVALID_IMAGE_FORMAT ((NTSTATUS)0xc000007bu)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xc0000023u)

#define IRP_MJ_CREATE 0x00
#define IRP_MJ_CLOSE 0x02
#define IRP_MJ_READ 0x03
#define IRP_MJ_WRITE 0x04
#define IRP_MJ_DEVICE_CONTROL 0x0e
#define IRP_MJ_CLEANUP 0x12
#define IRP_MJ_COUNT 28

#define MAX_DRIVERS 16
#define MAX_DEVICES 32
#define MAX_LINKS 32
#define MAX_OPEN 64
#define KUSER_HIGH 0xfffff78000000000ull

/* ---- the structures drivers read and write, in their x64 layouts */

struct ustr { /* UNICODE_STRING */
    uint16_t len, max;
    uint32_t pad;
    uint16_t *buf;
};

struct drv_obj { /* DRIVER_OBJECT, 0x150 bytes */
    int16_t type, size;
    uint32_t pad;
    struct dev_obj *device;
    uint32_t flags, pad2;
    void *start;
    uint32_t image_size, pad3;
    void *section, *extension;
    struct ustr name;
    struct ustr *hw_database;
    void *fast_io, *init, *start_io, *unload;
    void *major[IRP_MJ_COUNT];
};
_Static_assert(sizeof(struct drv_obj) == 0x150, "DRIVER_OBJECT");

struct dev_obj { /* DEVICE_OBJECT: the parts at fixed places, then the rest of its 0x150 bytes */
    int16_t type;
    uint16_t size;
    int32_t refs;
    struct drv_obj *driver;
    struct dev_obj *next, *attached;
    void *current_irp, *timer;
    uint32_t flags, characteristics;
    void *vpb, *extension;
    uint32_t device_type;
    int8_t stack_size;
    uint8_t rest[0x150 - 0x4d];
};
_Static_assert(sizeof(struct dev_obj) == 0x150, "DEVICE_OBJECT");

struct stack_loc { /* IO_STACK_LOCATION, 0x48 bytes */
    uint8_t major, minor, flags, control;
    uint32_t pad;
    uint64_t params[4];
    struct dev_obj *device;
    void *file;
    void *completion, *context;
};
_Static_assert(sizeof(struct stack_loc) == 0x48, "IO_STACK_LOCATION");

struct irp { /* IRP, 0xd0 bytes, its one stack location after it */
    int16_t type;
    uint16_t size;
    uint16_t cpu, pad;
    void *mdl;
    uint32_t flags, pad2;
    void *system_buffer;
    void *thread_list[2];
    int32_t status;
    uint32_t pad3;
    uint64_t information;
    int8_t requestor_mode;
    uint8_t pending_returned;
    int8_t stack_count, current_location;
    uint8_t cancel, cancel_irql, apc_env, alloc_flags;
    void *user_iosb, *user_event;
    void *overlay[2];
    void *cancel_routine, *user_buffer;
    void *driver_context[4];
    void *thread;
    void *aux_buffer;
    void *list[2];
    struct stack_loc *current_stack;
    void *original_file;
    void *pad4;
    struct stack_loc stack[1];
};
_Static_assert(__builtin_offsetof(struct irp, current_stack) == 0xb8, "IRP");
_Static_assert(__builtin_offsetof(struct irp, stack) == 0xd0, "IRP");

struct mdl { /* MDL */
    struct mdl *next;
    int16_t size, flags;
    uint32_t pad;
    void *process, *mapped, *start;
    uint32_t count, offset;
};
#define MDL_MAPPED_TO_SYSTEM_VA 0x0001
#define MDL_PAGES_LOCKED 0x0002
#define MDL_SOURCE_IS_NONPAGED_POOL 0x0004

struct file_obj { /* FILE_OBJECT: 0xd8 bytes; drivers keep their state in FsContext and FsContext2 */
    int16_t type, size;
    uint32_t pad;
    struct dev_obj *device;
    void *vpb, *fs_context, *fs_context2;
    uint8_t rest[0xd8 - 0x28];
};

static int timers_set; /* driver timers waiting to fire (below) */

struct dispatcher_header { /* the first 24 bytes of a KEVENT, KMUTEX, KSEMAPHORE, KTIMER */
    uint8_t type, absolute, size, inserted;
    int32_t signal;
    void *list[2];
};

/* ---- what is loaded */

struct driver {
    char name[64];
    uint8_t *image;
    uint32_t size;
    struct drv_obj *obj;
    bool used;
};

struct device {
    char name[64]; /* \Device\Name */
    struct dev_obj *obj;
};

struct link {
    char name[192]; /* what follows \DosDevices\ or \??\: a device interface's name is long */
    char target[64];
};

struct open_file {
    struct dev_obj *dev;
    struct file_obj *file;
    bool used, raw; /* raw: a disk or volume (rawdisk.c), not a driver's device */
    struct rawdisk disk;
    uint64_t pos; /* the file pointer: the ByteOffset of reads and writes */
};

static struct driver drivers[MAX_DRIVERS];
static struct device devices[MAX_DEVICES];
static struct link links[MAX_LINKS];
static struct open_file opened[MAX_OPEN];
static uint8_t *kuser;    /* KUSER_SHARED_DATA, aliased at KUSER_HIGH */
static uint8_t *fake_pcr; /* GS for the driver: a KPCR whose Prcb.CurrentThread is fake_thread */
static uint8_t *fake_thread, *fake_process;
static uint32_t caller_pid, caller_tid;
static bool caller_32;

/* ---- the processor state a driver expects while it runs: GS at a KPCR, the shared page mapped */

static uint64_t rdmsr_(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return lo | (uint64_t)hi << 32;
}

static void wrmsr_(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static void kuser_update(void)
{
    if (!kuser)
        return;
    uint64_t ms = hal_ticks_ms(), sys = (time_now_ms() + 11644473600000ull) * 10000ull, intr = ms * 10000ull;
    volatile uint32_t *t = (volatile uint32_t *)(kuser + 0x08);
    t[2] = (uint32_t)(intr >> 32), t[0] = (uint32_t)intr, t[1] = (uint32_t)(intr >> 32);
    t = (volatile uint32_t *)(kuser + 0x14);
    t[2] = (uint32_t)(sys >> 32), t[0] = (uint32_t)sys, t[1] = (uint32_t)(sys >> 32);
    uint64_t ticks = ms * 10000ull / 156250ull;
    t = (volatile uint32_t *)(kuser + 0x320);
    t[2] = (uint32_t)(ticks >> 32), t[0] = (uint32_t)ticks, t[1] = (uint32_t)(ticks >> 32);
    *(volatile uint32_t *)kuser = (uint32_t)ticks;
}

static bool world_init(void)
{
    if (!kuser) {
        kuser = kmalloc_pages(4096);
        fake_pcr = kzalloc(0x8000);
        fake_thread = kzalloc(0x1000);
        fake_process = kzalloc(0x1000);
        if (!kuser || !fake_pcr || !fake_thread || !fake_process)
            return false;
        memset(kuser, 0, 4096);
        uint32_t v;
        v = 1u << 24, memcpy(kuser + 0x04, &v, 4);                   /* TickCountMultiplier */
        v = 19045, memcpy(kuser + 0x260, &v, 4);                     /* NtBuildNumber */
        v = 1, memcpy(kuser + 0x264, &v, 4);                         /* NtProductType: workstation */
        v = 10, memcpy(kuser + 0x26c, &v, 4);                        /* NtMajorVersion */
        v = (uint32_t)hal_cpu_count(), memcpy(kuser + 0x3c0, &v, 4); /* ActiveProcessorCount */
        uint64_t self = (uint64_t)(uintptr_t)fake_pcr;
        memcpy(fake_pcr + 0x18, &self, 8); /* KPCR.Self */
        uint64_t prcb = self + 0x180;
        memcpy(fake_pcr + 0x20, &prcb, 8); /* KPCR.CurrentPrcb */
        uint64_t thread = (uint64_t)(uintptr_t)fake_thread;
        memcpy(fake_pcr + 0x188, &thread, 8); /* KPRCB.CurrentThread */
        uint64_t process = (uint64_t)(uintptr_t)fake_process;
        memcpy(fake_thread + 0xb8, &process, 8); /* KTHREAD.ApcState.Process */
        memcpy(fake_thread + 0x220, &process, 8);
        if (vmm_kernel_alias(KUSER_HIGH, (uintptr_t)kuser) != 0)
            klog("ntk: cannot map KUSER_SHARED_DATA");
    }
    kuser_update();
    return true;
}

/* calls into a driver go through here: GS is the driver's KPCR meanwhile */
#define DRIVER_CALL(expr)                                                                                    \
    ({                                                                                                       \
        uint64_t gs_ = rdmsr_(0xc0000101u);                                                                  \
        wrmsr_(0xc0000101u, (uint64_t)(uintptr_t)fake_pcr);                                                  \
        __auto_type r_ = (expr);                                                                             \
        wrmsr_(0xc0000101u, gs_);                                                                            \
        r_;                                                                                                  \
    })

static void follow(void); /* the log written out, when it is followed into a file */

/* ---- strings */

static void narrow(const struct ustr *u, char *out, size_t cap)
{
    size_t n = 0;
    for (size_t i = 0; u && u->buf && i < u->len / 2u && n + 1 < cap; i++)
        out[n++] = u->buf[i] < 128 ? (char)u->buf[i] : '?';
    out[n] = 0;
}

static struct ustr *widen(const char *s)
{
    size_t n = strlen(s);
    struct ustr *u = kzalloc(sizeof(*u) + (n + 1) * 2);
    if (!u)
        return NULL;
    u->buf = (uint16_t *)(u + 1);
    for (size_t i = 0; i < n; i++)
        u->buf[i] = (uint8_t)s[i];
    u->len = (uint16_t)(n * 2);
    u->max = (uint16_t)(n * 2 + 2);
    return u;
}

/* \DosDevices\X, \??\X, \GLOBAL??\X, \DosDevices\Global\X: X */
static const char *link_base(const char *name)
{
    static const char *const prefixes[] = {
        "\\DosDevices\\Global\\", "\\DosDevices\\", "\\??\\Global\\", "\\??\\", "\\GLOBAL??\\", "\\\\.\\", "\\\\?\\"};
    for (size_t i = 0; i < ARRAY_SIZE(prefixes); i++)
        if (!str_ncasecmp(name, prefixes[i], strlen(prefixes[i]))) {
            name += strlen(prefixes[i]);
            if (!str_ncasecmp(name, "Global\\", 7)) /* \\.\Global\Name: hardware tools open their drivers so */
                name += 7;
            return name;
        }
    return name;
}

/* ---- a small formatter for DbgPrint and the _vsnprintf family (the driver's own varargs) */

static void put_ch(char *out, size_t cap, size_t *n, char c)
{
    if (*n + 1 < cap)
        out[*n] = c;
    (*n)++;
}

static size_t ms_format(char *out, size_t cap, const char *fmt, __builtin_ms_va_list ap, bool wide_fmt)
{
    size_t n = 0;
    const uint16_t *wf = (const uint16_t *)fmt;
    for (size_t i = 0;; i++) {
        unsigned c = wide_fmt ? wf[i] : (uint8_t)fmt[i];
        if (!c)
            break;
        if (c != '%') {
            put_ch(out, cap, &n, c < 128 ? (char)c : '?');
            continue;
        }
#define NEXT() (wide_fmt ? wf[++i] : (uint8_t)fmt[++i])
        unsigned f = NEXT();
        bool zero = false, left = false;
        int width = 0, longs = 0;
        bool wide_arg = wide_fmt;
        while (f == '-' || f == '0' || f == '+' || f == ' ' || f == '#') {
            zero |= f == '0';
            left |= f == '-';
            f = NEXT();
        }
        if (f == '*') {
            width = __builtin_va_arg(ap, int);
            f = NEXT();
        }
        while (f >= '0' && f <= '9') {
            width = width * 10 + (int)(f - '0');
            f = NEXT();
        }
        if (f == '.') {
            f = NEXT();
            if (f == '*') {
                (void)__builtin_va_arg(ap, int);
                f = NEXT();
            }
            while (f >= '0' && f <= '9')
                f = NEXT();
        }
        for (;;) {
            if (f == 'l') {
                longs++;
            } else if (f == 'h') {
                wide_arg = false;
            } else if (f == 'w') {
                wide_arg = true;
            } else if (f == 'z' || f == 'j' || f == 't') {
                longs = 2;
            } else if (f == 'I') {
                if ((wide_fmt ? wf[i + 1] : fmt[i + 1]) == '6')
                    i += 2, longs = 2;
                else if ((wide_fmt ? wf[i + 1] : fmt[i + 1]) == '3')
                    i += 2, longs = 0;
                else
                    longs = 2;
            } else {
                break;
            }
            f = NEXT();
        }
#undef NEXT
        char num[32];
        const char *s = num;
        size_t len = 0;
        if (f == 's' || f == 'S' || f == 'Z' || f == 'c' || f == 'C') {
            bool w = (f == 'S' || f == 'C') ? !wide_fmt : wide_arg || longs;
            if (f == 'Z') {
                const struct ustr *u = __builtin_va_arg(ap, const struct ustr *);
                char tmp[128];
                narrow(u, tmp, sizeof(tmp));
                for (size_t k = 0; tmp[k]; k++)
                    put_ch(out, cap, &n, tmp[k]);
                continue;
            }
            if (f == 'c' || f == 'C') {
                put_ch(out, cap, &n, (char)__builtin_va_arg(ap, int));
                continue;
            }
            const void *p = __builtin_va_arg(ap, const void *);
            if (!p)
                p = w ? (const void *)u"(null)" : "(null)";
            if (w) {
                const uint16_t *ws = p;
                for (size_t k = 0; ws[k]; k++)
                    put_ch(out, cap, &n, ws[k] < 128 ? (char)ws[k] : '?');
            } else {
                for (const char *cs = p; *cs; cs++)
                    put_ch(out, cap, &n, *cs);
            }
            continue;
        }
        if (f == '%') {
            put_ch(out, cap, &n, '%');
            continue;
        }
        uint64_t v;
        if (f == 'p')
            v = (uint64_t)(uintptr_t) __builtin_va_arg(ap, void *), longs = 2, zero = true, width = 16;
        else if (longs >= 2)
            v = __builtin_va_arg(ap, uint64_t);
        else
            v = __builtin_va_arg(ap, uint32_t);
        bool neg = false;
        if ((f == 'd' || f == 'i') && (longs >= 2 ? (int64_t)v < 0 : (int32_t)v < 0)) {
            neg = true;
            v = longs >= 2 ? (uint64_t)(-(int64_t)v) : (uint64_t)(uint32_t)(-(int32_t)v);
        }
        unsigned base = (f == 'x' || f == 'X' || f == 'p') ? 16 : f == 'o' ? 8 : 10;
        char rev[24];
        size_t r = 0;
        do {
            unsigned d = (unsigned)(v % base);
            rev[r++] = (char)(d < 10 ? '0' + d : (f == 'X' ? 'A' : 'a') + d - 10);
            v /= base;
        } while (v && r < sizeof(rev));
        if (neg)
            num[len++] = '-';
        while (r)
            num[len++] = rev[--r];
        num[len] = 0;
        int pad = width - (int)len;
        while (!left && pad-- > 0)
            put_ch(out, cap, &n, zero ? '0' : ' ');
        for (size_t k = 0; k < len; k++)
            put_ch(out, cap, &n, s[k]);
        while (left && pad-- > 0)
            put_ch(out, cap, &n, ' ');
    }
    if (cap)
        out[n < cap ? n : cap - 1] = 0;
    return n;
}

/* ---- the exports */

static MS uint32_t DbgPrint(const char *fmt, ...)
{
    char buf[256];
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    ms_format(buf, sizeof(buf), fmt, ap, false);
    __builtin_ms_va_end(ap);
    size_t n = strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0;
    klog("driver: %s", buf);
    follow();
    return 0;
}

static MS uint32_t DbgPrintEx(uint32_t component, uint32_t level, const char *fmt, ...)
{
    (void)component;
    if (level > 3 && level < 32) /* DPFLTR_INFO_LEVEL and finer: off unless asked for, as on Windows */
        return 0;
    char buf[256];
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    ms_format(buf, sizeof(buf), fmt, ap, false);
    __builtin_ms_va_end(ap);
    klog("driver: %s", buf);
    follow();
    return 0;
}

static MS uint32_t vDbgPrintEx(uint32_t component, uint32_t level, const char *fmt, __builtin_ms_va_list ap)
{
    (void)component, (void)level;
    char buf[256];
    ms_format(buf, sizeof(buf), fmt, ap, false);
    klog("driver: %s", buf);
    follow();
    return 0;
}

static MS int k_vsnprintf(char *out, size_t cap, const char *fmt, __builtin_ms_va_list ap)
{
    size_t n = ms_format(out, cap, fmt, ap, false);
    return n >= cap ? -1 : (int)n;
}

static MS int k_snprintf(char *out, size_t cap, const char *fmt, ...)
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = k_vsnprintf(out, cap, fmt, ap);
    __builtin_ms_va_end(ap);
    return r;
}

static MS int k_sprintf(char *out, const char *fmt, ...)
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = (int)ms_format(out, 4096, fmt, ap, false);
    __builtin_ms_va_end(ap);
    return r;
}

static MS int k_vsnwprintf(uint16_t *out, size_t cap, const uint16_t *fmt, __builtin_ms_va_list ap)
{
    char tmp[512];
    size_t n = ms_format(tmp, sizeof(tmp), (const char *)fmt, ap, true), k = 0;
    for (; k + 1 < cap && tmp[k]; k++)
        out[k] = (uint8_t)tmp[k];
    if (cap)
        out[k] = 0;
    return n >= cap ? -1 : (int)n;
}

static MS int k_snwprintf(uint16_t *out, size_t cap, const uint16_t *fmt, ...)
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = k_vsnwprintf(out, cap, fmt, ap);
    __builtin_ms_va_end(ap);
    return r;
}

static MS int k_swprintf(uint16_t *out, const uint16_t *fmt, ...)
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = k_vsnwprintf(out, 2048, fmt, ap);
    __builtin_ms_va_end(ap);
    return r;
}

static MS int k_swprintf_s(uint16_t *out, size_t cap, const uint16_t *fmt, ...)
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = k_vsnwprintf(out, cap, fmt, ap);
    __builtin_ms_va_end(ap);
    return r;
}

static MS int k_memcmp(const void *a, const void *b, size_t n)
{
    return memcmp(a, b, n);
}

static MS size_t k_strlen(const char *s)
{
    return strlen(s);
}

static MS int k_strcmp(const char *a, const char *b)
{
    return strcmp(a, b);
}

static MS int k_strncmp(const char *a, const char *b, size_t n)
{
    return strncmp(a, b, n);
}

static MS int k_stricmp(const char *a, const char *b)
{
    return str_casecmp(a, b);
}

static MS int k_strnicmp(const char *a, const char *b, size_t n)
{
    return str_ncasecmp(a, b, n);
}

static MS char *k_strcpy(char *d, const char *s)
{
    size_t i = 0;
    for (; s[i]; i++)
        d[i] = s[i];
    d[i] = 0;
    return d;
}

static MS char *k_strncpy(char *d, const char *s, size_t n)
{
    size_t i = 0;
    for (; i < n && s[i]; i++)
        d[i] = s[i];
    for (; i < n; i++)
        d[i] = 0;
    return d;
}

static MS char *k_strchr(const char *s, int c)
{
    return strchr(s, c);
}

static MS char *k_strstr(const char *h, const char *n)
{
    return strstr(h, n);
}

static MS size_t k_wcslen(const uint16_t *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

static MS size_t k_wcsnlen(const uint16_t *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n])
        n++;
    return n;
}

static unsigned wlower(unsigned c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static MS int k_wcscmp(const uint16_t *a, const uint16_t *b)
{
    while (*a && *a == *b)
        a++, b++;
    return (int)*a - (int)*b;
}

static MS int k_wcsicmp(const uint16_t *a, const uint16_t *b)
{
    while (*a && wlower(*a) == wlower(*b))
        a++, b++;
    return (int)wlower(*a) - (int)wlower(*b);
}

static MS int k_wcsnicmp(const uint16_t *a, const uint16_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (wlower(a[i]) != wlower(b[i]))
            return (int)wlower(a[i]) - (int)wlower(b[i]);
        if (!a[i])
            break;
    }
    return 0;
}

static MS int k_wcsncmp(const uint16_t *a, const uint16_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (int)a[i] - (int)b[i];
        if (!a[i])
            break;
    }
    return 0;
}

static MS uint16_t *k_wcscpy(uint16_t *d, const uint16_t *s)
{
    size_t i = 0;
    for (; s[i]; i++)
        d[i] = s[i];
    d[i] = 0;
    return d;
}

static MS int k_wcscpy_s(uint16_t *d, size_t cap, const uint16_t *s)
{
    size_t n = k_wcslen(s);
    if (!d || n >= cap)
        return 34; /* ERANGE */
    k_wcscpy(d, s);
    return 0;
}

static MS uint16_t *k_wcscat(uint16_t *d, const uint16_t *s)
{
    k_wcscpy(d + k_wcslen(d), s);
    return d;
}

static MS uint16_t *k_wcschr(const uint16_t *s, uint16_t c)
{
    for (; *s; s++)
        if (*s == c)
            return (uint16_t *)s;
    return c ? NULL : (uint16_t *)s;
}

static MS uint16_t *k_wcsrchr(const uint16_t *s, uint16_t c)
{
    const uint16_t *last = NULL;
    for (; *s; s++)
        if (*s == c)
            last = s;
    return (uint16_t *)last;
}

static MS uint16_t *k_wcsstr(const uint16_t *h, const uint16_t *n)
{
    size_t ln = k_wcslen(n);
    for (; *h; h++)
        if (!k_wcsncmp(h, n, ln))
            return (uint16_t *)h;
    return ln ? NULL : (uint16_t *)h;
}

static MS int k_toupper(int c)
{
    return c >= 'a' && c <= 'z' ? c - 32 : c;
}

static MS int k_tolower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static MS uint16_t k_towupper(uint16_t c)
{
    return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32) : c;
}

static MS uint16_t k_towlower(uint16_t c)
{
    return (uint16_t)wlower(c);
}

static MS long k_atol(const char *s)
{
    return str_to_long(s, NULL, 10);
}

static MS void RtlInitUnicodeString(struct ustr *u, const uint16_t *s)
{
    size_t n = s ? k_wcslen(s) : 0;
    u->buf = (uint16_t *)s;
    u->len = (uint16_t)MIN(n * 2, 0xfffcu);
    u->max = s ? (uint16_t)(u->len + 2) : 0;
}

struct astr {
    uint16_t len, max;
    uint32_t pad;
    char *buf;
};

static MS void RtlInitAnsiString(struct astr *a, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    a->buf = (char *)s;
    a->len = (uint16_t)MIN(n, 0xfffeu);
    a->max = s ? (uint16_t)(a->len + 1) : 0;
}

static MS NTSTATUS RtlInitUnicodeStringEx(struct ustr *u, const uint16_t *s)
{
    RtlInitUnicodeString(u, s);
    return STATUS_SUCCESS;
}

static MS void RtlCopyUnicodeString(struct ustr *d, const struct ustr *s)
{
    if (!s) {
        d->len = 0;
        return;
    }
    uint16_t n = MIN(s->len, d->max);
    memcpy(d->buf, s->buf, n);
    d->len = n;
    if (n + 2 <= d->max)
        d->buf[n / 2] = 0;
}

static MS NTSTATUS RtlAppendUnicodeStringToString(struct ustr *d, const struct ustr *s)
{
    if (d->len + s->len > d->max)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy((uint8_t *)d->buf + d->len, s->buf, s->len);
    d->len = (uint16_t)(d->len + s->len);
    if (d->len + 2 <= d->max)
        d->buf[d->len / 2] = 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlAppendUnicodeToString(struct ustr *d, const uint16_t *s)
{
    struct ustr t;
    RtlInitUnicodeString(&t, s);
    return RtlAppendUnicodeStringToString(d, &t);
}

static MS int32_t RtlCompareUnicodeString(const struct ustr *a, const struct ustr *b, uint8_t nocase)
{
    size_t n = MIN(a->len, b->len) / 2;
    for (size_t i = 0; i < n; i++) {
        unsigned x = nocase ? wlower(a->buf[i]) : a->buf[i], y = nocase ? wlower(b->buf[i]) : b->buf[i];
        if (x != y)
            return (int32_t)x - (int32_t)y;
    }
    return (int32_t)a->len - (int32_t)b->len;
}

static MS uint8_t RtlEqualUnicodeString(const struct ustr *a, const struct ustr *b, uint8_t nocase)
{
    return a->len == b->len && !RtlCompareUnicodeString(a, b, nocase);
}

static MS uint16_t RtlAnsiCharToUnicodeChar(const uint8_t **from)
{
    return *(*from)++;
}

static MS NTSTATUS RtlAnsiStringToUnicodeString(struct ustr *d, const struct astr *s, uint8_t alloc)
{
    size_t n = s->len;
    if (alloc) {
        d->buf = kzalloc(n * 2 + 2);
        if (!d->buf)
            return STATUS_INSUFFICIENT_RESOURCES;
        d->max = (uint16_t)(n * 2 + 2);
    } else if (n * 2 > d->max) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    for (size_t i = 0; i < n; i++)
        d->buf[i] = (uint8_t)s->buf[i];
    d->len = (uint16_t)(n * 2);
    if (d->len + 2 <= d->max)
        d->buf[n] = 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlUnicodeStringToAnsiString(struct astr *d, const struct ustr *s, uint8_t alloc)
{
    size_t n = s->len / 2;
    if (alloc) {
        d->buf = kzalloc(n + 1);
        if (!d->buf)
            return STATUS_INSUFFICIENT_RESOURCES;
        d->max = (uint16_t)(n + 1);
    } else if (n > d->max) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    for (size_t i = 0; i < n; i++)
        d->buf[i] = s->buf[i] < 128 ? (char)s->buf[i] : '?';
    d->len = (uint16_t)n;
    if (n < d->max)
        d->buf[n] = 0;
    return STATUS_SUCCESS;
}

static MS void RtlFreeUnicodeString(struct ustr *u)
{
    kfree(u->buf);
    u->buf = NULL;
    u->len = u->max = 0;
}

static MS void RtlFreeAnsiString(struct astr *a)
{
    kfree(a->buf);
    a->buf = NULL;
    a->len = a->max = 0;
}

static MS NTSTATUS RtlIntegerToUnicodeString(uint32_t v, uint32_t base, struct ustr *u)
{
    char tmp[34];
    base = base ? base : 10;
    size_t n = 0;
    char rev[34];
    do {
        unsigned d = v % base;
        rev[n++] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
        v /= base;
    } while (v);
    for (size_t i = 0; i < n; i++)
        tmp[i] = rev[n - 1 - i];
    if (n * 2 > u->max)
        return STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < n; i++)
        u->buf[i] = (uint8_t)tmp[i];
    u->len = (uint16_t)(n * 2);
    if (u->len + 2 <= u->max)
        u->buf[n] = 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlUnicodeStringToInteger(const struct ustr *u, uint32_t base, uint32_t *v)
{
    char tmp[34];
    narrow(u, tmp, sizeof(tmp));
    const char *end;
    *v = (uint32_t)str_to_long(tmp, &end, (int)(base ? base : 10));
    return end == tmp ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
}

static MS size_t RtlCompareMemory(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    size_t i = 0;
    while (i < n && x[i] == y[i])
        i++;
    return i;
}

static MS NTSTATUS RtlGetVersion(uint32_t *info)
{
    info[1] = 10, info[2] = 0, info[3] = 19045, info[4] = 2; /* major, minor, build, VER_PLATFORM_WIN32_NT */
    if (info[0] == 284) { /* RTL_OSVERSIONINFOEXW: no service pack, then the suite mask and product type */
        uint8_t *ex = (uint8_t *)info + 276;
        memset(ex, 0, 8);
        ex[5] = 1; /* VER_SUITE_SINGLEUSERTS, 0x100 */
        ex[6] = 1; /* VER_NT_WORKSTATION */
    }
    return STATUS_SUCCESS;
}

static MS uint8_t PsGetVersion(uint32_t *major, uint32_t *minor, uint32_t *build, struct ustr *csd)
{
    (void)csd;
    if (major)
        *major = 10;
    if (minor)
        *minor = 0;
    if (build)
        *build = 19045;
    return 0;
}

/* ---- the registry: the Windows subsystem's (kernel/win32/registry.c), the same one programs see */

bool w32_reg_get(const char *path, const char *name, uint32_t *type, void *data, uint32_t *size);
bool w32_reg_key(const char *path, bool create);
bool w32_reg_nth(const char *path, bool values, uint32_t n, char *out, size_t cap);
bool w32_reg_set(const char *path, const char *name, uint32_t type, const void *data, uint32_t size);
bool w32_reg_delete_value(const char *path, const char *name);

#define STATUS_NO_MORE_ENTRIES ((NTSTATUS)0x8000001au)
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)0x80000005u)
#define REG_PATH 260
#define MAX_KEYS 64
#define KEY_HANDLE_BASE 0x7e000000u

static char *open_keys[MAX_KEYS]; /* the registry path of each key a driver holds open */

static void narrow_w(const uint16_t *w, size_t len, char *out, size_t cap)
{
    size_t n = 0;
    for (size_t i = 0; w && i < len && w[i] && n + 1 < cap; i++)
        out[n++] = w[i] < 128 ? (char)w[i] : '?';
    out[n] = 0;
}

static size_t wlen(const uint16_t *w)
{
    size_t n = 0;
    while (w && w[n])
        n++;
    return n;
}

/* \Registry\Machine\X -> HKLM\X, \Registry\User\X -> HKU\X; anything else as it is */
static void reg_native(const char *in, char *out, size_t cap)
{
    if (!str_ncasecmp(in, "\\Registry\\Machine", 17))
        ksnprintf(out, cap, "HKLM%s", in + 17);
    else if (!str_ncasecmp(in, "\\Registry\\User", 14))
        ksnprintf(out, cap, "HKU%s", in + 14);
    else
        ksnprintf(out, cap, "%s", in);
    size_t n = strlen(out);
    while (n && out[n - 1] == '\\')
        out[--n] = 0;
}

static const char *key_path(void *h)
{
    uintptr_t v = (uintptr_t)h;
    if (v < KEY_HANDLE_BASE || v >= KEY_HANDLE_BASE + MAX_KEYS * 4u || (v & 3))
        return NULL;
    return open_keys[(v - KEY_HANDLE_BASE) / 4];
}

struct obj_attr { /* OBJECT_ATTRIBUTES */
    uint32_t length, pad;
    void *root;
    const struct ustr *name;
    uint32_t attributes;
};

/* the registry path OBJECT_ATTRIBUTES name, under its root key when it has one */
static bool attr_path(const struct obj_attr *oa, char *out, size_t cap)
{
    char name[REG_PATH] = "";
    if (!oa)
        return false;
    narrow(oa->name, name, sizeof(name));
    if (oa->root) {
        const char *base = key_path(oa->root);
        if (!base)
            return false;
        ksnprintf(out, cap, name[0] ? "%s\\%s" : "%s", base, name);
        return true;
    }
    reg_native(name, out, cap);
    return true;
}

static NTSTATUS key_open(const char *path, bool create, void **out)
{
    if (!w32_reg_key(path, create))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    for (int i = 0; i < MAX_KEYS; i++) {
        if (open_keys[i])
            continue;
        size_t n = strlen(path) + 1;
        if (!(open_keys[i] = kmalloc(n)))
            return STATUS_INSUFFICIENT_RESOURCES;
        memcpy(open_keys[i], path, n);
        *out = (void *)(uintptr_t)(KEY_HANDLE_BASE + (uint32_t)i * 4u);
        return STATUS_SUCCESS;
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static MS NTSTATUS ZwOpenKey(void **out, uint32_t access, const struct obj_attr *oa)
{
    (void)access;
    char path[REG_PATH];
    if (!out || !attr_path(oa, path, sizeof(path)))
        return STATUS_INVALID_PARAMETER;
    *out = NULL;
    return key_open(path, false, out);
}

static MS NTSTATUS ZwOpenKeyEx(void **out, uint32_t access, const struct obj_attr *oa, uint32_t options)
{
    (void)options;
    return ZwOpenKey(out, access, oa);
}

static MS NTSTATUS ZwCreateKey(void **out, uint32_t access, const struct obj_attr *oa, uint32_t title,
                               const struct ustr *cls, uint32_t options, uint32_t *disposition)
{
    (void)access, (void)title, (void)cls, (void)options;
    char path[REG_PATH];
    if (!out || !attr_path(oa, path, sizeof(path)))
        return STATUS_INVALID_PARAMETER;
    bool existed = w32_reg_key(path, false);
    NTSTATUS st = key_open(path, true, out);
    if (st == STATUS_SUCCESS && disposition)
        *disposition = existed ? 2 : 1; /* REG_OPENED_EXISTING_KEY, REG_CREATED_NEW_KEY */
    return st;
}

static bool close_object_handle(void *h);
static void *object_of_handle(void *h);

static MS NTSTATUS ZwClose(void *h)
{
    uintptr_t v = (uintptr_t)h;
    if (close_object_handle(h))
        return STATUS_SUCCESS;
    if (key_path(h)) {
        kfree(open_keys[(v - KEY_HANDLE_BASE) / 4]);
        open_keys[(v - KEY_HANDLE_BASE) / 4] = NULL;
    }
    return STATUS_SUCCESS;
}

/* KEY_VALUE_BASIC (0), FULL (1) or PARTIAL (2) information about one value */
static NTSTATUS value_info(const char *path, const char *name, int cls, uint8_t *buf, uint32_t len,
                           uint32_t *result)
{
    uint32_t type = 0, size = 0;
    if (!w32_reg_get(path, name, &type, NULL, &size))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    uint32_t nlen = (uint32_t)strlen(name) * 2;
    uint32_t head = cls == 0 ? 12 : cls == 1 ? 20 : cls == 2 ? 12 : 0;
    if (!head)
        return STATUS_INVALID_PARAMETER;
    uint32_t data_at = cls == 1 ? (head + nlen + 7) & ~7u : head;
    uint32_t need = cls == 0 ? head + nlen : data_at + size;
    if (result)
        *result = need;
    if (len < head)
        return STATUS_BUFFER_TOO_SMALL;
    uint32_t w[5] = {0, type, 0, 0, 0};
    if (cls == 0)
        w[2] = nlen;
    else if (cls == 1)
        w[2] = data_at, w[3] = size, w[4] = nlen;
    else
        w[2] = size;
    memcpy(buf, w, head);
    if (cls != 2)
        for (uint32_t i = 0; i < nlen / 2 && head + i * 2 + 2 <= len; i++) {
            uint16_t c = (uint8_t)name[i];
            memcpy(buf + head + i * 2, &c, 2);
        }
    if (cls != 0 && len > data_at) {
        uint32_t room = len - data_at;
        w32_reg_get(path, name, NULL, buf + data_at, &room);
    }
    return len < need ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

static MS NTSTATUS ZwQueryValueKey(void *h, const struct ustr *value, int cls, void *buf, uint32_t len,
                                   uint32_t *result)
{
    const char *path = key_path(h);
    char name[128] = "";
    if (!path)
        return STATUS_INVALID_HANDLE;
    narrow(value, name, sizeof(name));
    return value_info(path, name, cls, buf, len, result);
}

static MS NTSTATUS ZwEnumerateValueKey(void *h, uint32_t index, int cls, void *buf, uint32_t len,
                                       uint32_t *result)
{
    const char *path = key_path(h);
    char name[128];
    if (!path)
        return STATUS_INVALID_HANDLE;
    if (!w32_reg_nth(path, true, index, name, sizeof(name)))
        return STATUS_NO_MORE_ENTRIES;
    return value_info(path, name, cls, buf, len, result);
}

/* KEY_BASIC_INFORMATION (0) or KEY_NODE_INFORMATION (1) of the nth subkey */
static MS NTSTATUS ZwEnumerateKey(void *h, uint32_t index, int cls, void *buf, uint32_t len, uint32_t *result)
{
    const char *path = key_path(h);
    char name[128];
    if (!path)
        return STATUS_INVALID_HANDLE;
    if (!w32_reg_nth(path, false, index, name, sizeof(name)))
        return STATUS_NO_MORE_ENTRIES;
    uint32_t nlen = (uint32_t)strlen(name) * 2, head = cls == 0 ? 16 : cls == 1 ? 24 : 0;
    if (!head)
        return STATUS_INVALID_PARAMETER;
    if (result)
        *result = head + nlen;
    if (len < head)
        return STATUS_BUFFER_TOO_SMALL;
    uint8_t *b = buf;
    memset(b, 0, head);
    if (cls == 1) { /* time, title index, class offset (none), class length, name length */
        uint32_t no_class = 0xffffffffu;
        memcpy(b + 12, &no_class, 4);
    }
    memcpy(b + head - 4, &nlen, 4); /* the name length comes last before the name */
    for (uint32_t i = 0; i < nlen / 2 && head + i * 2 + 2 <= len; i++) {
        uint16_t c = (uint8_t)name[i];
        memcpy(b + head + i * 2, &c, 2);
    }
    return len < head + nlen ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

static MS NTSTATUS ZwSetValueKey(void *h, const struct ustr *value, uint32_t title, uint32_t type,
                                 const void *data, uint32_t size)
{
    (void)title;
    const char *path = key_path(h);
    char name[128] = "";
    if (!path)
        return STATUS_INVALID_HANDLE;
    narrow(value, name, sizeof(name));
    return w32_reg_set(path, name, type, data, size) ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static MS NTSTATUS ZwDeleteValueKey(void *h, const struct ustr *value)
{
    const char *path = key_path(h);
    char name[128] = "";
    if (!path)
        return STATUS_INVALID_HANDLE;
    narrow(value, name, sizeof(name));
    return w32_reg_delete_value(path, name) ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

/* the key RtlQueryRegistryValues and RtlWriteRegistryValue mean by RelativeTo and Path */
static bool relative_path(uint32_t relative, const uint16_t *path, char *out, size_t cap)
{
    static const char *const bases[] = {"",
                                        "HKLM\\System\\CurrentControlSet\\Services",
                                        "HKLM\\System\\CurrentControlSet\\Control",
                                        "HKLM\\Software\\Microsoft\\Windows NT\\CurrentVersion",
                                        "HKLM\\Hardware\\DeviceMap",
                                        "HKCU"};
    char p[REG_PATH];
    if (relative & 0x40000000u) { /* RTL_REGISTRY_HANDLE */
        const char *k = key_path((void *)path);
        if (!k)
            return false;
        ksnprintf(out, cap, "%s", k);
        return true;
    }
    uint32_t r = relative & 0xffffu;
    narrow_w(path, wlen(path), p, sizeof(p));
    if (r == 0) {
        reg_native(p, out, cap);
        return true;
    }
    if (r >= ARRAY_SIZE(bases))
        return false;
    ksnprintf(out, cap, p[0] ? "%s\\%s" : "%s", bases[r], p[0] == '\\' ? p + 1 : p);
    return true;
}

struct query_entry { /* RTL_QUERY_REGISTRY_TABLE */
    NTSTATUS(MS *routine)
    (uint16_t *name, uint32_t type, void *data, uint32_t len, void *ctx, void *entry_ctx);
    uint32_t flags, pad;
    uint16_t *name;
    void *entry_ctx;
    uint32_t default_type, pad2;
    void *default_data;
    uint32_t default_len, pad3;
};

/* RTL_QUERY_REGISTRY_DIRECT: a DWORD, a UNICODE_STRING (allocated when it has no buffer) or sized data */
static void query_direct(void *dst, uint32_t type, const uint8_t *data, uint32_t len)
{
    if (type == 1 || type == 2 || type == 7) { /* strings */
        struct ustr *u = dst;
        uint32_t n = len >= 2 && !data[len - 1] && !data[len - 2] ? len - 2 : len;
        if (!u->buf) {
            u->buf = kmalloc(n + 2);
            if (!u->buf)
                return;
            u->max = (uint16_t)(n + 2);
        }
        n = MIN(n, (uint32_t)(u->max >= 2 ? u->max - 2 : 0));
        memcpy(u->buf, data, n);
        u->buf[n / 2] = 0;
        u->len = (uint16_t)n;
    } else if (len <= 4 && type == 4) {
        memset(dst, 0, 4);
        memcpy(dst, data, len);
    } else { /* a buffer whose size, as a negative LONG, is in its first four bytes */
        int32_t room;
        memcpy(&room, dst, 4);
        if (room < 0)
            memcpy(dst, data, MIN(len, (uint32_t)-room));
        else
            memcpy(dst, data, MIN(len, 4u));
    }
}

static NTSTATUS query_one(const char *path, struct query_entry *e, void *ctx)
{
    char name[128];
    narrow_w(e->name, wlen(e->name), name, sizeof(name));
    uint32_t type = 0, size = 0;
    uint8_t *data = NULL;
    if (w32_reg_get(path, name, &type, NULL, &size)) {
        data = kmalloc(size ? size : 1);
        if (!data)
            return STATUS_INSUFFICIENT_RESOURCES;
        w32_reg_get(path, name, NULL, data, &size);
    } else if (e->default_type) {
        type = e->default_type;
        size = e->default_len;
        if (!size && (type == 1 || type == 2) && e->default_data)
            size = (uint32_t)(wlen(e->default_data) * 2 + 2);
        data = kmalloc(size ? size : 1);
        if (!data)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (e->default_data)
            memcpy(data, e->default_data, size);
    } else {
        return (e->flags & 4) ? STATUS_OBJECT_NAME_NOT_FOUND
                              : STATUS_SUCCESS; /* RTL_QUERY_REGISTRY_REQUIRED */
    }
    NTSTATUS st = STATUS_SUCCESS;
    if (e->flags & 0x20)
        query_direct(e->entry_ctx, type, data, size);
    else if (e->routine)
        st = DRIVER_CALL(e->routine(e->name, type, data, size, ctx, e->entry_ctx));
    kfree(data);
    return st;
}

static MS NTSTATUS RtlQueryRegistryValues(uint32_t relative, const uint16_t *path, struct query_entry *table,
                                          void *ctx, void *env)
{
    (void)env;
    char top[REG_PATH], key[REG_PATH];
    if (!relative_path(relative, path, top, sizeof(top)) || !w32_reg_key(top, false))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    ksnprintf(key, sizeof(key), "%s", top);
    for (struct query_entry *e = table; e && (e->routine || e->name); e++) {
        if (e->flags & 2) /* TOPKEY */
            ksnprintf(key, sizeof(key), "%s", top);
        if (e->flags & 1) { /* SUBKEY: this and later entries read under it */
            char sub[128];
            narrow_w(e->name, wlen(e->name), sub, sizeof(sub));
            ksnprintf(key, sizeof(key), "%s\\%s", top, sub);
            if (!w32_reg_key(key, false))
                return STATUS_OBJECT_NAME_NOT_FOUND;
            continue;
        }
        if (!e->name && e->routine) { /* each value of the key */
            char vname[128];
            for (uint32_t i = 0; w32_reg_nth(key, true, i, vname, sizeof(vname)); i++) {
                uint16_t wide[128];
                size_t n = strlen(vname);
                for (size_t j = 0; j <= n; j++)
                    wide[j] = (uint8_t)vname[j];
                struct query_entry one = *e;
                one.name = wide;
                NTSTATUS st = query_one(key, &one, ctx);
                if (st < 0)
                    return st;
            }
            continue;
        }
        NTSTATUS st = e->name ? query_one(key, e, ctx) : STATUS_SUCCESS;
        if (st < 0)
            return st;
    }
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlWriteRegistryValue(uint32_t relative, const uint16_t *path, const uint16_t *value,
                                         uint32_t type, const void *data, uint32_t len)
{
    char key[REG_PATH], name[128];
    if (!relative_path(relative, path, key, sizeof(key)))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    narrow_w(value, wlen(value), name, sizeof(name));
    return w32_reg_set(key, name, type, data, len) ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static MS NTSTATUS RtlCheckRegistryKey(uint32_t relative, const uint16_t *path)
{
    char key[REG_PATH];
    return relative_path(relative, path, key, sizeof(key)) && w32_reg_key(key, false)
               ? STATUS_SUCCESS
               : STATUS_OBJECT_NAME_NOT_FOUND;
}

static MS NTSTATUS RtlCreateRegistryKey(uint32_t relative, const uint16_t *path)
{
    char key[REG_PATH];
    return relative_path(relative, path, key, sizeof(key)) && w32_reg_key(key, true)
               ? STATUS_SUCCESS
               : STATUS_OBJECT_NAME_NOT_FOUND;
}

static MS NTSTATUS registry_none(void)
{
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

static MS NTSTATUS status_ok(void)
{
    return STATUS_SUCCESS;
}

static MS void nothing(void)
{
}

static MS uint8_t yes(void)
{
    return 1;
}

static MS uint8_t no(void)
{
    return 0;
}

/* pools: the kernel heap. Windows promises drivers that a block of a page or more starts on a page. */
static void *pool_block(size_t size)
{
    return size >= 4096 ? kmalloc_page_aligned(size) : kmalloc(size ? size : 1);
}

static MS void *ExAllocatePoolWithTag(uint32_t type, size_t size, uint32_t tag)
{
    (void)type, (void)tag;
    return pool_block(size);
}

static MS void *ExAllocatePool(uint32_t type, size_t size)
{
    return ExAllocatePoolWithTag(type, size, 0);
}

static MS void *ExAllocatePoolWithQuotaTag(uint32_t type, size_t size, uint32_t tag)
{
    return ExAllocatePoolWithTag(type, size, tag);
}

static MS void *ExAllocatePool2(uint64_t flags, size_t size, uint32_t tag)
{
    (void)tag;
    void *p = pool_block(size);
    if (p && !(flags & 1)) /* POOL_FLAG_UNINITIALIZED */
        memset(p, 0, size);
    return p;
}

static MS void *ExAllocatePool3(uint64_t flags, size_t size, uint32_t tag, void *params, uint32_t count)
{
    (void)params, (void)count;
    return ExAllocatePool2(flags, size, tag);
}

static MS void ExFreePoolWithTag(void *p, uint32_t tag)
{
    (void)tag;
    kfree(p);
}

static MS void ExFreePool(void *p)
{
    kfree(p);
}

/* memory and I/O space */
static MS void *MmMapIoSpace(uint64_t phys, size_t size, uint32_t cache)
{
    (void)cache;
    if (!size)
        return NULL;
    uint64_t base = phys & ~0xfffull;
    uint8_t *m = vmm_map_uncached(base, (size_t)(phys - base + size + 0xfff) & ~(size_t)0xfff);
    return m ? m + (phys - base) : NULL;
}

static MS void *MmMapIoSpaceEx(uint64_t phys, size_t size, uint32_t protect)
{
    (void)protect;
    return MmMapIoSpace(phys, size, 0);
}

/* CM_PARTIAL_RESOURCE_DESCRIPTOR of a port or memory range: where it starts, and how long it is. A large range
   keeps its length without the low bits its flags name. */
static MS uint64_t RtlCmDecodeMemIoResource(const uint8_t *d, uint64_t *start)
{
    if (!d || (d[0] != 1 && d[0] != 3 && d[0] != 7))
        return 0;
    uint64_t at;
    uint32_t length;
    memcpy(&at, d + 4, 8);
    memcpy(&length, d + 12, 4);
    if (start)
        *start = at;
    if (d[0] != 7) /* CmResourceTypeMemoryLarge */
        return length;
    uint16_t flags;
    memcpy(&flags, d + 2, 2);
    return (uint64_t)length << (flags & 0x800 ? 32 : flags & 0x400 ? 16 : 8);
}

static MS uint64_t MmGetPhysicalAddress(void *va)
{
    return vmm_phys_any((uintptr_t)va);
}

static MS uint8_t MmIsAddressValid(void *va)
{
    uintptr_t v = (uintptr_t)va;
    return v >> 32 ? (v >> 39 & 511) == (KUSER_HIGH >> 39 & 511) : vmm_mapped(v);
}

static MS void *MmAllocateContiguousMemory(size_t size, uint64_t highest)
{
    (void)highest;
    void *p = kmalloc_pages((size + 0xfff) & ~(size_t)0xfff);
    if (p)
        memset(p, 0, size);
    return p;
}

static MS void *MmAllocateContiguousMemorySpecifyCache(size_t size, uint64_t lowest, uint64_t highest,
                                                       uint64_t boundary, uint32_t cache)
{
    (void)lowest, (void)boundary, (void)cache;
    return MmAllocateContiguousMemory(size, highest);
}

static MS void MmFreeContiguousMemory(void *p)
{
    kfree_pages(p);
}

static MS void *MmAllocateNonCachedMemory(size_t size)
{
    return MmAllocateContiguousMemory(size, ~0ull);
}

static MS void MmFreeNonCachedMemory(void *p, size_t size)
{
    (void)size;
    kfree_pages(p);
}

static MS struct mdl *IoAllocateMdl(void *va, uint32_t len, uint8_t secondary, uint8_t charge,
                                    struct irp *irp)
{
    (void)secondary, (void)charge;
    struct mdl *m = kzalloc(sizeof(*m) + 8 * ((len + 0x1fffu) / 0x1000u));
    if (!m)
        return NULL;
    m->size = (int16_t)(sizeof(*m) + 8 * ((len + 0x1fffu) / 0x1000u));
    m->start = (void *)((uintptr_t)va & ~(uintptr_t)0xfff);
    m->offset = (uint32_t)((uintptr_t)va & 0xfff);
    m->count = len;
    m->mapped = va;
    if (irp && !irp->mdl)
        irp->mdl = m;
    return m;
}

static MS void IoFreeMdl(struct mdl *m)
{
    kfree(m);
}

/* the MDL's page list (MmGetMdlPfnArray), which DMA drivers read: present pages, written once first when the
   device will write them, so a copy-on-write page is the process's own before its frame is handed out */
static void mdl_pages(struct mdl *m, bool touch, bool write)
{
    uint8_t *va = (uint8_t *)m->start;
    uint32_t n = (uint32_t)((m->offset + m->count + 0xfffu) >> 12);
    uint64_t *pfn = (uint64_t *)(m + 1);
    for (uint32_t i = 0; i < n; i++, va += 0x1000) {
        volatile uint8_t *b = va + (i ? 0 : m->offset);
        if (touch) {
            uint8_t v = *b;
            if (write)
                *b = v;
        }
        pfn[i] = vmm_phys_any((uintptr_t)va) >> 12;
    }
}

static MS void MmProbeAndLockPages(struct mdl *m, int mode, int op)
{
    (void)mode;
    mdl_pages(m, true, op != 0);
    m->flags |= MDL_PAGES_LOCKED;
}

static MS void MmBuildMdlForNonPagedPool(struct mdl *m)
{
    mdl_pages(m, false, false);
    m->flags |= MDL_SOURCE_IS_NONPAGED_POOL;
    m->mapped = (uint8_t *)m->start + m->offset;
}

static MS void *MmMapLockedPagesSpecifyCache(struct mdl *m, int mode, int cache, void *at, uint32_t bug,
                                             uint32_t prio); /* in ntmore.inc */

/* time */
static MS uint64_t KeQueryPerformanceCounter(uint64_t *freq)
{
    if (freq)
        *freq = 10000000ull;
    return hal_ticks_ms() * 10000ull;
}

static MS void KeQuerySystemTimePrecise(uint64_t *t)
{
    *t = (time_now_ms() + 11644473600000ull) * 10000ull;
}

static MS uint64_t KeQueryInterruptTime(void)
{
    return hal_ticks_ms() * 10000ull;
}

static MS uint64_t KeQueryUnbiasedInterruptTime(void)
{
    return hal_ticks_ms() * 10000ull;
}

static MS uint32_t KeQueryTimeIncrement(void)
{
    return 156250;
}

static MS void KeStallExecutionProcessor(uint32_t us)
{
    uint64_t end = hal_ticks_ms() + (us + 999) / 1000;
    if (us >= 1000) {
        while (hal_ticks_ms() < end)
            __asm__ volatile("pause");
        return;
    }
    for (uint32_t i = 0; i < us * 8; i++) /* about a microsecond per eight port reads */
        inb(0x80);
}

/* ---- system threads (PsCreateSystemThread) and work items. SynthOS runs a driver's code on the thread that
   called it, so a driver's own threads take turns: each has its own stack, runs until it waits, sleeps or ends,
   and the kernel's waits (ntk_service) and a driver's own waits outside its threads give them their turns. */

#define MAX_THREADS 16
#define THREAD_STACK (64 * 1024)
#define THREAD_HANDLE_BASE 0x7d000000u
#define THREAD_OBJECT 0x600 /* a KTHREAD's size; its dispatcher header is signalled when the thread ends */
#define NO_WAKE (~0ull)

enum { T_FREE, T_READY, T_WAITING, T_DONE };

struct sys_thread {
    int state;
    uint8_t *stack;
    uint32_t esp;
    void(MS *fn)(void *);
    void *ctx;
    uint8_t *obj; /* the KTHREAD drivers wait for; kept until its driver goes */
    struct dispatcher_header *wait_on;
    uint64_t wake_at; /* hal_ticks_ms, or NO_WAKE */
    NTSTATUS wait_result, exit_status;
    uint32_t id;
    uint8_t fpu_area[ARCH_FPU_AREA + 64];
};

static struct sys_thread threads[MAX_THREADS];
static struct sys_thread *running; /* the driver thread on the processor now */
static uint32_t sched_esp;         /* where a driver thread goes back to when it waits */
static int threads_live;
static uint8_t sched_fpu[ARCH_FPU_AREA + 64];

static uint8_t *fpu_of(uint8_t *area)
{
    return (uint8_t *)(((uintptr_t)area + 63) & ~(uintptr_t)63);
}

/* gives the processor back to whoever ran the threads; the thread carries on from here when its turn comes */
static void thread_yield(void)
{
    struct sys_thread *t = running;
    arch_fpu_save(fpu_of(t->fpu_area));
    arch_switch(&t->esp, sched_esp);
    arch_fpu_restore(fpu_of(t->fpu_area));
}

/* a wait inside a driver thread: until h is signalled (h may be NULL) or ms pass (NO_WAKE: no end) */
static NTSTATUS thread_wait(struct dispatcher_header *h, uint64_t ms)
{
    struct sys_thread *t = running;
    t->wait_on = h;
    t->wake_at = ms == NO_WAKE ? NO_WAKE : hal_ticks_ms() + ms;
    t->wait_result = STATUS_SUCCESS;
    t->state = T_WAITING;
    thread_yield();
    return t->wait_result;
}

static bool take(struct dispatcher_header *h);
static void run_threads(void);

static MS NTSTATUS KeDelayExecutionThread(int8_t mode, uint8_t alertable, const int64_t *interval)
{
    (void)mode, (void)alertable;
    int64_t t = interval ? *interval : 0;
    uint64_t ms = t < 0 ? (uint64_t)(-t) / 10000u : 0;
    if (t > 0) { /* absolute, in 100 ns since 1601 */
        uint64_t now = (time_now_ms() + 11644473600000ull) * 10000ull;
        ms = (uint64_t)t > now ? ((uint64_t)t - now) / 10000u : 0;
    }
    if (running) /* a driver thread lets the others run meanwhile */
        return thread_wait(NULL, ms);
    uint64_t end = hal_ticks_ms() + MIN(ms, 60000u);
    while (threads_live && hal_ticks_ms() < end) { /* so do the driver's other calls, for its threads */
        run_threads();
        hal_sleep_ms(1);
    }
    if (hal_ticks_ms() < end)
        hal_sleep_ms((uint32_t)(end - hal_ticks_ms()));
    return STATUS_SUCCESS;
}

/* synchronisation: a driver's code runs on the calling thread to the end, so waits only look */
static MS void KeInitializeEvent(struct dispatcher_header *e, int type, uint8_t state)
{
    memset(e, 0, sizeof(*e));
    e->type = (uint8_t)type; /* 0 notification, 1 synchronization */
    e->size = 6;
    e->signal = state;
    e->list[0] = e->list[1] = &e->list[0];
}

static MS int32_t KeSetEvent(struct dispatcher_header *e, int32_t boost, uint8_t wait)
{
    (void)boost, (void)wait;
    int32_t was = e->signal;
    e->signal = 1;
    return was;
}

static MS int32_t KeResetEvent(struct dispatcher_header *e)
{
    int32_t was = e->signal;
    e->signal = 0;
    return was;
}

static MS void KeClearEvent(struct dispatcher_header *e)
{
    e->signal = 0;
}

static MS int32_t KeReadStateEvent(struct dispatcher_header *e)
{
    return e->signal;
}

static MS void KeInitializeMutex(struct dispatcher_header *m, uint32_t level)
{
    (void)level;
    memset(m, 0, 56);
    m->type = 2;
    m->signal = 1;
    m->list[0] = m->list[1] = &m->list[0];
}

static MS int32_t KeReleaseMutex(struct dispatcher_header *m, uint8_t wait)
{
    (void)wait;
    return m->signal++;
}

static MS void KeInitializeSemaphore(struct dispatcher_header *s, int32_t count, int32_t limit)
{
    memset(s, 0, 32);
    s->type = 5;
    s->signal = count;
    memcpy((uint8_t *)s + 24, &limit, 4);
}

static MS int32_t KeReleaseSemaphore(struct dispatcher_header *s, int32_t boost, int32_t adjust, uint8_t wait)
{
    (void)boost, (void)wait;
    int32_t was = s->signal;
    s->signal += adjust;
    return was;
}

static bool take(struct dispatcher_header *h)
{
    if (h->signal <= 0)
        return false;
    if (h->type == 1 || h->type == 9) /* synchronization event, timer */
        h->signal = 0;
    else if (h->type == 2 || h->type == 5) /* mutex, semaphore */
        h->signal--;
    return true;
}

static volatile int dpcs_queued; /* DPCs that interrupts queued (below) */
static int interrupts_live;       /* ISRs connected (below): a DPC of theirs can set what a driver waits for */

static volatile bool usb_due; /* usbk.inc: a transfer came back, or a USB device came or went */
static bool usb_hooked;     /* usbk.inc: a USB driver was loaded */
static bool usb_waiting(void);
static int polling_waits; /* driver code waiting outside a driver thread, the service running under it */

/* a wait outside any driver thread: in a request's dispatch routine, or DriverEntry; the service runs meanwhile,
   so what the object waits for can happen */
static NTSTATUS wait_polling(struct dispatcher_header *h, uint64_t start, uint64_t limit)
{
    for (;;) {
        if (take(h))
            return STATUS_SUCCESS;
        if (hal_ticks_ms() - start >= limit)
            return STATUS_TIMEOUT;
        /* a timer, a driver thread or an interrupt's DPC */
        if ((timers_set && h->type >= 8 && h->type <= 9) || threads_live || interrupts_live || dpcs_queued ||
            usb_due || usb_waiting()) {
            ntk_service();
            if (take(h))
                return STATUS_SUCCESS;
            bool usb = usb_waiting();
            if ((threads_live || interrupts_live || usb) && hal_ticks_ms() - start <= 60000) {
                hal_sleep_ms(1);
                continue;
            }
            if (!threads_live && !interrupts_live && !usb)
                continue;
        }
        if (hal_ticks_ms() - start > 10000) { /* nothing else can set it while this thread waits */
            klog("ntk: a driver waits for an object nobody signals; giving up");
            return STATUS_TIMEOUT;
        }
        hal_sleep_ms(1);
    }
}

static MS NTSTATUS KeWaitForSingleObject(void *obj, int reason, int8_t mode, uint8_t alertable,
                                         const int64_t *timeout)
{
    (void)reason, (void)mode, (void)alertable;
    struct dispatcher_header *h = obj;
    uint64_t start = hal_ticks_ms(), limit = ~0ull;
    if (timeout)
        limit = *timeout < 0 ? (uint64_t)(-*timeout) / 10000u : 0;
    if (running) { /* a driver thread waits in turn with the others */
        if (take(h))
            return STATUS_SUCCESS;
        if (!limit)
            return STATUS_TIMEOUT;
        return thread_wait(h, limit == ~0ull ? NO_WAKE : limit);
    }
    polling_waits++;
    NTSTATUS st = wait_polling(h, start, limit);
    polling_waits--;
    return st;
}

static MS NTSTATUS KeWaitForMultipleObjects(uint32_t count, void **objs, int type, int reason, int8_t mode,
                                            uint8_t alertable, const int64_t *timeout, void *blocks)
{
    (void)type, (void)blocks;
    for (uint32_t i = 0; i < count; i++)
        if (((struct dispatcher_header *)objs[i])->signal > 0)
            return KeWaitForSingleObject(objs[i], reason, mode, alertable, timeout) == STATUS_SUCCESS
                       ? (NTSTATUS)i
                       : STATUS_TIMEOUT;
    return count ? KeWaitForSingleObject(objs[0], reason, mode, alertable, timeout) : STATUS_SUCCESS;
}

static MS uint8_t KeAcquireSpinLockRaiseToDpc(uint64_t *lock)
{
    (void)lock;
    return 0;
}

static MS void KeReleaseSpinLock(uint64_t *lock, uint8_t irql)
{
    (void)lock, (void)irql;
}

static MS void KeAcquireInStackQueuedSpinLock(uint64_t *lock, void *handle)
{
    (void)lock;
    memset(handle, 0, 24);
}

static MS void KeReleaseInStackQueuedSpinLock(void *handle)
{
    (void)handle;
}

static MS uint8_t KeGetCurrentIrql(void)
{
    return 0;
}

static MS uint8_t KfRaiseIrql(uint8_t irql)
{
    (void)irql;
    return 0;
}

static MS void *KeGetCurrentThread(void)
{
    return running ? running->obj : fake_thread;
}

static MS void *IoGetCurrentProcess(void)
{
    return fake_process;
}

static MS uint64_t PsGetCurrentProcessId(void)
{
    return running ? 4 : caller_pid; /* driver threads belong to the System process */
}

static MS uint64_t PsGetCurrentThreadId(void)
{
    return running ? running->id : caller_tid;
}

static struct sys_thread *thread_of_object(const void *obj)
{
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].obj && threads[i].obj == obj)
            return &threads[i];
    return NULL;
}

static MS uint64_t PsGetThreadId(void *thread)
{
    struct sys_thread *t = thread_of_object(thread);
    return t ? t->id : caller_tid;
}

static MS int8_t ExGetPreviousMode(void)
{
    return 1; /* UserMode: the request came from a program */
}

static MS uint32_t KeQueryActiveProcessorCount(uint64_t *mask)
{
    int n = hal_cpu_count();
    if (mask)
        *mask = n >= 64 ? ~0ull : (1ull << n) - 1;
    return (uint32_t)n;
}

static MS uint32_t KeQueryActiveProcessorCountEx(uint16_t group)
{
    return group == 0 || group == 0xffff ? (uint32_t)hal_cpu_count() : 0;
}

static MS uint64_t KeQueryActiveProcessors(void)
{
    uint64_t m;
    KeQueryActiveProcessorCount(&m);
    return m;
}

static MS uint32_t KeGetCurrentProcessorNumberEx(void *number)
{
    if (number)
        memset(number, 0, 4);
    return 0;
}

static MS uint64_t KeSetSystemAffinityThreadEx(uint64_t mask)
{
    (void)mask;
    return 0;
}

static MS uint64_t KeIpiGenericCall(uint64_t(MS *fn)(uint64_t), uint64_t ctx)
{
    return fn(ctx); /* on this processor only */
}

static MS void KeBugCheckEx(uint32_t code, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    klog("ntk: a driver stopped the system: bug check %x (%llx, %llx, %llx, %llx)", code,
         (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);
    panic("a Windows driver stopped the system (bug check 0x%x)", code);
}

static MS void KeBugCheck(uint32_t code)
{
    KeBugCheckEx(code, 0, 0, 0, 0);
}

/* DPCs and timers: a DPC queued runs at once; timers fire from ntk_service() */
struct kdpc {
    uint8_t type, importance;
    uint16_t number;
    uint32_t pad;
    void *list[2];
    void(MS *routine)(struct kdpc *, void *, void *, void *);
    void *context, *arg1, *arg2;
};

static MS void KeInitializeDpc(struct kdpc *d, void(MS *routine)(struct kdpc *, void *, void *, void *),
                               void *ctx)
{
    memset(d, 0, sizeof(*d));
    d->type = 0x13;
    d->routine = routine;
    d->context = ctx;
}

/* A DPC queued at an interrupt (an ISR's IoRequestDpc) waits here for ntk_service(); one queued anywhere else runs
   at once, as the processor would get to it before the caller goes on. */
#define MAX_DPCS 32
static struct queued_dpc {
    struct kdpc *dpc;
    void *a1, *a2;
} dpc_queue[MAX_DPCS];

static MS uint8_t KeInsertQueueDpc(struct kdpc *d, void *a1, void *a2)
{
    if (!hal_in_interrupt()) {
        d->routine(d, d->context, a1, a2);
        return 1;
    }
    for (int i = 0; i < MAX_DPCS; i++)
        if (dpc_queue[i].dpc == d)
            return 0; /* already queued */
    for (int i = 0; i < MAX_DPCS; i++)
        if (!dpc_queue[i].dpc) {
            dpc_queue[i] = (struct queued_dpc){d, a1, a2};
            dpcs_queued++;
            return 1;
        }
    return 0;
}

static MS uint8_t KeRemoveQueueDpc(struct kdpc *d)
{
    uint32_t flags = hal_irq_save();
    uint8_t found = 0;
    for (int i = 0; i < MAX_DPCS; i++)
        if (dpc_queue[i].dpc == d) {
            dpc_queue[i].dpc = NULL;
            dpcs_queued--;
            found = 1;
        }
    hal_irq_restore(flags);
    return found;
}

static int run_queued_dpc(struct queued_dpc q)
{
    q.dpc->routine(q.dpc, q.dpc->context, q.a1, q.a2);
    return 0;
}

/* runs the DPCs that interrupts queued, each with interrupts on */
static void run_dpcs(void)
{
    while (dpcs_queued > 0) {
        struct queued_dpc q = {0};
        uint32_t flags = hal_irq_save();
        for (int i = 0; i < MAX_DPCS && !q.dpc; i++)
            if (dpc_queue[i].dpc) {
                q = dpc_queue[i];
                dpc_queue[i].dpc = NULL;
                dpcs_queued--;
            }
        hal_irq_restore(flags);
        if (!q.dpc)
            break;
        DRIVER_CALL(run_queued_dpc(q));
    }
}

static MS void KeFlushQueuedDpcs(void)
{
    if (!hal_in_interrupt())
        run_dpcs();
}

static MS void KeInitializeTimer(struct dispatcher_header *t)
{
    memset(t, 0, 64);
    t->type = 8;
}

static MS void KeInitializeTimerEx(struct dispatcher_header *t, int type)
{
    KeInitializeTimer(t);
    t->type = type ? 9 : 8;
}

/* timers set are kept here and fired by ntk_service(), which the kernel's waits call */
#define MAX_TIMERS 64
static struct ktimer_slot {
    struct dispatcher_header *timer;
    struct kdpc *dpc;
    uint64_t due; /* hal_ticks_ms */
    uint32_t period;
} timers[MAX_TIMERS];

static int timer_find(const struct dispatcher_header *t)
{
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i].timer == t)
            return i;
    return -1;
}

static MS uint8_t KeCancelTimer(struct dispatcher_header *t)
{
    int i = timer_find(t);
    if (i < 0)
        return 0;
    timers[i].timer = NULL;
    timers_set--;
    t->inserted = 0;
    return 1;
}

static MS uint8_t KeSetTimerEx(struct dispatcher_header *t, int64_t due, int32_t period, struct kdpc *dpc)
{
    uint8_t was = KeCancelTimer(t);
    uint64_t ms;
    if (due < 0) {
        ms = (uint64_t)(-due) / 10000u;
    } else { /* absolute, in 100 ns since 1601 */
        uint64_t now = (time_now_ms() + 11644473600000ull) * 10000ull;
        ms = (uint64_t)due > now ? ((uint64_t)due - now) / 10000u : 0;
    }
    int i = timer_find(NULL);
    if (i < 0) {
        klog("ntk: more than %d driver timers", MAX_TIMERS);
        return was;
    }
    timers[i] = (struct ktimer_slot){t, dpc, hal_ticks_ms() + ms, period > 0 ? (uint32_t)period : 0};
    timers_set++;
    t->signal = 0;
    t->inserted = 1;
    return was;
}

static MS uint8_t KeSetTimer(struct dispatcher_header *t, int64_t due, struct kdpc *dpc)
{
    return KeSetTimerEx(t, due, 0, dpc);
}

static MS uint8_t KeReadStateTimer(struct dispatcher_header *t)
{
    return t->signal > 0;
}

static int run_dpc(struct kdpc *d)
{
    d->routine(d, d->context, NULL, NULL);
    return 0;
}

static int ndis_returns_waiting; /* ndis.inc */
static bool ndis_attach_due;     /* ndisflt.inc: a filter or protocol driver registered, or a card came */
static int ndis_modules_running; /* ndisflt.inc: filter modules in a card's data path */
static void ndis_service(void);
static void usbk_service(void);
static void usbk_watch(void);
static void ntk_prepare(void);

void ntk_service(void)
{
    static bool busy;
    usbk_watch();
    if (usb_hooked && !running && !hal_in_interrupt())
        usb_service(); /* devices plugged in or out while a program or a driver waits: the shell is not reading keys */
    if ((!timers_set && !threads_live && !dpcs_queued && !ndis_returns_waiting && !ndis_attach_due &&
         !ndis_modules_running && !usb_due) ||
        busy || running ||
        hal_in_interrupt())
        return;
    busy = true;
    ndis_service();
    usbk_service();
    run_dpcs();
    uint64_t now = hal_ticks_ms();
    for (int i = 0; i < MAX_TIMERS; i++) {
        struct ktimer_slot *k = &timers[i];
        if (!k->timer || now < k->due)
            continue;
        struct dispatcher_header *t = k->timer;
        struct kdpc *dpc = k->dpc;
        t->signal = 1;
        if (k->period) {
            k->due = now + k->period;
        } else {
            k->timer = NULL;
            timers_set--;
            t->inserted = 0;
        }
        if (dpc && dpc->routine)
            DRIVER_CALL(run_dpc(dpc));
    }
    run_threads();
    busy = false;
}

/* ---- interrupts

   A driver's ISR is put on a PIC line next to whatever answered the line before (a line can be shared, as PCI
   lines are): the line's old handler runs first, then each ISR connected to it, with the driver's GS and with the
   floating-point registers kept for the code the interrupt stopped. A line's vector, as HalGetInterruptVector and
   a device's resources give it, is VECTOR_BASE + the line. */
#define MAX_INTERRUPTS 8
#define VECTOR_BASE 0x30u
#define DEVICE_IRQL 12
#define KINTERRUPT_SIZE 0x100
static struct kint {
    uint8_t *obj; /* the KINTERRUPT the driver holds */
    uint8_t(MS *isr)(void *, void *);
    void *ctx;
    int line;
    uint32_t lock_flags;
    uint32_t count;
} kints[MAX_INTERRUPTS];
static irq_handler line_before[16];
static bool line_ours[16];
static uint8_t irq_fpu[ARCH_FPU_AREA] __attribute__((aligned(64)));

static int call_isr(struct kint *k)
{
    return k->isr(k->obj, k->ctx);
}

static void ntk_irq(struct regs *r)
{
    int line = (int)r->vector - 32;
    if (line < 0 || line >= 16)
        return;
    if (line_before[line])
        line_before[line](r);
    bool saved = false;
    for (int i = 0; i < MAX_INTERRUPTS; i++) {
        struct kint *k = &kints[i];
        if (!k->obj || k->line != line)
            continue;
        if (!saved)
            arch_fpu_save(irq_fpu), saved = true;
        if (DRIVER_CALL(call_isr(k)))
            k->count++;
    }
    if (saved)
        arch_fpu_restore(irq_fpu);
}

static int line_of_vector(uint32_t vector)
{
    if (vector >= VECTOR_BASE && vector < VECTOR_BASE + 16)
        return (int)(vector - VECTOR_BASE);
    return vector < 16 ? (int)vector : -1;
}

static MS uint32_t HalGetInterruptVector(int type, uint32_t bus, uint32_t level, uint32_t vector, uint8_t *irql,
                                         uint64_t *affinity)
{
    (void)type, (void)bus, (void)vector;
    if (level >= 16)
        return 0;
    if (irql)
        *irql = DEVICE_IRQL;
    if (affinity)
        *affinity = 1;
    return VECTOR_BASE + level;
}

static NTSTATUS connect_line(void **out, void *isr, void *ctx, int line)
{
    if (!out || !isr || line < 1 || line >= 16 || line == 2)
        return STATUS_INVALID_PARAMETER;
    uint8_t *obj = kzalloc(KINTERRUPT_SIZE);
    if (!obj)
        return STATUS_INSUFFICIENT_RESOURCES;
    *(uint16_t *)obj = 0x16; /* InterruptObject */
    *(uint16_t *)(obj + 2) = KINTERRUPT_SIZE;
    uint32_t flags = hal_irq_save();
    struct kint *k = NULL;
    for (int i = 0; i < MAX_INTERRUPTS && !k; i++)
        if (!kints[i].obj)
            k = &kints[i];
    if (!k) {
        hal_irq_restore(flags);
        kfree(obj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *k = (struct kint){.obj = obj, .isr = (uint8_t(MS *)(void *, void *))isr, .ctx = ctx, .line = line};
    interrupts_live++;
    if (!line_ours[line]) {
        line_before[line] = irq_current(line);
        line_ours[line] = true;
        irq_install(line, ntk_irq);
    }
    hal_irq_restore(flags);
    *out = obj;
    klog("ntk: interrupt connected on line %d", line);
    return STATUS_SUCCESS;
}

static struct kint *kint_of(const void *obj)
{
    for (int i = 0; obj && i < MAX_INTERRUPTS; i++)
        if (kints[i].obj == obj)
            return &kints[i];
    return NULL;
}

static void disconnect(struct kint *k)
{
    uint32_t flags = hal_irq_save();
    int line = k->line;
    uint8_t *obj = k->obj;
    k->obj = NULL;
    interrupts_live--;
    bool left = false;
    for (int i = 0; i < MAX_INTERRUPTS; i++)
        left |= kints[i].obj && kints[i].line == line;
    if (!left && line_ours[line]) {
        line_ours[line] = false;
        if (line_before[line])
            irq_install(line, line_before[line]);
        else
            irq_remove(line);
        line_before[line] = NULL;
    }
    hal_irq_restore(flags);
    kfree(obj);
}

static MS NTSTATUS IoConnectInterrupt(void **out, void *isr, void *ctx, void *lock, uint32_t vector, uint8_t irql,
                                      uint8_t sync_irql, int mode, uint8_t share, uint64_t mask, uint8_t floating)
{
    (void)lock, (void)irql, (void)sync_irql, (void)mode, (void)share, (void)mask, (void)floating;
    return connect_line(out, isr, ctx, line_of_vector(vector));
}

static MS void IoDisconnectInterrupt(void *obj)
{
    struct kint *k = kint_of(obj);
    if (k)
        disconnect(k);
}

static int pdo_line(const void *pdo);

/* IO_CONNECT_INTERRUPT_PARAMETERS: fully specified (1), line based (2), or message based (3), which falls back to
   the device's line, as on a machine without MSI, and says so in Version */
static MS NTSTATUS IoConnectInterruptEx(uint8_t *p)
{
    uint32_t *version = (uint32_t *)p;
    void *pdo = *(void **)(p + 8);
    void **out = *(void ***)(p + 16);
    void *routine = *(void **)(p + 24), *ctx = *(void **)(p + 32);
    switch (*version) {
    case 1:
        return connect_line(out, routine, ctx, line_of_vector(*(uint32_t *)(p + 52)));
    case 2:
        return connect_line(out, routine, ctx, pdo_line(pdo));
    case 3: {
        void *fallback = *(void **)(p + 56);
        if (!fallback)
            return STATUS_NOT_SUPPORTED;
        NTSTATUS s = connect_line(out, fallback, ctx, pdo_line(pdo));
        if (s >= 0)
            *version = 2;
        return s;
    }
    }
    return STATUS_INVALID_PARAMETER;
}

static MS void IoDisconnectInterruptEx(uint8_t *p)
{
    struct kint *k = kint_of(*(void **)(p + 8));
    if (k)
        disconnect(k);
}

static MS uint8_t KeSynchronizeExecution(void *obj, uint8_t(MS *routine)(void *), void *ctx)
{
    (void)obj;
    uint32_t flags = hal_irq_save();
    uint8_t r = routine(ctx);
    hal_irq_restore(flags);
    return r;
}

static MS uint8_t KeAcquireInterruptSpinLock(void *obj)
{
    uint32_t flags = hal_irq_save();
    struct kint *k = kint_of(obj);
    if (k)
        k->lock_flags = flags;
    return 0;
}

static MS void KeReleaseInterruptSpinLock(void *obj, uint8_t irql)
{
    (void)irql;
    struct kint *k = kint_of(obj);
    hal_irq_restore(k ? k->lock_flags : 0x200);
}

static MS NTSTATUS IoReportResourceForDetection(void *drv, void *drv_list, uint32_t drv_size, void *dev,
                                                void *dev_list, uint32_t dev_size, uint8_t *conflict)
{
    (void)drv, (void)drv_list, (void)drv_size, (void)dev, (void)dev_list, (void)dev_size;
    if (conflict)
        *conflict = 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS IoReportResourceUsage(void *cls, void *drv, void *drv_list, uint32_t drv_size, void *dev,
                                         void *dev_list, uint32_t dev_size, uint8_t override, uint8_t *conflict)
{
    (void)cls, (void)override;
    return IoReportResourceForDetection(drv, drv_list, drv_size, dev, dev_list, dev_size, conflict);
}

/* a driver going away takes its interrupts and queued DPCs with it */
static void interrupts_drop(const uint8_t *image, uint32_t size)
{
    for (int i = 0; i < MAX_INTERRUPTS; i++)
        if (kints[i].obj && (const uint8_t *)(uintptr_t)kints[i].isr >= image &&
            (const uint8_t *)(uintptr_t)kints[i].isr < image + size) {
            klog("ntk: driver left an interrupt connected on line %d", kints[i].line);
            disconnect(&kints[i]);
        }
    uint32_t flags = hal_irq_save();
    for (int i = 0; i < MAX_DPCS; i++)
        if (dpc_queue[i].dpc && (const uint8_t *)(uintptr_t)dpc_queue[i].dpc->routine >= image &&
            (const uint8_t *)(uintptr_t)dpc_queue[i].dpc->routine < image + size) {
            dpc_queue[i].dpc = NULL;
            dpcs_queued--;
        }
    hal_irq_restore(flags);
}


/* a driver going away takes its timers with it */
static void timers_drop(const uint8_t *image, uint32_t size)
{
    for (int i = 0; i < MAX_TIMERS; i++) {
        struct ktimer_slot *k = &timers[i];
        uintptr_t r = k->dpc ? (uintptr_t)k->dpc->routine : 0;
        if (k->timer && r >= (uintptr_t)image && r < (uintptr_t)image + size) {
            k->timer = NULL;
            timers_set--;
        }
    }
}

static void thread_entry(void)
{
    struct sys_thread *t = running;
    arch_fpu_restore(fpu_of(t->fpu_area));
    t->fn(t->ctx);
    t->exit_status = STATUS_SUCCESS;
    t->state = T_DONE;
    uint32_t dead;
    arch_switch(&dead, sched_esp);
    for (;;)
        ;
}

/* the stack arch_switch starts a thread from: the flags, six saved registers, then thread_entry */
static uint32_t thread_frame(uint8_t *top)
{
    uint64_t *sp = (uint64_t *)(((uintptr_t)top - 64) & ~(uintptr_t)15);
    *--sp = 0;
    *--sp = (uint64_t)(uintptr_t)thread_entry;
    for (int i = 0; i < 6; i++)
        *--sp = 0;
    *--sp = 0x202;
    return (uint32_t)(uintptr_t)sp;
}

/* a thread is the driver's while its code is in the driver's image */
static bool thread_in(const struct sys_thread *t, const uint8_t *image, uint32_t size)
{
    uintptr_t f = (uintptr_t)t->fn;
    return f >= (uintptr_t)image && f < (uintptr_t)image + size;
}

static NTSTATUS thread_start(void(MS *fn)(void *), void *ctx, void **handle, void **object)
{
    struct sys_thread *t = NULL;
    for (int i = 0; i < MAX_THREADS && !t; i++)
        if (threads[i].state == T_FREE && !threads[i].obj)
            t = &threads[i];
    for (int i = 0; i < MAX_THREADS && !t; i++) /* the object of a thread that ended long ago */
        if (threads[i].state == T_FREE && !threads[i].stack)
            t = &threads[i];
    if (!t) {
        klog("ntk: more than %d driver threads", MAX_THREADS);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    uint8_t *obj = t->obj ? t->obj : kzalloc(THREAD_OBJECT);
    uint8_t *stack = kmalloc_pages(THREAD_STACK);
    if (!obj || !stack) {
        if (!t->obj)
            kfree(obj);
        if (stack)
            kfree_pages(stack);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memset(obj, 0, THREAD_OBJECT);
    struct dispatcher_header *h = (struct dispatcher_header *)obj;
    h->type = 6; /* ThreadObject */
    h->size = 0x40; /* in longwords, as far as a byte holds */
    h->list[0] = h->list[1] = &h->list[0];
    uint64_t process = (uint64_t)(uintptr_t)fake_process;
    memcpy(obj + 0xb8, &process, 8);
    memcpy(obj + 0x220, &process, 8);
    int index = (int)(t - threads);
    static uint32_t next_id = 0x1000;
    *t = (struct sys_thread){.state = T_READY, .stack = stack, .fn = fn, .ctx = ctx, .obj = obj,
                             .wake_at = NO_WAKE, .id = next_id};
    next_id += 4;
    arch_fpu_save(fpu_of(t->fpu_area));
    t->esp = thread_frame(stack + THREAD_STACK);
    threads_live++;
    if (handle)
        *handle = (void *)(uintptr_t)(THREAD_HANDLE_BASE + (uint32_t)index * 4);
    if (object)
        *object = obj;
    return STATUS_SUCCESS;
}

static struct sys_thread *thread_of_handle(void *h)
{
    uintptr_t v = (uintptr_t)h;
    if (v < THREAD_HANDLE_BASE || v >= THREAD_HANDLE_BASE + MAX_THREADS * 4 || (v & 3))
        return NULL;
    struct sys_thread *t = &threads[(v - THREAD_HANDLE_BASE) / 4];
    return t->obj ? t : NULL;
}

/* gives each driver thread that can run its turn, until all of them wait or end */
static void run_threads(void)
{
    static bool busy;
    if (!threads_live || running || busy || hal_in_interrupt())
        return;
    busy = true;
    world_init();
    for (int pass = 0; pass < 4; pass++) {
        bool ran = false;
        for (int i = 0; i < MAX_THREADS; i++) {
            struct sys_thread *t = &threads[i];
            if (t->state == T_WAITING) {
                if (t->wait_on && take(t->wait_on)) {
                    t->wait_result = STATUS_SUCCESS;
                    t->state = T_READY;
                } else if (t->wake_at != NO_WAKE && hal_ticks_ms() >= t->wake_at) {
                    t->wait_result = t->wait_on ? STATUS_TIMEOUT : STATUS_SUCCESS;
                    t->state = T_READY;
                }
            }
            if (t->state != T_READY)
                continue;
            ran = true;
            t->wait_on = NULL;
            arch_fpu_save(fpu_of(sched_fpu));
            uint64_t gs = rdmsr_(0xc0000101u);
            wrmsr_(0xc0000101u, (uint64_t)(uintptr_t)fake_pcr);
            uint64_t me = (uint64_t)(uintptr_t)t->obj, base = (uint64_t)(uintptr_t)fake_thread;
            memcpy(fake_pcr + 0x188, &me, 8); /* KPRCB.CurrentThread */
            running = t;
            arch_switch(&sched_esp, t->esp);
            running = NULL;
            memcpy(fake_pcr + 0x188, &base, 8);
            wrmsr_(0xc0000101u, gs);
            arch_fpu_restore(fpu_of(sched_fpu));
            if (t->state == T_DONE) {
                ((struct dispatcher_header *)t->obj)->signal = 1;
                kfree_pages(t->stack);
                t->stack = NULL;
                t->state = T_FREE;
                threads_live--;
            }
        }
        if (!ran)
            break;
    }
    busy = false;
}

static MS NTSTATUS PsCreateSystemThread(void **h, uint32_t access, void *attr, void *process, void *cid,
                                        void(MS *fn)(void *), void *ctx)
{
    (void)access, (void)attr, (void)process;
    if (!fn)
        return STATUS_INVALID_PARAMETER;
    NTSTATUS st = thread_start(fn, ctx, h, NULL);
    if (st == STATUS_SUCCESS && cid) { /* CLIENT_ID: the System process and the thread's id */
        struct sys_thread *t = thread_of_handle(*h);
        uint64_t ids[2] = {4, t ? t->id : 0};
        memcpy(cid, ids, sizeof(ids));
    }
    return st;
}

static MS NTSTATUS PsTerminateSystemThread(NTSTATUS status)
{
    if (!running)
        return STATUS_INVALID_PARAMETER; /* only a driver's own thread can end itself */
    running->exit_status = status;
    running->state = T_DONE;
    uint32_t dead;
    arch_switch(&dead, sched_esp);
    for (;;)
        ;
}

static MS NTSTATUS KeWaitForSingleObject(void *obj, int reason, int8_t mode, uint8_t alertable,
                                         const int64_t *timeout);

/* ZwWaitForSingleObject on the handle PsCreateSystemThread gave: waits for the thread to end */
static MS NTSTATUS ZwWaitForSingleObject(void *h, uint8_t alertable, const int64_t *timeout)
{
    struct sys_thread *t = thread_of_handle(h);
    if (!t)
        return STATUS_INVALID_HANDLE;
    return KeWaitForSingleObject(t->obj, 0, 0, alertable, timeout);
}

static MS NTSTATUS ZwYieldExecution(void)
{
    if (running)
        thread_wait(NULL, 0);
    else
        run_threads();
    return STATUS_SUCCESS;
}

static MS int32_t KeSetPriorityThread(void *thread, int32_t priority)
{
    (void)thread, (void)priority;
    return 8;
}

static MS int32_t KeQueryPriorityThread(void *thread)
{
    (void)thread;
    return 8; /* drivers' threads are not scheduled by priority */
}

static MS uint8_t PsIsSystemThread(void *thread)
{
    return thread_of_object(thread) != NULL;
}

/* work items run on a thread of their own, the way a system worker thread runs them */
struct work_call {
    int kind; /* 0 IoQueueWorkItem, 1 IoQueueWorkItemEx, 2 ExQueueWorkItem */
    void *routine, *dev, *ctx, *item;
};

static MS void work_thread(void *arg)
{
    struct work_call w = *(struct work_call *)arg;
    kfree(arg);
    if (w.kind == 0)
        ((void(MS *)(void *, void *))w.routine)(w.dev, w.ctx);
    else if (w.kind == 1)
        ((void(MS *)(void *, void *, void *))w.routine)(w.dev, w.ctx, w.item);
    else
        ((void(MS *)(void *))w.routine)(w.ctx);
}

static void work_queue(int kind, void *routine, void *dev, void *ctx, void *item)
{
    struct work_call *w = kzalloc(sizeof(*w));
    if (!w || !routine) {
        kfree(w);
        return;
    }
    *w = (struct work_call){kind, routine, dev, ctx, item};
    if (thread_start(work_thread, w, NULL, NULL) != STATUS_SUCCESS)
        kfree(w);
}

struct io_work { /* what IoAllocateWorkItem returns: opaque to the driver */
    void *dev;
};

static MS void *IoAllocateWorkItem(void *dev)
{
    struct io_work *w = kzalloc(sizeof(*w));
    if (w)
        w->dev = dev;
    return w;
}

static MS void IoFreeWorkItem(void *item)
{
    kfree(item);
}

static MS void IoQueueWorkItem(struct io_work *item, void *routine, int queue, void *ctx)
{
    (void)queue;
    if (item)
        work_queue(0, routine, item->dev, ctx, item);
}

static MS void IoQueueWorkItemEx(struct io_work *item, void *routine, int queue, void *ctx)
{
    (void)queue;
    if (item)
        work_queue(1, routine, item->dev, ctx, item);
}

static MS uint32_t IoSizeofWorkItem(void)
{
    return sizeof(struct io_work);
}

static MS void IoInitializeWorkItem(void *dev, struct io_work *item)
{
    if (item)
        item->dev = dev;
}

struct work_queue_item { /* WORK_QUEUE_ITEM */
    void *list[2];
    void *routine;
    void *parameter;
};

static MS void ExQueueWorkItem(struct work_queue_item *item, int queue)
{
    (void)queue;
    if (item)
        work_queue(2, item->routine, NULL, item->parameter, item);
}

/* a driver going away takes its threads with it; one still running at that point is stopped where it waits */
static void threads_drop(const uint8_t *image, uint32_t size)
{
    for (int i = 0; i < MAX_THREADS; i++) {
        struct sys_thread *t = &threads[i];
        if (!t->obj || !thread_in(t, image, size))
            continue;
        if (t->state != T_FREE) {
            klog("ntk: a driver thread was still running when its driver unloaded; stopped");
            kfree_pages(t->stack);
            threads_live--;
        }
        kfree(t->obj);
        memset(t, 0, sizeof(*t));
    }
}

/* PCI configuration space (HAL) */
static MS uint32_t HalGetBusDataByOffset(int type, uint32_t bus, uint32_t slot, void *buf, uint32_t offset,
                                         uint32_t len)
{
    if (type != 4 || bus > 255) /* PCIConfiguration */
        return 0;
    struct pci_device d = {.bus = (uint8_t)bus, .dev = (uint8_t)(slot & 31), .fn = (uint8_t)(slot >> 5 & 7)};
    if ((pci_read(&d, 0) & 0xffff) == 0xffff) {
        if (len >= 2)
            memset(buf, 0xff, 2);
        return 2;
    }
    uint8_t *out = buf;
    for (uint32_t i = 0; i < len && offset + i < 256; i++)
        out[i] = (uint8_t)(pci_read(&d, (uint8_t)((offset + i) & ~3u)) >> ((offset + i) & 3) * 8);
    return MIN(len, 256 - MIN(offset, 256u));
}

static MS uint32_t HalSetBusDataByOffset(int type, uint32_t bus, uint32_t slot, const void *buf,
                                         uint32_t offset, uint32_t len)
{
    if (type != 4 || bus > 255)
        return 0;
    struct pci_device d = {.bus = (uint8_t)bus, .dev = (uint8_t)(slot & 31), .fn = (uint8_t)(slot >> 5 & 7)};
    const uint8_t *in = buf;
    for (uint32_t i = 0; i < len && offset + i < 256; i++) {
        uint8_t at = (uint8_t)((offset + i) & ~3u), sh = (uint8_t)((offset + i) & 3) * 8;
        uint32_t v = pci_read(&d, at);
        pci_write(&d, at, (v & ~(0xffu << sh)) | (uint32_t)in[i] << sh);
    }
    return MIN(len, 256 - MIN(offset, 256u));
}

static MS uint32_t HalGetBusData(int type, uint32_t bus, uint32_t slot, void *buf, uint32_t len)
{
    return HalGetBusDataByOffset(type, bus, slot, buf, 0, len);
}

static MS uint8_t HalTranslateBusAddress(int type, uint32_t bus, uint64_t addr, uint32_t *space,
                                         uint64_t *out)
{
    (void)type, (void)bus, (void)space;
    *out = addr;
    return 1;
}

static MS uint8_t READ_PORT_UCHAR(uintptr_t p)
{
    return inb((uint16_t)p);
}

static MS uint16_t READ_PORT_USHORT(uintptr_t p)
{
    return inw((uint16_t)p);
}

static MS uint32_t READ_PORT_ULONG(uintptr_t p)
{
    return inl((uint16_t)p);
}

static MS void WRITE_PORT_UCHAR(uintptr_t p, uint8_t v)
{
    outb((uint16_t)p, v);
}

static MS void WRITE_PORT_USHORT(uintptr_t p, uint16_t v)
{
    outw((uint16_t)p, v);
}

static MS void WRITE_PORT_ULONG(uintptr_t p, uint32_t v)
{
    outl((uint16_t)p, v);
}

/* objects and the I/O manager */
static MS NTSTATUS ObReferenceObjectByHandle(void *h, uint32_t access, void *type, int8_t mode, void **obj,
                                             void *info)
{
    (void)access, (void)type, (void)mode, (void)info;
    struct sys_thread *t = thread_of_handle(h);
    void *o = t ? t->obj : NULL;
    if ((intptr_t)h == -2) /* NtCurrentThread() */
        o = KeGetCurrentThread();
    if ((intptr_t)h == -1) /* NtCurrentProcess() */
        o = IoGetCurrentProcess();
    if (!o)
        o = object_of_handle(h);
    if (obj)
        *obj = o;
    return o ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

static MS intptr_t ObfReferenceObject(void *o)
{
    (void)o;
    return 1;
}

static MS NTSTATUS IoCreateDevice(struct drv_obj *drv, uint32_t ext_size, const struct ustr *name,
                                  uint32_t type, uint32_t characteristics, uint8_t exclusive,
                                  struct dev_obj **out)
{
    (void)exclusive;
    char n[64] = "";
    narrow(name, n, sizeof(n));
    int slot = -1;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (n[0] && devices[i].obj && !str_casecmp(devices[i].name, n))
            return STATUS_OBJECT_NAME_COLLISION;
        if (!devices[i].obj && slot < 0)
            slot = i;
    }
    struct dev_obj *d = kzalloc(sizeof(*d) + ((ext_size + 15) & ~15u));
    if (slot < 0 || !d) {
        kfree(d);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    d->type = 3;
    d->size = (uint16_t)(sizeof(*d) + ext_size);
    d->refs = 1;
    d->driver = drv;
    d->flags = 0x80; /* DO_DEVICE_INITIALIZING, which the driver clears */
    d->characteristics = characteristics;
    d->device_type = type;
    d->stack_size = 1;
    d->extension = ext_size ? (void *)(d + 1) : NULL;
    d->next = drv->device;
    drv->device = d;
    str_copy(devices[slot].name, n, sizeof(devices[slot].name));
    devices[slot].obj = d;
    *out = d;
    klog("ntk: device %s", n[0] ? n : "(unnamed)");
    return STATUS_SUCCESS;
}

static MS void IoDeleteDevice(struct dev_obj *d)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].obj == d)
            devices[i].obj = NULL;
        else if (devices[i].obj && devices[i].obj->attached == d) /* deleted without IoDetachDevice */
            devices[i].obj->attached = NULL;
    }
    for (int i = 0; i < MAX_OPEN; i++)
        if (opened[i].used && opened[i].dev == d)
            opened[i].dev = NULL;
    if (d->driver) {
        struct dev_obj **p = &d->driver->device;
        while (*p && *p != d)
            p = &(*p)->next;
        if (*p)
            *p = d->next;
    }
    kfree(d);
}

static MS NTSTATUS IoCreateSymbolicLink(const struct ustr *link, const struct ustr *target)
{
    char l[200], t[64];
    narrow(link, l, sizeof(l));
    narrow(target, t, sizeof(t));
    for (int i = 0; i < MAX_LINKS; i++)
        if (!links[i].name[0]) {
            str_copy(links[i].name, link_base(l), sizeof(links[i].name));
            str_copy(links[i].target, t, sizeof(links[i].target));
            klog("ntk: \\\\.\\%s -> %s", links[i].name, t);
            return STATUS_SUCCESS;
        }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static MS NTSTATUS IoDeleteSymbolicLink(const struct ustr *link)
{
    char l[200];
    narrow(link, l, sizeof(l));
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].name[0] && !str_casecmp(links[i].name, link_base(l))) {
            links[i].name[0] = 0;
            return STATUS_SUCCESS;
        }
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

/* ---- requests going down a stack of devices

   An IRP has a stack location for each device in the stack it is sent to. IoCallDriver moves to the next one down
   and calls that device's driver; IoCompleteRequest walks back up, calling each completion routine an upper driver
   set, until one wants the request back (STATUS_MORE_PROCESSING_REQUIRED) or the top is passed. Then the request is
   finished as its sender asked: the status block written, the event set, a buffered result copied out, and a
   request the I/O manager built freed. */
#define SL_PENDING_RETURNED 0x01
#define SL_INVOKE_ON_CANCEL 0x20
#define SL_INVOKE_ON_SUCCESS 0x40
#define SL_INVOKE_ON_ERROR 0x80
#define IRP_BUFFERED_IO 0x10
#define IRP_DEALLOCATE_BUFFER 0x20
#define IRP_INPUT_OPERATION 0x40
#define IRP_FREE_WHEN_DONE 0x80 /* in AllocationFlags: built by IoBuild*Request, freed when it completes */
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xc0000016u)
#define IRP_BYTES(n) (__builtin_offsetof(struct irp, stack) + (size_t)(n) * sizeof(struct stack_loc))

static void irp_init(struct irp *irp, int8_t stacks)
{
    memset(irp, 0, IRP_BYTES(stacks));
    irp->type = 6;
    irp->size = (uint16_t)IRP_BYTES(stacks);
    irp->stack_count = stacks;
    irp->current_location = (int8_t)(stacks + 1);
    irp->current_stack = &irp->stack[stacks]; /* one past the last: IoGetNextIrpStackLocation is the last */
    irp->thread = fake_thread;
    irp->thread_list[0] = irp->thread_list[1] = &irp->thread_list[0];
}

static MS struct irp *IoAllocateIrp(int8_t stacks, uint8_t charge)
{
    (void)charge;
    if (stacks < 1)
        stacks = 1;
    struct irp *irp = kmalloc(IRP_BYTES(stacks));
    if (irp)
        irp_init(irp, stacks);
    return irp;
}

static MS void IoInitializeIrp(struct irp *irp, uint16_t size, int8_t stacks)
{
    (void)size;
    irp_init(irp, stacks);
}

static MS void IoFreeIrp(struct irp *irp)
{
    kfree(irp);
}

static MS void IoReuseIrp(struct irp *irp, NTSTATUS status)
{
    uint8_t flags = irp->alloc_flags;
    irp_init(irp, irp->stack_count);
    irp->alloc_flags = flags;
    irp->status = status;
}

static struct dev_obj *top_of(struct dev_obj *d)
{
    while (d && d->attached)
        d = d->attached;
    return d;
}

static MS NTSTATUS IofCallDriver(struct dev_obj *dev, struct irp *irp)
{
    if (irp->current_location <= 1) {
        klog("ntk: a request was sent further down than it has stack locations for");
        return STATUS_INVALID_PARAMETER;
    }
    irp->current_location--;
    struct stack_loc *s = --irp->current_stack;
    s->device = dev;
    typedef NTSTATUS(MS * dispatch_fn)(struct dev_obj *, struct irp *);
    return ((dispatch_fn)dev->driver->major[s->major])(dev, irp);
}

static void irp_finish(struct irp *irp)
{
    if (irp->user_iosb) {
        int64_t *iosb = irp->user_iosb;
        iosb[0] = irp->status;
        iosb[1] = (int64_t)irp->information;
    }
    if ((irp->flags & IRP_INPUT_OPERATION) && irp->system_buffer && irp->user_buffer && irp->status >= 0)
        memcpy(irp->user_buffer, irp->system_buffer, (size_t)irp->information);
    if (irp->flags & IRP_DEALLOCATE_BUFFER) {
        kfree(irp->system_buffer);
        irp->system_buffer = NULL;
    }
    if (irp->mdl && (irp->alloc_flags & IRP_FREE_WHEN_DONE)) {
        IoFreeMdl(irp->mdl);
        irp->mdl = NULL;
    }
    void *event = irp->user_event;
    bool free_it = irp->alloc_flags & IRP_FREE_WHEN_DONE;
    if (free_it)
        kfree(irp);
    if (event)
        KeSetEvent(event, 0, 0);
}

static MS void IofCompleteRequest(struct irp *irp, int8_t boost)
{
    (void)boost;
    typedef NTSTATUS(MS * completion_fn)(struct dev_obj *, struct irp *, void *);
    while (irp->current_location <= irp->stack_count) {
        struct stack_loc *s = irp->current_stack;
        irp->pending_returned = s->control & SL_PENDING_RETURNED;
        completion_fn routine = (completion_fn)s->completion;
        void *ctx = s->context;
        uint8_t control = s->control;
        s->minor = s->flags = s->control = 0;
        s->completion = s->context = NULL;
        irp->current_location++;
        irp->current_stack++;
        struct dev_obj *dev = irp->current_location <= irp->stack_count ? irp->current_stack->device : NULL;
        bool call = routine && ((irp->status >= 0 && (control & SL_INVOKE_ON_SUCCESS)) ||
                                (irp->status < 0 && (control & SL_INVOKE_ON_ERROR)) ||
                                (irp->cancel && (control & SL_INVOKE_ON_CANCEL)));
        if (call) {
            if (routine(dev, irp, ctx) == STATUS_MORE_PROCESSING_REQUIRED)
                return;
        } else if (irp->pending_returned && irp->current_location <= irp->stack_count) {
            irp->current_stack->control |= SL_PENDING_RETURNED;
        }
    }
    irp_finish(irp);
}

static MS NTSTATUS IoSetCompletionRoutineEx(struct dev_obj *dev, struct irp *irp, void *routine, void *ctx,
                                            uint8_t success, uint8_t error, uint8_t cancel)
{
    (void)dev;
    struct stack_loc *s = irp->current_stack - 1;
    s->completion = routine;
    s->context = ctx;
    s->control = (uint8_t)((success ? SL_INVOKE_ON_SUCCESS : 0) | (error ? SL_INVOKE_ON_ERROR : 0) |
                           (cancel ? SL_INVOKE_ON_CANCEL : 0));
    return STATUS_SUCCESS;
}

static MS uint8_t IoCancelIrp(struct irp *irp)
{
    irp->cancel = 1;
    typedef void(MS * cancel_fn)(struct dev_obj *, struct irp *);
    cancel_fn routine = (cancel_fn)irp->cancel_routine;
    if (!routine)
        return 0;
    irp->cancel_routine = NULL;
    struct dev_obj *dev = irp->current_location <= irp->stack_count ? irp->current_stack->device : NULL;
    routine(dev, irp);
    return 1;
}

/* the cancel spin lock: requests run one at a time here, so it guards nothing; a cancel routine releases it */
static MS void IoAcquireCancelSpinLock(uint8_t *irql)
{
    if (irql)
        *irql = 0;
}

static MS void IoReleaseCancelSpinLock(uint8_t irql)
{
    (void)irql;
}

/* IoBuildDeviceIoControlRequest: a request for another driver's device, buffers as the code's method says */
static MS struct irp *IoBuildDeviceIoControlRequest(uint32_t code, struct dev_obj *dev, void *in, uint32_t in_len,
                                                    void *out, uint32_t out_len, uint8_t internal, void *event,
                                                    void *iosb)
{
    struct irp *irp = IoAllocateIrp(top_of(dev)->stack_size, 0);
    if (!irp)
        return NULL;
    struct stack_loc *s = irp->current_stack - 1;
    s->major = internal ? 0x0f : IRP_MJ_DEVICE_CONTROL;
    s->params[0] = out_len;
    s->params[1] = in_len;
    s->params[2] = code;
    unsigned method = code & 3;
    if (method == 0) {
        size_t n = MAX(MAX(in_len, out_len), 1u);
        irp->system_buffer = kzalloc(n);
        if (!irp->system_buffer) {
            kfree(irp);
            return NULL;
        }
        if (in && in_len)
            memcpy(irp->system_buffer, in, in_len);
        irp->flags = IRP_BUFFERED_IO | IRP_DEALLOCATE_BUFFER | (out && out_len ? IRP_INPUT_OPERATION : 0);
        irp->user_buffer = out;
    } else if (method == 3) {
        s->params[3] = (uint64_t)(uintptr_t)in;
        irp->user_buffer = out;
    } else {
        irp->system_buffer = in;
        if (out && out_len) {
            irp->mdl = IoAllocateMdl(out, out_len, 0, 0, NULL);
            if (irp->mdl)
                ((struct mdl *)irp->mdl)->flags |= MDL_MAPPED_TO_SYSTEM_VA | MDL_PAGES_LOCKED;
        }
        irp->user_buffer = out;
    }
    irp->user_event = event;
    irp->user_iosb = iosb;
    irp->alloc_flags |= IRP_FREE_WHEN_DONE;
    return irp;
}

/* IoBuildSynchronousFsdRequest / IoBuildAsynchronousFsdRequest: a read, write, flush or shutdown */
static MS struct irp *IoBuildAsynchronousFsdRequest(uint32_t major, struct dev_obj *dev, void *buf, uint32_t len,
                                                    const int64_t *offset, void *iosb)
{
    struct dev_obj *top = top_of(dev);
    struct irp *irp = IoAllocateIrp(top->stack_size, 0);
    if (!irp)
        return NULL;
    struct stack_loc *s = irp->current_stack - 1;
    s->major = (uint8_t)major;
    if (major == IRP_MJ_READ || major == IRP_MJ_WRITE) {
        s->params[0] = len;
        s->params[2] = offset ? (uint64_t)*offset : 0;
        irp->user_buffer = buf;
        if (top->flags & 4) { /* DO_BUFFERED_IO */
            irp->system_buffer = kzalloc(MAX(len, 1u));
            if (irp->system_buffer && major == IRP_MJ_WRITE && buf)
                memcpy(irp->system_buffer, buf, len);
            irp->flags = IRP_BUFFERED_IO | IRP_DEALLOCATE_BUFFER | (major == IRP_MJ_READ ? IRP_INPUT_OPERATION : 0);
        } else if (top->flags & 0x10) { /* DO_DIRECT_IO */
            irp->mdl = IoAllocateMdl(buf, len, 0, 0, NULL);
            if (irp->mdl)
                ((struct mdl *)irp->mdl)->flags |= MDL_MAPPED_TO_SYSTEM_VA | MDL_PAGES_LOCKED;
        }
    }
    irp->user_iosb = iosb;
    irp->alloc_flags |= IRP_FREE_WHEN_DONE;
    return irp;
}

static MS struct irp *IoBuildSynchronousFsdRequest(uint32_t major, struct dev_obj *dev, void *buf, uint32_t len,
                                                   const int64_t *offset, void *event, void *iosb)
{
    struct irp *irp = IoBuildAsynchronousFsdRequest(major, dev, buf, len, offset, iosb);
    if (irp)
        irp->user_event = event;
    return irp;
}

/* ---- stacks of devices: a filter or function driver attached above another device */

static MS struct dev_obj *IoGetAttachedDevice(struct dev_obj *d)
{
    return top_of(d);
}

static MS struct dev_obj *IoAttachDeviceToDeviceStack(struct dev_obj *src, struct dev_obj *target)
{
    struct dev_obj *top = top_of(target);
    if (!src || !top || top == src)
        return NULL;
    top->attached = src;
    src->stack_size = (int8_t)(top->stack_size + 1);
    klog("ntk: a device attached above another, %d stack locations", src->stack_size);
    return top;
}

static MS NTSTATUS IoAttachDeviceToDeviceStackSafe(struct dev_obj *src, struct dev_obj *target,
                                                   struct dev_obj **attached_to)
{
    struct dev_obj *top = IoAttachDeviceToDeviceStack(src, target);
    if (attached_to)
        *attached_to = top;
    return top ? STATUS_SUCCESS : (NTSTATUS)0xc000000eu; /* STATUS_NO_SUCH_DEVICE */
}

static MS NTSTATUS IoAttachDevice(struct dev_obj *src, const struct ustr *name, struct dev_obj **attached_to)
{
    char n[64];
    narrow(name, n, sizeof(n));
    struct dev_obj *target = NULL;
    for (int i = 0; i < MAX_DEVICES && !target; i++)
        if (devices[i].obj && !str_casecmp(devices[i].name, n))
            target = devices[i].obj;
    if (!target)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    return IoAttachDeviceToDeviceStackSafe(src, target, attached_to);
}

static MS void IoDetachDevice(struct dev_obj *target)
{
    if (target)
        target->attached = NULL;
}

/* the device below one in its stack, with a reference the caller drops */
static MS struct dev_obj *IoGetLowerDeviceObject(struct dev_obj *d)
{
    for (int i = 0; d && i < MAX_DEVICES; i++)
        if (devices[i].obj && devices[i].obj->attached == d)
            return devices[i].obj;
    return NULL;
}

static MS struct dev_obj *IoGetDeviceAttachmentBaseRef(struct dev_obj *d)
{
    struct dev_obj *below;
    while ((below = IoGetLowerDeviceObject(d)))
        d = below;
    return d;
}

/* IO_REMOVE_LOCK: Removed, three reserved bytes, IoCount, then an event */
static MS void IoInitializeRemoveLockEx(uint8_t *lock, uint32_t tag, uint32_t minutes, uint32_t high, uint32_t size)
{
    (void)tag, (void)minutes, (void)high;
    memset(lock, 0, MIN(size, 32u));
    *(int32_t *)(lock + 4) = 1;
}

static MS NTSTATUS IoAcquireRemoveLockEx(uint8_t *lock, void *tag, const char *file, uint32_t line, uint32_t size)
{
    (void)tag, (void)file, (void)line, (void)size;
    if (lock[0])
        return (NTSTATUS)0xc0000056u; /* STATUS_DELETE_PENDING */
    (*(int32_t *)(lock + 4))++;
    return STATUS_SUCCESS;
}

static MS void IoReleaseRemoveLockEx(uint8_t *lock, void *tag, uint32_t size)
{
    (void)tag, (void)size;
    (*(int32_t *)(lock + 4))--;
}

static MS void IoReleaseRemoveLockAndWaitEx(uint8_t *lock, void *tag, uint32_t size)
{
    (void)tag, (void)size;
    lock[0] = 1;
    *(int32_t *)(lock + 4) -= 2; /* this caller's hold and the one the lock started with */
}

static MS void PoStartNextPowerIrp(struct irp *irp)
{
    (void)irp;
}

static MS uint32_t PoSetPowerState(struct dev_obj *dev, int type, uint32_t state)
{
    (void)dev, (void)type;
    return state;
}

/* ---- Plug and Play

   A driver an INF installed for PCI devices (inf.c writes the device's Service) is started the way Windows starts
   it: after DriverEntry, its AddDevice gets a physical device object for each such device, which the PCI bus driver
   here owns, and the stack the driver builds on it gets IRP_MN_START_DEVICE with the device's resources: its BARs
   as memory and port ranges and its line as an interrupt. Stopping the driver removes the devices first. */
#define IRP_MJ_POWER 0x16
#define IRP_MJ_SYSTEM_CONTROL 0x17
#define IRP_MJ_PNP 0x1b
#define IRP_MN_START_DEVICE 0x00
#define IRP_MN_REMOVE_DEVICE 0x02
#define IRP_MN_QUERY_DEVICE_RELATIONS 0x07
#define IRP_MN_QUERY_CAPABILITIES 0x09
#define MAX_PNP 32 /* devices with a driver, and those a display miniport looks up */
#define SPDRP_SERVICE 4u
#define SPDRP_BUSNUMBER 0x15u
#define SPDRP_ADDRESS 0x1cu
int w32_dev_count(void);
bool w32_dev_property(int i, uint32_t spdrp, char *text, size_t cap);
bool w32_dev_instance(int i, char *out, size_t cap);
bool w32_dev_interface(int i, const void *guid, bool on);
uint64_t w32_dev_usb(int i); /* devtree.c (x32 code): its struct usb_device */

static struct pnp_dev {
    struct dev_obj *pdo;
    struct drv_obj *driver; /* the function driver whose AddDevice took it */
    int index;              /* in devtree.c's list */
    struct pci_device pci;
    uint8_t line;
    bool started;
    bool root; /* a root-enumerated device (ROOT\\...): no bus, no resources */
    bool is_usb;            /* a USB device (usbk.inc): URBs, no resources */
    bool named; /* a driver looked it up by name: the object stays when no driver is on it */
    bool usb_gone;          /* unplugged, its stack to be removed */
    struct usb_device *usb; /* while plugged in */
    void *pipes;
} pnp[MAX_PNP];
static struct drv_obj *bus_driver; /* the PCI bus driver: the owner of the physical device objects */

static struct pnp_dev *pnp_of(const struct dev_obj *pdo)
{
    for (int i = 0; pdo && i < MAX_PNP; i++)
        if (pnp[i].pdo == pdo)
            return &pnp[i];
    return NULL;
}

static void pdo_name(const struct pnp_dev *p, char *out, size_t cap)
{
    ksnprintf(out, cap,
              p->root     ? "\\Device\\NTPNP_ROOT%04d"
              : p->is_usb ? "\\Device\\NTPNP_USB%04d"
                          : "\\Device\\NTPNP_PCI%04d",
              p->index);
}

static int pdo_line(const void *pdo)
{
    struct pnp_dev *p = pnp_of(pdo);
    return p && p->line ? p->line : -1;
}

/* ---- DMA: an adapter per device, with the version 2 operations. There is no IOMMU and the heap is physically
   contiguous, so a logical address is the physical one and map registers need no bounce buffers; memory sits
   below 4 GiB, so 32-bit devices are fine too. */

struct sg_elem { /* SCATTER_GATHER_ELEMENT */
    uint64_t address;
    uint32_t length, pad;
    uint64_t reserved;
};
struct sg_list { /* SCATTER_GATHER_LIST */
    uint32_t count, pad;
    uint64_t reserved;
    struct sg_elem e[];
};
struct dma_adapter { /* DMA_ADAPTER, then ours */
    uint16_t version, size;
    uint32_t pad;
    const void *ops;
    struct dev_obj *pdo;
    uint32_t max_length;
};
typedef MS int (*dma_exec)(struct dev_obj *, void *, void *, void *); /* returns IO_ALLOCATION_ACTION */
typedef MS void (*sg_exec)(struct dev_obj *, void *, struct sg_list *, void *);

static uint32_t span_pages(const void *va, uint32_t len)
{
    return len ? (uint32_t)((((uintptr_t)va & 0xfff) + len + 0xfff) >> 12) : 0;
}

/* the physical address of va inside an MDL, from its page list when it has one */
static uint64_t mdl_phys(const struct mdl *m, const uint8_t *va)
{
    const uint8_t *start = m->start;
    if (m->flags & (MDL_PAGES_LOCKED | MDL_SOURCE_IS_NONPAGED_POOL) && va >= start) {
        const uint64_t *pfn = (const uint64_t *)(m + 1);
        size_t page = (size_t)(va - start) >> 12;
        if (page < span_pages((uint8_t *)m->start + m->offset, m->count) && pfn[page])
            return pfn[page] << 12 | ((uintptr_t)va & 0xfff);
    }
    return vmm_phys_any((uintptr_t)va);
}

/* the next physically contiguous run of an MDL chain: from va, at most len bytes */
static uint32_t dma_run(const struct mdl *m, const uint8_t *va, uint32_t len, uint64_t *phys)
{
    *phys = mdl_phys(m, va);
    uint32_t n = MIN(len, 0x1000u - (uint32_t)((uintptr_t)va & 0xfff));
    while (n < len && mdl_phys(m, va + n) == *phys + n)
        n += MIN(len - n, 0x1000u);
    return n;
}

/* fills an S/G list for len bytes from va through the MDL chain; returns its element count */
static uint32_t sg_fill(const struct mdl *m, const uint8_t *va, uint32_t len, struct sg_list *out, uint32_t cap)
{
    uint32_t count = 0;
    while (m && len) {
        const uint8_t *end = (const uint8_t *)m->start + m->offset + m->count;
        if (va < (const uint8_t *)m->start + m->offset || va >= end) {
            m = m->next;
            if (m)
                va = (const uint8_t *)m->start + m->offset;
            continue;
        }
        uint32_t here = (uint32_t)MIN((size_t)len, (size_t)(end - va));
        while (here) {
            uint64_t phys;
            uint32_t n = dma_run(m, va, here, &phys);
            if (out && count < cap) {
                out->e[count].address = phys;
                out->e[count].length = n;
                out->e[count].reserved = 0;
            }
            count++;
            va += n, here -= n, len -= n;
        }
    }
    if (out)
        out->count = MIN(count, cap);
    return count;
}

static uint32_t sg_pages(const struct mdl *m, const void *va, uint32_t len)
{
    (void)m;
    return span_pages(va, len) + 1;
}

static MS void PutDmaAdapter(struct dma_adapter *a)
{
    kfree(a);
}

static MS void *AllocateCommonBuffer(struct dma_adapter *a, uint32_t len, uint64_t *logical, uint8_t cached)
{
    (void)a, (void)cached;
    void *p = kmalloc_pages((len + 0xfffu) & ~0xfffu);
    if (!p)
        return NULL;
    memset(p, 0, len);
    if (logical)
        *logical = vmm_phys(p);
    return p;
}

static MS void FreeCommonBuffer(struct dma_adapter *a, uint32_t len, uint64_t logical, void *va, uint8_t cached)
{
    (void)a, (void)len, (void)logical, (void)cached;
    kfree_pages(va);
}

/* the channel is free at once: the routine runs now, with the device's current request */
static MS NTSTATUS AllocateAdapterChannel(struct dma_adapter *a, struct dev_obj *dev, uint32_t regs, dma_exec fn,
                                          void *ctx)
{
    (void)a, (void)regs;
    if (!fn)
        return STATUS_INVALID_PARAMETER;
    fn(dev, dev ? dev->current_irp : NULL, (void *)1, ctx);
    return STATUS_SUCCESS;
}

static MS uint8_t FlushAdapterBuffers(struct dma_adapter *a, struct mdl *m, void *regs, void *va, uint32_t len,
                                      uint8_t write)
{
    (void)a, (void)m, (void)regs, (void)va, (void)len, (void)write;
    __asm__ volatile("mfence" ::: "memory");
    return 1;
}

static MS void FreeAdapterChannel(struct dma_adapter *a)
{
    (void)a;
}

static MS void FreeMapRegisters(struct dma_adapter *a, void *regs, uint32_t n)
{
    (void)a, (void)regs, (void)n;
}

static MS uint64_t MapTransfer(struct dma_adapter *a, struct mdl *m, void *regs, void *va, uint32_t *len,
                               uint8_t write)
{
    (void)a, (void)regs, (void)write;
    uint64_t phys = 0;
    if (m && len)
        *len = dma_run(m, va, *len, &phys);
    return phys;
}

static MS uint32_t GetDmaAlignment(struct dma_adapter *a)
{
    (void)a;
    return 1;
}

static MS uint32_t ReadDmaCounter(struct dma_adapter *a)
{
    (void)a;
    return 0;
}

static MS NTSTATUS GetScatterGatherList(struct dma_adapter *a, struct dev_obj *dev, struct mdl *m, void *va,
                                        uint32_t len, sg_exec fn, void *ctx, uint8_t write)
{
    (void)a, (void)write;
    uint32_t cap = sg_pages(m, va, len);
    struct sg_list *sg = kzalloc(sizeof(*sg) + cap * sizeof(sg->e[0]));
    if (!sg)
        return STATUS_INSUFFICIENT_RESOURCES;
    sg_fill(m, va, len, sg, cap);
    fn(dev, dev ? dev->current_irp : NULL, sg, ctx);
    return STATUS_SUCCESS;
}

static MS void PutScatterGatherList(struct dma_adapter *a, struct sg_list *sg, uint8_t write)
{
    (void)a, (void)write;
    kfree(sg);
}

static MS NTSTATUS CalculateScatterGatherList(struct dma_adapter *a, struct mdl *m, void *va, uint32_t len,
                                              uint32_t *size, uint32_t *regs)
{
    (void)a;
    uint32_t n = sg_pages(m, va, len);
    if (size)
        *size = (uint32_t)(sizeof(struct sg_list) + n * sizeof(struct sg_elem));
    if (regs)
        *regs = n;
    return STATUS_SUCCESS;
}

static MS NTSTATUS BuildScatterGatherList(struct dma_adapter *a, struct dev_obj *dev, struct mdl *m, void *va,
                                          uint32_t len, sg_exec fn, void *ctx, uint8_t write, void *buf,
                                          uint32_t buf_len)
{
    (void)a, (void)write;
    uint32_t need = sg_fill(m, va, len, NULL, 0);
    if (!buf || buf_len < sizeof(struct sg_list) + need * sizeof(struct sg_elem))
        return (NTSTATUS)0xc0000023u; /* STATUS_BUFFER_TOO_SMALL */
    sg_fill(m, va, len, buf, need);
    fn(dev, dev ? dev->current_irp : NULL, buf, ctx);
    return STATUS_SUCCESS;
}

static MS NTSTATUS BuildMdlFromScatterGatherList(struct dma_adapter *a, struct sg_list *sg, struct mdl *orig,
                                                 struct mdl **out)
{
    (void)a, (void)sg, (void)orig, (void)out;
    return (NTSTATUS)0xc0000002u; /* STATUS_NOT_IMPLEMENTED */
}

static const struct {
    uint32_t size, pad;
    const void *fn[15];
} dma_ops = {sizeof(dma_ops),
             0,
             {PutDmaAdapter, AllocateCommonBuffer, FreeCommonBuffer, AllocateAdapterChannel, FlushAdapterBuffers,
              FreeAdapterChannel, FreeMapRegisters, MapTransfer, GetDmaAlignment, ReadDmaCounter,
              GetScatterGatherList, PutScatterGatherList, CalculateScatterGatherList, BuildScatterGatherList,
              BuildMdlFromScatterGatherList}};

/* DEVICE_DESCRIPTION: Version, Master, ScatterGather, ..., MaximumLength at 32 */
static MS struct dma_adapter *IoGetDmaAdapter(struct dev_obj *pdo, const uint8_t *desc, uint32_t *regs)
{
    if (!desc)
        return NULL;
    struct dma_adapter *a = kzalloc(sizeof(*a));
    if (!a)
        return NULL;
    a->version = 1;
    a->size = 16;
    a->ops = &dma_ops;
    a->pdo = pdo;
    memcpy(&a->max_length, desc + 32, 4);
    if (regs)
        *regs = MIN(a->max_length / 0x1000u + 1, 256u);
    return a;
}

static MS struct dma_adapter *HalGetAdapter(const uint8_t *desc, uint32_t *regs)
{
    return IoGetDmaAdapter(NULL, desc, regs);
}

/* BUS_INTERFACE_STANDARD from the PCI bus driver: config space and the DMA adapter of one device */
static MS void bus_ref(void *ctx)
{
    (void)ctx;
}

static MS uint8_t bus_translate(void *ctx, uint64_t addr, uint32_t len, uint32_t *space, uint64_t *out)
{
    (void)ctx, (void)len;
    if (space)
        *space = *space; /* memory stays memory, ports stay ports */
    if (out)
        *out = addr;
    return 1;
}

static MS struct dma_adapter *bus_dma(void *ctx, const uint8_t *desc, uint32_t *regs)
{
    return IoGetDmaAdapter(ctx, desc, regs);
}

static MS uint32_t bus_get(void *ctx, uint32_t type, void *buf, uint32_t offset, uint32_t len)
{
    struct pnp_dev *p = pnp_of(ctx);
    (void)type;
    return p && !p->root && !p->is_usb ? HalGetBusDataByOffset(4, p->pci.bus, (uint32_t)p->pci.fn << 5 | p->pci.dev, buf, offset, len) : 0;
}

static MS uint32_t bus_set(void *ctx, uint32_t type, const void *buf, uint32_t offset, uint32_t len)
{
    struct pnp_dev *p = pnp_of(ctx);
    (void)type;
    return p && !p->root && !p->is_usb ? HalSetBusDataByOffset(4, p->pci.bus, (uint32_t)p->pci.fn << 5 | p->pci.dev, buf, offset, len) : 0;
}

/* GUID_BUS_INTERFACE_STANDARD {496b8280-6f25-11d0-beaf-08002be2092f} */
static const uint8_t guid_bus_standard[16] = {0x80, 0x82, 0x6b, 0x49, 0x25, 0x6f, 0xd0, 0x11,
                                              0xbe, 0xaf, 0x08, 0x00, 0x2b, 0xe2, 0x09, 0x2f};

/* IRP_MN_QUERY_INTERFACE on a PCI device: Parameters are InterfaceType, Size, Version, Interface */
static NTSTATUS bus_interface(struct dev_obj *pdo, const struct stack_loc *s)
{
    const uint8_t *guid = (const uint8_t *)(uintptr_t)s->params[0];
    uint16_t size = (uint16_t)s->params[1];
    uint8_t *out = (uint8_t *)(uintptr_t)s->params[2];
    struct pnp_dev *p = pnp_of(pdo);
    if (!guid || !out || memcmp(guid, guid_bus_standard, 16) || !p || p->root || p->is_usb)
        return STATUS_NOT_SUPPORTED;
    if (size < 64)
        return STATUS_INVALID_PARAMETER;
    const void *fns[6] = {bus_ref, bus_ref, bus_translate, bus_dma, bus_set, bus_get};
    *(uint16_t *)out = 64;
    *(uint16_t *)(out + 2) = 1;
    memcpy(out + 8, &pdo, 8);
    memcpy(out + 16, fns, sizeof(fns));
    return STATUS_SUCCESS;
}

static NTSTATUS usb_interface(struct dev_obj *pdo, const struct stack_loc *s); /* usbk.inc */
static MS NTSTATUS pdo_internal(struct dev_obj *d, struct irp *irp);
static void usbk_release(struct pnp_dev *p);
static void usbk_init(void);

/* the bus driver's answers: start, stop and remove succeed, capabilities and the target relation are given, the
   rest keep the status the request came with */
static MS NTSTATUS pdo_pnp(struct dev_obj *d, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    struct pnp_dev *p = pnp_of(d);
    NTSTATUS st = irp->status;
    switch (s->minor) {
    case IRP_MN_START_DEVICE: /* as Windows' PCI driver does: decoding and bus mastering on, so DMA reaches memory */
        if (p && !p->root && !p->is_usb) {
            uint32_t cmd = pci_read(&p->pci, 4);
            pci_write(&p->pci, 4, (cmd & 0xffff) | 0x7);
        }
        st = STATUS_SUCCESS;
        break;
    case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x17:
        st = STATUS_SUCCESS;
        break;
    case IRP_MN_QUERY_CAPABILITIES: { /* DEVICE_CAPABILITIES */
        uint8_t *caps = (uint8_t *)(uintptr_t)s->params[0];
        if (caps && p) {
            *(uint32_t *)(caps + 4) |= 1u << 6;                                 /* UniqueID */
            *(uint32_t *)(caps + 8) = p->root ? 0xffffffffu : (uint32_t)p->pci.dev << 16 | p->pci.fn; /* Address */
            if (p->is_usb) {
                *(uint32_t *)(caps + 4) |= 1u << 4 | 1u << 9; /* Removable, SurpriseRemovalOK */
                *(uint32_t *)(caps + 8) = p->usb ? (uint32_t)p->usb->port : 0;
            }
            *(uint32_t *)(caps + 0x0c) = 0xffffffffu;                           /* UINumber */
            for (int i = 0; i < 7; i++)                                         /* DeviceState: D0 when working */
                *(uint32_t *)(caps + 0x10 + 4 * i) = i == 1 ? 1 : 4;
        }
        st = STATUS_SUCCESS;
        break;
    }
    case 0x08: /* IRP_MN_QUERY_INTERFACE */
        if (bus_interface(d, s) == STATUS_SUCCESS || usb_interface(d, s) == STATUS_SUCCESS)
            st = STATUS_SUCCESS;
        break;
    case IRP_MN_QUERY_DEVICE_RELATIONS:
        if ((uint32_t)s->params[0] == 4) { /* TargetDeviceRelation: this device */
            void **rel = kzalloc(16);
            if (rel) {
                *(uint32_t *)rel = 1;
                rel[1] = d;
                irp->information = (uint64_t)(uintptr_t)rel;
                st = STATUS_SUCCESS;
            }
        }
        break;
    }
    irp->status = st;
    IofCompleteRequest(irp, 0);
    return st;
}

static MS NTSTATUS pdo_power(struct dev_obj *d, struct irp *irp)
{
    (void)d;
    irp->status = STATUS_SUCCESS;
    IofCompleteRequest(irp, 0);
    return STATUS_SUCCESS;
}

static MS NTSTATUS pdo_other(struct dev_obj *d, struct irp *irp)
{
    (void)d;
    NTSTATUS st = irp->status;
    IofCompleteRequest(irp, 0);
    return st;
}

static bool bus_init(void)
{
    if (bus_driver)
        return true;
    bus_driver = kzalloc(sizeof(*bus_driver) + 64);
    if (!bus_driver)
        return false;
    bus_driver->type = 4;
    bus_driver->size = sizeof(*bus_driver);
    bus_driver->extension = (uint8_t *)(bus_driver + 1);
    memcpy(bus_driver->extension, &bus_driver, 8);
    struct ustr *name = widen("\\Driver\\PCI");
    if (name)
        bus_driver->name = *name;
    for (int i = 0; i < IRP_MJ_COUNT; i++)
        bus_driver->major[i] = (void *)pdo_other;
    bus_driver->major[IRP_MJ_PNP] = (void *)pdo_pnp;
    bus_driver->major[IRP_MJ_POWER] = (void *)pdo_power;
    bus_driver->major[0x0f] = (void *)pdo_internal; /* IRP_MJ_INTERNAL_DEVICE_CONTROL: URBs */
    return true;
}

/* a PnP request down the device's stack, waited for */
static NTSTATUS pnp_request(struct dev_obj *pdo, uint8_t minor, uint64_t p0, uint64_t p1)
{
    struct dev_obj *top = top_of(pdo);
    struct irp *irp = IoAllocateIrp(top->stack_size, 0);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct dispatcher_header done = {0};
    irp->status = STATUS_NOT_SUPPORTED;
    irp->user_event = &done;
    struct stack_loc *s = irp->current_stack - 1;
    s->major = IRP_MJ_PNP;
    s->minor = minor;
    s->params[0] = p0;
    s->params[1] = p1;
    NTSTATUS st = DRIVER_CALL(IofCallDriver(top, irp));
    for (int i = 0; i < 5000 && st == STATUS_PENDING && !done.signal; i++) {
        ntk_service();
        if (!done.signal)
            hal_sleep_ms(1);
    }
    if (!done.signal) {
        irp->user_event = NULL;
        return st == STATUS_PENDING ? STATUS_TIMEOUT : st;
    }
    st = irp->status;
    kfree(irp);
    return st;
}

/* a BAR's size, found as the bus driver finds it: all ones written with decoding off, the mask read back */
static uint32_t bar_size(const struct pci_device *d, uint8_t off, uint32_t v)
{
    uint32_t flags = hal_irq_save();
    uint32_t cmd = pci_read(d, 4) & 0xffff;
    pci_write(d, 4, cmd & ~3u);
    pci_write(d, off, 0xffffffffu);
    uint32_t m = pci_read(d, off);
    pci_write(d, off, v);
    pci_write(d, 4, cmd);
    hal_irq_restore(flags);
    m &= v & 1 ? ~3u : ~0xfu;
    if (v & 1)
        m |= 0xffff0000u;
    return m ? ~m + 1 : 0;
}

/* CM_RESOURCE_LIST with one full descriptor; the partial ones are 20 bytes each, packed to 4 */
static uint8_t *resource_list(const struct pnp_dev *p, bool translated)
{
    uint8_t *l = kzalloc(0x14 + 8 * 20);
    if (!l)
        return NULL;
    *(uint32_t *)l = 1;
    *(uint32_t *)(l + 4) = 5; /* PCIBus */
    *(uint32_t *)(l + 8) = p->pci.bus;
    *(uint16_t *)(l + 0x0c) = 1;
    *(uint16_t *)(l + 0x0e) = 1;
    uint32_t n = 0;
    for (int b = 0; b < 6 && n < 7; b++) {
        uint8_t off = (uint8_t)(0x10 + 4 * b);
        uint32_t v = pci_read(&p->pci, off);
        if (!v || v == 0xffffffffu)
            continue;
        uint32_t size = bar_size(&p->pci, off, v);
        uint64_t start = v & (v & 1 ? ~3u : ~0xfu);
        if (!(v & 1) && (v >> 1 & 3) == 2 && b < 5) /* 64-bit: the next BAR holds the high half */
            start |= (uint64_t)pci_read(&p->pci, (uint8_t)(off + 4)) << 32, b++;
        if (!size)
            continue;
        uint8_t *d = l + 0x14 + 20 * n++;
        d[0] = v & 1 ? 1 : 3; /* CmResourceTypePort, CmResourceTypeMemory */
        d[1] = 1;             /* CmResourceShareDeviceExclusive */
        *(uint16_t *)(d + 2) = v & 1 ? 1 : 0; /* CM_RESOURCE_PORT_IO, CM_RESOURCE_MEMORY_READ_WRITE */
        memcpy(d + 4, &start, 8);
        memcpy(d + 12, &size, 4);
    }
    if (p->line) {
        uint8_t *d = l + 0x14 + 20 * n++;
        d[0] = 2; /* CmResourceTypeInterrupt */
        d[1] = 3; /* CmResourceShareShared */
        uint32_t level = p->line, vector = translated ? VECTOR_BASE + p->line : p->line;
        uint64_t affinity = 1;
        memcpy(d + 4, &level, 4);
        memcpy(d + 8, &vector, 4);
        memcpy(d + 12, &affinity, 8);
    }
    *(uint32_t *)(l + 0x10) = n;
    return l;
}

static int parse_uint(const char *s)
{
    int v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return v;
}

static struct drv_obj *driver_named(const char *service)
{
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (drivers[i].used && !str_casecmp(drivers[i].name, service))
            return drivers[i].obj;
    return NULL;
}

static MS NTSTATUS IoCreateDevice(struct drv_obj *drv, uint32_t ext_size, const struct ustr *name,
                                  uint32_t type, uint32_t characteristics, uint8_t exclusive,
                                  struct dev_obj **out);
static MS void IoDeleteDevice(struct dev_obj *d);

/* The device object of entry i of devtree.c's list, made if there is none yet; a PCI device's carries its bus
   address and interrupt line. NULL if there is no such device or no room. */
static struct pnp_dev *pdo_make(int i)
{
    for (int k = 0; k < MAX_PNP; k++)
        if (pnp[k].pdo && pnp[k].index == i)
            return &pnp[k];
    struct pnp_dev *p = NULL;
    for (int k = 0; k < MAX_PNP && !p; k++)
        if (!pnp[k].pdo)
            p = &pnp[k];
    if (!p || !bus_init())
        return NULL;
    char text[64];
    struct usb_device *usb = (struct usb_device *)(uintptr_t)w32_dev_usb(i);
    bool root = !usb && !w32_dev_property(i, SPDRP_BUSNUMBER, text, sizeof(text));
    int bus = root || usb ? 0 : parse_uint(text), address = 0;
    if (!root && !usb) {
        if (!w32_dev_property(i, SPDRP_ADDRESS, text, sizeof(text)))
            return NULL;
        address = parse_uint(text);
    }
    *p = (struct pnp_dev){.index = i, .root = root, .is_usb = usb != NULL, .usb = usb};
    char name[48];
    pdo_name(p, name, sizeof(name));
    struct ustr *uname = widen(name);
    struct dev_obj *pdo = NULL;
    NTSTATUS st = uname ? IoCreateDevice(bus_driver, 0, uname, 0x22, 0x100 /* FILE_AUTOGENERATED_DEVICE_NAME */, 0, &pdo)
                        : STATUS_INSUFFICIENT_RESOURCES;
    kfree(uname);
    if (st < 0) {
        memset(p, 0, sizeof(*p));
        return NULL;
    }
    pdo->flags &= ~0x80u;
    p->pdo = pdo;
    if (!root && !usb) {
        p->pci = (struct pci_device){.bus = (uint8_t)bus, .dev = (uint8_t)(address >> 16), .fn = (uint8_t)address};
        uint8_t line = (uint8_t)pci_read(&p->pci, 0x3c);
        p->line = line > 0 && line < 16 ? line : 0;
    }
    return p;
}

/* a device object no driver is on any more: kept if it was looked up by name */
static void pdo_release(struct pnp_dev *p)
{
    if (p->named) {
        p->driver = NULL, p->started = false;
        return;
    }
    IoDeleteDevice(p->pdo);
    memset(p, 0, sizeof(*p));
}

/* Windows names the PCI bus's device objects \Device\NTPNP_PCInnnn, and display miniports look the bus's devices
   up by those names */
static struct dev_obj *pci_pdo_named(const char *name)
{
    static const char prefix[] = "\\Device\\NTPNP_PCI";
    size_t n = sizeof(prefix) - 1;
    if (str_ncasecmp(name, prefix, n) || strlen(name) != n + 4 || !world_init())
        return NULL;
    int i = 0;
    for (size_t k = n; k < n + 4; k++) {
        if (name[k] < '0' || name[k] > '9')
            return NULL;
        i = i * 10 + name[k] - '0';
    }
    char text[16];
    if (i >= w32_dev_count() || w32_dev_usb(i) || !w32_dev_property(i, SPDRP_BUSNUMBER, text, sizeof(text)))
        return NULL;
    struct pnp_dev *p = pdo_make(i);
    if (!p)
        return NULL;
    p->named = true;
    return p->pdo;
}

/* each device installed for the service that has no driver yet: a physical device object, AddDevice, then start.
   A PCI device brings its bus address, memory, ports and line; a root-enumerated one (a virtual adapter, a
   software device) has none of them and starts with no resources. */
void ntk_pnp_add(const char *service)
{
    struct drv_obj *obj = driver_named(service);
    typedef NTSTATUS(MS * add_fn)(struct drv_obj *, struct dev_obj *);
    add_fn add = obj ? *(add_fn *)((uint8_t *)obj->extension + 8) : NULL;
    if (!add || !bus_init())
        return;
    int count = w32_dev_count();
    for (int i = 0; i < count; i++) {
        char text[64];
        if (!w32_dev_property(i, SPDRP_SERVICE, text, sizeof(text)) || str_casecmp(text, service))
            continue;
        bool taken = false;
        for (int k = 0; k < MAX_PNP; k++)
            taken |= pnp[k].pdo && pnp[k].index == i && pnp[k].driver;
        struct pnp_dev *p = taken ? NULL : pdo_make(i);
        if (!p)
            continue;
        p->driver = obj;
        struct dev_obj *pdo = p->pdo;
        bool root = p->root, usb = p->is_usb;
        char name[48];
        pdo_name(p, name, sizeof(name));
        NTSTATUS st = DRIVER_CALL(add(obj, pdo));
        if (st < 0 || !pdo->attached) {
            klog("ntk: %s: AddDevice for %s returned %x", service, name, (uint32_t)st);
            pdo_release(p);
            continue;
        }
        bool pci = !root && !usb;
        uint8_t *raw = pci ? resource_list(p, false) : NULL, *translated = pci ? resource_list(p, true) : NULL;
        st = pnp_request(pdo, IRP_MN_START_DEVICE, (uint64_t)(uintptr_t)raw, (uint64_t)(uintptr_t)translated);
        kfree(raw);
        kfree(translated);
        p->started = st >= 0;
        if (root || usb)
            klog("ntk: %s: %s device %s started: %x", service, usb ? "usb" : "root", name, (uint32_t)st);
        else
            klog("ntk: %s: device %02x:%02x.%x started: %x", service, p->pci.bus, p->pci.dev, p->pci.fn,
                 (uint32_t)st);
        if (!p->started) {
            pnp_request(pdo, IRP_MN_REMOVE_DEVICE, 0, 0);
            pdo_release(p);
        }
    }
}

static void pnp_remove_one(struct pnp_dev *p)
{
    char name[48];
    pdo_name(p, name, sizeof(name));
    NTSTATUS st = pnp_request(p->pdo, IRP_MN_REMOVE_DEVICE, 0, 0);
    klog("ntk: device %s removed: %x", name, (uint32_t)st);
    if (p->is_usb)
        usbk_release(p);
    pdo_release(p);
}

/* a driver going away: its devices are removed first, the function driver taking its own device off each */
static void pnp_remove(struct drv_obj *obj)
{
    for (int i = 0; i < MAX_PNP; i++)
        if (pnp[i].pdo && pnp[i].driver == obj)
            pnp_remove_one(&pnp[i]);
}

/* a device uninstalled (SetupDiRemoveDevice, DIF_REMOVE): its stack is torn down, the driver stays loaded */
void ntk_pnp_remove_index(int index)
{
    if (!world_init())
        return;
    for (int i = 0; i < MAX_PNP; i++)
        if (pnp[i].pdo && pnp[i].index == index)
            pnp_remove_one(&pnp[i]);
}

/* DEVICE_REGISTRY_PROPERTY to the property devtree.c keeps: text, a list, or a number */
static MS NTSTATUS IoGetDeviceProperty(struct dev_obj *dev, uint32_t prop, uint32_t len, void *buf, uint32_t *result)
{
    static const uint8_t spdrp[] = {0, 1, 2, 0xff, 0xff, 7, 8, 9, 0xb, 0xc, 0xd, 0xe, 0xff, 0xff, 0x15, 0x16, 0x1c,
                                    0x10, 0x22};
    struct pnp_dev *p = pnp_of(dev);
    if (!p)
        return (NTSTATUS)0xc0000010u; /* STATUS_INVALID_DEVICE_REQUEST */
    uint8_t out[512];
    uint32_t need = 0;
    if (prop == 0xd) { /* LegacyBusType: Internal for a root device, PNPBus for a USB one */
        uint32_t v = p->root ? 0 : p->is_usb ? 15 : 5;
        memcpy(out, &v, need = 4);
    } else if (prop == 0xc && p->root) {
        return (NTSTATUS)0xc0000034u; /* STATUS_OBJECT_NAME_NOT_FOUND: a root device has no bus */
    } else if (prop == 0xc && p->is_usb) { /* BusTypeGuid: GUID_BUS_TYPE_USB */
        static const uint8_t usb_guid[16] = {0xbc, 0xeb, 0x7d, 0x9d, 0x5d, 0xc8, 0xd1, 0x11,
                                             0x9e, 0xb4, 0x00, 0x60, 0x08, 0xc3, 0xa1, 0x9a};
        memcpy(out, usb_guid, need = 16);
    } else if (prop == 0xc) { /* BusTypeGuid: GUID_BUS_TYPE_PCI */
        static const uint8_t pci_guid[16] = {0xb0, 0xdf, 0xeb, 0xc8, 0x10, 0xb5, 0xd0, 0x11,
                                             0x80, 0xe5, 0x00, 0xa0, 0xc9, 0x25, 0x42, 0xe3};
        memcpy(out, pci_guid, need = 16);
    } else {
        char text[256];
        if (prop >= sizeof(spdrp) || spdrp[prop] == 0xff || !w32_dev_property(p->index, spdrp[prop], text, sizeof(text)))
            return (NTSTATUS)0xc00000f0u; /* STATUS_INVALID_PARAMETER_2 */
        if (prop == 0xe || prop == 0x10 || prop == 0x11 || prop == 0x12) {
            uint32_t v = (uint32_t)parse_uint(text);
            memcpy(out, &v, need = 4);
        } else {
            bool list = prop == 1 || prop == 2;
            size_t n = strlen(text);
            for (size_t k = 0; k < n && k < 250; k++) {
                uint16_t c = text[k] == '\n' && list ? 0 : (uint8_t)text[k];
                memcpy(out + 2 * k, &c, 2);
            }
            n = MIN(n, (size_t)250);
            memset(out + 2 * n, 0, list ? 4 : 2);
            need = (uint32_t)(2 * n + (list ? 4 : 2));
        }
    }
    if (result)
        *result = need;
    if (len < need)
        return (NTSTATUS)0xc0000023u; /* STATUS_BUFFER_TOO_SMALL */
    memcpy(buf, out, need);
    return STATUS_SUCCESS;
}

/* a device interface: \??\ and the instance id with '#' for '\', then the class GUID; turning it on makes the link */
static MS NTSTATUS IoRegisterDeviceInterface(struct dev_obj *pdo, const uint8_t *guid, const struct ustr *ref,
                                             struct ustr *out)
{
    (void)ref;
    struct pnp_dev *p = pnp_of(pdo);
    char inst[128], name[200];
    if (!p || !guid || !out || !w32_dev_instance(p->index, inst, sizeof(inst)))
        return (NTSTATUS)0xc0000010u;
    for (char *c = inst; *c; c++)
        *c = *c == '\\' ? '#' : *c;
    uint32_t d1;
    uint16_t d2, d3;
    memcpy(&d1, guid, 4), memcpy(&d2, guid + 4, 2), memcpy(&d3, guid + 6, 2);
    ksnprintf(name, sizeof(name), "\\??\\%s#{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", inst, d1, d2, d3,
              guid[8], guid[9], guid[10], guid[11], guid[12], guid[13], guid[14], guid[15]);
    size_t n = strlen(name);
    out->buf = kmalloc((n + 1) * 2);
    if (!out->buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (size_t k = 0; k <= n; k++)
        out->buf[k] = (uint8_t)name[k];
    out->len = (uint16_t)(n * 2);
    out->max = (uint16_t)(n * 2 + 2);
    return STATUS_SUCCESS;
}

static MS NTSTATUS IoCreateSymbolicLink(const struct ustr *link, const struct ustr *target);
static MS NTSTATUS IoDeleteSymbolicLink(const struct ustr *link);

/* the {xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx} at the end of an interface's link, as GUID bytes */
static bool guid_of_link(const char *l, uint8_t *g)
{
    const char *b = NULL;
    for (const char *c = l; *c; c++)
        if (*c == '{')
            b = c + 1;
    if (!b || strlen(b) < 37)
        return false;
    static const int at[16] = {6, 4, 2, 0, 11, 9, 16, 14, 19, 21, 24, 26, 28, 30, 32, 34};
    for (int i = 0; i < 16; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = b[at[i] + k];
            int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
            if (d < 0)
                return false;
            v = v * 16 + d;
        }
        g[i] = (uint8_t)v;
    }
    return true;
}

static MS NTSTATUS IoSetDeviceInterfaceState(const struct ustr *link, uint8_t enable)
{
    char l[200], inst[128];
    narrow(link, l, sizeof(l));
    for (int i = 0; i < MAX_PNP; i++) {
        if (!pnp[i].pdo || !w32_dev_instance(pnp[i].index, inst, sizeof(inst)))
            continue;
        for (char *c = inst; *c; c++)
            *c = *c == '\\' ? '#' : *c;
        if (str_ncasecmp(link_base(l), inst, strlen(inst)))
            continue;
        uint8_t guid[16];
        if (guid_of_link(l, guid))
            w32_dev_interface(pnp[i].index, guid, enable != 0); /* user mode finds it with SetupDi */
        if (!enable)
            return IoDeleteSymbolicLink(link);
        char target[48];
        pdo_name(&pnp[i], target, sizeof(target));
        struct ustr *t = widen(target);
        NTSTATUS st = t ? IoCreateSymbolicLink(link, t) : STATUS_INSUFFICIENT_RESOURCES;
        kfree(t);
        return st;
    }
    return STATUS_OBJECT_NAME_NOT_FOUND;
}



static MS uint8_t IoIs32bitProcess(struct irp *irp)
{
    (void)irp;
    return caller_32;
}

static MS NTSTATUS IoGetDeviceObjectPointer(const struct ustr *name, uint32_t access, void **file, void **dev);
static MS NTSTATUS ZwLoadDriver(const struct ustr *service_key);

static MS void chkstk(void)
{
}

static MS void *MmGetSystemRoutineAddress(const struct ustr *name);

/* variables drivers import: the import table entry is the variable's address */
static uint32_t v_safe_boot, v_build = 0xf0004a65u /* 19045, free build */;
static uint8_t v_kd_enabled, v_kd_not_present = 1, v_processors;
static void *v_highest_user = (void *)0x7ffffffeffffull, *v_system_start = (void *)0xffff800000000000ull;
static uint64_t v_probe = 0x7fffffff0000ull;

/* A Windows display miniport checks its own pointers against these, and on Windows kernel memory is above every
   program's. SynthOS's kernel memory starts where 32-bit programs' ends, so a miniport is told that. It takes no
   pointer from a program itself: the graphics kernel between them copies what programs pass. */
static void *v_miniport_highest_user = (void *)(VMM_USER_END - 0x10001ull);
static void *v_miniport_system_start = (void *)(uint64_t)VMM_USER_END;
static uint64_t v_miniport_probe = VMM_USER_END - 0x10000ull;

static void *miniport_lookup(const char *sym)
{
    if (!strcmp(sym, "MmHighestUserAddress"))
        return &v_miniport_highest_user;
    if (!strcmp(sym, "MmSystemRangeStart"))
        return &v_miniport_system_start;
    if (!strcmp(sym, "MmUserProbeAddress"))
        return &v_miniport_probe;
    return NULL;
}

/* a display miniport is known by the device it registers with: its image names \Device\DxgKrnl */
static bool is_miniport(const uint8_t *img, size_t size)
{
    static const char name[] = "\\device\\dxgkrnl";
    size_t n = sizeof(name) - 1;
    for (size_t at = 0; at + 2 * n <= size; at += 2) {
        size_t i = 0;
        while (i < n && !img[at + 2 * i + 1] && (img[at + 2 * i] | 0x20) == (name[i] | 0x20))
            i++;
        if (i == n)
            return true;
    }
    return false;
}

static uint8_t v_object_type[0x100];
static void *v_type_ptr = v_object_type;

static void *missing_stub(const char *name);
#include "wdf.inc"
struct ntk_export {
    const char *name;
    void *fn;
};
#include "ntmore.inc"
#include "ntproc.inc"
#include "ntseh.inc"
#include "ntextra.inc"
#include "ntflt.inc"
#include "ntdxg.inc"
#include "ndis.inc"
#include "ndishw.inc"
#include "ndisflt.inc"
#include "ndisprot.inc"
#include "wfpk.inc"
#include "usbk.inc"
#include "hidk.inc"
#include "hidusbk.inc"

#define E(n)                                                                                                 \
    {                                                                                                        \
        #n, (void *)n                                                                                        \
    }
#define A(n, f)                                                                                              \
    {                                                                                                        \
        n, (void *)f                                                                                         \
    }
static const struct ntk_export ntk_exports[] = {
    E(WdfVersionBind),
    E(WdfVersionUnbind),
    E(WdfVersionBindClass),
    E(WdfVersionUnbindClass),
    E(WdfLdrQueryInterface),
    E(DbgPrint),
    E(DbgPrintEx),
    E(vDbgPrintEx),
    A("DbgPrompt", status_ok),
    A("DbgBreakPoint", nothing),
    A("KdRefreshDebuggerNotPresent", yes),
    A("KdDisableDebugger", status_ok),
    A("KdChangeOption", status_ok),
    A("_vsnprintf", k_vsnprintf),
    A("_snprintf", k_snprintf),
    A("sprintf", k_sprintf),
    A("_vsnwprintf", k_vsnwprintf),
    A("_snwprintf", k_snwprintf),
    A("swprintf", k_swprintf),
    A("swprintf_s", k_swprintf_s),
    A("_snwprintf_s", k_swprintf_s),
    A("vsprintf_s", k_vsnprintf),
    A("_vsnprintf_s", k_vsnprintf),
    A("memcmp", k_memcmp),
    A("RtlCompareMemory", RtlCompareMemory),
    A("strlen", k_strlen),
    A("strcmp", k_strcmp),
    A("strncmp", k_strncmp),
    A("_stricmp", k_stricmp),
    A("_strnicmp", k_strnicmp),
    A("strcpy", k_strcpy),
    A("strncpy", k_strncpy),
    A("strchr", k_strchr),
    A("strstr", k_strstr),
    A("wcslen", k_wcslen),
    A("wcsnlen", k_wcsnlen),
    A("wcscmp", k_wcscmp),
    A("wcsncmp", k_wcsncmp),
    A("_wcsicmp", k_wcsicmp),
    A("_wcsnicmp", k_wcsnicmp),
    A("wcscpy", k_wcscpy),
    A("wcscpy_s", k_wcscpy_s),
    A("wcscat", k_wcscat),
    A("wcschr", k_wcschr),
    A("wcsrchr", k_wcsrchr),
    A("wcsstr", k_wcsstr),
    A("toupper", k_toupper),
    A("tolower", k_tolower),
    A("towupper", k_towupper),
    A("towlower", k_towlower),
    A("atol", k_atol),
    A("atoi", k_atol),
    E(RtlInitUnicodeString),
    E(RtlInitUnicodeStringEx),
    E(RtlInitAnsiString),
    A("RtlInitString", RtlInitAnsiString),
    E(RtlCopyUnicodeString),
    E(RtlAppendUnicodeStringToString),
    E(RtlAppendUnicodeToString),
    E(RtlCompareUnicodeString),
    E(RtlEqualUnicodeString),
    E(RtlAnsiStringToUnicodeString), E(RtlAnsiCharToUnicodeChar),
    E(RtlUnicodeStringToAnsiString),
    E(RtlFreeUnicodeString),
    E(RtlFreeAnsiString),
    E(RtlIntegerToUnicodeString),
    E(RtlUnicodeStringToInteger),
    E(RtlGetVersion),
    E(PsGetVersion),
    E(RtlQueryRegistryValues),
    E(RtlWriteRegistryValue),
    E(RtlCheckRegistryKey),
    E(RtlCreateRegistryKey),
    E(ZwOpenKey),
    E(ZwOpenKeyEx),
    E(ZwCreateKey),
    E(ZwQueryValueKey),
    E(ZwSetValueKey),
    E(ZwDeleteValueKey),
    E(ZwEnumerateKey),
    E(ZwEnumerateValueKey),
    E(ZwClose),
    A("ZwFlushKey", status_ok),
    A("IoOpenDeviceRegistryKey", registry_none),
    E(ExAllocatePoolWithTag),
    E(ExAllocatePool),
    E(ExAllocatePoolWithQuotaTag),
    E(ExAllocatePool2),
    E(ExAllocatePool3),
    E(ExFreePoolWithTag),
    E(ExFreePool),
    E(MmMapIoSpace),
    E(MmMapIoSpaceEx),
    E(RtlCmDecodeMemIoResource),
    A("MmUnmapIoSpace", nothing),
    E(MmGetPhysicalAddress),
    E(MmIsAddressValid),
    E(MmAllocateContiguousMemory),
    E(MmAllocateContiguousMemorySpecifyCache),
    E(MmFreeContiguousMemory),
    E(MmAllocateNonCachedMemory),
    E(MmFreeNonCachedMemory),
    E(IoAllocateMdl),
    E(IoFreeMdl),
    E(MmProbeAndLockPages),
    A("MmUnlockPages", nothing),
    E(MmBuildMdlForNonPagedPool),
    E(MmGetSystemRoutineAddress),
    A("MmIsDriverVerifying", no),
    E(KeQueryPerformanceCounter),
    E(KeQuerySystemTimePrecise),
    A("KeQuerySystemTime", KeQuerySystemTimePrecise),
    E(KeQueryInterruptTime),
    E(KeQueryUnbiasedInterruptTime),
    E(KeQueryTimeIncrement),
    E(KeStallExecutionProcessor),
    E(KeDelayExecutionThread),
    E(KeInitializeEvent),
    E(KeSetEvent),
    E(KeResetEvent),
    E(KeClearEvent),
    E(KeReadStateEvent),
    E(KeInitializeMutex),
    E(KeReleaseMutex),
    E(KeInitializeSemaphore),
    E(KeReleaseSemaphore),
    A("KeReadStateSemaphore", KeReadStateEvent), /* the same place in the object */
    E(KeWaitForSingleObject),
    E(KeWaitForMultipleObjects),
    A("KeWaitForMutexObject", KeWaitForSingleObject),
    E(KeAcquireSpinLockRaiseToDpc),
    E(KeReleaseSpinLock),
    A("KeAcquireSpinLockAtDpcLevel", nothing),
    A("KeReleaseSpinLockFromDpcLevel", nothing),
    A("KefAcquireSpinLockAtDpcLevel", nothing),
    A("KefReleaseSpinLockFromDpcLevel", nothing),
    E(KeAcquireInStackQueuedSpinLock),
    E(KeReleaseInStackQueuedSpinLock),
    A("KeAcquireInStackQueuedSpinLockAtDpcLevel", KeAcquireInStackQueuedSpinLock),
    A("KeReleaseInStackQueuedSpinLockFromDpcLevel", KeReleaseInStackQueuedSpinLock),
    A("KeInitializeSpinLock", nothing),
    E(KeGetCurrentIrql),
    E(KfRaiseIrql),
    A("KeRaiseIrqlToDpcLevel", KfRaiseIrql),
    A("KfLowerIrql", nothing),
    A("KeLowerIrql", nothing),
    A("ExAcquireFastMutex", nothing),
    A("ExReleaseFastMutex", nothing),
    A("ExAcquireFastMutexUnsafe", nothing),
    A("ExReleaseFastMutexUnsafe", nothing),
    A("ExInitializeResourceLite", status_ok),
    A("ExDeleteResourceLite", status_ok),
    A("ExAcquireResourceExclusiveLite", yes),
    A("ExAcquireResourceSharedLite", yes),
    A("ExReleaseResourceLite", nothing),
    A("ExReleaseResourceForThreadLite", nothing),
    A("ExEnterCriticalRegionAndAcquireResourceExclusive", status_ok), /* returns no Win32 thread: NULL */
    A("ExEnterCriticalRegionAndAcquireResourceShared", status_ok),
    A("ExReleaseResourceAndLeaveCriticalRegion", nothing),
    A("KeEnterCriticalRegion", nothing),
    A("KeLeaveCriticalRegion", nothing),
    A("KeEnterGuardedRegion", nothing),
    A("KeLeaveGuardedRegion", nothing),
    A("ExAcquirePushLockExclusiveEx", nothing),
    A("ExReleasePushLockExclusiveEx", nothing),
    A("ExAcquirePushLockSharedEx", nothing),
    A("ExReleasePushLockSharedEx", nothing),
    E(KeGetCurrentThread),
    A("PsGetCurrentThread", KeGetCurrentThread),
    E(IoGetCurrentProcess),
    A("PsGetCurrentProcess", IoGetCurrentProcess),
    E(PsGetCurrentProcessId),
    E(PsGetCurrentThreadId),
    E(PsGetThreadId),
    E(ExGetPreviousMode),
    A("KeGetPreviousMode", ExGetPreviousMode),
    E(KeQueryActiveProcessorCount),
    E(KeQueryActiveProcessorCountEx),
    E(KeQueryActiveProcessors),
    A("KeQueryMaximumProcessorCount", KeQueryActiveProcessorCount),
    A("KeQueryMaximumProcessorCountEx", KeQueryActiveProcessorCountEx),
    E(KeGetCurrentProcessorNumberEx),
    A("KeSetSystemAffinityThread", nothing),
    E(KeSetSystemAffinityThreadEx),
    A("KeRevertToUserAffinityThread", nothing),
    A("KeRevertToUserAffinityThreadEx", nothing),
    A("KeSetSystemGroupAffinityThread", nothing),
    A("KeRevertToUserGroupAffinityThread", nothing),
    E(KeIpiGenericCall),
    E(KeBugCheckEx),
    E(KeBugCheck),
    E(KeInitializeDpc),
    A("KeInitializeThreadedDpc", KeInitializeDpc), /* run as an ordinary one, as Windows does with them off */
    E(KeInsertQueueDpc),
    E(KeRemoveQueueDpc),
    E(HalGetInterruptVector),
    E(IoConnectInterrupt),
    E(IoConnectInterruptEx),
    E(IoDisconnectInterrupt),
    E(IoDisconnectInterruptEx),
    E(KeSynchronizeExecution),
    E(KeAcquireInterruptSpinLock),
    E(KeReleaseInterruptSpinLock),
    E(IoReportResourceForDetection),
    E(IoReportResourceUsage),
    E(KeFlushQueuedDpcs),
    E(KeInitializeTimer),
    E(KeInitializeTimerEx),
    E(KeSetTimer),
    E(KeSetTimerEx),
    E(KeCancelTimer),
    E(KeReadStateTimer),
    E(PsCreateSystemThread),
    E(PsTerminateSystemThread),
    E(KeSetPriorityThread),
    E(KeQueryPriorityThread),
    E(ZwYieldExecution),
    A("KeSetBasePriorityThread", KeSetPriorityThread),
    E(PsIsSystemThread),
    E(HalGetBusDataByOffset),
    E(HalSetBusDataByOffset),
    E(HalGetBusData),
    E(HalTranslateBusAddress),
    E(READ_PORT_UCHAR),
    E(READ_PORT_USHORT),
    E(READ_PORT_ULONG),
    E(WRITE_PORT_UCHAR),
    E(WRITE_PORT_USHORT),
    E(WRITE_PORT_ULONG),
    E(ObReferenceObjectByHandle),
    E(ObfReferenceObject),
    A("ObfDereferenceObject", ObfReferenceObject),
    A("ObDereferenceObject", ObfReferenceObject),
    A("ObDereferenceObjectDeferDelete", ObfReferenceObject),
    E(IoCreateDevice),
    E(IoDeleteDevice),
    E(IoCreateSymbolicLink),
    A("IoCreateUnprotectedSymbolicLink", IoCreateSymbolicLink),
    E(IoDeleteSymbolicLink),
    E(IofCompleteRequest),
    E(IofCallDriver),
    A("IoCallDriver", IofCallDriver),
    A("PoCallDriver", IofCallDriver),
    E(IoAllocateIrp),
    E(IoInitializeIrp),
    E(IoFreeIrp),
    E(IoReuseIrp),
    E(IoSetCompletionRoutineEx),
    E(IoCancelIrp),
    E(IoAcquireCancelSpinLock),
    E(IoReleaseCancelSpinLock),
    E(IoBuildDeviceIoControlRequest),
    E(IoBuildSynchronousFsdRequest),
    E(IoBuildAsynchronousFsdRequest),
    E(IoGetAttachedDevice),
    A("IoGetAttachedDeviceReference", IoGetAttachedDevice),
    E(IoAttachDeviceToDeviceStack),
    E(IoAttachDeviceToDeviceStackSafe),
    E(IoAttachDevice),
    E(IoDetachDevice),
    E(IoGetLowerDeviceObject),
    E(IoGetDeviceAttachmentBaseRef),
    E(IoInitializeRemoveLockEx),
    E(IoAcquireRemoveLockEx),
    E(IoReleaseRemoveLockEx),
    E(IoReleaseRemoveLockAndWaitEx),
    E(PoStartNextPowerIrp),
    E(PoSetPowerState),
    E(IoGetDeviceProperty),
    E(IoGetDmaAdapter),
    E(HalGetAdapter),
    E(IoRegisterDeviceInterface),
    E(IoSetDeviceInterfaceState),
    A("IoInvalidateDeviceRelations", nothing),
    A("IoInvalidateDeviceState", nothing),
    A("IoCompleteRequest", IofCompleteRequest),
    E(IoIs32bitProcess),
    E(IoGetDeviceObjectPointer), E(ZwLoadDriver),
    E(IoAllocateWorkItem),
    E(IoFreeWorkItem),
    E(IoQueueWorkItem),
    E(IoQueueWorkItemEx),
    E(IoSizeofWorkItem),
    E(IoInitializeWorkItem),
    A("IoUninitializeWorkItem", nothing),
    E(ExQueueWorkItem),
    A("IoRegisterShutdownNotification", status_ok),
    A("IoUnregisterShutdownNotification", nothing),
    A("IoWMIRegistrationControl", status_ok),
    A("IoRegisterDriverReinitialization", nothing),
    A("PsSetCreateProcessNotifyRoutine", status_ok),
    A("PsSetCreateProcessNotifyRoutineEx", status_ok),
    A("PsSetCreateThreadNotifyRoutine", status_ok),
    A("PsSetLoadImageNotifyRoutine", status_ok),
    A("PsRemoveCreateThreadNotifyRoutine", status_ok),
    A("PsRemoveLoadImageNotifyRoutine", status_ok),
    A("ObRegisterCallbacks", status_ok),
    A("ObUnRegisterCallbacks", nothing),
    A("CmRegisterCallback", status_ok),
    A("CmRegisterCallbackEx", status_ok),
    A("CmUnRegisterCallback", status_ok),
    A("__chkstk", chkstk),
    A("_chkstk", chkstk),
    /* variables */
    A("InitSafeBootMode", &v_safe_boot),
    A("NtBuildNumber", &v_build),
    A("KdDebuggerEnabled", &v_kd_enabled),
    A("KdDebuggerNotPresent", &v_kd_not_present),
    A("KeNumberProcessors", &v_processors),
    A("MmHighestUserAddress", &v_highest_user),
    A("MmSystemRangeStart", &v_system_start),
    A("MmUserProbeAddress", &v_probe),
    A("IoFileObjectType", &v_type_ptr),
    A("PsProcessType", &v_type_ptr),
    A("PsThreadType", &v_type_ptr),
    A("ExEventObjectType", &v_type_ptr),
    A("IoDeviceObjectType", &v_type_ptr),
    A("IoDriverObjectType", &v_type_ptr),
    A("SeExports", &v_se_exports_ptr),
    NTMORE_EXPORTS, NTPROC_EXPORTS, NTSEH_EXPORTS, NTEXTRA_EXPORTS, NTFLT_EXPORTS, NDIS_EXPORTS, NDISFLT_EXPORTS,
    NDISPROT_EXPORTS, WFPK_EXPORTS, NDISHW_EXPORTS, USBK_EXPORTS, HIDK_EXPORTS,
};

static void *pe_export_unused __attribute__((used)) =
    (void *)pe_export; /* the loader's export reader: unused here */

static void *lookup(const char *name)
{
    for (size_t i = 0; i < ARRAY_SIZE(ntk_exports); i++)
        if (!strcmp(ntk_exports[i].name, name))
            return ntk_exports[i].fn;
    return NULL;
}

static MS void *MmGetSystemRoutineAddress(const struct ustr *name)
{
    char n[96];
    narrow(name, n, sizeof(n));
    return lookup(n);
}

/* the log written out, if it is being followed into a file */
static void follow(void)
{
    if (log_follow)
        log_follow(false);
}

/* an import with nothing behind it: logs its name, returns STATUS_NOT_IMPLEMENTED */
static MS NTSTATUS missing(const char *name)
{
    klog("ntk: a driver called %s, which is not implemented", name);
    follow();
    return STATUS_NOT_IMPLEMENTED;
}

static void *missing_stub(const char *name)
{
    size_t n = strlen(name);
    uint8_t *s = kmalloc(32 + n + 1);
    if (!s)
        return NULL;
    char *copy = (char *)s + 32;
    memcpy(copy, name, n + 1);
    uint64_t a = (uint64_t)(uintptr_t)copy, f = (uint64_t)(uintptr_t)missing;
    s[0] = 0x48, s[1] = 0xb9; /* mov rcx, name */
    memcpy(s + 2, &a, 8);
    s[10] = 0x48, s[11] = 0xb8; /* mov rax, missing */
    memcpy(s + 12, &f, 8);
    s[20] = 0xff, s[21] = 0xe0; /* jmp rax */
    return s;
}

/* ---- loading */

static bool known_dll(const char *dll)
{
    return !str_casecmp(dll, "ntoskrnl.exe") || !str_casecmp(dll, "hal.dll") ||
           !str_casecmp(dll, "netio.sys") || !str_casecmp(dll, "ksecdd.sys") || /* kernel libraries */
           !str_casecmp(dll, "ntdll.dll") || !str_ncasecmp(dll, "ext-ms-win-", 11) ||
           !str_ncasecmp(dll, "api-ms-win-", 11) || !str_casecmp(dll, "wdfldr.sys") ||
           !str_casecmp(dll, "wpprecorder.sys") ||
           !str_casecmp(dll, "fltmgr.sys") || !str_casecmp(dll, "ndis.sys") || !str_casecmp(dll, "fwpkclnt.sys") ||
           !str_casecmp(dll, "usbd.sys") || !str_casecmp(dll, "hidclass.sys");
}

/* what every driver needs before its DriverEntry: the export tables, process and exception support */
static void ntk_prepare(void)
{
    v_processors = (uint8_t)MIN(hal_cpu_count(), 255);
    more_init(ntk_exports, ARRAY_SIZE(ntk_exports));
    procs_init();
    seh_init();
    extra_init();
}

int ntk_load(const char *service, const char *path)
{
    ntk_prepare();
    usbk_init();
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (drivers[i].used && !str_casecmp(drivers[i].name, service))
            return STATUS_IMAGE_ALREADY_LOADED;
    int slot = -1;
    for (int i = 0; i < MAX_DRIVERS && slot < 0; i++)
        if (!drivers[i].used)
            slot = i;
    if (slot < 0 || !world_init())
        return STATUS_INSUFFICIENT_RESOURCES;
    char *file = NULL;
    size_t size = 0;
    if (vfs_read_all(path, &file, &size) != 0) {
        klog("ntk: %s: cannot read %s", service, path);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    struct pe_info pe;
    if (!parse_headers((const uint8_t *)file, size, &pe) || !pe.pe64) {
        klog("ntk: %s: not a 64-bit driver", service);
        kfree(file);
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    uint8_t *img = kmalloc_pages(pe.image_size);
    if (!img) {
        kfree(file);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memset(img, 0, pe.image_size);
    memcpy(img, file, MIN(pe.headers_size, MIN((uint32_t)size, pe.image_size)));
    for (uint16_t i = 0; i < pe.sections; i++) {
        struct pe_section sec;
        if (pe_section(&pe, size, size, i, &sec))
            memcpy(img + sec.va, file + sec.ptr, sec.copy);
    }
    apply_relocations(&pe, img, (uint64_t)(uintptr_t)img - pe.image_base);
    /* imports: from the NT kernel interface here, anything else refused */
    struct pe_import imp = {0};
    bool miniport = is_miniport(img, pe.image_size);
    int r, missing_count = 0;
    char foreign[64] = "";
    while ((r = pe_import_next(&pe, img, pe.image_size, &imp)) > 0) {
        bool ours = known_dll(imp.dll);
        if (!ours && !foreign[0])
            str_copy(foreign, imp.dll, sizeof(foreign));
        const char *sym;
        uint32_t ord;
        for (uint32_t k = 0; (r = pe_thunk(img, pe.image_size, &imp, true, k, &sym, &ord)) > 0; k++) {
            void *fn = sym && ours ? lookup(sym) : NULL;
            if (fn && miniport && miniport_lookup(sym))
                fn = miniport_lookup(sym);
            if (!fn) {
                char what[96];
                ksnprintf(what, sizeof(what), "%s!%s", imp.dll, sym ? sym : "(ordinal)");
                fn = missing_stub(what);
                missing_count++;
            }
            pe_thunk_set(img, &imp, true, k, (uint64_t)(uintptr_t)fn);
        }
    }
    kfree(file);
    if (foreign[0]) {
        bool display = !str_casecmp(foreign, "dxgkrnl.sys") || !str_casecmp(foreign, "VIDEOPRT.SYS");
        klog("ntk: %s needs %s, %s", service, foreign,
             display ? "the Windows display driver model; SynthOS drives graphics cards itself"
                       : "a kernel module SynthOS does not have");
        kfree_pages(img);
        return STATUS_NOT_SUPPORTED;
    }
    if (!pe.entry || pe.entry >= pe.image_size) {
        kfree_pages(img);
        return STATUS_DRIVER_ENTRYPOINT_NOT_FOUND;
    }
    struct drv_obj *obj = kzalloc(sizeof(*obj) + 64);
    if (!obj) {
        kfree_pages(img);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    obj->type = 4;
    obj->size = sizeof(*obj);
    obj->start = img;
    obj->image_size = pe.image_size;
    obj->extension = (uint8_t *)(obj + 1);
    memcpy(obj->extension, &obj, 8);
    obj->init = img + pe.entry;
    for (int i = 0; i < IRP_MJ_COUNT; i++)
        obj->major[i] = missing_stub("an IRP the driver does not handle");
    char regpath[160];
    ksnprintf(regpath, sizeof(regpath), "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\%s",
              service);
    struct ustr *drvname = widen(service), *reg = widen(regpath);
    if (drvname)
        obj->name = *drvname;
    drivers[slot] = (struct driver){.image = img, .size = pe.image_size, .obj = obj, .used = true};
    str_copy(drivers[slot].name, service, sizeof(drivers[slot].name));
    klog("ntk: %s: %u KB at %p, %d imports not implemented; calling DriverEntry", service,
         pe.image_size >> 10, (void *)img, missing_count);
    follow();
    typedef NTSTATUS(MS * entry_fn)(struct drv_obj *, struct ustr *);
    NTSTATUS s = DRIVER_CALL(((entry_fn)obj->init)(obj, reg));
    klog("ntk: %s: DriverEntry returned %x", service, (uint32_t)s);
    follow();
    if (s < 0) {
        while (obj->device)
            IoDeleteDevice(obj->device);
        drivers[slot].used = false;
        kfree(obj);
        kfree_pages(img);
        return s;
    }
    ntk_pnp_add(service);
    return s;
}

int ntk_unload(const char *service)
{
    for (int i = 0; i < MAX_DRIVERS; i++) {
        struct driver *d = &drivers[i];
        if (!d->used || str_casecmp(d->name, service))
            continue;
        world_init();
        NTSTATUS fs;
        bool filter = flt_unload_driver(d->obj, &fs); /* a minifilter unloads through FilterUnload */
        if (filter && fs < 0)
            return fs;
        if (!filter && !d->obj->unload)
            return STATUS_INVALID_DEVICE_REQUEST; /* a driver with no unload routine stays */
        pnp_remove(d->obj);
        hidk_drop(d->obj);
        typedef void(MS * unload_fn)(struct drv_obj *);
        if (!filter)
            DRIVER_CALL((((unload_fn)d->obj->unload)(d->obj), 0));
        while (d->obj->device)
            IoDeleteDevice(d->obj->device);
        timers_drop(d->image, d->size);
        threads_drop(d->image, d->size);
        interrupts_drop(d->image, d->size);
        wfpk_drop(d->image, d->size);
        kfree(d->obj);
        kfree_pages(d->image);
        d->used = false;
        klog("ntk: %s unloaded", service);
        return STATUS_SUCCESS;
    }
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

bool ntk_loaded(const char *service)
{
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (drivers[i].used && !str_casecmp(drivers[i].name, service))
            return true;
    return false;
}

/* ---- requests */

static struct dev_obj *device_named(const char *name)
{
    for (int i = 0; i < MAX_DEVICES; i++)
        if (devices[i].obj && !str_casecmp(devices[i].name, name))
            return devices[i].obj;
    return NULL;
}

static struct dev_obj *device_for(const char *name)
{
    const char *base = link_base(name);
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].name[0] && !str_casecmp(links[i].name, base))
            return device_named(links[i].target);
    return NULL;
}

bool ntk_device_exists(const char *name)
{
    struct rawdisk r;
    return device_for(name) != NULL || rawdisk_find(name, &r);
}

void ntk_caller(uint32_t pid, uint32_t tid, bool is32)
{
    caller_pid = pid, caller_tid = tid, caller_32 = is32;
}

/* sends a request, built by the caller in a one-location template, to the top of the device's stack in an IRP with
   a location for each device there, and waits for it to complete */
static NTSTATUS send(struct dev_obj *dev, struct file_obj *file, uint8_t major, struct irp *tmpl,
                     uint64_t *info)
{
    if (!world_init())
        return STATUS_INSUFFICIENT_RESOURCES;
    struct dev_obj *top = top_of(dev);
    struct irp *irp = IoAllocateIrp(top->stack_size, 0);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct dispatcher_header done = {0}; /* a notification event the completion sets */
    irp->mdl = tmpl->mdl;
    irp->flags = tmpl->flags;
    irp->system_buffer = tmpl->system_buffer;
    irp->user_buffer = tmpl->user_buffer;
    irp->requestor_mode = 1;
    irp->status = STATUS_PENDING;
    irp->original_file = file;
    irp->user_event = &done;
    struct stack_loc *s = irp->current_stack - 1;
    *s = tmpl->stack[0];
    s->major = major;
    s->file = file;
    NTSTATUS st = DRIVER_CALL(IofCallDriver(top, irp));
    if (st == STATUS_PENDING) {
        for (int i = 0; i < 5000 && !done.signal; i++) {
            ntk_service();
            if (!done.signal)
                hal_sleep_ms(1);
        }
        if (!done.signal) { /* asked back; a driver with no cancel routine keeps it, and nothing waits for it */
            DRIVER_CALL((IoCancelIrp(irp), 0));
            for (int i = 0; i < 100 && !done.signal; i++) {
                ntk_service();
                if (!done.signal)
                    hal_sleep_ms(1);
            }
        }
        if (!done.signal) {
            irp->user_event = NULL;
            return STATUS_TIMEOUT;
        }
        st = irp->status;
    }
    if (info)
        *info = irp->information;
    kfree(irp);
    return st;
}

/* An open of \\.\name: IRP_MJ_CREATE; a handle (1..) or a negative NTSTATUS */
int ntk_open(const char *name)
{
    struct dev_obj *dev = device_for(name);
    struct rawdisk disk;
    if (!dev && rawdisk_find(name, &disk)) {
        for (int i = 0; i < MAX_OPEN; i++)
            if (!opened[i].used) {
                opened[i] = (struct open_file){.used = true, .raw = true, .disk = disk};
                return i + 1;
            }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (!dev)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    int slot = -1;
    for (int i = 0; i < MAX_OPEN && slot < 0; i++)
        if (!opened[i].used)
            slot = i;
    struct file_obj *f = kzalloc(sizeof(*f));
    struct irp *irp = kzalloc(sizeof(struct irp));
    void *security = kzalloc(64);
    if (slot < 0 || !f || !irp || !security) {
        kfree(f), kfree(irp), kfree(security);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    f->type = 5;
    f->size = sizeof(*f);
    f->device = dev;
    irp->stack[0].params[0] = (uint64_t)(uintptr_t)security;
    NTSTATUS s = send(dev, f, IRP_MJ_CREATE, irp, NULL);
    kfree(irp);
    kfree(security);
    if (s < 0) {
        kfree(f);
        return s;
    }
    opened[slot] = (struct open_file){.dev = dev, .file = f, .used = true};
    return slot + 1;
}

void ntk_close(int h)
{
    if (h < 1 || h > MAX_OPEN || !opened[h - 1].used)
        return;
    struct open_file *o = &opened[h - 1];
    if (o->dev && !o->raw) {
        struct irp *irp = kzalloc(sizeof(struct irp));
        if (irp) {
            send(o->dev, o->file, IRP_MJ_CLEANUP, irp, NULL);
            memset(irp, 0, sizeof(*irp));
            send(o->dev, o->file, IRP_MJ_CLOSE, irp, NULL);
            kfree(irp);
        }
    }
    kfree(o->file);
    o->used = false;
}

/* DeviceIoControl: the buffers as the control code's method says */
int ntk_ioctl(int h, uint32_t code, uint64_t in, uint32_t in_len, uint64_t out, uint32_t out_len,
              uint32_t *done)
{
    *done = 0;
    if (h < 1 || h > MAX_OPEN || !opened[h - 1].used)
        return STATUS_INVALID_HANDLE;
    struct open_file *o = &opened[h - 1];
    if (o->raw)
        return rawdisk_ioctl(&o->disk, code, (const void *)(uintptr_t)in, in_len, (void *)(uintptr_t)out,
                             out_len, done);
    if (!o->dev)
        return STATUS_INVALID_HANDLE;
    struct irp *irp = kzalloc(sizeof(struct irp));
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    unsigned method = code & 3;
    void *sys = NULL;
    struct mdl *m = NULL;
    if (method == 0) { /* buffered: one system buffer for both ways */
        sys = kzalloc(MAX(MAX(in_len, out_len), 1u));
        if (!sys) {
            kfree(irp);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        if (in && in_len)
            memcpy(sys, (void *)(uintptr_t)in, in_len);
        irp->system_buffer = sys;
    } else if (method == 1 || method == 2) { /* direct: input buffered, output through an MDL */
        if (in && in_len && (sys = kzalloc(in_len)))
            memcpy(sys, (void *)(uintptr_t)in, in_len);
        irp->system_buffer = sys;
        if (out && out_len) {
            m = IoAllocateMdl((void *)(uintptr_t)out, out_len, 0, 0, NULL);
            if (m) { /* locked as the I/O manager does: present, with its page list for DMA */
                mdl_pages(m, true, method == 2);
                m->flags |= MDL_MAPPED_TO_SYSTEM_VA | MDL_PAGES_LOCKED;
            }
            irp->mdl = m;
        }
    } else { /* neither: the program's own addresses */
        irp->user_buffer = (void *)(uintptr_t)out;
        irp->stack[0].params[3] = in;
    }
    irp->stack[0].params[0] = out_len;
    irp->stack[0].params[1] = in_len;
    irp->stack[0].params[2] = code;
    if (method != 3)
        irp->user_buffer = (void *)(uintptr_t)out;
    uint64_t info = 0;
    NTSTATUS s = send(o->dev, o->file, IRP_MJ_DEVICE_CONTROL, irp, &info);
    if (method == 0 && s >= 0 && out && out_len)
        memcpy((void *)(uintptr_t)out, sys, MIN((uint32_t)info, out_len));
    *done = (uint32_t)MIN(info, (uint64_t)(method == 0 ? out_len : 0xffffffffu));
    kfree(sys);
    kfree(m);
    kfree(irp);
    return s;
}

/* ReadFile / WriteFile on a device: the device's flags choose the buffers */
int ntk_rw(int h, bool write, uint64_t buf, uint32_t len, uint32_t *done)
{
    *done = 0;
    if (h < 1 || h > MAX_OPEN || !opened[h - 1].used)
        return STATUS_INVALID_HANDLE;
    struct open_file *o = &opened[h - 1];
    if (o->raw)
        return write ? STATUS_ACCESS_DENIED
                     : rawdisk_read(&o->disk, &o->pos, (void *)(uintptr_t)buf, len, done);
    if (!o->dev)
        return STATUS_INVALID_HANDLE;
    struct irp *irp = kzalloc(sizeof(struct irp));
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    void *sys = NULL;
    struct mdl *m = NULL;
    if (o->dev->flags & 4) { /* DO_BUFFERED_IO */
        sys = kzalloc(MAX(len, 1u));
        if (sys && write)
            memcpy(sys, (void *)(uintptr_t)buf, len);
        irp->system_buffer = sys;
    } else if (o->dev->flags & 0x10) { /* DO_DIRECT_IO */
        m = IoAllocateMdl((void *)(uintptr_t)buf, len, 0, 0, NULL);
        if (m) { /* a read fills the program's pages, a write only reads them */
            mdl_pages(m, true, !write);
            m->flags |= MDL_MAPPED_TO_SYSTEM_VA | MDL_PAGES_LOCKED;
        }
        irp->mdl = m;
    }
    irp->user_buffer = (void *)(uintptr_t)buf;
    irp->stack[0].params[0] = len;
    irp->stack[0].params[2] = o->pos; /* Parameters.Read.ByteOffset */
    uint64_t info = 0;
    NTSTATUS s = send(o->dev, o->file, write ? IRP_MJ_WRITE : IRP_MJ_READ, irp, &info);
    if (s >= 0)
        o->pos += MIN(info, (uint64_t)len);
    if (sys && !write && s >= 0)
        memcpy((void *)(uintptr_t)buf, sys, MIN((uint32_t)info, len));
    *done = (uint32_t)MIN(info, (uint64_t)len);
    kfree(sys);
    kfree(m);
    kfree(irp);
    return s;
}
/* An overlapped read or write (ReadFile with an OVERLAPPED): the request stays with the driver, as a game's read of
   a gamepad's next report does, and the program's own waits ask after it (ntk_rw_poll) or take it back
   (ntk_rw_cancel, CancelIo). The request's buffers live here until it ends. */
struct ntk_aio {
    struct irp *irp;
    struct dispatcher_header done;
    void *sys;
    struct mdl *m;
    uint64_t buf;
    uint32_t len;
    int h;
    bool write;
};

static int aio_finish(struct ntk_aio *a, uint32_t *done)
{
    NTSTATUS s = a->irp->status;
    uint64_t info = a->irp->information;
    struct open_file *o = a->h >= 1 && a->h <= MAX_OPEN && opened[a->h - 1].used ? &opened[a->h - 1] : NULL;
    if (o && s >= 0)
        o->pos += MIN(info, (uint64_t)a->len);
    if (a->sys && !a->write && s >= 0)
        memcpy((void *)(uintptr_t)a->buf, a->sys, MIN((uint32_t)info, a->len));
    *done = (uint32_t)MIN(info, (uint64_t)a->len);
    kfree(a->irp);
    kfree(a->sys);
    kfree(a->m);
    kfree(a);
    return s;
}

int ntk_rw_start(int h, bool write, uint64_t buf, uint32_t len, uint32_t *done, uint64_t *aio)
{
    *done = 0;
    *aio = 0;
    if (h < 1 || h > MAX_OPEN || !opened[h - 1].used || opened[h - 1].raw || !opened[h - 1].dev)
        return ntk_rw(h, write, buf, len, done);
    if (!world_init())
        return STATUS_INSUFFICIENT_RESOURCES;
    struct open_file *o = &opened[h - 1];
    struct ntk_aio *a = kzalloc(sizeof(*a));
    struct dev_obj *top = top_of(o->dev);
    struct irp *irp = a ? IoAllocateIrp(top->stack_size, 0) : NULL;
    if (!irp) {
        kfree(a);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *a = (struct ntk_aio){.irp = irp, .buf = buf, .len = len, .h = h, .write = write};
    if (o->dev->flags & 4) { /* DO_BUFFERED_IO */
        a->sys = kzalloc(MAX(len, 1u));
        if (a->sys && write)
            memcpy(a->sys, (void *)(uintptr_t)buf, len);
        irp->system_buffer = a->sys;
    } else if (o->dev->flags & 0x10) { /* DO_DIRECT_IO */
        a->m = IoAllocateMdl((void *)(uintptr_t)buf, len, 0, 0, NULL);
        if (a->m) {
            mdl_pages(a->m, true, !write);
            a->m->flags |= MDL_MAPPED_TO_SYSTEM_VA | MDL_PAGES_LOCKED;
        }
        irp->mdl = a->m;
    }
    irp->user_buffer = (void *)(uintptr_t)buf;
    irp->requestor_mode = 1;
    irp->status = STATUS_PENDING;
    irp->original_file = o->file;
    irp->user_event = &a->done;
    struct stack_loc *s = irp->current_stack - 1;
    *s = (struct stack_loc){0};
    s->major = write ? IRP_MJ_WRITE : IRP_MJ_READ;
    s->file = o->file;
    s->params[0] = len;
    s->params[2] = o->pos;
    NTSTATUS st = DRIVER_CALL(IofCallDriver(top, irp));
    if (st != STATUS_PENDING || a->done.signal)
        return aio_finish(a, done);
    *aio = (uint64_t)(uintptr_t)a;
    return STATUS_PENDING;
}

int ntk_rw_poll(uint64_t aio, uint32_t *done)
{
    struct ntk_aio *a = (struct ntk_aio *)(uintptr_t)aio;
    *done = 0;
    if (!a->done.signal)
        ntk_service();
    return a->done.signal ? aio_finish(a, done) : STATUS_PENDING;
}

int ntk_rw_cancel(uint64_t aio, uint32_t *done)
{
    struct ntk_aio *a = (struct ntk_aio *)(uintptr_t)aio;
    uint32_t dropped;
    if (!done) /* the program is gone: nothing is copied back */
        done = &dropped, a->len = 0;
    *done = 0;
    if (!a->done.signal)
        DRIVER_CALL((IoCancelIrp(a->irp), 0));
    for (int i = 0; i < 100 && !a->done.signal; i++) {
        ntk_service();
        if (!a->done.signal)
            hal_sleep_ms(1);
    }
    if (a->done.signal)
        return aio_finish(a, done);
    /* a driver with no cancel routine keeps it: its buffers stay with it, and nothing waits for it */
    a->irp->user_event = NULL;
    return STATUS_CANCELLED;
}

/* SetFilePointer on a device: FILE_BEGIN, FILE_CURRENT, FILE_END (a disk's size) */
int ntk_seek(int h, int64_t distance, uint32_t method, uint64_t *pos)
{
    if (h < 1 || h > MAX_OPEN || !opened[h - 1].used)
        return STATUS_INVALID_HANDLE;
    struct open_file *o = &opened[h - 1];
    int64_t base = method == 1 ? (int64_t)o->pos : 0;
    if (method == 2) {
        if (!o->raw)
            return STATUS_INVALID_PARAMETER;
        uint32_t len = 0;
        uint8_t size[8];
        if (rawdisk_ioctl(&o->disk, 0x7405c, NULL, 0, size, 8, &len) < 0)
            return STATUS_INVALID_PARAMETER;
        memcpy(&base, size, 8);
    } else if (method > 2) {
        return STATUS_INVALID_PARAMETER;
    }
    if (base + distance < 0)
        return STATUS_INVALID_PARAMETER;
    o->pos = (uint64_t)(base + distance);
    if (pos)
        *pos = o->pos;
    return STATUS_SUCCESS;
}
#endif
