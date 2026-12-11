/* Windows kernel drivers (.sys) for 64-bit programs: a first step. A program that starts a kernel-driver service
   (StartService on SERVICE_KERNEL_DRIVER, as utilities and installers do for their own drivers) gets the driver
   loaded into its own process: the image is mapped like a DLL, its imports from ntoskrnl.exe and hal.dll are the
   functions here (the Rtl and Zw ones of ntdll and the C library of msvcrt where these have none), and DriverEntry
   runs with a DRIVER_OBJECT laid out as on 64-bit Windows. The devices and symbolic links it makes can then be
   opened with CreateFile (\\.\Name), and DeviceIoControl, CloseHandle and ControlService(STOP) become IRPs to its
   dispatch routines (buffered, direct and neither methods), completed synchronously.

   Not here: other processes than the one that started the driver, Plug and Play (AddDevice, IRP_MJ_PNP),
   interrupts, DMA, physical memory (MmMapIoSpace fails), system threads, KMDF (wdfldr.sys) and the graphics
   driver model (dxgkrnl.sys): a GPU vendor's display driver loads its imports softly but does not run. */

#include <synth/arch_win32.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>

#include "win64.h"

#ifdef __x86_64__

#define P(v) w64_ptr(v)
#define U(v) ((uint32_t)(uintptr_t)(v))

#define MAX_DRIVERS 8
#define MAX_DEVICES 32
#define MAX_LINKS 32

/* layouts of 64-bit Windows */
#define DRV_DEVICE 0x08
#define DRV_START 0x18
#define DRV_SIZE 0x20
#define DRV_EXTENSION 0x30
#define DRV_NAME 0x38
#define DRV_INIT 0x58
#define DRV_UNLOAD 0x68
#define DRV_MAJOR 0x70
#define DRV_BYTES 0x150
#define MAJOR_COUNT 28

#define DEV_DRIVER 0x08
#define DEV_NEXT 0x10
#define DEV_FLAGS 0x30
#define DEV_CHARACTERISTICS 0x34
#define DEV_EXTENSION 0x40
#define DEV_TYPE 0x48
#define DEV_STACK 0x4c
#define DEV_BYTES 0x150

#define IRP_MDL 0x08
#define IRP_SYSTEM_BUFFER 0x18
#define IRP_STATUS 0x30
#define IRP_INFORMATION 0x38
#define IRP_MODE 0x40
#define IRP_STACK_COUNT 0x42
#define IRP_LOCATION 0x43
#define IRP_USER_BUFFER 0x70
#define IRP_THREAD 0x98
#define IRP_STACK_PTR 0xb8
#define IRP_FILE 0xc0
#define IRP_BYTES 0xd0
#define STACK_BYTES 0x48

#define FILE_DEVICE 0x08
#define FILE_NAME 0x58
#define FILE_BYTES 0xd8

#define MDL_FLAGS 0x0a
#define MDL_SYSTEM_VA 0x18
#define MDL_START_VA 0x20
#define MDL_COUNT 0x28
#define MDL_OFFSET 0x2c
#define MDL_BYTES 0x30

enum {
    MJ_CREATE = 0,
    MJ_CLOSE = 2,
    MJ_READ = 3,
    MJ_WRITE = 4,
    MJ_DEVICE_CONTROL = 14,
    MJ_CLEANUP = 18,
};

#define ST_SUCCESS 0u
#define ST_PENDING 0x103u
#define ST_BUFFER_OVERFLOW 0x80000005u
#define ST_UNSUCCESSFUL 0xc0000001u
#define ST_NOT_IMPLEMENTED 0xc0000002u
#define ST_INVALID_PARAMETER 0xc000000du
#define ST_INVALID_DEVICE_REQUEST 0xc0000010u
#define ST_NO_MEMORY 0xc0000017u
#define ST_OBJECT_NAME_NOT_FOUND 0xc0000034u
#define ST_OBJECT_NAME_COLLISION 0xc0000035u
#define ST_INSUFFICIENT_RESOURCES 0xc000009au
#define ST_CANCELLED 0xc0000120u

#define IRP_MAGIC 0x50524953u /* "SIRP": before each IRP, with whether it was completed */

struct driver {
    char service[64];
    uint8_t *object;
    struct w32_image *image;
};

struct device {
    char name[96]; /* \Device\Name, empty when unnamed */
    uint8_t *object;
    int driver;
};

struct link {
    char name[96]; /* without \??\, \DosDevices\ or Global\ */
    char target[96];
};

/* the kernel's variables that drivers import as data */
struct kdata {
    uint8_t debugger_not_present, debugger_enabled, processors, pad;
    uint32_t safe_boot;
    uint64_t highest_user, system_start, user_probe;
    uint64_t object_types[8];
    uint8_t process[0x40]; /* what PsGetCurrentProcess returns: nothing a driver may look into */
};

struct ntk {
    struct driver drivers[MAX_DRIVERS];
    struct device devices[MAX_DEVICES];
    struct link links[MAX_LINKS];
    struct kdata data;
    bool dying; /* the process is going away: handles close without calling the driver */
};

static W32_STATE struct ntk *K;

static uint16_t rd16(const void *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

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

static struct ntk *state(void)
{
    if (!K && (K = w32_zalloc(sizeof(*K)))) {
        K->data.debugger_not_present = 1;
        K->data.processors = 1;
        K->data.highest_user = 0x7ffffffeffffull;
        K->data.system_start = 0xffff800000000000ull;
        K->data.user_probe = 0x7fffffff0000ull;
    }
    return K;
}

/* memory the driver sees as pool: 16-byte aligned, the heap block's address just below */
static void *pool_alloc(size_t size, bool zero)
{
    uint8_t *raw = zero ? w32_zalloc(size + 32) : w32_alloc(size + 32);
    if (!raw)
        return NULL;
    uint8_t *p = (uint8_t *)ALIGN_UP((uintptr_t)raw + 16, 16u);
    put32(p - 8, U(raw));
    put32(p - 4, 0x6c6f6f50u); /* "Pool" */
    return p;
}

static void pool_free(void *p)
{
    uint8_t *b = p;
    if (b && rd32(b - 4) == 0x6c6f6f50u) {
        put32(b - 4, 0);
        w32_free((void *)(uintptr_t)rd32(b - 8));
    }
}

/* a UNICODE_STRING (64-bit layout) as UTF-8 */
static void ustr_text(uint64_t us, char *out, size_t cap)
{
    out[0] = 0;
    if (!us)
        return;
    const uint8_t *s = P(us);
    uint16_t len = rd16(s);
    uint64_t buf = rd64(s + 8);
    if (buf && len)
        w32_wide_to_cp(P(buf), len / 2, out, cap, 65001);
    out[MIN(cap - 1, strlen(out))] = 0;
}

/* a UNICODE_STRING in the process's memory */
static uint8_t *ustr_new(const char *text)
{
    size_t n = strlen(text) + 1;
    uint8_t *s = w32_zalloc(16 + n * 2);
    if (!s)
        return NULL;
    WCHAR *w = (WCHAR *)(s + 16);
    size_t chars = w32_cp_to_wide(text, -1, w, n, 65001);
    uint16_t len = (uint16_t)((chars ? chars - 1 : 0) * 2);
    put16(s, len);
    put16(s + 2, (uint16_t)(len + 2));
    put64(s + 8, U(w));
    return s;
}

static const char *after_prefix(const char *name)
{
    static const char *const prefixes[] = {"\\\\.\\", "\\\\?\\", "\\??\\", "\\DosDevices\\", "\\GLOBAL??\\"};
    for (size_t i = 0; i < ARRAY_SIZE(prefixes); i++)
        if (!str_ncasecmp(name, prefixes[i], strlen(prefixes[i]))) {
            name += strlen(prefixes[i]);
            break;
        }
    if (!str_ncasecmp(name, "Global\\", 7))
        name += 7;
    else if (!str_ncasecmp(name, "GLOBALROOT\\", 11))
        name += 10;
    return name;
}

static int driver_of(uint64_t object)
{
    for (int i = 0; K && i < MAX_DRIVERS; i++)
        if (K->drivers[i].object && U(K->drivers[i].object) == object)
            return i;
    return -1;
}

static int device_of(uint64_t object)
{
    for (int i = 0; K && i < MAX_DEVICES; i++)
        if (K->devices[i].object && U(K->devices[i].object) == object)
            return i;
    return -1;
}

static int device_named(const char *name)
{
    for (int i = 0; K && i < MAX_DEVICES; i++)
        if (K->devices[i].object && K->devices[i].name[0] && !str_casecmp(K->devices[i].name, name))
            return i;
    return -1;
}

static uint32_t error_of(uint32_t status)
{
    switch (status) {
    case ST_SUCCESS:
        return 0;
    case ST_INVALID_DEVICE_REQUEST:
    case ST_NOT_IMPLEMENTED:
        return 1; /* ERROR_INVALID_FUNCTION */
    case ST_OBJECT_NAME_NOT_FOUND:
        return ERROR_FILE_NOT_FOUND;
    case ST_BUFFER_OVERFLOW:
        return 234; /* ERROR_MORE_DATA */
    case ST_CANCELLED:
        return 995;
    }
    void *fn = w32_builtin_lookup("ntdll.dll", "RtlNtStatusToDosError");
    return fn ? ((uint32_t(WINAPI *)(uint32_t))fn)(status) : 31;
}

/* ---- IRPs */

/* sends one IRP to a device and waits for it to be completed; the result's information in *info */
static uint32_t send_irp(int dev, uint8_t major, const uint64_t params[4], uint64_t system_buffer,
                         uint64_t user_buffer, uint64_t mdl, uint64_t file, uint64_t *info)
{
    struct device *d = &K->devices[dev];
    struct driver *drv = &K->drivers[d->driver];
    uint8_t *raw = w32_zalloc(16 + IRP_BYTES + STACK_BYTES);
    if (!raw)
        return ST_INSUFFICIENT_RESOURCES;
    uint8_t *irp = raw + 16, *stack = irp + IRP_BYTES;
    put32(raw, IRP_MAGIC);
    put16(irp, 6);
    put16(irp + 2, IRP_BYTES + STACK_BYTES);
    put64(irp + IRP_MDL, mdl);
    put64(irp + IRP_SYSTEM_BUFFER, system_buffer);
    irp[IRP_MODE] = 1; /* UserMode */
    irp[IRP_STACK_COUNT] = 1;
    irp[IRP_LOCATION] = 1;
    put64(irp + IRP_USER_BUFFER, user_buffer);
    put64(irp + IRP_STACK_PTR, U(stack));
    put64(irp + IRP_FILE, file);
    stack[0] = major;
    for (int i = 0; i < 4; i++)
        put64(stack + 8 + i * 8, params[i]);
    put64(stack + 0x28, U(d->object));
    put64(stack + 0x30, file);
    uint64_t fn = rd64(drv->object + DRV_MAJOR + major * 8);
    uint64_t args[2] = {U(d->object), U(irp)};
    uint32_t status = fn ? (uint32_t)w64_call(fn, 2, args) : ST_INVALID_DEVICE_REQUEST;
    /* a request the driver left pending is waited for, as for a synchronous handle */
    for (int waited = 0; status == ST_PENDING && !rd32(raw + 4) && waited < 30000; waited += 5)
        w32_sleep(5);
    if (rd32(raw + 4))
        status = rd32(irp + IRP_STATUS);
    else if (status == ST_PENDING) {
        klog("ntoskrnl: %s left a request pending, cancelled", drv->service);
        status = ST_CANCELLED;
    }
    *info = rd64(irp + IRP_INFORMATION);
    put32(raw, 0);
    w32_free(raw);
    return status;
}

/* ---- handles to devices: the device's slot + 1 in value, the FILE_OBJECT in max */

static HANDLE local_open(const char *name, DWORD access, bool *matched)
{
    *matched = false;
    if (!K || !name)
        return INVALID_HANDLE_VALUE;
    const char *rest = after_prefix(name);
    char target[96];
    int dev = -1;
    size_t used = 0;
    if (!str_ncasecmp(rest, "\\Device\\", 8)) {
        for (int i = 0; i < MAX_DEVICES; i++) {
            size_t n = strlen(K->devices[i].name);
            if (K->devices[i].object && n && !str_ncasecmp(rest, K->devices[i].name, n) &&
                (!rest[n] || rest[n] == '\\')) {
                dev = i;
                used = n;
            }
        }
    } else if (rest != name) {
        for (int i = 0; i < MAX_LINKS; i++) {
            size_t n = strlen(K->links[i].name);
            if (n && !str_ncasecmp(rest, K->links[i].name, n) && (!rest[n] || rest[n] == '\\')) {
                str_copy(target, K->links[i].target, sizeof(target));
                dev = device_named(target);
                used = n;
                break;
            }
        }
    }
    if (dev < 0)
        return INVALID_HANDLE_VALUE;
    *matched = true;
    uint8_t *file = w32_zalloc(FILE_BYTES + 32);
    uint8_t *security = w32_zalloc(0x20);
    if (!file || !security) {
        w32_free(file);
        w32_free(security);
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    put16(file, 5);
    put16(file + 2, FILE_BYTES);
    put64(file + FILE_DEVICE, U(K->devices[dev].object));
    file[0x4a] = (access & 0x80000001u) != 0;
    file[0x4b] = (access & 0x40000002u) != 0;
    if (rest[used]) { /* the rest of the name, for the driver */
        uint8_t *us = ustr_new(rest + used);
        if (us) {
            memcpy(file + FILE_NAME, us, 8);
            put64(file + FILE_NAME + 8, rd64(us + 8));
        }
    }
    put32(security + 0x10, access);
    uint64_t params[4] = {U(security), 1u << 24 /* FILE_OPEN */, 0, 0}, info;
    uint32_t status = send_irp(dev, MJ_CREATE, params, 0, 0, 0, U(file), &info);
    w32_free(security);
    if (status) {
        w32_free(file);
        w32_set_error(error_of(status));
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = w32_handle_new(WH_DEVICE);
    struct w32_object *o = w32_handle_get(h);
    if (!o) {
        w32_free(file);
        return INVALID_HANDLE_VALUE;
    }
    o->value = (uint32_t)dev + 1;
    o->max = U(file);
    o->access = access;
    o->path = kstrdup(name);
    w32_set_error(0);
    return h;
}

static int device_of_handle(HANDLE h, uint64_t *file)
{
    struct w32_object *o = w32_handle_get(h);
    if (!K || !o || o->type != WH_DEVICE || o->owner || !o->value || o->value > MAX_DEVICES ||
        !K->devices[o->value - 1].object)
        return -1;
    *file = o->max;
    return (int)o->value - 1;
}

static void local_close(struct w32_object *o)
{
    if (!K || o->type != WH_DEVICE || !o->value || o->value > MAX_DEVICES)
        return;
    int dev = (int)o->value - 1;
    uint64_t params[4] = {0, 0, 0, 0}, info;
    if (K->devices[dev].object && !K->dying) {
        send_irp(dev, MJ_CLEANUP, params, 0, 0, 0, o->max, &info);
        send_irp(dev, MJ_CLOSE, params, 0, 0, 0, o->max, &info);
    }
    w32_free((void *)(uintptr_t)o->max);
    o->max = 0;
    o->value = 0;
}

void w32_drivers_cleanup(void)
{
    if (K)
        K->dying = true;
}

/* DeviceIoControl as the native call has it: the status, and the bytes returned in *info */
static uint32_t local_ioctl(HANDLE h, uint32_t code, void *in, uint32_t in_len, void *out, uint32_t out_len,
                            uint64_t *info, bool *matched)
{
    uint64_t file;
    int dev = device_of_handle(h, &file);
    *info = 0;
    *matched = dev >= 0;
    if (dev < 0)
        return ST_INVALID_DEVICE_REQUEST;
    uint64_t params[4] = {out_len, in_len, code, U(in)};
    uint32_t method = code & 3, status;
    if (method == 0) { /* METHOD_BUFFERED: one copy for both directions */
        uint32_t size = MAX(in_len, out_len);
        uint8_t *buf = size ? pool_alloc(size, true) : NULL;
        if (size && !buf)
            return ST_INSUFFICIENT_RESOURCES;
        if (in && in_len)
            memcpy(buf, in, in_len);
        params[3] = 0;
        status = send_irp(dev, MJ_DEVICE_CONTROL, params, U(buf), U(out), 0, file, info);
        if (*info > out_len)
            *info = out_len;
        if (out && buf && (status == ST_SUCCESS || status == ST_BUFFER_OVERFLOW))
            memcpy(out, buf, (size_t)*info);
        pool_free(buf);
    } else if (method == 3) { /* METHOD_NEITHER: the caller's own buffers */
        status = send_irp(dev, MJ_DEVICE_CONTROL, params, 0, U(out), 0, file, info);
    } else { /* in and out direct: the input copied, the output described by an MDL */
        uint8_t *buf = in_len ? pool_alloc(in_len, false) : NULL, *mdl = out && out_len ? w32_zalloc(MDL_BYTES) : NULL;
        if (in && in_len && buf)
            memcpy(buf, in, in_len);
        if (mdl) {
            put16(mdl + 8, MDL_BYTES);
            put16(mdl + MDL_FLAGS, 0x0005); /* mapped to system address, nonpaged */
            put64(mdl + MDL_SYSTEM_VA, U(out));
            put64(mdl + MDL_START_VA, U(out) & ~0xfffu);
            put32(mdl + MDL_COUNT, out_len);
            put32(mdl + MDL_OFFSET, U(out) & 0xfffu);
        }
        params[3] = 0;
        status = send_irp(dev, MJ_DEVICE_CONTROL, params, U(buf), U(out), U(mdl), file, info);
        pool_free(buf);
        w32_free(mdl);
    }
    return status;
}

BOOL w32_device_ioctl(HANDLE h, DWORD code, void *in, DWORD in_len, void *out, DWORD out_len, DWORD *returned)
{
    uint64_t info;
    bool matched;
    uint32_t status = w32_device_ioctl_nt(h, code, in, in_len, out, out_len, &info, &matched);
    if (returned)
        *returned = (DWORD)info;
    if (!matched) {
        w32_set_error(1); /* ERROR_INVALID_FUNCTION: no driver behind the handle */
        return FALSE;
    }
    w32_set_error(error_of(status));
    return status == ST_SUCCESS || (status < 0x80000000u && status != ST_PENDING);
}

/* ---- loading and unloading */

/* an ImagePath as Windows has it (\SystemRoot\..., System32\..., \??\C:\...) as a Windows path */
static void image_path(const char *service, const char *raw, char *out, size_t cap)
{
    if (!raw || !raw[0])
        ksnprintf(out, cap, "C:\\Windows\\System32\\drivers\\%s.sys", service);
    else if (!str_ncasecmp(raw, "\\SystemRoot\\", 12))
        ksnprintf(out, cap, "C:\\Windows\\%s", raw + 12);
    else if (!str_ncasecmp(raw, "%SystemRoot%\\", 13) || !str_ncasecmp(raw, "%windir%\\", 9))
        ksnprintf(out, cap, "C:\\Windows\\%s", strchr(raw + 1, '%') + 2);
    else if (!str_ncasecmp(raw, "\\??\\", 4))
        str_copy(out, raw + 4, cap);
    else if (!str_ncasecmp(raw, "System32\\", 9) || !str_ncasecmp(raw, "SysWOW64\\", 9))
        ksnprintf(out, cap, "C:\\Windows\\%s", raw);
    else
        str_copy(out, raw, cap);
}

static void forget_devices(int drv)
{
    for (int i = 0; i < MAX_DEVICES; i++)
        if (K->devices[i].object && K->devices[i].driver == drv) {
            for (int l = 0; l < MAX_LINKS; l++)
                if (K->links[l].name[0] && !str_casecmp(K->links[l].target, K->devices[i].name))
                    K->links[l].name[0] = 0;
            w32_free((void *)(uintptr_t)rd32(K->devices[i].object - 8));
            memset(&K->devices[i], 0, sizeof(K->devices[i]));
        }
}

/* in the driver host: 0 or the error */
static uint32_t local_load(const char *service, const char *raw_path)
{
    if (!w32->win64 || !state()) {
        return 50; /* ERROR_NOT_SUPPORTED: drivers run in 64-bit programs only */
    }
    int slot = -1;
    for (int i = 0; i < MAX_DRIVERS; i++) {
        if (K->drivers[i].object && !str_casecmp(K->drivers[i].service, service)) {
            return 1056; /* ERROR_SERVICE_ALREADY_RUNNING */
        }
        if (!K->drivers[i].object && slot < 0)
            slot = i;
    }
    char path[300];
    image_path(service, raw_path, path, sizeof(path));
    int err = 0;
    struct w32_image *img = w32_load(path, NULL, &err);
    if (!img || !img->pe64 || img->builtin || !img->entry) {
        klog("ntoskrnl: %s: cannot load %s (%d)", service, path, err);
        return img ? 193 : (err ? (uint32_t)err : ERROR_FILE_NOT_FOUND);
    }
    img->initialized = true; /* its entry point is DriverEntry, never a DllMain */
    if (slot < 0) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    uint8_t *obj = w32_zalloc(DRV_BYTES + 0x40);
    char reg[160];
    ksnprintf(reg, sizeof(reg), "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\%s", service);
    char drvname[96];
    ksnprintf(drvname, sizeof(drvname), "\\Driver\\%s", service);
    uint8_t *reg_us = ustr_new(reg), *name_us = ustr_new(drvname);
    if (!obj || !reg_us || !name_us) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    uint8_t *ext = obj + DRV_BYTES;
    put16(obj, 4);
    put16(obj + 2, DRV_BYTES);
    put64(obj + DRV_START, img->base);
    put32(obj + DRV_SIZE, img->size);
    put64(obj + DRV_EXTENSION, U(ext));
    memcpy(obj + DRV_NAME, name_us, 16);
    put64(obj + DRV_INIT, img->entry);
    uint64_t invalid = U(w64_stub("ntoskrnl.exe", "IopInvalidDeviceRequest", 0));
    for (int i = 0; i < MAJOR_COUNT; i++)
        put64(obj + DRV_MAJOR + i * 8, invalid);
    put64(ext, U(obj));
    uint8_t *key_us = ustr_new(service);
    if (key_us)
        memcpy(ext + 0x18, key_us, 16);
    struct driver *d = &K->drivers[slot];
    str_copy(d->service, service, sizeof(d->service));
    d->object = obj;
    d->image = img;
    uint64_t args[2] = {U(obj), U(reg_us)};
    uint32_t status = (uint32_t)w64_call(img->entry, 2, args);
    if (status >= 0x80000000u) {
        klog("ntoskrnl: %s: DriverEntry failed (0x%08x)", service, status);
        forget_devices(slot);
        memset(d, 0, sizeof(*d));
        return error_of(status);
    }
    klog("ntoskrnl: loaded %s from %s", service, path);
    return 0;
}

static uint32_t local_unload(const char *service)
{
    for (int i = 0; K && i < MAX_DRIVERS; i++) {
        struct driver *d = &K->drivers[i];
        if (!d->object || str_casecmp(d->service, service))
            continue;
        uint64_t unload = rd64(d->object + DRV_UNLOAD);
        if (!unload) {
            return 1052; /* ERROR_INVALID_SERVICE_CONTROL: a driver without DriverUnload stays */
        }
        uint64_t args[1] = {U(d->object)};
        w64_call(unload, 1, args);
        forget_devices(i);
        memset(d, 0, sizeof(*d));
        klog("ntoskrnl: unloaded %s", service);
        return 0;
    }
    return 1062; /* ERROR_SERVICE_NOT_ACTIVE */
}

/* ---- the driver host: one 64-bit process (drvhost.exe) holds every loaded driver; programs reach the drivers'
   devices through requests the host serves, so 32-bit programs and other processes than the one that started a
   driver can use it */

#define HOST_EXE "C:\\Windows\\System32\\drvhost.exe"
#define HOST_NAMES 64

enum { REQ_LOAD = 1, REQ_UNLOAD, REQ_OPEN, REQ_IOCTL, REQ_CLOSE };

struct request {
    int kind;
    volatile int done;
    char name[160];
    char path[260];
    uint32_t access, code, in_len, out_len, handle;
    uint8_t *in, *out; /* kernel memory: both processes reach it */
    uint32_t status, error;
    uint64_t info;
    bool matched;
    struct request *next;
};

/* shared by all processes, like the services' running state */
static struct {
    uint32_t pid;
    bool ready;
    int drivers;
    struct request *head;
    char names[HOST_NAMES][96]; /* the hosted devices (\Device\X) and symbolic links (X) */
} host;

static bool host_alive(void)
{
    return host.pid && host.ready && w32_process_by_pid(host.pid);
}

static bool in_host(void)
{
    return host.pid && host.pid == w32_current_pid();
}

static void publish_names(void)
{
    int n = 0;
    for (int i = 0; K && i < MAX_DEVICES && n < HOST_NAMES; i++)
        if (K->devices[i].object && K->devices[i].name[0])
            str_copy(host.names[n++], K->devices[i].name, sizeof(host.names[0]));
    for (int i = 0; K && i < MAX_LINKS && n < HOST_NAMES; i++)
        if (K->links[i].name[0])
            str_copy(host.names[n++], K->links[i].name, sizeof(host.names[0]));
    for (; n < HOST_NAMES; n++)
        host.names[n][0] = 0;
    host.drivers = 0;
    for (int i = 0; K && i < MAX_DRIVERS; i++)
        host.drivers += K->drivers[i].object != NULL;
}

/* whether the name is one of the hosted devices, as local_open would match it */
static bool hosted_name(const char *name)
{
    const char *rest = after_prefix(name);
    bool device = !str_ncasecmp(rest, "\\Device\\", 8);
    if (!device && rest == name)
        return false;
    for (int i = 0; i < HOST_NAMES; i++) {
        size_t n = strlen(host.names[i]);
        bool is_device = !str_ncasecmp(host.names[i], "\\Device\\", 8);
        if (n && is_device == device && !str_ncasecmp(rest, host.names[i], n) && (!rest[n] || rest[n] == '\\'))
            return true;
    }
    return false;
}

static void finish_request(struct request *r)
{
    r->done = 1;
}

/* the host's side of one request, in the host process */
static void serve(struct request *r)
{
    switch (r->kind) {
    case REQ_LOAD:
        r->error = local_load(r->name, r->path[0] ? r->path : NULL);
        break;
    case REQ_UNLOAD:
        r->error = local_unload(r->name);
        break;
    case REQ_OPEN: {
        HANDLE h = local_open(r->name, r->access, &r->matched);
        r->error = h == INVALID_HANDLE_VALUE ? w32_error() : 0;
        r->handle = h == INVALID_HANDLE_VALUE ? 0 : (uint32_t)(uintptr_t)h;
        break;
    }
    case REQ_IOCTL: {
        uint8_t *in = r->in_len ? w32_alloc(r->in_len) : NULL, *out = r->out_len ? w32_zalloc(r->out_len) : NULL;
        if ((r->in_len && !in) || (r->out_len && !out)) {
            r->status = ST_INSUFFICIENT_RESOURCES;
        } else {
            if (in)
                memcpy(in, r->in, r->in_len);
            r->status = local_ioctl((HANDLE)(uintptr_t)r->handle, r->code, in, r->in_len, out, r->out_len, &r->info,
                                    &r->matched);
            if (out && r->info)
                memcpy(r->out, out, (size_t)MIN(r->info, (uint64_t)r->out_len));
        }
        w32_free(in);
        w32_free(out);
        break;
    }
    case REQ_CLOSE:
        w32_handle_close((HANDLE)(uintptr_t)r->handle);
        break;
    }
    publish_names();
}

/* drvhost.exe's whole life: SynthDriverHost() serves requests until no driver is left */
static uint64_t h_driver_host(uint64_t *a, const uint64_t *f, void *t)
{
    if (host_alive() || !w32->win64 || !state())
        return 0;
    host.pid = w32_current_pid();
    host.ready = true;
    klog("ntoskrnl: driver host is pid %u", host.pid);
    for (int idle = 0; host.drivers || idle < 3000;) {
        struct request *r = host.head;
        if (!r) { /* a quick answer while requests come, then a slower look */
            uint32_t nap = idle < 200 ? 1 : 10;
            w32_sleep(nap);
            idle += (int)nap;
            continue;
        }
        host.head = r->next;
        idle = 0;
        serve(r);
        finish_request(r);
    }
    host.ready = false;
    host.pid = 0;
    for (struct request *r = host.head; r; r = host.head) { /* posted while the host was leaving */
        host.head = r->next;
        r->error = 1062;
        r->status = ST_UNSUCCESSFUL;
        finish_request(r);
    }
    klog("ntoskrnl: driver host ends, no driver is loaded");
    return 0;
}

static bool start_host(void)
{
    if (host_alive())
        return true;
    uint32_t info[4] = {0};
    if (!w32_create_process(HOST_EXE, NULL, info)) {
        klog("ntoskrnl: cannot start %s", HOST_EXE);
        return false;
    }
    w32_handle_close((HANDLE)(uintptr_t)info[0]);
    w32_handle_close((HANDLE)(uintptr_t)info[1]);
    for (int waited = 0; waited < 10000 && !host_alive(); waited += 5)
        w32_sleep(5);
    return host_alive();
}

/* posts a request and waits for the host to serve it; false when there is no host */
static bool ask_host(struct request *r)
{
    if (!host_alive())
        return false;
    r->next = NULL;
    r->done = 0;
    struct request **at = &host.head;
    while (*at)
        at = &(*at)->next;
    *at = r;
    while (!r->done) {
        w32_sleep(1);
        if (!r->done && !host_alive()) {
            for (at = &host.head; *at; at = &(*at)->next) /* the host is gone without serving it */
                if (*at == r) {
                    *at = r->next;
                    break;
                }
            return false;
        }
    }
    return true;
}

uint32_t w32_driver_host_pid(void)
{
    return host_alive() ? host.pid : 0;
}

bool w32_driver_load(const char *service, const char *raw_path)
{
    if (in_host()) {
        uint32_t err = local_load(service, raw_path);
        publish_names();
        w32_set_error(err);
        return !err;
    }
    if (!start_host()) {
        w32_set_error(1053); /* ERROR_SERVICE_REQUEST_TIMEOUT: no driver host */
        return false;
    }
    struct request *r = kzalloc(sizeof(*r));
    if (!r) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    r->kind = REQ_LOAD;
    str_copy(r->name, service, sizeof(r->name));
    str_copy(r->path, raw_path ? raw_path : "", sizeof(r->path));
    uint32_t err = ask_host(r) ? r->error : 1053; /* ERROR_SERVICE_REQUEST_TIMEOUT */
    kfree(r);
    w32_set_error(err);
    return !err;
}

bool w32_driver_unload(const char *service)
{
    struct request *r = kzalloc(sizeof(*r));
    if (!r) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    r->kind = REQ_UNLOAD;
    str_copy(r->name, service, sizeof(r->name));
    uint32_t err;
    if (in_host()) {
        err = local_unload(service);
        publish_names();
    } else {
        err = ask_host(r) ? r->error : 1062; /* ERROR_SERVICE_NOT_ACTIVE: the host is gone */
    }
    kfree(r);
    w32_set_error(err);
    return !err;
}

/* a handle of another process to a hosted device: the host's handle in value, the host's pid in owner */
HANDLE w32_device_open(const char *name, DWORD access, bool *matched)
{
    *matched = false;
    if (!name || !host_alive())
        return INVALID_HANDLE_VALUE;
    if (in_host())
        return local_open(name, access, matched);
    if (!hosted_name(name))
        return INVALID_HANDLE_VALUE;
    struct request *r = kzalloc(sizeof(*r));
    if (!r)
        return INVALID_HANDLE_VALUE;
    r->kind = REQ_OPEN;
    str_copy(r->name, name, sizeof(r->name));
    r->access = access;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (ask_host(r) && r->matched) {
        *matched = true;
        if (r->handle && (h = w32_handle_new(WH_DEVICE)) != INVALID_HANDLE_VALUE) {
            struct w32_object *o = w32_handle_get(h);
            o->value = r->handle;
            o->owner = host.pid;
            o->access = access;
            o->path = kstrdup(name);
        } else if (!r->handle) {
            w32_set_error(r->error);
        }
    }
    kfree(r);
    if (h != INVALID_HANDLE_VALUE)
        w32_set_error(0);
    return h;
}

void w32_device_close(struct w32_object *o)
{
    if (o->type != WH_DEVICE)
        return;
    if (!o->owner) {
        local_close(o);
        return;
    }
    struct request *r = kzalloc(sizeof(*r));
    if (r && o->owner == host.pid) {
        r->kind = REQ_CLOSE;
        r->handle = o->value;
        ask_host(r);
    }
    kfree(r);
    o->value = 0;
    o->owner = 0;
}

uint32_t w32_device_ioctl_nt(HANDLE h, uint32_t code, void *in, uint32_t in_len, void *out, uint32_t out_len,
                             uint64_t *info, bool *matched)
{
    struct w32_object *o = w32_handle_get(h);
    *info = 0;
    *matched = false;
    if (!o || o->type != WH_DEVICE)
        return ST_INVALID_DEVICE_REQUEST;
    if (!o->owner)
        return local_ioctl(h, code, in, in_len, out, out_len, info, matched);
    *matched = true;
    if (o->owner != host.pid || !host_alive())
        return ST_INVALID_DEVICE_REQUEST; /* the host, and the driver, have gone */
    struct request *r = kzalloc(sizeof(*r));
    uint8_t *kin = in_len ? kmalloc(in_len) : NULL, *kout = out_len ? kzalloc(out_len) : NULL;
    uint32_t status = ST_INSUFFICIENT_RESOURCES;
    if (r && (!in_len || kin) && (!out_len || kout)) {
        if (kin)
            memcpy(kin, in, in_len);
        r->kind = REQ_IOCTL;
        r->handle = o->value;
        r->code = code;
        r->in = kin;
        r->in_len = in && in_len ? in_len : 0;
        r->out = kout;
        r->out_len = out && out_len ? out_len : 0;
        if (ask_host(r)) {
            status = r->status;
            *info = r->info;
            if (out && *info)
                memcpy(out, kout, (size_t)MIN(*info, (uint64_t)out_len));
        } else {
            status = ST_INVALID_DEVICE_REQUEST;
        }
    }
    kfree(kin);
    kfree(kout);
    kfree(r);
    return status;
}

/* ---- ntoskrnl.exe */

static uint64_t h_invalid_request(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *irp = P(a[1]);
    put32(irp + IRP_STATUS, ST_INVALID_DEVICE_REQUEST);
    put64(irp + IRP_INFORMATION, 0);
    if (rd32(irp - 16) == IRP_MAGIC)
        put32(irp - 12, 1);
    return ST_INVALID_DEVICE_REQUEST;
}

/* IoCreateDevice(driver, extension size, name, type, characteristics, exclusive, &device) */
static uint64_t h_create_device(uint64_t *a, const uint64_t *f, void *t)
{
    int drv = driver_of(a[0]);
    if (drv < 0 || !a[6])
        return ST_INVALID_PARAMETER;
    char name[96];
    ustr_text(a[2], name, sizeof(name));
    if (name[0] && device_named(name) >= 0)
        return ST_OBJECT_NAME_COLLISION;
    int slot = -1;
    for (int i = 0; i < MAX_DEVICES && slot < 0; i++)
        if (!K->devices[i].object)
            slot = i;
    uint32_t ext = (uint32_t)a[1];
    uint8_t *raw = slot >= 0 ? w32_zalloc(DEV_BYTES + ext + 32) : NULL;
    if (!raw)
        return ST_INSUFFICIENT_RESOURCES;
    uint8_t *dev = (uint8_t *)ALIGN_UP((uintptr_t)raw + 8, 16u);
    put32(dev - 8, U(raw));
    uint8_t *drvobj = K->drivers[drv].object;
    put16(dev, 3);
    put16(dev + 2, DEV_BYTES);
    put32(dev + 4, 1);
    put64(dev + DEV_DRIVER, a[0]);
    put64(dev + DEV_NEXT, rd64(drvobj + DRV_DEVICE));
    put64(drvobj + DRV_DEVICE, U(dev));
    put32(dev + DEV_FLAGS, 0x80 | (a[5] ? 0x08 : 0)); /* DO_DEVICE_INITIALIZING, DO_EXCLUSIVE */
    put32(dev + DEV_CHARACTERISTICS, (uint32_t)a[4]);
    put64(dev + DEV_EXTENSION, ext ? U(dev + DEV_BYTES) : 0);
    put32(dev + DEV_TYPE, (uint32_t)a[3]);
    dev[DEV_STACK] = 1;
    struct device *d = &K->devices[slot];
    str_copy(d->name, name, sizeof(d->name));
    d->object = dev;
    d->driver = drv;
    put64(P(a[6]), U(dev));
    return ST_SUCCESS;
}

static uint64_t h_delete_device(uint64_t *a, const uint64_t *f, void *t)
{
    int i = device_of(a[0]);
    if (i < 0)
        return 0;
    uint8_t *dev = K->devices[i].object, *drvobj = K->drivers[K->devices[i].driver].object;
    /* off the driver's list of devices */
    uint8_t *at = drvobj + DRV_DEVICE;
    for (int guard = 0; rd64(at) && guard < MAX_DEVICES; guard++) {
        if (rd64(at) == U(dev)) {
            put64(at, rd64(dev + DEV_NEXT));
            break;
        }
        at = (uint8_t *)P(rd64(at)) + DEV_NEXT;
    }
    w32_free((void *)(uintptr_t)rd32(dev - 8));
    memset(&K->devices[i], 0, sizeof(K->devices[i]));
    return 0;
}

static uint64_t h_create_link(uint64_t *a, const uint64_t *f, void *t)
{
    char name[96], target[96];
    ustr_text(a[0], name, sizeof(name));
    ustr_text(a[1], target, sizeof(target));
    const char *short_name = after_prefix(name);
    if (!short_name[0] || !state())
        return ST_INVALID_PARAMETER;
    int slot = -1;
    for (int i = 0; i < MAX_LINKS; i++) {
        if (K->links[i].name[0] && !str_casecmp(K->links[i].name, short_name))
            return ST_OBJECT_NAME_COLLISION;
        if (!K->links[i].name[0] && slot < 0)
            slot = i;
    }
    if (slot < 0)
        return ST_INSUFFICIENT_RESOURCES;
    str_copy(K->links[slot].name, short_name, sizeof(K->links[slot].name));
    str_copy(K->links[slot].target, target, sizeof(K->links[slot].target));
    return ST_SUCCESS;
}

static uint64_t h_delete_link(uint64_t *a, const uint64_t *f, void *t)
{
    char name[96];
    ustr_text(a[0], name, sizeof(name));
    const char *short_name = after_prefix(name);
    for (int i = 0; K && i < MAX_LINKS; i++)
        if (K->links[i].name[0] && !str_casecmp(K->links[i].name, short_name)) {
            K->links[i].name[0] = 0;
            return ST_SUCCESS;
        }
    return ST_OBJECT_NAME_NOT_FOUND;
}

static uint64_t h_complete_request(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *irp = P(a[0]);
    if (irp && rd32(irp - 16) == IRP_MAGIC)
        put32(irp - 12, 1);
    return 0;
}

/* ExAllocatePool(type, size), ExAllocatePoolWithTag(type, size, tag), ExAllocatePool2(flags, size, tag):
   Pool2 zeroes unless POOL_FLAG_UNINITIALIZED */
static uint64_t h_pool(uint64_t *a, const uint64_t *f, void *t)
{
    return U(pool_alloc((size_t)a[1], false));
}

static uint64_t h_pool2(uint64_t *a, const uint64_t *f, void *t)
{
    return U(pool_alloc((size_t)a[1], !(a[0] & 2)));
}

static uint64_t h_free_pool(uint64_t *a, const uint64_t *f, void *t)
{
    pool_free(P(a[0]));
    return 0;
}

static uint64_t h_zero(uint64_t *a, const uint64_t *f, void *t)
{
    return 0;
}

static uint64_t h_true(uint64_t *a, const uint64_t *f, void *t)
{
    return 1;
}

static uint64_t h_user_mode(uint64_t *a, const uint64_t *f, void *t)
{
    return 1;
}

static uint64_t h_not_implemented(uint64_t *a, const uint64_t *f, void *t)
{
    return ST_NOT_IMPLEMENTED;
}

static uint64_t h_c_specific_handler(uint64_t *a, const uint64_t *f, void *t)
{
    return 1; /* ExceptionContinueSearch */
}

static uint64_t h_process_id(uint64_t *a, const uint64_t *f, void *t)
{
    return w32_current_pid();
}

static uint64_t h_thread_id(uint64_t *a, const uint64_t *f, void *t)
{
    return CALL("kernel32.dll", "GetCurrentThreadId");
}

static uint64_t h_current_process(uint64_t *a, const uint64_t *f, void *t)
{
    return state() ? U(K->data.process) : 0;
}

/* KEVENT: the header's type at 0, signal state at 4 */
static uint64_t h_init_event(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *e = P(a[0]);
    memset(e, 0, 0x18);
    e[0] = (uint8_t)a[1];
    e[2] = 6;
    put32(e + 4, a[2] ? 1 : 0);
    put64(e + 8, U(e + 8));
    put64(e + 16, U(e + 8));
    return 0;
}

static uint64_t h_set_event(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *e = P(a[0]);
    uint32_t was = rd32(e + 4);
    put32(e + 4, 1);
    return was;
}

static uint64_t h_reset_event(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *e = P(a[0]);
    uint32_t was = rd32(e + 4);
    put32(e + 4, 0);
    return was;
}

/* KeWaitForSingleObject(object, reason, mode, alertable, timeout): events (and objects whose header reads like
   one) are polled; a relative timeout is negative in 100 ns units */
static uint64_t h_wait(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *e = P(a[0]);
    int64_t timeout = a[4] ? (int64_t)rd64(P(a[4])) : INT64_MIN;
    uint64_t limit = timeout == INT64_MIN ? UINT64_MAX : timeout < 0 ? (uint64_t)(-timeout) / 10000 : 0;
    for (uint64_t waited = 0;; waited += 5) {
        if (rd32(e + 4)) {
            if (e[0] == 1) /* a synchronization event resets itself */
                put32(e + 4, 0);
            return ST_SUCCESS;
        }
        if (waited >= limit)
            return 0x102; /* STATUS_TIMEOUT */
        w32_sleep(5);
    }
}

static uint64_t h_delay(uint64_t *a, const uint64_t *f, void *t)
{
    int64_t interval = a[2] ? (int64_t)rd64(P(a[2])) : 0;
    w32_sleep(interval < 0 ? (uint32_t)MIN((uint64_t)(-interval) / 10000, 0xffffffffull) : 0);
    return ST_SUCCESS;
}

/* a short busy wait; anything of a millisecond or more sleeps */
static uint64_t h_stall(uint64_t *a, const uint64_t *f, void *t)
{
    if (a[0] >= 1000) {
        w32_sleep((uint32_t)MIN(a[0] / 1000, 1000ull));
        return 0;
    }
    for (uint64_t i = 0; i < a[0] * 100; i++)
        __asm__ volatile("pause");
    return 0;
}

static uint64_t h_performance_counter(uint64_t *a, const uint64_t *f, void *t)
{
    if (a[0])
        put64(P(a[0]), 10000000);
    return hal_ticks_ms() * 10000;
}

static uint64_t h_time_increment(uint64_t *a, const uint64_t *f, void *t)
{
    return 156250;
}

static uint64_t h_processor_count(uint64_t *a, const uint64_t *f, void *t)
{
    return 1;
}

static uint64_t h_spin_acquire(uint64_t *a, const uint64_t *f, void *t)
{
    return 0; /* the previous IRQL: PASSIVE_LEVEL */
}

/* MmGetSystemRoutineAddress(name): what a driver imports by name at run time */
static uint64_t h_routine_address(uint64_t *a, const uint64_t *f, void *t)
{
    char name[64];
    ustr_text(a[0], name, sizeof(name));
    if (!name[0])
        return 0;
    return U(w64_lookup("ntoskrnl.exe", name, 0, false));
}

static uint64_t h_address_valid(uint64_t *a, const uint64_t *f, void *t)
{
    return a[0] >= 0x10000 && !(a[0] >> 32);
}

/* an MDL for (address, length, ...) */
static uint64_t h_allocate_mdl(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *mdl = w32_zalloc(MDL_BYTES);
    if (!mdl)
        return 0;
    put16(mdl + 8, MDL_BYTES);
    put64(mdl + MDL_START_VA, a[0] & ~0xfffull);
    put32(mdl + MDL_COUNT, (uint32_t)a[1]);
    put32(mdl + MDL_OFFSET, (uint32_t)(a[0] & 0xfff));
    return U(mdl);
}

static uint64_t h_free_mdl(uint64_t *a, const uint64_t *f, void *t)
{
    w32_free(P(a[0]));
    return 0;
}

/* the pages are already where the driver can reach them: locking only marks the MDL mapped */
static uint64_t h_lock_pages(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *mdl = P(a[0]);
    put16(mdl + MDL_FLAGS, (uint16_t)(rd16(mdl + MDL_FLAGS) | 0x0003));
    put64(mdl + MDL_SYSTEM_VA, rd64(mdl + MDL_START_VA) + rd32(mdl + MDL_OFFSET));
    return 0;
}

static uint64_t h_map_locked(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *mdl = P(a[0]);
    uint64_t va = rd64(mdl + MDL_START_VA) + rd32(mdl + MDL_OFFSET);
    put64(mdl + MDL_SYSTEM_VA, va);
    put16(mdl + MDL_FLAGS, (uint16_t)(rd16(mdl + MDL_FLAGS) | 0x0001));
    return va;
}

static uint64_t h_map_io(uint64_t *a, const uint64_t *f, void *t)
{
    klog("ntoskrnl: a driver asked for physical memory at 0x%llx (%llu bytes): not given",
         (unsigned long long)a[0], (unsigned long long)a[1]);
    return 0;
}

static uint64_t h_bugcheck(uint64_t *a, const uint64_t *f, void *t)
{
    klog("ntoskrnl: a driver called KeBugCheck 0x%08x (0x%llx 0x%llx)", (uint32_t)a[0], (unsigned long long)a[1],
         (unsigned long long)a[2]);
    CALL("kernel32.dll", "ExitProcess", 0xdead);
    return 0;
}

/* IoAllocateWorkItem(device) / IoQueueWorkItem(item, routine, queue, context): the routine runs at once */
static uint64_t h_work_item(uint64_t *a, const uint64_t *f, void *t)
{
    uint64_t *item = w32_zalloc(16);
    if (item)
        item[0] = a[0];
    return U(item);
}

static uint64_t h_queue_work(uint64_t *a, const uint64_t *f, void *t)
{
    const uint64_t *item = P(a[0]);
    uint64_t args[2] = {item ? item[0] : 0, a[3]};
    if (a[1])
        w64_call(a[1], 2, args);
    return 0;
}

static uint64_t h_free_work(uint64_t *a, const uint64_t *f, void *t)
{
    w32_free(P(a[0]));
    return 0;
}

/* DbgPrint's format with the arguments as 64-bit slots: %s %S %ls %ws %wZ %c %d %i %u %x %X %p, with flags,
   width and the h, l, ll, I64, I32 and z sizes */
static void dbg_format(char *out, size_t cap, const char *fmt, const uint64_t *args)
{
    size_t n = 0;
    int arg = 0;
    while (*fmt && n + 1 < cap) {
        if (*fmt != '%') {
            out[n++] = *fmt++;
            continue;
        }
        const char *start = fmt++;
        while (*fmt && strchr("-+ #0123456789.*", *fmt))
            fmt++;
        bool wide = false, big = false;
        for (;;) {
            if (*fmt == 'h' || *fmt == 'z' || *fmt == 'l') {
                wide |= *fmt == 'l' || *fmt == 'w';
                big |= *fmt == 'z' || (fmt[0] == 'l' && fmt[1] == 'l');
                fmt += fmt[0] == 'l' && fmt[1] == 'l' ? 2 : 1;
            } else if (*fmt == 'w') {
                wide = true;
                fmt++;
            } else if (*fmt == 'I' && fmt[1] == '6' && fmt[2] == '4') {
                big = true;
                fmt += 3;
            } else if (*fmt == 'I' && fmt[1] == '3' && fmt[2] == '2') {
                fmt += 3;
            } else {
                break;
            }
        }
        char spec[16], piece[160];
        size_t len = MIN((size_t)(fmt - start), sizeof(spec) - 4);
        memcpy(spec, start, len);
        spec[len] = 0;
        char *p;
        while ((p = strchr(spec, 'w')) || (p = strchr(spec, 'l')) || (p = strchr(spec, 'h')) || (p = strchr(spec, 'z')))
            memmove(p, p + 1, strlen(p));
        if ((p = strstr(spec, "I64")) || (p = strstr(spec, "I32")))
            memmove(p, p + 3, strlen(p + 2));
        piece[0] = 0;
        uint64_t v = *fmt && *fmt != '%' ? args[arg++] : 0;
        switch (*fmt) {
        case '%':
            str_copy(piece, "%", sizeof(piece));
            break;
        case 's':
        case 'S':
            if (!v)
                str_copy(piece, "(null)", sizeof(piece));
            else if ((*fmt == 'S') != wide)
                w32_wide_to_cp(P(v), -1, piece, sizeof(piece), 65001);
            else
                str_copy(piece, P(v), sizeof(piece));
            break;
        case 'Z':
            ustr_text(v, piece, sizeof(piece));
            break;
        case 'c':
            piece[0] = (char)v;
            piece[1] = 0;
            break;
        case 'p':
            ksnprintf(piece, sizeof(piece), "%016llx", (unsigned long long)v);
            break;
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X': {
            str_append(spec, "ll", sizeof(spec));
            size_t sl = strlen(spec);
            spec[sl] = *fmt == 'i' ? 'd' : *fmt;
            spec[sl + 1] = 0;
            long long value = big ? (long long)v : *fmt == 'd' || *fmt == 'i' ? (long long)(int32_t)v : (long long)(uint32_t)v;
            ksnprintf(piece, sizeof(piece), spec, value);
            break;
        }
        default:
            str_copy(piece, start, MIN(sizeof(piece), (size_t)(fmt - start) + 2));
        }
        if (*fmt)
            fmt++;
        n += (size_t)ksnprintf(out + n, cap - n, "%s", piece);
    }
    out[MIN(n, cap - 1)] = 0;
}

static void dbg_log(const char *fmt, const uint64_t *args)
{
    char text[256];
    dbg_format(text, sizeof(text), fmt, args);
    size_t n = strlen(text);
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r'))
        text[--n] = 0;
    klog("driver: %s", text);
}

static uint64_t h_dbg_print(uint64_t *a, const uint64_t *f, void *t)
{
    if (a[0])
        dbg_log(P(a[0]), a + 1);
    return 0;
}

static uint64_t h_dbg_print_ex(uint64_t *a, const uint64_t *f, void *t)
{
    if (a[2] && a[1] <= 3) /* the error, warning, trace and info levels; masks above are filtered */
        dbg_log(P(a[2]), a + 3);
    return 0;
}

static void *data_of(size_t offset)
{
    return state() ? (uint8_t *)&K->data + offset : NULL;
}

static void *d_not_present(void)
{
    return data_of(offsetof(struct kdata, debugger_not_present));
}

static void *d_enabled(void)
{
    return data_of(offsetof(struct kdata, debugger_enabled));
}

static void *d_processors(void)
{
    return data_of(offsetof(struct kdata, processors));
}

static void *d_safe_boot(void)
{
    return data_of(offsetof(struct kdata, safe_boot));
}

static void *d_highest_user(void)
{
    return data_of(offsetof(struct kdata, highest_user));
}

static void *d_system_start(void)
{
    return data_of(offsetof(struct kdata, system_start));
}

static void *d_user_probe(void)
{
    return data_of(offsetof(struct kdata, user_probe));
}

static void *d_object_type(void)
{
    return data_of(offsetof(struct kdata, object_types));
}

static const struct w64_export ntoskrnl_exports[] = {
    W64_FN("IopInvalidDeviceRequest", h_invalid_request),
    W64_FN("IoCreateDevice", h_create_device),
    W64_FN("IoDeleteDevice", h_delete_device),
    W64_FN("IoCreateSymbolicLink", h_create_link),
    W64_FN("IoCreateUnprotectedSymbolicLink", h_create_link),
    W64_FN("IoDeleteSymbolicLink", h_delete_link),
    W64_FN("IofCompleteRequest", h_complete_request),
    W64_FN("IoGetCurrentProcess", h_current_process),
    W64_FN("IoIs32bitProcess", h_zero),
    W64_FN("IoAllocateMdl", h_allocate_mdl),
    W64_FN("IoFreeMdl", h_free_mdl),
    W64_FN("IoAllocateWorkItem", h_work_item),
    W64_FN("IoQueueWorkItem", h_queue_work),
    W64_FN("IoFreeWorkItem", h_free_work),
    W64_FN("IoRegisterShutdownNotification", h_zero),
    W64_FN("IoUnregisterShutdownNotification", h_zero),
    W64_FN("IoWMIRegistrationControl", h_zero),
    W64_FN("ExAllocatePool", h_pool),
    W64_FN("ExAllocatePoolWithTag", h_pool),
    W64_FN("ExAllocatePoolWithQuotaTag", h_pool),
    W64_FN("ExAllocatePool2", h_pool2),
    W64_FN("ExFreePool", h_free_pool),
    W64_FN("ExFreePoolWithTag", h_free_pool),
    W64_FN("ExGetPreviousMode", h_user_mode),
    W64_FN("ExInitializeResourceLite", h_zero),
    W64_FN("ExDeleteResourceLite", h_zero),
    W64_FN("ExAcquireResourceExclusiveLite", h_true),
    W64_FN("ExAcquireResourceSharedLite", h_true),
    W64_FN("ExReleaseResourceLite", h_zero),
    W64_FN("ExReleaseResourceForThreadLite", h_zero),
    W64_FN("ExAcquireFastMutex", h_zero),
    W64_FN("ExReleaseFastMutex", h_zero),
    W64_FN("KeInitializeEvent", h_init_event),
    W64_FN("KeSetEvent", h_set_event),
    W64_FN("KeResetEvent", h_reset_event),
    W64_FN("KeClearEvent", h_reset_event),
    W64_FN("KeReadStateEvent", h_zero),
    W64_FN("KeWaitForSingleObject", h_wait),
    W64_FN("KeDelayExecutionThread", h_delay),
    W64_FN("KeStallExecutionProcessor", h_stall),
    W64_FN("KeQueryPerformanceCounter", h_performance_counter),
    W64_FN("KeQueryTimeIncrement", h_time_increment),
    W64_FN("KeQueryActiveProcessorCount", h_processor_count),
    W64_FN("KeQueryActiveProcessorCountEx", h_processor_count),
    W64_FN("KeGetCurrentProcessorNumberEx", h_zero),
    W64_FN("KeAcquireSpinLockRaiseToDpc", h_spin_acquire),
    W64_FN("KeReleaseSpinLock", h_zero),
    W64_FN("KeAcquireSpinLockAtDpcLevel", h_zero),
    W64_FN("KeReleaseSpinLockFromDpcLevel", h_zero),
    W64_FN("KeAcquireInStackQueuedSpinLock", h_zero),
    W64_FN("KeReleaseInStackQueuedSpinLock", h_zero),
    W64_FN("KeEnterCriticalRegion", h_zero),
    W64_FN("KeLeaveCriticalRegion", h_zero),
    W64_FN("KeEnterGuardedRegion", h_zero),
    W64_FN("KeLeaveGuardedRegion", h_zero),
    W64_FN("KeBugCheck", h_bugcheck),
    W64_FN("KeBugCheckEx", h_bugcheck),
    W64_FN("MmGetSystemRoutineAddress", h_routine_address),
    W64_FN("MmIsAddressValid", h_address_valid),
    W64_FN("MmProbeAndLockPages", h_lock_pages),
    W64_FN("MmBuildMdlForNonPagedPool", h_lock_pages),
    W64_FN("MmUnlockPages", h_zero),
    W64_FN("MmMapLockedPagesSpecifyCache", h_map_locked),
    W64_FN("MmMapLockedPages", h_map_locked),
    W64_FN("MmUnmapLockedPages", h_zero),
    W64_FN("MmMapIoSpace", h_map_io),
    W64_FN("MmMapIoSpaceEx", h_map_io),
    W64_FN("MmUnmapIoSpace", h_zero),
    W64_FN("MmGetPhysicalAddress", h_zero),
    W64_FN("PsGetCurrentProcessId", h_process_id),
    W64_FN("PsGetCurrentThreadId", h_thread_id),
    W64_FN("PsGetCurrentProcess", h_current_process),
    W64_FN("PsGetProcessId", h_process_id),
    W64_FN("PsSetCreateProcessNotifyRoutine", h_zero),
    W64_FN("PsSetCreateProcessNotifyRoutineEx", h_zero),
    W64_FN("PsSetCreateThreadNotifyRoutine", h_zero),
    W64_FN("PsRemoveCreateThreadNotifyRoutine", h_zero),
    W64_FN("PsSetLoadImageNotifyRoutine", h_zero),
    W64_FN("PsRemoveLoadImageNotifyRoutine", h_zero),
    W64_FN("PsCreateSystemThread", h_not_implemented),
    W64_FN("ObfReferenceObject", h_zero),
    W64_FN("ObfDereferenceObject", h_zero),
    W64_FN("ObReferenceObjectByPointer", h_zero),
    W64_FN("ObReferenceObjectByHandle", h_not_implemented),
    W64_FN("DbgPrint", h_dbg_print),
    W64_FN("DbgPrintEx", h_dbg_print_ex),
    W64_FN("DbgBreakPoint", h_zero),
    W64_FN("__C_specific_handler", h_c_specific_handler),
    W64_DATA("KdDebuggerNotPresent", d_not_present),
    W64_DATA("KdDebuggerEnabled", d_enabled),
    W64_DATA("KeNumberProcessors", d_processors),
    W64_DATA("InitSafeBootMode", d_safe_boot),
    W64_DATA("MmHighestUserAddress", d_highest_user),
    W64_DATA("MmSystemRangeStart", d_system_start),
    W64_DATA("MmUserProbeAddress", d_user_probe),
    W64_DATA("IoFileObjectType", d_object_type),
    W64_DATA("IoDeviceObjectType", d_object_type),
    W64_DATA("IoDriverObjectType", d_object_type),
    W64_DATA("PsProcessType", d_object_type),
    W64_DATA("PsThreadType", d_object_type),
    W64_DATA("ExEventObjectType", d_object_type),
    W64_DATA("SeExports", d_object_type),
};
W64_EXPORTS(ntoskrnl_module, "ntoskrnl.exe", ntoskrnl_exports);

static const struct w64_export hal_exports[] = {
    W64_FN("KeStallExecutionProcessor", h_stall),
    W64_FN("KeQueryPerformanceCounter", h_performance_counter),
    W64_FN("HalGetBusData", h_zero),
    W64_FN("HalGetBusDataByOffset", h_zero),
    W64_FN("HalSetBusDataByOffset", h_zero),
};
W64_EXPORTS(hal_module, "hal.dll", hal_exports);

/* NtLoadDriver / NtUnloadDriver(UNICODE_STRING *key) for 64-bit programs */
static uint64_t h_load_driver(uint64_t *a, const uint64_t *f, void *t)
{
    char key[260];
    ustr_text(a[0], key, sizeof(key));
    return w64_sx(key[0] ? w32_service_driver(key, true) : ST_INVALID_PARAMETER);
}

static uint64_t h_unload_driver(uint64_t *a, const uint64_t *f, void *t)
{
    char key[260];
    ustr_text(a[0], key, sizeof(key));
    return w64_sx(key[0] ? w32_service_driver(key, false) : ST_INVALID_PARAMETER);
}

static const struct w64_export ntdll_driver_exports[] = {
    W64_FN("NtLoadDriver", h_load_driver),
    W64_FN("ZwLoadDriver", h_load_driver),
    W64_FN("NtUnloadDriver", h_unload_driver),
    W64_FN("ZwUnloadDriver", h_unload_driver),
};
W64_EXPORTS(ntdll_driver_module, "ntdll.dll", ntdll_driver_exports);

static const struct w64_export host_exports[] = {
    W64_FN("SynthDriverHost", h_driver_host),
};
W64_EXPORTS(host_module, "kernel32.dll", host_exports);

#endif
