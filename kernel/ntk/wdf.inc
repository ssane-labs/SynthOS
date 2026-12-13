/* ---- the Kernel-Mode Driver Framework (KMDF): what Wdf01000.sys and WDFLDR.SYS give a driver

   A KMDF driver is linked with a stub, FxDriverEntry, that calls WDFLDR.SYS!WdfVersionBind before the driver's
   own DriverEntry. Bind hands back the framework's function table, and every WdfXxx call in the driver is an
   indirect call through it, by the index that wdffuncenum.h gives (the table only grows: 1.15 has 444 entries,
   1.33 has 458, and an older driver uses a prefix). Each function takes the WDF_DRIVER_GLOBALS pointer first,
   then its documented parameters. Indices, structure layouts and enumeration values here follow Microsoft's KMDF
   headers (Windows-Driver-Frameworks on GitHub, MIT licensed); the code is our own.

   Handles are pointers to our objects. Every object has a parent (the driver when none is named), children that
   go with it, cleanup and destroy callbacks and typed contexts, as in KMDF. A device the framework creates is a
   WDM device object whose dispatch routines are the framework's: Plug and Play and power requests drive the
   driver's EvtDevice callbacks (prepare hardware, D0 entry, interrupts, ...), and I/O requests become WDFREQUESTs
   presented through the device's queues. */

#include "wdfnames.h"

#define WDF_MINOR 33
#define WDF_TABLE 512 /* a driver built for a newer framework indexes past ours: those entries log their number */
#define WOBJ_MAGIC 0x4a424f57u
#define WDEV_MAGIC 0x56454457u
#define WCTX 4
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120u)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184u)
#define STATUS_OBJECT_NAME_EXISTS ((NTSTATUS)0x40000000u)
#define STATUS_NOT_FOUND ((NTSTATUS)0xc0000225u)
#define IRP_MJ_INTERNAL_DEVICE_CONTROL 0x0f
#define DO_BUFFERED_IO 0x04u
#define DO_DIRECT_IO 0x10u

enum wkind {
    WK_ANY, WK_DRIVER, WK_DEVICE, WK_QUEUE, WK_REQUEST, WK_MEMORY, WK_TIMER, WK_WORKITEM, WK_DPC, WK_INTERRUPT,
    WK_SPINLOCK, WK_WAITLOCK, WK_STRING, WK_COLLECTION, WK_KEY, WK_FILE, WK_OBJECT, WK_RESLIST, WK_TARGET, WK_DMA,
    WK_COMMONBUF, WK_LOOKASIDE
};

typedef void(MS *wv1)(void *);
typedef void(MS *wv2)(void *, void *);
typedef NTSTATUS(MS *ws1)(void *);
typedef NTSTATUS(MS *ws2)(void *, void *);
typedef NTSTATUS(MS *ws3)(void *, void *, void *);

struct wobj;

struct wdf_globals {     /* WDF_DRIVER_GLOBALS, which the driver reads, then ours */
    struct wobj *driver; /* WDFDRIVER */
    uint32_t flags, tag;
    char name[32];
    uint8_t displace_unload;
    uint8_t pad[7];
    struct drv_obj *obj;
    struct wdriver *drv;
    uint16_t minor;
};
_Static_assert(__builtin_offsetof(struct wdf_globals, obj) == 56, "WDF_DRIVER_GLOBALS");

struct wctx {
    const void *unique;
    uint8_t *data;
};

struct wobj {
    uint32_t magic;
    uint8_t kind, deleting, cleaned;
    int32_t refs;
    struct wdf_globals *g;
    struct wobj *parent, *children, *next;
    void(MS *cleanup)(void *), (MS *destroy)(void *);
    struct wctx ctx[WCTX];
};

struct wdriver {
    struct wobj o;
    void *add, *unload;
    uint32_t init_flags;
    uint16_t *regpath;
};

struct wqueue;
struct wint;

struct wdevice {
    struct wobj o;
    struct dev_obj *dev, *pdo, *lower;
    bool control, filter, started;
    uint8_t pnp[144];        /* WDF_PNPPOWER_EVENT_CALLBACKS */
    uint8_t file_cfg[40];    /* WDF_FILEOBJECT_CONFIG */
    uint8_t file_attrs[56];  /* WDF_OBJECT_ATTRIBUTES of its file objects */
    uint8_t req_attrs[56];   /* ... and of its requests */
    void *preprocess, *in_caller;
    uint8_t pre_major;
    struct irp *preprocessed; /* the request a preprocess callback handed back */
    struct wqueue *def_queue, *dispatch[IRP_MJ_COUNT];
    struct wobj *raw, *translated, *target;
    struct ustr links[4], ifaces[4];
    int nlinks, nifaces;
    char name[64];
};

struct wrequest {
    struct wobj o;
    struct irp *irp;
    struct wdevice *d;
    struct wqueue *q;
    struct wrequest *next, *held_next; /* waiting in its queue; presented to the driver and not completed */
    bool from_irp, done, held, formatted, sent_done, sync_send, own_irp;
    uint64_t info;
    NTSTATUS status;
    NTSTATUS *sync_status; /* the dispatch routine still running for it: what to return */
    bool *sync_done;
    void *completion, *completion_ctx, *cancel, *target;
    uint8_t completion_params[72];
};

struct wqueue {
    struct wobj o;
    struct wdevice *d;
    int type; /* 1 sequential, 2 parallel, 3 manual */
    bool allow_zero, stopped;
    void *io_default, *io_read, *io_write, *io_ioctl, *io_internal, *io_stop, *io_resume, *io_canceled;
    struct wrequest *head, *tail, *held, *current;
    void *ready, *ready_ctx;
};

struct wmem {
    struct wobj o;
    uint8_t *buf;
    size_t size;
    bool owned;
};

struct wtimer {
    struct wobj o;
    uint8_t ktimer[64] __attribute__((aligned(16)));
    struct kdpc dpc;
    void *fn;
    uint32_t period;
};

struct wwork {
    struct wobj o;
    void *fn;
    bool queued;
};

struct wdpc {
    struct wobj o;
    struct kdpc k;
    void *fn;
};

struct wint {
    struct wobj o;
    struct wdevice *d;
    void *kint, *isr, *dpc, *enable, *disable, *workitem;
    struct kdpc k;
    uint8_t res[20];
    bool has_res, enabled;
    uint32_t lock_flags;
    bool work_queued;
};

struct wstring {
    struct wobj o;
    struct ustr u;
};

struct wcoll {
    struct wobj o;
    struct wobj **items;
    uint32_t n, cap;
};

struct wkey {
    struct wobj o;
    void *h;
};

struct wfile {
    struct wobj o;
    struct file_obj *fo;
    struct wdevice *d;
};

struct wres {
    struct wobj o;
    uint8_t *list; /* CM_RESOURCE_LIST, our copy */
};

struct wtarget {
    struct wobj o;
    struct wdevice *d;
    struct dev_obj *dev;
};

struct wdma {
    struct wobj o;
    struct wdevice *d;
    struct dma_adapter *a;
    uint32_t regs;
    size_t max;
};

struct wcommon {
    struct wobj o;
    struct wdma *e;
    void *va;
    uint64_t la;
    size_t len;
};

struct wlookaside {
    struct wobj o;
    size_t size;
    uint8_t mem_attrs[56];
    bool has_attrs;
};

static struct wdf_globals *wdf_clients[MAX_DRIVERS];
static void *wdf_table[WDF_TABLE];
static int wdf_devices_named;

/* ---- objects */

static struct wobj *wo(void *h, int kind)
{
    struct wobj *o = h;
    if (!o || o->magic != WOBJ_MAGIC || (kind && o->kind != kind)) {
        klog("ntk: kmdf: a driver passed a handle that is not a %s object", kind ? "matching" : "framework");
        return NULL;
    }
    return o;
}

#define WO(h, k, T) ((T *)wo((h), (k)))

static const void *ctx_unique(const uint8_t *info)
{
    typedef const uint8_t *(MS * get_fn)(void);
    get_fn get = *(get_fn *)(info + 32); /* EvtDriverGetUniqueContextType */
    if (get) {
        const uint8_t *i = get();
        if (i)
            info = i;
    }
    const void *u = *(const void *const *)(info + 24); /* UniqueType */
    return u ? u : info;
}

/* WDF_OBJECT_CONTEXT_TYPE_INFO: Size, ContextName, ContextSize (16), UniqueType (24), its getter (32) */
static NTSTATUS ctx_add(struct wobj *o, const uint8_t *info, size_t override, void **out)
{
    if (!info)
        return STATUS_SUCCESS;
    const void *u = ctx_unique(info);
    size_t size = override ? override : *(const size_t *)(info + 16);
    int free_slot = -1;
    for (int i = 0; i < WCTX; i++) {
        if (o->ctx[i].unique == u) {
            if (out)
                *out = o->ctx[i].data;
            return STATUS_OBJECT_NAME_EXISTS;
        }
        if (!o->ctx[i].unique && free_slot < 0)
            free_slot = i;
    }
    uint8_t *block = free_slot >= 0 ? kzalloc(16 + MAX(size, (size_t)1)) : NULL;
    if (!block)
        return STATUS_INSUFFICIENT_RESOURCES;
    *(struct wobj **)block = o;
    o->ctx[free_slot] = (struct wctx){u, block + 16};
    if (out)
        *out = block + 16;
    return STATUS_SUCCESS;
}

static void wobj_link(struct wobj *o, struct wobj *parent)
{
    o->parent = parent;
    if (parent) {
        o->next = parent->children;
        parent->children = o;
    }
}

static void wobj_unlink(struct wobj *o)
{
    if (!o->parent)
        return;
    struct wobj **p = &o->parent->children;
    while (*p && *p != o)
        p = &(*p)->next;
    if (*p)
        *p = o->next;
    o->parent = NULL;
    o->next = NULL;
}

/* a new object: the attributes' callbacks, parent and context type, the default parent otherwise */
static void *wobj_new(struct wdf_globals *g, int kind, size_t size, const uint8_t *attrs, struct wobj *parent)
{
    struct wobj *o = kzalloc(size);
    if (!o)
        return NULL;
    o->magic = WOBJ_MAGIC;
    o->kind = (uint8_t)kind;
    o->refs = 1;
    o->g = g;
    if (attrs && *(const uint32_t *)attrs) {
        o->cleanup = *(void *const *)(attrs + 8);
        o->destroy = *(void *const *)(attrs + 16);
        struct wobj *p = *(struct wobj *const *)(attrs + 32);
        if (p && p->magic == WOBJ_MAGIC)
            parent = p;
        if (ctx_add(o, *(const uint8_t *const *)(attrs + 48), *(const size_t *)(attrs + 40), NULL) < 0) {
            kfree(o);
            return NULL;
        }
    }
    if (!parent && g && g->driver && kind != WK_DRIVER && kind != WK_REQUEST)
        parent = g->driver;
    wobj_link(o, parent);
    return o;
}

static void wobj_delete(struct wobj *o);
static void wobj_teardown(struct wobj *o);
static void wobj_free(struct wobj *o);

static void wobj_deref(struct wobj *o)
{
    if (--o->refs > 0)
        return;
    if (o->destroy)
        o->destroy(o);
    wobj_free(o);
    for (int i = 0; i < WCTX; i++)
        if (o->ctx[i].data)
            kfree(o->ctx[i].data - 16);
    o->magic = 0;
    kfree(o);
}

/* children first, then the object's own cleanup callback, then what it holds */
static void wobj_cleanup(struct wobj *o)
{
    if (o->cleaned)
        return;
    o->cleaned = 1;
    while (o->children)
        wobj_delete(o->children);
    if (o->cleanup)
        o->cleanup(o);
    wobj_teardown(o);
}

static void wobj_delete(struct wobj *o)
{
    if (!o || o->deleting) {
        if (o && o->parent && o->deleting) /* deleted while its parent goes: only unlink */
            wobj_unlink(o);
        return;
    }
    o->deleting = 1;
    wobj_cleanup(o);
    wobj_unlink(o);
    wobj_deref(o);
}

static struct wdf_globals *client_of(const struct drv_obj *obj)
{
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (wdf_clients[i] && wdf_clients[i]->obj == obj)
            return wdf_clients[i];
    return NULL;
}

static struct wdevice *wdev_of(struct dev_obj *dev)
{
    void **ext = dev ? dev->extension : NULL;
    if (!ext || (uintptr_t)ext[0] != WDEV_MAGIC)
        return NULL;
    return ext[1];
}

static struct ustr *ustr_dup(const struct ustr *s)
{
    struct ustr *u = kzalloc(sizeof(*u) + (s ? s->len : 0) + 2);
    if (!u)
        return NULL;
    u->buf = (uint16_t *)(u + 1);
    if (s && s->buf)
        memcpy(u->buf, s->buf, s->len);
    u->len = s ? s->len : 0;
    u->max = (uint16_t)(u->len + 2);
    return u;
}

/* waits for a flag a completion sets, running timers, DPCs and driver threads meanwhile */
static bool wait_flag(volatile bool *f, int ms)
{
    for (int i = 0; i < ms && !*f; i++) {
        ntk_service();
        if (!*f)
            hal_sleep_ms(1);
    }
    return *f;
}

/* ---- WDFLDR.SYS: binding a driver to the framework */

static void wdf_table_init(void);

/* WDF_BIND_INFO: Size, Component, Version {Major, Minor, Build} (16), FuncCount (28), FuncTable (32), Module;
   WDF_BIND_INFO2 adds MinimumVersionRequired*, ClientVersionHigherThanFramework*, FuncCountPtr*, StructCountPtr*,
   StructTable (48..) */
static MS NTSTATUS WdfVersionBind(struct drv_obj *obj, const struct ustr *regpath, uint8_t *bind, void **out)
{
    if (!bind || !out)
        return STATUS_INVALID_PARAMETER;
    uint32_t size = *(uint32_t *)bind, major = *(uint32_t *)(bind + 16), minor = *(uint32_t *)(bind + 20);
    uint32_t count = *(uint32_t *)(bind + 28);
    void **table = *(void ***)(bind + 32);
    char who[32];
    narrow(&obj->name, who, sizeof(who));
    if (major != 1 || !table || count > WDF_TABLE) {
        klog("ntk: %s wants KMDF %u.%u with %u functions, which SynthOS does not have", who, major, minor, count);
        return (NTSTATUS)0xc0000024u; /* STATUS_OBJECT_TYPE_MISMATCH */
    }
    int slot = -1;
    for (int i = 0; i < MAX_DRIVERS && slot < 0; i++)
        if (!wdf_clients[i])
            slot = i;
    struct wdf_globals *g = slot >= 0 ? kzalloc(sizeof(*g)) : NULL;
    if (!g)
        return STATUS_INSUFFICIENT_RESOURCES;
    wdf_table_init();
    g->obj = obj;
    g->tag = 0x72447846; /* 'FxDr' */
    g->minor = (uint16_t)minor;
    str_copy(g->name, who, sizeof(g->name));
    if (count <= 438) /* up to 1.13 the driver keeps its own copy of the table */
        memcpy(table, wdf_table, count * sizeof(void *));
    else /* from 1.15 FuncTable is &WdfFunctions, which then points at ours */
        *(void ***)table = wdf_table;
    if (size >= 88) {
        uint8_t *higher = *(uint8_t **)(bind + 56);
        uint32_t *funcs = *(uint32_t **)(bind + 64);
        if (higher)
            *higher = 0; /* sizes of structures are the driver's own */
        if (funcs)
            *funcs = WDF_FUNCS;
    }
    wdf_clients[slot] = g;
    (void)regpath;
    *out = g;
    klog("ntk: %s binds to the driver framework (KMDF 1.%u, %u functions)", who, minor, count);
    return STATUS_SUCCESS;
}

static void wdf_driver_gone(struct wdf_globals *g);

static MS NTSTATUS WdfVersionUnbind(const struct ustr *regpath, uint8_t *bind, struct wdf_globals *g)
{
    (void)regpath, (void)bind;
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (wdf_clients[i] == g && g) {
            wdf_driver_gone(g);
            wdf_clients[i] = NULL;
            kfree(g);
        }
    return STATUS_SUCCESS;
}

static MS NTSTATUS WdfVersionBindClass(uint8_t *bind, void *g, uint8_t *cls)
{
    (void)bind, (void)g;
    char name[64] = "?";
    const uint16_t *w = cls ? *(const uint16_t **)(cls + 8) : NULL; /* WDF_CLASS_BIND_INFO.ClassName */
    for (int i = 0; w && w[i] && i < 63; i++)
        name[i] = (char)w[i], name[i + 1] = 0;
    klog("ntk: kmdf: a driver needs the class extension %s, which SynthOS does not have", name);
    return STATUS_NOT_SUPPORTED;
}

static MS void WdfVersionUnbindClass(uint8_t *bind, void *g, uint8_t *cls)
{
    (void)bind, (void)g, (void)cls;
}

static MS NTSTATUS WdfLdrQueryInterface(void *iface)
{
    (void)iface;
    return STATUS_NOT_SUPPORTED;
}

/* ---- the driver */

static MS NTSTATUS wdf_add_device(struct drv_obj *obj, struct dev_obj *pdo);
static MS NTSTATUS wdf_dispatch(struct dev_obj *dev, struct irp *irp);
static MS void wdf_unload(struct drv_obj *obj);

/* WDF_DRIVER_CONFIG: Size, EvtDriverDeviceAdd (8), EvtDriverUnload (16), DriverInitFlags (24), DriverPoolTag */
static MS NTSTATUS w_DriverCreate(struct wdf_globals *g, struct drv_obj *obj, const struct ustr *regpath,
                                  const uint8_t *attrs, const uint8_t *config, void **out)
{
    if (!g || !obj || !config || g->driver)
        return g && g->driver ? STATUS_INVALID_DEVICE_STATE : STATUS_INVALID_PARAMETER;
    struct wdriver *d = wobj_new(g, WK_DRIVER, sizeof(*d), attrs, NULL);
    if (!d)
        return STATUS_INSUFFICIENT_RESOURCES;
    d->add = *(void *const *)(config + 8);
    d->unload = *(void *const *)(config + 16);
    d->init_flags = *(const uint32_t *)(config + 24);
    if (*(const uint32_t *)(config + 28))
        g->tag = *(const uint32_t *)(config + 28);
    struct ustr *rp = ustr_dup(regpath);
    d->regpath = rp ? rp->buf : NULL;
    if (!(d->init_flags & 2)) { /* WdfDriverInitNoDispatchOverride: the framework's dispatch routines */
        for (int i = 0; i < IRP_MJ_COUNT; i++)
            obj->major[i] = (void *)wdf_dispatch;
        if (!(d->init_flags & 1)) /* not WdfDriverInitNonPnpDriver */
            memcpy((uint8_t *)obj->extension + 8, &(void *){(void *)wdf_add_device}, 8);
    }
    g->driver = &d->o;
    g->drv = d;
    g->flags |= d->init_flags;
    if ((d->init_flags & 3) && !d->unload) {
        g->displace_unload = 0;
    } else {
        g->displace_unload = 1;
        obj->unload = (void *)wdf_unload;
    }
    if (out)
        *out = d;
    return STATUS_SUCCESS;
}

static MS void wdf_unload(struct drv_obj *obj)
{
    struct wdf_globals *g = client_of(obj);
    if (!g || !g->drv)
        return;
    if (g->drv->unload)
        ((wv1)g->drv->unload)(g->drv);
    wdf_driver_gone(g);
}

/* the driver object goes, and everything under it, control devices included */
static void wdf_driver_gone(struct wdf_globals *g)
{
    struct wdriver *d = g->drv;
    if (!d)
        return;
    g->drv = NULL;
    g->driver = NULL;
    wobj_delete(&d->o);
}

static MS uint16_t *w_DriverGetRegistryPath(struct wdf_globals *g, void *driver)
{
    struct wdriver *d = WO(driver, WK_DRIVER, struct wdriver);
    (void)g;
    return d ? d->regpath : NULL;
}

static MS struct drv_obj *w_DriverWdmGetDriverObject(struct wdf_globals *g, void *driver)
{
    (void)driver;
    return g->obj;
}

static MS void *w_WdmDriverGetWdfDriverHandle(struct wdf_globals *g, struct drv_obj *obj)
{
    struct wdf_globals *c = client_of(obj);
    (void)g;
    return c ? c->driver : NULL;
}

static MS NTSTATUS w_DriverRegisterTraceInfo(struct wdf_globals *g, void *obj, void *fn, void *ctx)
{
    (void)g, (void)obj, (void)fn, (void)ctx;
    return STATUS_NOT_SUPPORTED;
}

static MS NTSTATUS w_StringCreate(struct wdf_globals *g, const struct ustr *s, const uint8_t *attrs, void **out);
static NTSTATUS string_set(struct wstring *s, const char *text);

static MS NTSTATUS w_DriverRetrieveVersionString(struct wdf_globals *g, void *driver, void *string)
{
    (void)g, (void)driver;
    struct wstring *s = WO(string, WK_STRING, struct wstring);
    return s ? string_set(s, "Kernel Mode Driver Framework version 1.33 (SynthOS)") : STATUS_INVALID_PARAMETER;
}

/* WDF_DRIVER_VERSION_AVAILABLE_PARAMS: Size, MajorVersion (4), MinorVersion (8) */
static MS uint8_t w_DriverIsVersionAvailable(struct wdf_globals *g, void *driver, const uint8_t *p)
{
    (void)g, (void)driver;
    return p && *(const uint32_t *)(p + 4) == 1 && *(const uint32_t *)(p + 8) <= WDF_MINOR;
}

/* ---- registry keys */

static NTSTATUS key_object(struct wdf_globals *g, const uint8_t *attrs, const char *path, bool create, void **out)
{
    void *h = NULL;
    NTSTATUS st = key_open(path, create, &h);
    if (st < 0)
        return st;
    struct wkey *k = wobj_new(g, WK_KEY, sizeof(*k), attrs, NULL);
    if (!k) {
        ZwClose(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    k->h = h;
    *out = k;
    return STATUS_SUCCESS;
}

static void driver_key(struct wdf_globals *g, char *out, size_t cap)
{
    char rp[REG_PATH] = "";
    if (g->drv && g->drv->regpath) {
        struct ustr u;
        RtlInitUnicodeString(&u, g->drv->regpath);
        narrow(&u, rp, sizeof(rp));
    }
    reg_native(rp, out, cap);
}

static MS NTSTATUS w_DriverOpenParametersRegistryKey(struct wdf_globals *g, void *driver, uint32_t access,
                                                     const uint8_t *attrs, void **out)
{
    (void)driver, (void)access;
    char path[REG_PATH], full[REG_PATH];
    driver_key(g, path, sizeof(path));
    ksnprintf(full, sizeof(full), "%s\\Parameters", path);
    return key_object(g, attrs, full, true, out);
}

static NTSTATUS key_path_of(void *parent, const struct ustr *name, char *out, size_t cap)
{
    char n[REG_PATH] = "";
    narrow(name, n, sizeof(n));
    if (parent) {
        struct wkey *k = WO(parent, WK_KEY, struct wkey);
        const char *base = k ? key_path(k->h) : NULL;
        if (!base)
            return STATUS_INVALID_HANDLE;
        ksnprintf(out, cap, n[0] ? "%s\\%s" : "%s", base, n);
    } else {
        reg_native(n, out, cap);
    }
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RegistryOpenKey(struct wdf_globals *g, void *parent, const struct ustr *name, uint32_t access,
                                     const uint8_t *attrs, void **out)
{
    (void)access;
    char path[REG_PATH];
    NTSTATUS st = key_path_of(parent, name, path, sizeof(path));
    return st < 0 ? st : key_object(g, attrs, path, false, out);
}

static MS NTSTATUS w_RegistryCreateKey(struct wdf_globals *g, void *parent, const struct ustr *name,
                                       uint32_t access, uint32_t options, uint32_t *disposition,
                                       const uint8_t *attrs, void **out)
{
    (void)access, (void)options;
    char path[REG_PATH];
    NTSTATUS st = key_path_of(parent, name, path, sizeof(path));
    if (st < 0)
        return st;
    bool existed = w32_reg_key(path, false);
    st = key_object(g, attrs, path, true, out);
    if (st >= 0 && disposition)
        *disposition = existed ? 2 : 1;
    return st;
}

static MS void w_RegistryClose(struct wdf_globals *g, void *key)
{
    (void)g;
    struct wkey *k = WO(key, WK_KEY, struct wkey);
    if (k)
        wobj_delete(&k->o);
}

static MS void *w_RegistryWdmGetHandle(struct wdf_globals *g, void *key)
{
    (void)g;
    struct wkey *k = WO(key, WK_KEY, struct wkey);
    return k ? k->h : NULL;
}

static MS NTSTATUS w_RegistryRemoveValue(struct wdf_globals *g, void *key, const struct ustr *name)
{
    (void)g;
    struct wkey *k = WO(key, WK_KEY, struct wkey);
    return k ? ZwDeleteValueKey(k->h, name) : STATUS_INVALID_HANDLE;
}

/* a value: its type, and as much of its data as fits; *size in is the room, out what the value has */
static NTSTATUS reg_get(void *key, const struct ustr *name, uint32_t *type, void *buf, uint32_t *size)
{
    struct wkey *k = WO(key, WK_KEY, struct wkey);
    const char *path = k ? key_path(k->h) : NULL;
    if (!path)
        return STATUS_INVALID_HANDLE;
    char n[128] = "";
    narrow(name, n, sizeof(n));
    uint32_t need = 0, t = 0;
    if (!w32_reg_get(path, n, &t, NULL, &need))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (type)
        *type = t;
    uint32_t room = *size;
    *size = need;
    if (!buf || room < need)
        return STATUS_BUFFER_OVERFLOW;
    w32_reg_get(path, n, NULL, buf, &room);
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RegistryQueryValue(struct wdf_globals *g, void *key, const struct ustr *name, uint32_t len,
                                        void *buf, uint32_t *out_len, uint32_t *type)
{
    (void)g;
    uint32_t size = len;
    NTSTATUS st = reg_get(key, name, type, buf, &size);
    if (out_len)
        *out_len = size;
    return st;
}

static MS NTSTATUS w_RegistryQueryULong(struct wdf_globals *g, void *key, const struct ustr *name, uint32_t *v)
{
    (void)g;
    uint32_t type = 0, size = 4, data = 0;
    NTSTATUS st = reg_get(key, name, &type, &data, &size);
    if (st < 0)
        return st;
    if (type != 4 || size != 4) /* REG_DWORD */
        return (NTSTATUS)0xc0000024u;
    *v = data;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RegistryQueryUnicodeString(struct wdf_globals *g, void *key, const struct ustr *name,
                                                uint16_t *need, struct ustr *out)
{
    (void)g;
    uint32_t type = 0, size = out ? out->max : 0;
    NTSTATUS st = reg_get(key, name, &type, out ? out->buf : NULL, &size);
    if (st < 0 && st != STATUS_BUFFER_OVERFLOW)
        return st;
    if (type != 1 && type != 2) /* REG_SZ, REG_EXPAND_SZ */
        return (NTSTATUS)0xc0000024u;
    uint32_t chars = size / 2;
    if (chars && out && out->buf && size <= out->max && !out->buf[chars - 1])
        chars--;
    if (need)
        *need = (uint16_t)(chars * 2);
    if (st < 0 || !out)
        return STATUS_BUFFER_OVERFLOW;
    out->len = (uint16_t)(chars * 2);
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RegistryQueryString(struct wdf_globals *g, void *key, const struct ustr *name, void *string)
{
    struct wstring *s = WO(string, WK_STRING, struct wstring);
    if (!s)
        return STATUS_INVALID_PARAMETER;
    uint16_t need = 0;
    struct ustr probe = {0};
    NTSTATUS st = w_RegistryQueryUnicodeString(g, key, name, &need, &probe);
    if (st < 0 && st != STATUS_BUFFER_OVERFLOW)
        return st;
    uint16_t *buf = kzalloc((size_t)need + 4);
    if (!buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct ustr u = {0, (uint16_t)(need + 2), 0, buf};
    st = w_RegistryQueryUnicodeString(g, key, name, NULL, &u);
    if (st < 0) {
        kfree(buf);
        return st;
    }
    kfree(s->u.buf);
    s->u = u;
    return STATUS_SUCCESS;
}

static NTSTATUS reg_set(void *key, const struct ustr *name, uint32_t type, const void *data, uint32_t size)
{
    struct wkey *k = WO(key, WK_KEY, struct wkey);
    return k ? ZwSetValueKey(k->h, name, 0, type, data, size) : STATUS_INVALID_HANDLE;
}

static MS NTSTATUS w_RegistryAssignValue(struct wdf_globals *g, void *key, const struct ustr *name, uint32_t type,
                                         uint32_t len, const void *buf)
{
    (void)g;
    return reg_set(key, name, type, buf, len);
}

static MS NTSTATUS w_RegistryAssignULong(struct wdf_globals *g, void *key, const struct ustr *name, uint32_t v)
{
    (void)g;
    return reg_set(key, name, 4, &v, 4);
}

static MS NTSTATUS w_RegistryAssignUnicodeString(struct wdf_globals *g, void *key, const struct ustr *name,
                                                 const struct ustr *v)
{
    (void)g;
    uint16_t *buf = kzalloc((size_t)v->len + 2);
    if (!buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(buf, v->buf, v->len);
    NTSTATUS st = reg_set(key, name, 1, buf, (uint32_t)v->len + 2);
    kfree(buf);
    return st;
}

static MS NTSTATUS w_RegistryAssignString(struct wdf_globals *g, void *key, const struct ustr *name, void *string)
{
    struct wstring *s = WO(string, WK_STRING, struct wstring);
    return s ? w_RegistryAssignUnicodeString(g, key, name, &s->u) : STATUS_INVALID_PARAMETER;
}

/* ---- strings */

static NTSTATUS string_set(struct wstring *s, const char *text)
{
    struct ustr *u = widen(text);
    if (!u)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct ustr *copy = ustr_dup(u);
    kfree(u);
    if (!copy)
        return STATUS_INSUFFICIENT_RESOURCES;
    uint16_t *buf = kmalloc((size_t)copy->len + 2);
    if (!buf) {
        kfree(copy);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memcpy(buf, copy->buf, (size_t)copy->len + 2);
    kfree(s->u.buf);
    s->u = (struct ustr){copy->len, (uint16_t)(copy->len + 2), 0, buf};
    kfree(copy);
    return STATUS_SUCCESS;
}

static NTSTATUS string_set_u(struct wstring *s, const struct ustr *src)
{
    uint16_t *buf = kzalloc((size_t)(src ? src->len : 0) + 2);
    if (!buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (src && src->buf)
        memcpy(buf, src->buf, src->len);
    kfree(s->u.buf);
    s->u = (struct ustr){src ? src->len : 0, (uint16_t)((src ? src->len : 0) + 2), 0, buf};
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_StringCreate(struct wdf_globals *g, const struct ustr *src, const uint8_t *attrs, void **out)
{
    struct wstring *s = wobj_new(g, WK_STRING, sizeof(*s), attrs, NULL);
    if (!s)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (string_set_u(s, src) < 0) {
        wobj_delete(&s->o);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *out = s;
    return STATUS_SUCCESS;
}

static MS void w_StringGetUnicodeString(struct wdf_globals *g, void *string, struct ustr *out)
{
    (void)g;
    struct wstring *s = WO(string, WK_STRING, struct wstring);
    if (s && out)
        *out = s->u;
}

/* ---- memory */

static struct wmem *mem_new(struct wdf_globals *g, const uint8_t *attrs, struct wobj *parent, void *buf,
                            size_t size, bool owned)
{
    struct wmem *m = wobj_new(g, WK_MEMORY, sizeof(*m), attrs, parent);
    if (!m)
        return NULL;
    m->buf = buf;
    m->size = size;
    m->owned = owned;
    return m;
}

static MS NTSTATUS w_MemoryCreate(struct wdf_globals *g, const uint8_t *attrs, int pool, uint32_t tag, size_t size,
                                  void **out, void **buffer)
{
    (void)pool, (void)tag;
    if (!size || !out)
        return STATUS_INVALID_PARAMETER;
    uint8_t *buf = kzalloc(size);
    struct wmem *m = buf ? mem_new(g, attrs, NULL, buf, size, true) : NULL;
    if (!m) {
        kfree(buf);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *out = m;
    if (buffer)
        *buffer = buf;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_MemoryCreatePreallocated(struct wdf_globals *g, const uint8_t *attrs, void *buf, size_t size,
                                              void **out)
{
    struct wmem *m = buf && size ? mem_new(g, attrs, NULL, buf, size, false) : NULL;
    if (!m)
        return buf && size ? STATUS_INSUFFICIENT_RESOURCES : STATUS_INVALID_PARAMETER;
    *out = m;
    return STATUS_SUCCESS;
}

static MS void *w_MemoryGetBuffer(struct wdf_globals *g, void *mem, size_t *size)
{
    (void)g;
    struct wmem *m = WO(mem, WK_MEMORY, struct wmem);
    if (size)
        *size = m ? m->size : 0;
    return m ? m->buf : NULL;
}

static MS NTSTATUS w_MemoryAssignBuffer(struct wdf_globals *g, void *mem, void *buf, size_t size)
{
    (void)g;
    struct wmem *m = WO(mem, WK_MEMORY, struct wmem);
    if (!m || m->owned)
        return STATUS_INVALID_DEVICE_REQUEST;
    m->buf = buf;
    m->size = size;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_MemoryCopyToBuffer(struct wdf_globals *g, void *mem, size_t offset, void *dst, size_t n)
{
    (void)g;
    struct wmem *m = WO(mem, WK_MEMORY, struct wmem);
    if (!m || !dst || offset > m->size || n > m->size - offset)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(dst, m->buf + offset, n);
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_MemoryCopyFromBuffer(struct wdf_globals *g, void *mem, size_t offset, const void *src,
                                          size_t n)
{
    (void)g;
    struct wmem *m = WO(mem, WK_MEMORY, struct wmem);
    if (!m || !src || offset > m->size || n > m->size - offset)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(m->buf + offset, src, n);
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_LookasideListCreate(struct wdf_globals *g, const uint8_t *attrs, size_t size, int pool,
                                         const uint8_t *mem_attrs, uint32_t tag, void **out)
{
    (void)pool, (void)tag;
    struct wlookaside *l = size ? wobj_new(g, WK_LOOKASIDE, sizeof(*l), attrs, NULL) : NULL;
    if (!l)
        return size ? STATUS_INSUFFICIENT_RESOURCES : STATUS_INVALID_PARAMETER;
    l->size = size;
    if (mem_attrs && *(const uint32_t *)mem_attrs) {
        memcpy(l->mem_attrs, mem_attrs, sizeof(l->mem_attrs));
        l->has_attrs = true;
    }
    *out = l;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_MemoryCreateFromLookaside(struct wdf_globals *g, void *list, void **out)
{
    struct wlookaside *l = WO(list, WK_LOOKASIDE, struct wlookaside);
    if (!l)
        return STATUS_INVALID_PARAMETER;
    return w_MemoryCreate(g, l->has_attrs ? l->mem_attrs : NULL, 0, 0, l->size, out, NULL);
}

/* ---- generic objects and contexts */

static MS void *w_ObjectGetTypedContextWorker(struct wdf_globals *g, void *h, const uint8_t *info)
{
    (void)g;
    struct wobj *o = wo(h, WK_ANY);
    if (!o || !info)
        return NULL;
    const void *u = ctx_unique(info);
    for (int i = 0; i < WCTX; i++)
        if (o->ctx[i].unique == u || o->ctx[i].unique == info)
            return o->ctx[i].data;
    return NULL;
}

static MS NTSTATUS w_ObjectAllocateContext(struct wdf_globals *g, void *h, const uint8_t *attrs, void **ctx)
{
    (void)g;
    struct wobj *o = wo(h, WK_ANY);
    if (!o || !attrs || !*(const uint8_t *const *)(attrs + 48))
        return STATUS_INVALID_PARAMETER;
    void *data = NULL;
    NTSTATUS st = ctx_add(o, *(const uint8_t *const *)(attrs + 48), *(const size_t *)(attrs + 40), &data);
    if (st >= 0 && st != STATUS_OBJECT_NAME_EXISTS && !o->cleanup)
        o->cleanup = *(void *const *)(attrs + 8);
    if (ctx)
        *ctx = data;
    return st;
}

static MS void *w_ObjectContextGetObject(struct wdf_globals *g, void *ctx)
{
    (void)g;
    return ctx ? *(void **)((uint8_t *)ctx - 16) : NULL;
}

static MS void w_ObjectReferenceActual(struct wdf_globals *g, void *h, void *tag, int line, const char *file)
{
    (void)g, (void)tag, (void)line, (void)file;
    struct wobj *o = wo(h, WK_ANY);
    if (o)
        o->refs++;
}

static MS void w_ObjectDereferenceActual(struct wdf_globals *g, void *h, void *tag, int line, const char *file)
{
    (void)g, (void)tag, (void)line, (void)file;
    struct wobj *o = wo(h, WK_ANY);
    if (o)
        wobj_deref(o);
}

static MS NTSTATUS w_ObjectCreate(struct wdf_globals *g, const uint8_t *attrs, void **out)
{
    struct wobj *o = wobj_new(g, WK_OBJECT, sizeof(*o), attrs, NULL);
    if (!o)
        return STATUS_INSUFFICIENT_RESOURCES;
    *out = o;
    return STATUS_SUCCESS;
}

static MS void w_ObjectDelete(struct wdf_globals *g, void *h)
{
    (void)g;
    struct wobj *o = wo(h, WK_ANY);
    if (!o)
        return;
    if (o->kind == WK_DEVICE && !((struct wdevice *)o)->control) {
        klog("ntk: kmdf: a driver deleted its Plug and Play device; it goes when the device is removed");
        return;
    }
    if (o->kind == WK_REQUEST && ((struct wrequest *)o)->from_irp) {
        klog("ntk: kmdf: a driver deleted a request it was given instead of completing it");
        return;
    }
    wobj_delete(o);
}

static MS void w_ObjectNothing(struct wdf_globals *g, void *h)
{
    (void)g, (void)h;
}

/* ---- locks: one processor, and driver code does not run in two places at once */

static MS NTSTATUS w_LockCreate(struct wdf_globals *g, const uint8_t *attrs, void **out, int kind)
{
    struct wobj *o = wobj_new(g, kind, sizeof(*o), attrs, NULL);
    if (!o)
        return STATUS_INSUFFICIENT_RESOURCES;
    *out = o;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_SpinLockCreate(struct wdf_globals *g, const uint8_t *attrs, void **out)
{
    return w_LockCreate(g, attrs, out, WK_SPINLOCK);
}

static MS NTSTATUS w_WaitLockCreate(struct wdf_globals *g, const uint8_t *attrs, void **out)
{
    return w_LockCreate(g, attrs, out, WK_WAITLOCK);
}

static MS NTSTATUS w_WaitLockAcquire(struct wdf_globals *g, void *lock, const int64_t *timeout)
{
    (void)g, (void)lock, (void)timeout;
    return STATUS_SUCCESS;
}

/* ---- collections */

static MS NTSTATUS w_CollectionCreate(struct wdf_globals *g, const uint8_t *attrs, void **out)
{
    struct wcoll *c = wobj_new(g, WK_COLLECTION, sizeof(*c), attrs, NULL);
    if (!c)
        return STATUS_INSUFFICIENT_RESOURCES;
    *out = c;
    return STATUS_SUCCESS;
}

static MS uint32_t w_CollectionGetCount(struct wdf_globals *g, void *coll)
{
    (void)g;
    struct wcoll *c = WO(coll, WK_COLLECTION, struct wcoll);
    return c ? c->n : 0;
}

static MS NTSTATUS w_CollectionAdd(struct wdf_globals *g, void *coll, void *item)
{
    (void)g;
    struct wcoll *c = WO(coll, WK_COLLECTION, struct wcoll);
    struct wobj *o = wo(item, WK_ANY);
    if (!c || !o)
        return STATUS_INVALID_PARAMETER;
    if (c->n == c->cap) {
        uint32_t cap = c->cap ? c->cap * 2 : 8;
        struct wobj **items = kzalloc(cap * sizeof(*items));
        if (!items)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (c->items)
            memcpy(items, c->items, c->n * sizeof(*items));
        kfree(c->items);
        c->items = items;
        c->cap = cap;
    }
    o->refs++;
    c->items[c->n++] = o;
    return STATUS_SUCCESS;
}

static MS void w_CollectionRemoveItem(struct wdf_globals *g, void *coll, uint32_t index)
{
    (void)g;
    struct wcoll *c = WO(coll, WK_COLLECTION, struct wcoll);
    if (!c || index >= c->n)
        return;
    struct wobj *o = c->items[index];
    memmove(&c->items[index], &c->items[index + 1], (c->n - index - 1) * sizeof(*c->items));
    c->n--;
    wobj_deref(o);
}

static MS void w_CollectionRemove(struct wdf_globals *g, void *coll, void *item)
{
    struct wcoll *c = WO(coll, WK_COLLECTION, struct wcoll);
    for (uint32_t i = 0; c && i < c->n; i++)
        if (c->items[i] == item) {
            w_CollectionRemoveItem(g, coll, i);
            return;
        }
}

static MS void *w_CollectionGetItem(struct wdf_globals *g, void *coll, uint32_t index)
{
    (void)g;
    struct wcoll *c = WO(coll, WK_COLLECTION, struct wcoll);
    return c && index < c->n ? c->items[index] : NULL;
}

static MS void *w_CollectionGetFirstItem(struct wdf_globals *g, void *coll)
{
    return w_CollectionGetItem(g, coll, 0);
}

static MS void *w_CollectionGetLastItem(struct wdf_globals *g, void *coll)
{
    struct wcoll *c = WO(coll, WK_COLLECTION, struct wcoll);
    return c && c->n ? c->items[c->n - 1] : NULL;
}

/* ---- timers, DPCs, work items */

static MS void wtimer_dpc(struct kdpc *k, void *ctx, void *a1, void *a2)
{
    (void)k, (void)a1, (void)a2;
    struct wtimer *t = ctx;
    if (t->fn)
        ((wv1)t->fn)(t);
}

static struct wobj *attrs_parent(const uint8_t *attrs)
{
    struct wobj *p = attrs && *(const uint32_t *)attrs ? *(struct wobj *const *)(attrs + 32) : NULL;
    return p && p->magic == WOBJ_MAGIC ? p : NULL;
}

/* WDF_TIMER_CONFIG: Size, EvtTimerFunc (8), Period in ms (16), AutomaticSerialization, TolerableDelay */
static MS NTSTATUS w_TimerCreate(struct wdf_globals *g, const uint8_t *config, const uint8_t *attrs, void **out)
{
    if (!config || !attrs_parent(attrs))
        return STATUS_INVALID_PARAMETER;
    struct wtimer *t = wobj_new(g, WK_TIMER, sizeof(*t), attrs, NULL);
    if (!t)
        return STATUS_INSUFFICIENT_RESOURCES;
    t->fn = *(void *const *)(config + 8);
    t->period = *(const uint32_t *)(config + 16);
    KeInitializeTimerEx((struct dispatcher_header *)t->ktimer, 0);
    KeInitializeDpc(&t->dpc, wtimer_dpc, t);
    *out = t;
    return STATUS_SUCCESS;
}

static MS uint8_t w_TimerStart(struct wdf_globals *g, void *timer, int64_t due)
{
    (void)g;
    struct wtimer *t = WO(timer, WK_TIMER, struct wtimer);
    if (!t)
        return 0;
    if (!due)
        due = -1;
    return KeSetTimerEx((struct dispatcher_header *)t->ktimer, due, (int32_t)t->period, &t->dpc);
}

static MS uint8_t w_TimerStop(struct wdf_globals *g, void *timer, uint8_t wait)
{
    (void)g, (void)wait;
    struct wtimer *t = WO(timer, WK_TIMER, struct wtimer);
    return t ? KeCancelTimer((struct dispatcher_header *)t->ktimer) : 0;
}

static MS void *w_GetParentObject(struct wdf_globals *g, void *h)
{
    (void)g;
    struct wobj *o = wo(h, WK_ANY);
    return o ? o->parent : NULL;
}

static MS void wdpc_run(struct kdpc *k, void *ctx, void *a1, void *a2)
{
    (void)k, (void)a1, (void)a2;
    struct wdpc *d = ctx;
    if (d->fn)
        ((wv1)d->fn)(d);
}

/* WDF_DPC_CONFIG: Size, EvtDpcFunc (8), AutomaticSerialization */
static MS NTSTATUS w_DpcCreate(struct wdf_globals *g, const uint8_t *config, const uint8_t *attrs, void **out)
{
    if (!config || !attrs_parent(attrs))
        return STATUS_INVALID_PARAMETER;
    struct wdpc *d = wobj_new(g, WK_DPC, sizeof(*d), attrs, NULL);
    if (!d)
        return STATUS_INSUFFICIENT_RESOURCES;
    d->fn = *(void *const *)(config + 8);
    KeInitializeDpc(&d->k, wdpc_run, d);
    *out = d;
    return STATUS_SUCCESS;
}

static MS uint8_t w_DpcEnqueue(struct wdf_globals *g, void *dpc)
{
    (void)g;
    struct wdpc *d = WO(dpc, WK_DPC, struct wdpc);
    return d ? KeInsertQueueDpc(&d->k, NULL, NULL) : 0;
}

static MS uint8_t w_DpcCancel(struct wdf_globals *g, void *dpc, uint8_t wait)
{
    (void)g, (void)wait;
    struct wdpc *d = WO(dpc, WK_DPC, struct wdpc);
    return d ? KeRemoveQueueDpc(&d->k) : 0;
}

static MS struct kdpc *w_DpcWdmGetDpc(struct wdf_globals *g, void *dpc)
{
    (void)g;
    struct wdpc *d = WO(dpc, WK_DPC, struct wdpc);
    return d ? &d->k : NULL;
}

static MS void wwork_run(void *ctx)
{
    struct wwork *w = ctx;
    w->queued = false;
    if (w->o.magic == WOBJ_MAGIC && !w->o.deleting && w->fn)
        ((wv1)w->fn)(w);
    wobj_deref(&w->o);
}

/* WDF_WORKITEM_CONFIG: Size, EvtWorkItemFunc (8), AutomaticSerialization */
static MS NTSTATUS w_WorkItemCreate(struct wdf_globals *g, const uint8_t *config, const uint8_t *attrs, void **out)
{
    if (!config || !attrs_parent(attrs))
        return STATUS_INVALID_PARAMETER;
    struct wwork *w = wobj_new(g, WK_WORKITEM, sizeof(*w), attrs, NULL);
    if (!w)
        return STATUS_INSUFFICIENT_RESOURCES;
    w->fn = *(void *const *)(config + 8);
    *out = w;
    return STATUS_SUCCESS;
}

static MS void w_WorkItemEnqueue(struct wdf_globals *g, void *item)
{
    (void)g;
    struct wwork *w = WO(item, WK_WORKITEM, struct wwork);
    if (!w || w->queued)
        return;
    w->queued = true;
    w->o.refs++; /* until it has run */
    work_queue(2, (void *)wwork_run, NULL, w, NULL);
}

static MS void w_WorkItemFlush(struct wdf_globals *g, void *item)
{
    (void)g;
    struct wwork *w = WO(item, WK_WORKITEM, struct wwork);
    for (int i = 0; w && w->queued && !running && i < 5000; i++) {
        ntk_service();
        if (w->queued)
            hal_sleep_ms(1);
    }
}

/* ---- interrupts */

static MS uint8_t wint_isr(void *kint, void *ctx)
{
    (void)kint;
    struct wint *w = ctx;
    return ((uint8_t(MS *)(void *, uint32_t))w->isr)(w, 0);
}

static MS void wint_dpc(struct kdpc *k, void *ctx, void *a1, void *a2)
{
    (void)k, (void)a1, (void)a2;
    struct wint *w = ctx;
    if (w->dpc)
        ((wv2)w->dpc)(w, w->d);
}

/* WDF_INTERRUPT_CONFIG: Size, SpinLock (8), ShareVector (16), FloatingSave (20), AutomaticSerialization (21),
   EvtInterruptIsr (24), Dpc (32), Enable (40), Disable (48), WorkItem (56), InterruptRaw (64), InterruptTranslated
   (72), WaitLock (80), PassiveHandling (88) */
static MS NTSTATUS w_InterruptCreate(struct wdf_globals *g, void *device, const uint8_t *config,
                                     const uint8_t *attrs, void **out)
{
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (!d || !config || !*(void *const *)(config + 24))
        return STATUS_INVALID_PARAMETER;
    struct wint *w = wobj_new(g, WK_INTERRUPT, sizeof(*w), attrs, &d->o);
    if (!w)
        return STATUS_INSUFFICIENT_RESOURCES;
    w->d = d;
    w->isr = *(void *const *)(config + 24);
    w->dpc = *(void *const *)(config + 32);
    w->enable = *(void *const *)(config + 40);
    w->disable = *(void *const *)(config + 48);
    w->workitem = *(void *const *)(config + 56);
    const uint8_t *trans = *(const uint8_t *const *)(config + 72);
    if (trans) {
        memcpy(w->res, trans, 20);
        w->has_res = true;
    }
    KeInitializeDpc(&w->k, wint_dpc, w);
    *out = w;
    return STATUS_SUCCESS;
}

static NTSTATUS wint_connect(struct wint *w)
{
    if (w->kint || !w->has_res)
        return w->kint ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
    uint32_t vector;
    memcpy(&vector, w->res + 8, 4);
    return connect_line(&w->kint, (void *)wint_isr, w, line_of_vector(vector));
}

static void wint_disconnect(struct wint *w)
{
    KeRemoveQueueDpc(&w->k);
    struct kint *k = kint_of(w->kint);
    if (k)
        disconnect(k);
    w->kint = NULL;
}

static MS uint8_t w_InterruptQueueDpcForIsr(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = intr;
    return w && w->o.magic == WOBJ_MAGIC ? KeInsertQueueDpc(&w->k, NULL, NULL) : 0;
}

static MS void wint_work(void *ctx)
{
    struct wint *w = ctx;
    w->work_queued = false;
    if (w->o.magic == WOBJ_MAGIC && w->workitem)
        ((wv2)w->workitem)(w, w->d);
}

static MS uint8_t w_InterruptQueueWorkItemForIsr(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = intr;
    if (!w || w->o.magic != WOBJ_MAGIC || w->work_queued || !w->workitem)
        return 0;
    w->work_queued = true;
    work_queue(2, (void *)wint_work, NULL, w, NULL);
    return 1;
}

static MS uint8_t w_InterruptSynchronize(struct wdf_globals *g, void *intr, void *fn, void *ctx)
{
    (void)g;
    uint32_t flags = hal_irq_save();
    uint8_t r = ((uint8_t(MS *)(void *, void *))fn)(intr, ctx);
    hal_irq_restore(flags);
    return r;
}

static MS void w_InterruptAcquireLock(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = WO(intr, WK_INTERRUPT, struct wint);
    uint32_t flags = hal_irq_save();
    if (w)
        w->lock_flags = flags;
}

static MS uint8_t w_InterruptTryToAcquireLock(struct wdf_globals *g, void *intr)
{
    w_InterruptAcquireLock(g, intr);
    return 1;
}

static MS void w_InterruptReleaseLock(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = WO(intr, WK_INTERRUPT, struct wint);
    hal_irq_restore(w ? w->lock_flags : 0x200);
}

static MS void w_InterruptEnable(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = WO(intr, WK_INTERRUPT, struct wint);
    if (w && !w->enabled && w->kint) {
        if (w->enable)
            ((ws2)w->enable)(w, w->d);
        w->enabled = true;
    }
}

static MS void w_InterruptDisable(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = WO(intr, WK_INTERRUPT, struct wint);
    if (w && w->enabled) {
        if (w->disable)
            ((ws2)w->disable)(w, w->d);
        w->enabled = false;
    }
}

static MS void *w_InterruptWdmGetInterrupt(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = WO(intr, WK_INTERRUPT, struct wint);
    return w ? w->kint : NULL;
}

static MS void *w_InterruptGetDevice(struct wdf_globals *g, void *intr)
{
    (void)g;
    struct wint *w = WO(intr, WK_INTERRUPT, struct wint);
    return w ? w->d : NULL;
}

/* WDF_INTERRUPT_INFO: Size, TargetProcessorSet (16), MessageNumber (28), Vector (32), Irql (36), Mode (40),
   Polarity (44), MessageSignaled (48), ShareDisposition (49), Group (56) */
static MS void w_InterruptGetInfo(struct wdf_globals *g, void *intr, uint8_t *info)
{
    (void)g;
    struct wint *w = WO(intr, WK_INTERRUPT, struct wint);
    if (!w || !info)
        return;
    uint32_t size = *(uint32_t *)info;
    memset(info + 4, 0, MIN(size, 64u) - 4);
    if (!w->has_res)
        return;
    *(uint64_t *)(info + 16) = 1;
    memcpy(info + 32, w->res + 8, 4);
    info[36] = DEVICE_IRQL;
    *(uint32_t *)(info + 40) = (*(uint16_t *)(w->res + 2) & 1) ? 1 : 0; /* Latched, LevelSensitive */
    info[49] = w->res[1];
}

static MS void w_InterruptNothing(struct wdf_globals *g, void *intr)
{
    (void)g, (void)intr;
}

/* ---- resource lists */

static struct wres *reslist_new(struct wdevice *d, const uint8_t *list)
{
    uint32_t n = list ? *(const uint32_t *)(list + 0x10) : 0;
    struct wres *r = wobj_new(d->o.g, WK_RESLIST, sizeof(*r), NULL, &d->o);
    if (!r)
        return NULL;
    r->list = kzalloc(0x14 + 20 * (size_t)MAX(n, 1u));
    if (!r->list) {
        wobj_delete(&r->o);
        return NULL;
    }
    if (list)
        memcpy(r->list, list, 0x14 + 20 * (size_t)n);
    return r;
}

static MS uint32_t w_CmResourceListGetCount(struct wdf_globals *g, void *list)
{
    (void)g;
    struct wres *r = WO(list, WK_RESLIST, struct wres);
    return r ? *(uint32_t *)(r->list + 0x10) : 0;
}

static MS uint8_t *w_CmResourceListGetDescriptor(struct wdf_globals *g, void *list, uint32_t index)
{
    struct wres *r = WO(list, WK_RESLIST, struct wres);
    return r && index < w_CmResourceListGetCount(g, list) ? r->list + 0x14 + 20 * index : NULL;
}

/* ---- file objects */

static struct wfile *wfile_of(struct wdevice *d, const void *fo)
{
    for (struct wobj *c = d ? d->o.children : NULL; c && fo; c = c->next)
        if (c->kind == WK_FILE && ((struct wfile *)c)->fo == fo)
            return (struct wfile *)c;
    return NULL;
}

static MS void *w_FileObjectGetDevice(struct wdf_globals *g, void *file)
{
    (void)g;
    struct wfile *f = WO(file, WK_FILE, struct wfile);
    return f ? f->d : NULL;
}

static MS void *w_FileObjectWdmGetFileObject(struct wdf_globals *g, void *file)
{
    (void)g;
    struct wfile *f = WO(file, WK_FILE, struct wfile);
    return f ? f->fo : NULL;
}

static MS struct ustr *w_FileObjectGetFileName(struct wdf_globals *g, void *file)
{
    (void)g;
    struct wfile *f = WO(file, WK_FILE, struct wfile);
    return f && f->fo ? (struct ustr *)((uint8_t *)f->fo + 0x58) : NULL;
}

static MS uint32_t w_FileObjectGetFlags(struct wdf_globals *g, void *file)
{
    (void)g;
    struct wfile *f = WO(file, WK_FILE, struct wfile);
    return f && f->fo ? *(uint32_t *)((uint8_t *)f->fo + 0x50) : 0;
}

static MS uint64_t w_FileObjectGetInitiatorProcessId(struct wdf_globals *g, void *file)
{
    (void)g, (void)file;
    return caller_pid;
}

/* ---- queues and requests */

static void queue_dispatch(struct wqueue *q, struct wrequest *r);
static void request_complete(struct wrequest *r, NTSTATUS st, uint64_t info);

static void queue_unlink(struct wqueue *q, struct wrequest *r)
{
    if (!q)
        return;
    struct wrequest **p = &q->head, *prev = NULL;
    while (*p && *p != r)
        prev = *p, p = &(*p)->next;
    if (*p) {
        *p = r->next;
        if (q->tail == r)
            q->tail = prev;
        r->next = NULL;
    }
    p = &q->held;
    while (*p && *p != r)
        p = &(*p)->held_next;
    if (*p) {
        *p = r->held_next;
        r->held_next = NULL;
        r->held = false;
    }
}

static void queue_append(struct wqueue *q, struct wrequest *r)
{
    r->q = q;
    r->next = NULL;
    bool was_empty = !q->head;
    if (q->tail)
        q->tail->next = r;
    else
        q->head = r;
    q->tail = r;
    if (q->type == 3 && was_empty && q->ready)
        ((wv2)q->ready)(q, q->ready_ctx);
}

static void queue_hold(struct wqueue *q, struct wrequest *r)
{
    r->q = q;
    r->held = true;
    r->held_next = q->held;
    q->held = r;
}

/* hands a request to the queue's callback for its type */
static void queue_present(struct wqueue *q, struct wrequest *r)
{
    struct stack_loc *s = r->irp->current_stack;
    void *fn = NULL;
    switch (s->major) {
    case IRP_MJ_READ:
        fn = q->io_read;
        break;
    case IRP_MJ_WRITE:
        fn = q->io_write;
        break;
    case IRP_MJ_DEVICE_CONTROL:
        fn = q->io_ioctl;
        break;
    case IRP_MJ_INTERNAL_DEVICE_CONTROL:
        fn = q->io_internal;
        break;
    }
    bool specific = fn != NULL;
    if (!fn)
        fn = q->io_default;
    if (!fn) {
        request_complete(r, STATUS_INVALID_DEVICE_REQUEST, 0);
        return;
    }
    queue_hold(q, r);
    if (q->type == 1)
        q->current = r;
    if (specific && (s->major == IRP_MJ_READ || s->major == IRP_MJ_WRITE))
        ((void(MS *)(void *, void *, size_t))fn)(q, r, (uint32_t)s->params[0]);
    else if (specific)
        ((void(MS *)(void *, void *, size_t, size_t, uint32_t))fn)(q, r, (uint32_t)s->params[0],
                                                                   (uint32_t)s->params[1], (uint32_t)s->params[2]);
    else
        ((wv2)fn)(q, r);
}

static void queue_next(struct wqueue *q)
{
    while (q && q->type == 1 && !q->current && q->head && !q->stopped) {
        struct wrequest *r = q->head;
        q->head = r->next;
        if (!q->head)
            q->tail = NULL;
        r->next = NULL;
        queue_present(q, r);
    }
}

static void queue_dispatch(struct wqueue *q, struct wrequest *r)
{
    struct stack_loc *s = r->irp->current_stack;
    if ((s->major == IRP_MJ_READ || s->major == IRP_MJ_WRITE) && !(uint32_t)s->params[0] && !q->allow_zero) {
        request_complete(r, STATUS_SUCCESS, 0);
        return;
    }
    if (q->type == 3 || q->stopped || (q->type == 1 && q->current)) {
        queue_append(q, r);
        return;
    }
    queue_present(q, r);
}

static void file_gone(struct wdevice *d, const void *fo);

/* completion: the IRP goes back up, a request the framework made for it goes away, a sequential queue moves on */
static void request_complete(struct wrequest *r, NTSTATUS st, uint64_t info)
{
    if (r->done) {
        klog("ntk: kmdf: a request was completed twice");
        return;
    }
    r->done = true;
    r->status = st;
    r->info = info;
    struct wqueue *q = r->q;
    queue_unlink(q, r);
    bool next = q && q->type == 1 && q->current == r;
    if (next)
        q->current = NULL;
    if (r->sync_done) {
        *r->sync_status = st;
        *r->sync_done = true;
    }
    struct irp *irp = r->irp;
    if (irp && (r->from_irp || r->own_irp)) {
        irp->status = st;
        irp->information = info;
        irp->cancel_routine = NULL;
        if (r->from_irp && irp->current_stack->major == IRP_MJ_CREATE && st < 0)
            file_gone(r->d, irp->current_stack->file);
        if (r->from_irp)
            IofCompleteRequest(irp, 0);
    }
    if (r->from_irp)
        wobj_delete(&r->o);
    if (next)
        queue_next(q);
}

static MS void w_RequestCompleteWithInformation(struct wdf_globals *g, void *req, NTSTATUS st, uint64_t info)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (r)
        request_complete(r, st, info);
}

static MS void w_RequestComplete(struct wdf_globals *g, void *req, NTSTATUS st)
{
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (r)
        request_complete(r, st, r->irp ? r->irp->information : r->info);
}

static MS void w_RequestCompleteWithPriorityBoost(struct wdf_globals *g, void *req, NTSTATUS st, int8_t boost)
{
    (void)boost;
    w_RequestComplete(g, req, st);
}

static MS void w_RequestSetInformation(struct wdf_globals *g, void *req, uint64_t info)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (r && r->irp)
        r->irp->information = info;
}

static MS uint64_t w_RequestGetInformation(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    return r && r->irp ? r->irp->information : 0;
}

static MS NTSTATUS w_RequestGetStatus(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    return r ? (r->sent_done ? r->status : r->irp ? r->irp->status : r->status) : STATUS_INVALID_HANDLE;
}

/* WDF_REQUEST_PARAMETERS: Size, MinorFunction (2), Type (4), then the stack location's parameters from 8, with
   lengths widened to size_t */
static MS void w_RequestGetParameters(struct wdf_globals *g, void *req, uint8_t *p)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !p || !r->irp)
        return;
    struct stack_loc *s = r->irp->current_stack;
    memset(p, 0, 40);
    *(uint16_t *)p = 40;
    p[2] = s->minor;
    *(uint32_t *)(p + 4) = s->major;
    memcpy(p + 8, s->params, 32);
    if (s->major == IRP_MJ_READ || s->major == IRP_MJ_WRITE) {
        *(uint64_t *)(p + 8) = (uint32_t)s->params[0];
    } else if (s->major == IRP_MJ_DEVICE_CONTROL || s->major == IRP_MJ_INTERNAL_DEVICE_CONTROL) {
        *(uint64_t *)(p + 8) = (uint32_t)s->params[0];
        *(uint64_t *)(p + 16) = (uint32_t)s->params[1];
        *(uint64_t *)(p + 24) = (uint32_t)s->params[2];
    }
    *(uint32_t *)p = 40;
}

static void *mdl_va(struct mdl *m)
{
    return m ? MmMapLockedPagesSpecifyCache(m, 0, 1, NULL, 0, 0) : NULL;
}

/* the system's copy of a request's buffer, as the device's I/O method and the control code's method say */
static NTSTATUS request_buffer(struct wrequest *r, bool output, void **buf, size_t *len)
{
    struct irp *irp = r->irp;
    if (!irp)
        return STATUS_INVALID_DEVICE_REQUEST;
    struct stack_loc *s = irp->current_stack;
    void *p = NULL;
    size_t n = 0;
    switch (s->major) {
    case IRP_MJ_DEVICE_CONTROL:
    case IRP_MJ_INTERNAL_DEVICE_CONTROL: {
        uint32_t method = (uint32_t)s->params[2] & 3;
        if (method == 3)
            return STATUS_INVALID_DEVICE_REQUEST;
        if (!output) {
            p = irp->system_buffer;
            n = (uint32_t)s->params[1];
        } else {
            p = method == 0 ? irp->system_buffer : mdl_va(irp->mdl);
            n = (uint32_t)s->params[0];
        }
        break;
    }
    case IRP_MJ_READ:
    case IRP_MJ_WRITE: {
        if (output != (s->major == IRP_MJ_READ))
            return STATUS_INVALID_DEVICE_REQUEST;
        uint32_t flags = r->d ? r->d->dev->flags : 0;
        n = (uint32_t)s->params[0];
        if (flags & DO_DIRECT_IO)
            p = mdl_va(irp->mdl);
        else if (flags & DO_BUFFERED_IO)
            p = irp->system_buffer;
        else
            return STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (!n || !p)
        return STATUS_BUFFER_TOO_SMALL;
    *buf = p;
    *len = n;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RequestRetrieveBuffer(void *req, size_t min, void **buf, size_t *len, bool output)
{
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !buf)
        return STATUS_INVALID_PARAMETER;
    void *p = NULL;
    size_t n = 0;
    NTSTATUS st = request_buffer(r, output, &p, &n);
    if (st < 0)
        return st;
    if (n < min)
        return STATUS_BUFFER_TOO_SMALL;
    *buf = p;
    if (len)
        *len = n;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RequestRetrieveInputBuffer(struct wdf_globals *g, void *req, size_t min, void **buf,
                                                size_t *len)
{
    (void)g;
    return w_RequestRetrieveBuffer(req, min, buf, len, false);
}

static MS NTSTATUS w_RequestRetrieveOutputBuffer(struct wdf_globals *g, void *req, size_t min, void **buf,
                                                 size_t *len)
{
    (void)g;
    return w_RequestRetrieveBuffer(req, min, buf, len, true);
}

static NTSTATUS request_memory(struct wdf_globals *g, void *req, void **out, bool output)
{
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    void *p = NULL;
    size_t n = 0;
    NTSTATUS st = r ? request_buffer(r, output, &p, &n) : STATUS_INVALID_PARAMETER;
    if (st < 0)
        return st;
    struct wmem *m = mem_new(g, NULL, &r->o, p, n, false);
    if (!m)
        return STATUS_INSUFFICIENT_RESOURCES;
    *out = m;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RequestRetrieveInputMemory(struct wdf_globals *g, void *req, void **out)
{
    return request_memory(g, req, out, false);
}

static MS NTSTATUS w_RequestRetrieveOutputMemory(struct wdf_globals *g, void *req, void **out)
{
    return request_memory(g, req, out, true);
}

static MS NTSTATUS w_RequestRetrieveWdmMdl(struct wdf_globals *g, void *req, struct mdl **out)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->irp || !r->irp->mdl)
        return STATUS_INVALID_DEVICE_REQUEST;
    *out = r->irp->mdl;
    return STATUS_SUCCESS;
}

/* METHOD_NEITHER and neither-I/O reads and writes: the program's own addresses */
static MS NTSTATUS w_RequestRetrieveUnsafeUserInputBuffer(struct wdf_globals *g, void *req, size_t min,
                                                          void **buf, size_t *len)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->irp)
        return STATUS_INVALID_PARAMETER;
    struct stack_loc *s = r->irp->current_stack;
    void *p;
    size_t n;
    if (s->major == IRP_MJ_DEVICE_CONTROL || s->major == IRP_MJ_INTERNAL_DEVICE_CONTROL)
        p = (void *)(uintptr_t)s->params[3], n = (uint32_t)s->params[1];
    else if (s->major == IRP_MJ_WRITE)
        p = r->irp->user_buffer, n = (uint32_t)s->params[0];
    else
        return STATUS_INVALID_DEVICE_REQUEST;
    if (!n || n < min)
        return STATUS_BUFFER_TOO_SMALL;
    *buf = p;
    if (len)
        *len = n;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RequestRetrieveUnsafeUserOutputBuffer(struct wdf_globals *g, void *req, size_t min,
                                                           void **buf, size_t *len)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->irp)
        return STATUS_INVALID_PARAMETER;
    struct stack_loc *s = r->irp->current_stack;
    size_t n;
    if (s->major == IRP_MJ_DEVICE_CONTROL || s->major == IRP_MJ_INTERNAL_DEVICE_CONTROL || s->major == IRP_MJ_READ)
        n = (uint32_t)s->params[0];
    else
        return STATUS_INVALID_DEVICE_REQUEST;
    if (!n || n < min)
        return STATUS_BUFFER_TOO_SMALL;
    *buf = r->irp->user_buffer;
    if (len)
        *len = n;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RequestProbeAndLock(struct wdf_globals *g, void *req, void *buf, size_t len, void **out)
{
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !buf || !len)
        return STATUS_INVALID_PARAMETER;
    struct wmem *m = mem_new(g, NULL, &r->o, buf, len, false);
    if (!m)
        return STATUS_INSUFFICIENT_RESOURCES;
    *out = m;
    return STATUS_SUCCESS;
}

static MS void *w_RequestGetFileObject(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    return r && r->irp && r->d ? wfile_of(r->d, r->irp->current_stack->file) : NULL;
}

static MS int8_t w_RequestGetRequestorMode(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    return r && r->irp ? r->irp->requestor_mode : 0;
}

static MS uint8_t w_RequestIsFrom32BitProcess(struct wdf_globals *g, void *req)
{
    (void)g, (void)req;
    return caller_32;
}

static MS uint64_t w_RequestGetRequestorProcessId(struct wdf_globals *g, void *req)
{
    (void)g, (void)req;
    return caller_pid;
}

static MS struct irp *w_RequestWdmGetIrp(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    return r ? r->irp : NULL;
}

static MS void *w_RequestGetIoQueue(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    return r ? r->q : NULL;
}

/* the request leaves the driver's hands for another queue */
static MS NTSTATUS w_RequestForwardToIoQueue(struct wdf_globals *g, void *req, void *queue)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    struct wqueue *to = WO(queue, WK_QUEUE, struct wqueue);
    if (!r || !to || r->done || to == r->q)
        return STATUS_INVALID_DEVICE_REQUEST;
    struct wqueue *from = r->q;
    queue_unlink(from, r);
    bool next = from && from->type == 1 && from->current == r;
    if (next)
        from->current = NULL;
    queue_dispatch(to, r);
    if (next)
        queue_next(from);
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RequestRequeue(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->q || r->q->type != 3)
        return STATUS_INVALID_DEVICE_REQUEST;
    struct wqueue *q = r->q;
    queue_unlink(q, r);
    r->next = q->head;
    q->head = r;
    if (!q->tail)
        q->tail = r;
    return STATUS_SUCCESS;
}

static MS void w_RequestStopAcknowledge(struct wdf_globals *g, void *req, uint8_t requeue)
{
    if (requeue)
        w_RequestRequeue(g, req);
}

static MS void wreq_cancel(struct dev_obj *dev, struct irp *irp)
{
    (void)dev;
    struct wrequest *r = irp->driver_context[3];
    if (r && r->o.magic == WOBJ_MAGIC && r->cancel) {
        void *fn = r->cancel;
        r->cancel = NULL;
        ((wv1)fn)(r);
    }
}

static MS NTSTATUS w_RequestMarkCancelableEx(struct wdf_globals *g, void *req, void *fn)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->irp || !fn)
        return STATUS_INVALID_PARAMETER;
    if (r->irp->cancel)
        return STATUS_CANCELLED;
    r->cancel = fn;
    r->irp->driver_context[3] = r;
    r->irp->cancel_routine = (void *)wreq_cancel;
    return STATUS_SUCCESS;
}

static MS void w_RequestMarkCancelable(struct wdf_globals *g, void *req, void *fn)
{
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (w_RequestMarkCancelableEx(g, req, fn) == STATUS_CANCELLED && r)
        ((wv1)fn)(r);
}

static MS NTSTATUS w_RequestUnmarkCancelable(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->irp)
        return STATUS_INVALID_PARAMETER;
    bool was = r->cancel != NULL;
    r->cancel = NULL;
    r->irp->cancel_routine = NULL;
    return was || !r->irp->cancel ? STATUS_SUCCESS : STATUS_CANCELLED;
}

static MS uint8_t w_RequestIsCanceled(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    return r && r->irp ? r->irp->cancel : 0;
}

static MS uint8_t w_No(struct wdf_globals *g, void *h)
{
    (void)g, (void)h;
    return 0;
}

static MS void w_RequestSetCompletionRoutine(struct wdf_globals *g, void *req, void *fn, void *ctx)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (r)
        r->completion = fn, r->completion_ctx = ctx;
}

static MS void w_RequestGetCompletionParams(struct wdf_globals *g, void *req, uint8_t *p)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (r && p)
        memcpy(p, r->completion_params, sizeof(r->completion_params));
}

static MS void w_RequestFormatRequestUsingCurrentType(struct wdf_globals *g, void *req)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->irp || r->irp->current_location <= 1)
        return;
    struct stack_loc *s = r->irp->current_stack, *n = s - 1;
    *n = *s;
    n->completion = n->context = NULL;
    n->control = 0;
    r->formatted = true;
}

static MS void w_RequestWdmFormatUsingStackLocation(struct wdf_globals *g, void *req, const struct stack_loc *src)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->irp || !src || r->irp->current_location <= 1)
        return;
    struct stack_loc *n = r->irp->current_stack - 1;
    *n = *src;
    n->completion = n->context = NULL;
    n->control = 0;
    r->formatted = true;
}

/* WDF_REQUEST_COMPLETION_PARAMS: Size, Type (4), IoStatus (8), Parameters (24) */
static MS NTSTATUS wreq_sent(struct dev_obj *dev, struct irp *irp, void *ctx)
{
    (void)dev;
    struct wrequest *r = ctx;
    r->status = irp->status;
    r->info = irp->information;
    r->sent_done = true;
    uint8_t *p = r->completion_params;
    memset(p, 0, sizeof(r->completion_params));
    *(uint32_t *)p = sizeof(r->completion_params);
    struct stack_loc *s = irp->current_location <= irp->stack_count ? irp->current_stack : NULL;
    *(uint32_t *)(p + 4) = s ? s->major : 0;
    *(int64_t *)(p + 8) = irp->status;
    *(uint64_t *)(p + 16) = irp->information;
    if (r->sync_send)
        return STATUS_MORE_PROCESSING_REQUIRED;
    if (r->completion) {
        ((void(MS *)(void *, void *, void *, void *))r->completion)(r, r->target, p, r->completion_ctx);
        return STATUS_MORE_PROCESSING_REQUIRED;
    }
    if (r->from_irp) { /* nobody to tell: it finishes on its way up */
        r->done = true;
        queue_unlink(r->q, r);
        wobj_delete(&r->o);
    }
    return STATUS_SUCCESS;
}

/* WDF_REQUEST_SEND_OPTIONS: Size, Flags (4: 1 timeout, 2 synchronous, 4 ignore target state, 8 send and forget),
   Timeout (8) */
static MS uint8_t w_RequestSend(struct wdf_globals *g, void *req, void *target, const uint8_t *options)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    struct wtarget *t = WO(target, WK_TARGET, struct wtarget);
    if (!r || !t || !t->dev || !r->irp)
        return 0;
    uint32_t flags = options ? *(const uint32_t *)(options + 4) : 0;
    struct irp *irp = r->irp;
    if (flags & 8) { /* send and forget: the request is no longer the framework's */
        if (!r->from_irp)
            return 0;
        r->done = true;
        struct wqueue *q = r->q;
        queue_unlink(q, r);
        bool next = q && q->type == 1 && q->current == r;
        if (next)
            q->current = NULL;
        NTSTATUS *ss = r->sync_status;
        bool *sd = r->sync_done;
        wobj_delete(&r->o);
        irp->current_location++;
        irp->current_stack++;
        NTSTATUS st = IofCallDriver(t->dev, irp);
        if (sd)
            *ss = st, *sd = true;
        if (next)
            queue_next(q);
        return 1;
    }
    if (irp->current_location <= 1)
        return 0;
    if (!r->formatted)
        w_RequestFormatRequestUsingCurrentType(g, req);
    r->target = t;
    r->sent_done = false;
    r->sync_send = (flags & 2) != 0;
    IoSetCompletionRoutineEx(t->dev, irp, (void *)wreq_sent, r, 1, 1, 1);
    r->formatted = false;
    IofCallDriver(t->dev, irp);
    if (r->sync_send) {
        uint64_t ms = 5000;
        if ((flags & 1) && options && *(const int64_t *)(options + 8) < 0)
            ms = (uint64_t)(-*(const int64_t *)(options + 8)) / 10000u + 1;
        if (!wait_flag(&r->sent_done, (int)MIN(ms, 60000ull))) {
            r->status = STATUS_TIMEOUT;
            return 1;
        }
    }
    return 1;
}

static MS void *w_DeviceGetIoTarget(struct wdf_globals *g, void *device);

/* WdfRequestCreate: a request of the driver's own, with an IRP for the target's stack */
static MS NTSTATUS w_RequestCreate(struct wdf_globals *g, const uint8_t *attrs, void *target, void **out)
{
    struct wtarget *t = target ? WO(target, WK_TARGET, struct wtarget) : NULL;
    int8_t stacks = (int8_t)((t && t->dev ? top_of(t->dev)->stack_size : 1) + 1);
    struct irp *irp = IoAllocateIrp(stacks, 0);
    struct wrequest *r = irp ? wobj_new(g, WK_REQUEST, sizeof(*r), attrs, NULL) : NULL;
    if (!r) {
        kfree(irp);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    irp->current_location--, irp->current_stack--; /* a location of its own, as the framework's are */
    r->irp = irp;
    r->own_irp = true;
    r->status = STATUS_SUCCESS;
    *out = r;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_RequestReuse(struct wdf_globals *g, void *req, const uint8_t *params)
{
    (void)g;
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!r || !r->own_irp)
        return STATUS_INVALID_DEVICE_REQUEST;
    int8_t stacks = r->irp->stack_count;
    irp_init(r->irp, stacks);
    r->irp->current_location--, r->irp->current_stack--;
    r->irp->status = params ? *(const NTSTATUS *)(params + 8) : STATUS_SUCCESS;
    r->done = r->sent_done = r->formatted = false;
    r->completion = NULL;
    return STATUS_SUCCESS;
}

/* WDF_IO_QUEUE_CONFIG: Size, DispatchType (4), PowerManaged (8), AllowZeroLengthRequests (12), DefaultQueue (13),
   EvtIoDefault (16), Read, Write, DeviceControl, InternalDeviceControl, Stop, Resume, CanceledOnQueue (72) */
static MS NTSTATUS w_IoQueueCreate(struct wdf_globals *g, void *device, const uint8_t *config, const uint8_t *attrs,
                                   void **out)
{
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (!d || !config)
        return STATUS_INVALID_PARAMETER;
    int type = *(const int32_t *)(config + 4);
    bool def = config[13];
    if (type < 1 || type > 3 || (def && d->def_queue))
        return STATUS_INVALID_PARAMETER;
    struct wqueue *q = wobj_new(g, WK_QUEUE, sizeof(*q), attrs, &d->o);
    if (!q)
        return STATUS_INSUFFICIENT_RESOURCES;
    q->d = d;
    q->type = type;
    q->allow_zero = config[12];
    void *const *fn = (void *const *)(config + 16);
    q->io_default = fn[0], q->io_read = fn[1], q->io_write = fn[2], q->io_ioctl = fn[3], q->io_internal = fn[4];
    q->io_stop = fn[5], q->io_resume = fn[6], q->io_canceled = fn[7];
    if (def)
        d->def_queue = q;
    if (out)
        *out = q;
    return STATUS_SUCCESS;
}

static MS void *w_IoQueueGetDevice(struct wdf_globals *g, void *queue)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    return q ? q->d : NULL;
}

static MS NTSTATUS w_IoQueueRetrieveNextRequest(struct wdf_globals *g, void *queue, void **out)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    if (!q || !out)
        return STATUS_INVALID_PARAMETER;
    if (q->type != 3)
        return STATUS_INVALID_DEVICE_REQUEST;
    struct wrequest *r = q->head;
    if (!r)
        return STATUS_NO_MORE_ENTRIES;
    q->head = r->next;
    if (!q->head)
        q->tail = NULL;
    r->next = NULL;
    queue_hold(q, r);
    *out = r;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_IoQueueRetrieveRequestByFileObject(struct wdf_globals *g, void *queue, void *file, void **out)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    struct wfile *f = WO(file, WK_FILE, struct wfile);
    if (!q || !f || q->type != 3)
        return STATUS_INVALID_PARAMETER;
    for (struct wrequest *r = q->head; r; r = r->next)
        if (r->irp && r->irp->current_stack->file == f->fo) {
            queue_unlink(q, r);
            queue_hold(q, r);
            *out = r;
            return STATUS_SUCCESS;
        }
    return STATUS_NO_MORE_ENTRIES;
}

/* a look along a manual queue: the request after found that matches the file, referenced for the driver */
static MS NTSTATUS w_IoQueueFindRequest(struct wdf_globals *g, void *queue, void *found, void *file, uint8_t *params,
                                        void **out)
{
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    struct wfile *f = file ? WO(file, WK_FILE, struct wfile) : NULL;
    if (!q || !out)
        return STATUS_INVALID_PARAMETER;
    struct wrequest *r = q->head;
    if (found) {
        while (r && r != found)
            r = r->next;
        if (!r)
            return STATUS_NOT_FOUND;
        r = r->next;
    }
    for (; r; r = r->next)
        if (!f || (r->irp && r->irp->current_stack->file == f->fo)) {
            r->o.refs++;
            if (params)
                w_RequestGetParameters(g, r, params);
            *out = r;
            return STATUS_SUCCESS;
        }
    return STATUS_NO_MORE_ENTRIES;
}

static MS NTSTATUS w_IoQueueRetrieveFoundRequest(struct wdf_globals *g, void *queue, void *found, void **out)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    struct wrequest *r = q ? q->head : NULL;
    while (r && r != found)
        r = r->next;
    if (!r)
        return STATUS_NOT_FOUND;
    queue_unlink(q, r);
    queue_hold(q, r);
    *out = r;
    return STATUS_SUCCESS;
}

/* WDF_IO_QUEUE_STATE: WdfIoQueueAcceptRequests 1, DispatchRequests 2, NoRequests 4, DriverNoRequests 8 */
static MS uint32_t w_IoQueueGetState(struct wdf_globals *g, void *queue, uint32_t *waiting, uint32_t *driver)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    uint32_t w = 0, h = 0;
    for (struct wrequest *r = q ? q->head : NULL; r; r = r->next)
        w++;
    for (struct wrequest *r = q ? q->held : NULL; r; r = r->held_next)
        h++;
    if (waiting)
        *waiting = w;
    if (driver)
        *driver = h;
    return (q && !q->stopped ? 3u : 1u) | (w ? 0 : 4u) | (h ? 0 : 8u);
}

static MS void w_IoQueueStart(struct wdf_globals *g, void *queue)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    if (!q)
        return;
    q->stopped = false;
    if (q->type == 2)
        while (q->head) {
            struct wrequest *r = q->head;
            q->head = r->next;
            if (!q->head)
                q->tail = NULL;
            r->next = NULL;
            queue_present(q, r);
        }
    queue_next(q);
}

static MS void w_IoQueueStopSynchronously(struct wdf_globals *g, void *queue)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    if (q)
        q->stopped = true;
}

static MS void w_IoQueueStop(struct wdf_globals *g, void *queue, void *fn, void *ctx)
{
    w_IoQueueStopSynchronously(g, queue);
    if (fn)
        ((wv2)fn)(queue, ctx);
}

/* the requests still waiting go back cancelled; those the driver holds are its to finish */
static void queue_purge(struct wqueue *q)
{
    while (q->head) {
        struct wrequest *r = q->head;
        if (q->io_canceled) {
            queue_unlink(q, r);
            queue_hold(q, r);
            ((wv2)q->io_canceled)(q, r);
            if (r->o.magic == WOBJ_MAGIC && !r->done && r->held && r->q == q)
                request_complete(r, STATUS_CANCELLED, 0);
        } else {
            request_complete(r, STATUS_CANCELLED, 0);
        }
    }
}

static MS void w_IoQueuePurgeSynchronously(struct wdf_globals *g, void *queue)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    if (q)
        q->stopped = true, queue_purge(q);
}

static MS void w_IoQueuePurge(struct wdf_globals *g, void *queue, void *fn, void *ctx)
{
    w_IoQueuePurgeSynchronously(g, queue);
    if (fn)
        ((wv2)fn)(queue, ctx);
}

static MS void w_IoQueueDrainSynchronously(struct wdf_globals *g, void *queue)
{
    w_IoQueueStopSynchronously(g, queue);
}

static MS void w_IoQueueDrain(struct wdf_globals *g, void *queue, void *fn, void *ctx)
{
    w_IoQueueStop(g, queue, fn, ctx);
}

static MS NTSTATUS w_IoQueueReadyNotify(struct wdf_globals *g, void *queue, void *fn, void *ctx)
{
    (void)g;
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    if (!q || q->type != 3)
        return STATUS_INVALID_PARAMETER;
    q->ready = fn;
    q->ready_ctx = ctx;
    if (fn && q->head)
        ((wv2)fn)(q, ctx);
    return STATUS_SUCCESS;
}

/* ---- devices */

struct winit { /* WDFDEVICE_INIT: opaque to the driver */
    struct wdf_globals *g;
    struct dev_obj *pdo;
    bool control, filter, exclusive, taken;
    uint32_t type, chars, io_type;
    struct ustr *name;
    uint8_t pnp[144], file_cfg[40], file_attrs[56], req_attrs[56];
    void *preprocess, *in_caller;
    uint8_t pre_major;
};

static MS void w_DeviceInitFree(struct wdf_globals *g, struct winit *init)
{
    (void)g;
    if (init) {
        kfree(init->name);
        kfree(init);
    }
}

static MS void w_DeviceInitSetPnpPowerEventCallbacks(struct wdf_globals *g, struct winit *init, const uint8_t *cb)
{
    (void)g;
    if (init && cb)
        memcpy(init->pnp, cb, MIN(*(const uint32_t *)cb, (uint32_t)sizeof(init->pnp)));
}

static MS void w_DeviceInitSetIoType(struct wdf_globals *g, struct winit *init, int type)
{
    (void)g;
    if (init)
        init->io_type = (uint32_t)type;
}

/* WDF_IO_TYPE_CONFIG: Size, ReadWriteIoType (4), DeviceControlIoType (8), DirectTransferThreshold */
static MS void w_DeviceInitSetIoTypeEx(struct wdf_globals *g, struct winit *init, const uint8_t *cfg)
{
    (void)g;
    if (init && cfg)
        init->io_type = *(const uint32_t *)(cfg + 4);
}

static MS void w_DeviceInitSetExclusive(struct wdf_globals *g, struct winit *init, uint8_t on)
{
    (void)g;
    if (init)
        init->exclusive = on;
}

static MS void w_DeviceInitSetDeviceType(struct wdf_globals *g, struct winit *init, uint32_t type)
{
    (void)g;
    if (init)
        init->type = type;
}

static MS NTSTATUS w_DeviceInitAssignName(struct wdf_globals *g, struct winit *init, const struct ustr *name)
{
    (void)g;
    if (!init)
        return STATUS_INVALID_PARAMETER;
    kfree(init->name);
    init->name = name ? ustr_dup(name) : NULL;
    return !name || init->name ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static MS void w_DeviceInitSetCharacteristics(struct wdf_globals *g, struct winit *init, uint32_t chars,
                                              uint8_t or_in)
{
    (void)g;
    if (init)
        init->chars = or_in ? init->chars | chars : chars;
}

/* WDF_FILEOBJECT_CONFIG: Size, EvtDeviceFileCreate (8), EvtFileClose (16), EvtFileCleanup (24),
   AutoForwardCleanupClose (32), FileObjectClass (36) */
static MS void w_DeviceInitSetFileObjectConfig(struct wdf_globals *g, struct winit *init, const uint8_t *cfg,
                                               const uint8_t *attrs)
{
    (void)g;
    if (!init)
        return;
    if (cfg)
        memcpy(init->file_cfg, cfg, MIN(*(const uint32_t *)cfg, (uint32_t)sizeof(init->file_cfg)));
    if (attrs && *(const uint32_t *)attrs)
        memcpy(init->file_attrs, attrs, sizeof(init->file_attrs));
}

static MS void w_DeviceInitSetRequestAttributes(struct wdf_globals *g, struct winit *init, const uint8_t *attrs)
{
    (void)g;
    if (init && attrs && *(const uint32_t *)attrs)
        memcpy(init->req_attrs, attrs, sizeof(init->req_attrs));
}

static MS NTSTATUS w_DeviceInitAssignWdmIrpPreprocessCallback(struct wdf_globals *g, struct winit *init, void *fn,
                                                             uint8_t major, const uint8_t *minors, uint32_t n)
{
    (void)g, (void)minors, (void)n;
    if (!init || !fn || major >= IRP_MJ_COUNT)
        return STATUS_INVALID_PARAMETER;
    init->preprocess = fn;
    init->pre_major = major;
    return STATUS_SUCCESS;
}

static MS void w_DeviceInitSetIoInCallerContextCallback(struct wdf_globals *g, struct winit *init, void *fn)
{
    (void)g;
    if (init)
        init->in_caller = fn;
}

static MS void w_DeviceInitIgnore(struct wdf_globals *g, struct winit *init, uint64_t a)
{
    (void)g, (void)init, (void)a;
}

static MS NTSTATUS w_DeviceInitOk(struct wdf_globals *g, struct winit *init, void *a)
{
    (void)g, (void)init, (void)a;
    return STATUS_SUCCESS;
}

static MS struct winit *w_ControlDeviceInitAllocate(struct wdf_globals *g, void *driver, const struct ustr *sddl)
{
    (void)driver, (void)sddl;
    struct winit *init = kzalloc(sizeof(*init));
    if (!init)
        return NULL;
    init->g = g;
    init->control = true;
    init->type = 0x22; /* FILE_DEVICE_UNKNOWN */
    init->io_type = 2;
    return init;
}

static MS struct dev_obj *w_FdoInitWdmGetPhysicalDevice(struct wdf_globals *g, struct winit *init)
{
    (void)g;
    return init ? init->pdo : NULL;
}

static MS void w_FdoInitSetFilter(struct wdf_globals *g, struct winit *init)
{
    (void)g;
    if (init)
        init->filter = true;
}

static MS NTSTATUS wdf_add_device(struct drv_obj *obj, struct dev_obj *pdo)
{
    struct wdf_globals *g = client_of(obj);
    if (!g || !g->drv || !g->drv->add)
        return STATUS_INVALID_DEVICE_REQUEST;
    struct winit *init = kzalloc(sizeof(*init));
    if (!init)
        return STATUS_INSUFFICIENT_RESOURCES;
    init->g = g;
    init->pdo = pdo;
    init->type = pdo->device_type ? pdo->device_type : 0x22;
    init->io_type = 2;
    NTSTATUS st = ((ws2)g->drv->add)(g->drv, init);
    if (st < 0)
        klog("ntk: kmdf: %s: EvtDriverDeviceAdd failed: %x", g->name, (uint32_t)st);
    w_DeviceInitFree(g, init); /* a Plug and Play init is the framework's, whether WdfDeviceCreate took it or not */
    return st;
}

static void device_teardown(struct wdevice *d);

static MS NTSTATUS w_DeviceCreate(struct wdf_globals *g, struct winit **pinit, const uint8_t *attrs, void **out)
{
    struct winit *init = pinit ? *pinit : NULL;
    if (!init || !g->drv || init->taken)
        return STATUS_INVALID_PARAMETER;
    char name[64];
    if (init->name)
        narrow(init->name, name, sizeof(name));
    else
        ksnprintf(name, sizeof(name), "\\Device\\WdfDevice%04d", ++wdf_devices_named);
    struct ustr *uname = widen(name);
    struct dev_obj *dev = NULL;
    NTSTATUS st = uname ? IoCreateDevice(g->obj, 16, uname, init->type, init->chars, init->exclusive, &dev)
                        : STATUS_INSUFFICIENT_RESOURCES;
    kfree(uname);
    if (st < 0)
        return st;
    struct wdevice *d = wobj_new(g, WK_DEVICE, sizeof(*d), attrs, init->control ? &g->drv->o : NULL);
    if (!d) {
        IoDeleteDevice(dev);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (!init->control) { /* a Plug and Play device belongs to its stack, not to the driver object */
        wobj_unlink(&d->o);
    }
    ((void **)dev->extension)[0] = (void *)(uintptr_t)WDEV_MAGIC;
    ((void **)dev->extension)[1] = d;
    d->dev = dev;
    d->pdo = init->pdo;
    d->control = init->control;
    d->filter = init->filter;
    str_copy(d->name, name, sizeof(d->name));
    memcpy(d->pnp, init->pnp, sizeof(d->pnp));
    memcpy(d->file_cfg, init->file_cfg, sizeof(d->file_cfg));
    memcpy(d->file_attrs, init->file_attrs, sizeof(d->file_attrs));
    memcpy(d->req_attrs, init->req_attrs, sizeof(d->req_attrs));
    d->preprocess = init->preprocess;
    d->pre_major = init->pre_major;
    d->in_caller = init->in_caller;
    dev->flags |= init->io_type == 3 ? DO_DIRECT_IO : init->io_type == 2 ? DO_BUFFERED_IO : 0;
    if (!init->control) {
        d->lower = IoAttachDeviceToDeviceStack(dev, init->pdo);
        if (!d->lower) {
            device_teardown(d);
            wobj_delete(&d->o);
            return STATUS_INVALID_DEVICE_STATE;
        }
        dev->flags &= ~0x80u; /* DO_DEVICE_INITIALIZING: the framework clears it after EvtDriverDeviceAdd */
        dev->flags |= d->lower->flags & 0x2000u; /* DO_POWER_PAGABLE */
    }
    /* a control device's init is freed here; a Plug and Play one when EvtDriverDeviceAdd returns */
    if (init->control)
        w_DeviceInitFree(g, init);
    else
        init->taken = true;
    *pinit = NULL;
    if (out)
        *out = d;
    return STATUS_SUCCESS;
}

static MS void w_ControlFinishInitializing(struct wdf_globals *g, void *device)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (d)
        d->dev->flags &= ~0x80u;
}

static MS void *w_WdmDeviceGetWdfDeviceHandle(struct wdf_globals *g, struct dev_obj *dev)
{
    (void)g;
    return wdev_of(dev);
}

static MS struct dev_obj *w_DeviceWdmGetDeviceObject(struct wdf_globals *g, void *device)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d ? d->dev : NULL;
}

static MS struct dev_obj *w_DeviceWdmGetAttachedDevice(struct wdf_globals *g, void *device)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d ? d->lower : NULL;
}

static MS struct dev_obj *w_DeviceWdmGetPhysicalDevice(struct wdf_globals *g, void *device)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d ? d->pdo : NULL;
}

static MS void *w_DeviceGetDriver(struct wdf_globals *g, void *device)
{
    (void)device;
    return g->driver;
}

static MS NTSTATUS w_DeviceRetrieveDeviceName(struct wdf_globals *g, void *device, void *string)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    struct wstring *s = WO(string, WK_STRING, struct wstring);
    return d && s ? string_set(s, d->name) : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS w_DeviceCreateSymbolicLink(struct wdf_globals *g, void *device, const struct ustr *link)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (!d || !link || d->nlinks >= 4)
        return STATUS_INVALID_PARAMETER;
    struct ustr *target = widen(d->name), *copy = ustr_dup(link);
    NTSTATUS st = target && copy ? IoCreateSymbolicLink(link, target) : STATUS_INSUFFICIENT_RESOURCES;
    kfree(target);
    if (st < 0) {
        kfree(copy);
        return st;
    }
    d->links[d->nlinks++] = *copy; /* its buffer is the tail of copy's block, freed at teardown */
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_DeviceCreateDeviceInterface(struct wdf_globals *g, void *device, const uint8_t *guid,
                                                 const struct ustr *ref)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (!d || !guid || d->control || d->nifaces >= 4)
        return STATUS_INVALID_DEVICE_REQUEST;
    struct ustr link = {0};
    NTSTATUS st = IoRegisterDeviceInterface(d->pdo, guid, ref, &link);
    if (st < 0)
        return st;
    d->ifaces[d->nifaces++] = link;
    if (d->started)
        IoSetDeviceInterfaceState(&link, 1);
    return STATUS_SUCCESS;
}

static int iface_index(struct wdevice *d, const uint8_t *guid)
{
    for (int i = 0; i < d->nifaces; i++) {
        char l[200];
        uint8_t gl[16];
        narrow(&d->ifaces[i], l, sizeof(l));
        if (guid_of_link(l, gl) && !memcmp(gl, guid, 16))
            return i;
    }
    return -1;
}

static MS void w_DeviceSetDeviceInterfaceState(struct wdf_globals *g, void *device, const uint8_t *guid,
                                               const struct ustr *ref, uint8_t on)
{
    (void)g, (void)ref;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    int i = d && guid ? iface_index(d, guid) : -1;
    if (i >= 0)
        IoSetDeviceInterfaceState(&d->ifaces[i], on);
}

static MS NTSTATUS w_DeviceSetDeviceInterfaceStateEx(struct wdf_globals *g, void *device, const uint8_t *guid,
                                                     const struct ustr *ref, uint8_t on)
{
    w_DeviceSetDeviceInterfaceState(g, device, guid, ref, on);
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_DeviceRetrieveDeviceInterfaceString(struct wdf_globals *g, void *device, const uint8_t *guid,
                                                         const struct ustr *ref, void *string)
{
    (void)g, (void)ref;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    struct wstring *s = WO(string, WK_STRING, struct wstring);
    int i = d && guid ? iface_index(d, guid) : -1;
    if (i < 0 || !s)
        return STATUS_INVALID_DEVICE_REQUEST;
    return string_set_u(s, &d->ifaces[i]);
}

static MS NTSTATUS w_DeviceQueryProperty(struct wdf_globals *g, void *device, uint32_t prop, uint32_t len,
                                         void *buf, uint32_t *result)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d && d->pdo ? IoGetDeviceProperty(d->pdo, prop, len, buf, result) : STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS property_memory(struct wdf_globals *g, struct dev_obj *pdo, uint32_t prop, const uint8_t *attrs,
                                void **out)
{
    uint32_t need = 0;
    if (!pdo)
        return STATUS_INVALID_DEVICE_REQUEST;
    NTSTATUS st = IoGetDeviceProperty(pdo, prop, 0, NULL, &need);
    if (!need)
        return st < 0 ? st : STATUS_INVALID_DEVICE_REQUEST;
    void *mem = NULL, *buf = NULL;
    st = w_MemoryCreate(g, attrs, 0, 0, need, &mem, &buf);
    if (st < 0)
        return st;
    st = IoGetDeviceProperty(pdo, prop, need, buf, &need);
    if (st < 0) {
        wobj_delete(mem);
        return st;
    }
    *out = mem;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_DeviceAllocAndQueryProperty(struct wdf_globals *g, void *device, uint32_t prop, int pool,
                                                 const uint8_t *attrs, void **out)
{
    (void)pool;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d ? property_memory(g, d->pdo, prop, attrs, out) : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS w_FdoInitQueryProperty(struct wdf_globals *g, struct winit *init, uint32_t prop, uint32_t len,
                                          void *buf, uint32_t *result)
{
    (void)g;
    return init && init->pdo ? IoGetDeviceProperty(init->pdo, prop, len, buf, result)
                             : STATUS_INVALID_DEVICE_REQUEST;
}

static MS NTSTATUS w_FdoInitAllocAndQueryProperty(struct wdf_globals *g, struct winit *init, uint32_t prop,
                                                  int pool, const uint8_t *attrs, void **out)
{
    (void)pool;
    return init ? property_memory(g, init->pdo, prop, attrs, out) : STATUS_INVALID_PARAMETER;
}

/* PLUGPLAY_REGKEY_DEVICE (1): the device's hardware key; PLUGPLAY_REGKEY_DRIVER (2): the driver's */
static NTSTATUS device_key(struct wdf_globals *g, struct dev_obj *pdo, uint32_t type, const uint8_t *attrs,
                           void **out)
{
    char path[REG_PATH], inst[128];
    struct pnp_dev *p = pnp_of(pdo);
    if ((type & 1) && p && w32_dev_instance(p->index, inst, sizeof(inst)))
        ksnprintf(path, sizeof(path), "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\%s\\Device Parameters", inst);
    else if (type & 2) {
        char base[REG_PATH];
        driver_key(g, base, sizeof(base));
        ksnprintf(path, sizeof(path), "%s\\Parameters", base);
    } else
        return STATUS_INVALID_DEVICE_REQUEST;
    return key_object(g, attrs, path, true, out);
}

static MS NTSTATUS w_DeviceOpenRegistryKey(struct wdf_globals *g, void *device, uint32_t type, uint32_t access,
                                           const uint8_t *attrs, void **out)
{
    (void)access;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d ? device_key(g, d->pdo, type, attrs, out) : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS w_FdoInitOpenRegistryKey(struct wdf_globals *g, struct winit *init, uint32_t type,
                                            uint32_t access, const uint8_t *attrs, void **out)
{
    (void)access;
    return init ? device_key(g, init->pdo, type, attrs, out) : STATUS_INVALID_PARAMETER;
}

static MS void w_DeviceSetCharacteristics(struct wdf_globals *g, void *device, uint32_t chars)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (d)
        d->dev->characteristics = chars;
}

static MS uint32_t w_DeviceGetCharacteristics(struct wdf_globals *g, void *device)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d ? d->dev->characteristics : 0;
}

static MS void w_DeviceSetFailed(struct wdf_globals *g, void *device, int action)
{
    (void)device;
    klog("ntk: kmdf: %s reports its device failed (action %d)", g->name, action);
}

static MS void *w_DeviceGetDefaultQueue(struct wdf_globals *g, void *device)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return d ? d->def_queue : NULL;
}

static MS NTSTATUS w_DeviceConfigureRequestDispatching(struct wdf_globals *g, void *device, void *queue, int type)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    struct wqueue *q = WO(queue, WK_QUEUE, struct wqueue);
    if (!d || !q || type < 0 || type >= IRP_MJ_COUNT)
        return STATUS_INVALID_PARAMETER;
    d->dispatch[type] = q;
    return STATUS_SUCCESS;
}

static MS void *w_DeviceGetFileObject(struct wdf_globals *g, void *device, void *fo)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    return wfile_of(d, fo);
}

static struct wqueue *queue_for(struct wdevice *d, uint8_t major)
{
    return d->dispatch[major] ? d->dispatch[major] : d->def_queue;
}

/* after EvtIoInCallerContext: the request goes on to the queues */
static MS NTSTATUS w_DeviceEnqueueRequest(struct wdf_globals *g, void *device, void *req)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    struct wrequest *r = WO(req, WK_REQUEST, struct wrequest);
    if (!d || !r || !r->irp)
        return STATUS_INVALID_PARAMETER;
    struct wqueue *q = queue_for(d, r->irp->current_stack->major);
    if (!q)
        return STATUS_INVALID_DEVICE_REQUEST;
    queue_dispatch(q, r);
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_DeviceWdmDispatchPreprocessedIrp(struct wdf_globals *g, void *device, struct irp *irp)
{
    (void)g;
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (!d || !irp)
        return STATUS_INVALID_PARAMETER;
    d->preprocessed = irp; /* the driver skipped its location, as for IoCallDriver to itself */
    return IofCallDriver(d->dev, irp);
}

static MS void *w_DeviceGetIoTarget(struct wdf_globals *g, void *device)
{
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (!d || !d->lower)
        return NULL;
    if (!d->target) {
        struct wtarget *t = wobj_new(g, WK_TARGET, sizeof(*t), NULL, &d->o);
        if (!t)
            return NULL;
        t->d = d;
        t->dev = d->lower;
        d->target = &t->o;
    }
    return d->target;
}

static MS void *w_IoTargetGetDevice(struct wdf_globals *g, void *target)
{
    (void)g;
    struct wtarget *t = WO(target, WK_TARGET, struct wtarget);
    return t ? t->d : NULL;
}

static MS struct dev_obj *w_IoTargetWdmGetTargetDeviceObject(struct wdf_globals *g, void *target)
{
    (void)g;
    struct wtarget *t = WO(target, WK_TARGET, struct wtarget);
    return t ? t->dev : NULL;
}

/* WDF_MEMORY_DESCRIPTOR: Type (1 buffer, 2 MDL, 3 handle), then Buffer and Length, or Memory and Offsets */
static bool memory_desc(const uint8_t *m, void **buf, uint32_t *len)
{
    *buf = NULL, *len = 0;
    if (!m)
        return true;
    int type = *(const int32_t *)m;
    if (type == 1) {
        *buf = *(void *const *)(m + 8);
        *len = *(const uint32_t *)(m + 16);
        return true;
    }
    if (type == 3) {
        struct wmem *mem = wo(*(void *const *)(m + 8), WK_MEMORY) ? *(struct wmem *const *)(m + 8) : NULL;
        const size_t *off = *(const size_t *const *)(m + 16);
        if (!mem)
            return false;
        size_t o = off ? off[0] : 0, n = off && off[1] ? off[1] : mem->size - o;
        if (o > mem->size || n > mem->size - o)
            return false;
        *buf = mem->buf + o;
        *len = (uint32_t)n;
        return true;
    }
    return false;
}

static MS NTSTATUS w_IoTargetSendIoctl(void *target, uint32_t code, const uint8_t *in, const uint8_t *out,
                                       uint64_t *bytes, bool internal)
{
    struct wtarget *t = WO(target, WK_TARGET, struct wtarget);
    void *ib, *ob;
    uint32_t il, ol;
    if (!t || !t->dev || !memory_desc(in, &ib, &il) || !memory_desc(out, &ob, &ol))
        return STATUS_INVALID_PARAMETER;
    struct dispatcher_header done = {0};
    int64_t iosb[2] = {STATUS_PENDING, 0};
    struct irp *irp = IoBuildDeviceIoControlRequest(code, t->dev, ib, il, ob, ol, internal, &done, iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS st = IofCallDriver(t->dev, irp);
    if (st == STATUS_PENDING)
        wait_flag((volatile bool *)&done.signal, 5000);
    if (st == STATUS_PENDING && !done.signal)
        return STATUS_TIMEOUT;
    if (bytes)
        *bytes = (uint64_t)iosb[1];
    return (NTSTATUS)iosb[0];
}

static MS NTSTATUS w_IoTargetSendIoctlSynchronously(struct wdf_globals *g, void *target, void *req, uint32_t code,
                                                    const uint8_t *in, const uint8_t *out, const uint8_t *options,
                                                    uint64_t *bytes)
{
    (void)g, (void)req, (void)options;
    return w_IoTargetSendIoctl(target, code, in, out, bytes, false);
}

static MS NTSTATUS w_IoTargetSendInternalIoctlSynchronously(struct wdf_globals *g, void *target, void *req,
                                                            uint32_t code, const uint8_t *in, const uint8_t *out,
                                                            const uint8_t *options, uint64_t *bytes)
{
    (void)g, (void)req, (void)options;
    return w_IoTargetSendIoctl(target, code, in, out, bytes, true);
}

/* ---- DMA */

/* WDF_DMA_ENABLER_CONFIG: Size, Profile (4: 1 packet, 2 scatter/gather, 3/4 their 64-bit forms, 6 duplex),
   MaximumLength (8) */
static MS NTSTATUS w_DmaEnablerCreate(struct wdf_globals *g, void *device, const uint8_t *config,
                                      const uint8_t *attrs, void **out)
{
    struct wdevice *d = WO(device, WK_DEVICE, struct wdevice);
    if (!d || !config || !d->pdo)
        return STATUS_INVALID_PARAMETER;
    int profile = *(const int32_t *)(config + 4);
    size_t max = *(const size_t *)(config + 8);
    uint8_t desc[64] = {0}; /* DEVICE_DESCRIPTION, version 2 */
    *(uint32_t *)desc = 2;
    desc[4] = 1;                                         /* Master */
    desc[5] = profile != 1 && profile != 3;              /* ScatterGather */
    desc[8] = 1;                                         /* Dma32BitAddresses */
    desc[11] = profile == 3 || profile == 4 || profile >= 5; /* Dma64BitAddresses */
    *(uint32_t *)(desc + 20) = 5;                        /* PCIBus */
    *(uint32_t *)(desc + 32) = (uint32_t)MIN(max, (size_t)0xffffffffu);
    uint32_t regs = 0;
    struct dma_adapter *a = IoGetDmaAdapter(d->pdo, desc, &regs);
    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct wdma *e = wobj_new(g, WK_DMA, sizeof(*e), attrs, &d->o);
    if (!e) {
        PutDmaAdapter(a);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    e->d = d;
    e->a = a;
    e->regs = regs;
    e->max = max;
    *out = e;
    return STATUS_SUCCESS;
}

static MS size_t w_DmaEnablerGetMaximumLength(struct wdf_globals *g, void *enabler)
{
    (void)g;
    struct wdma *e = WO(enabler, WK_DMA, struct wdma);
    return e ? e->max : 0;
}

static MS size_t w_DmaEnablerGetMaximumScatterGatherElements(struct wdf_globals *g, void *enabler)
{
    (void)g;
    struct wdma *e = WO(enabler, WK_DMA, struct wdma);
    return e ? e->regs : 0;
}

static MS struct dma_adapter *w_DmaEnablerWdmGetDmaAdapter(struct wdf_globals *g, void *enabler, int direction)
{
    (void)g, (void)direction;
    struct wdma *e = WO(enabler, WK_DMA, struct wdma);
    return e ? e->a : NULL;
}

static MS NTSTATUS w_CommonBufferCreate(struct wdf_globals *g, void *enabler, size_t len, const uint8_t *attrs,
                                        void **out)
{
    struct wdma *e = WO(enabler, WK_DMA, struct wdma);
    if (!e || !len)
        return STATUS_INVALID_PARAMETER;
    uint64_t la = 0;
    void *va = AllocateCommonBuffer(e->a, (uint32_t)len, &la, 1);
    if (!va)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct wcommon *c = wobj_new(g, WK_COMMONBUF, sizeof(*c), attrs, &e->o);
    if (!c) {
        FreeCommonBuffer(e->a, (uint32_t)len, la, va, 1);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    c->e = e, c->va = va, c->la = la, c->len = len;
    *out = c;
    return STATUS_SUCCESS;
}

static MS NTSTATUS w_CommonBufferCreateWithConfig(struct wdf_globals *g, void *enabler, size_t len,
                                                  const uint8_t *config, const uint8_t *attrs, void **out)
{
    (void)config; /* the buffers start on a page: any alignment a device asks for */
    return w_CommonBufferCreate(g, enabler, len, attrs, out);
}

static MS void *w_CommonBufferGetAlignedVirtualAddress(struct wdf_globals *g, void *cb)
{
    (void)g;
    struct wcommon *c = WO(cb, WK_COMMONBUF, struct wcommon);
    return c ? c->va : NULL;
}

static MS uint64_t w_CommonBufferGetAlignedLogicalAddress(struct wdf_globals *g, void *cb)
{
    (void)g;
    struct wcommon *c = WO(cb, WK_COMMONBUF, struct wcommon);
    return c ? c->la : 0;
}

static MS size_t w_CommonBufferGetLength(struct wdf_globals *g, void *cb)
{
    (void)g;
    struct wcommon *c = WO(cb, WK_COMMONBUF, struct wcommon);
    return c ? c->len : 0;
}

/* ---- what each kind holds, let go of when the object goes */

static void file_gone(struct wdevice *d, const void *fo)
{
    struct wfile *f = wfile_of(d, fo);
    if (f)
        wobj_delete(&f->o);
}

static void device_teardown(struct wdevice *d)
{
    for (int i = 0; i < d->nlinks; i++) {
        IoDeleteSymbolicLink(&d->links[i]);
        kfree((uint8_t *)d->links[i].buf - sizeof(struct ustr));
    }
    for (int i = 0; i < d->nifaces; i++) {
        IoSetDeviceInterfaceState(&d->ifaces[i], 0);
        kfree(d->ifaces[i].buf);
    }
    d->nlinks = d->nifaces = 0;
    if (d->dev) {
        if (d->lower)
            IoDetachDevice(d->lower);
        IoDeleteDevice(d->dev);
        d->dev = NULL;
    }
}

static void wobj_teardown(struct wobj *o)
{
    switch (o->kind) {
    case WK_TIMER:
        KeCancelTimer((struct dispatcher_header *)((struct wtimer *)o)->ktimer);
        break;
    case WK_DPC:
        KeRemoveQueueDpc(&((struct wdpc *)o)->k);
        break;
    case WK_INTERRUPT:
        wint_disconnect((struct wint *)o);
        break;
    case WK_QUEUE:
        queue_purge((struct wqueue *)o);
        break;
    case WK_KEY:
        ZwClose(((struct wkey *)o)->h);
        break;
    case WK_COLLECTION: {
        struct wcoll *c = (struct wcoll *)o;
        while (c->n)
            wobj_deref(c->items[--c->n]);
        break;
    }
    case WK_DEVICE:
        device_teardown((struct wdevice *)o);
        break;
    case WK_COMMONBUF: {
        struct wcommon *c = (struct wcommon *)o;
        if (c->va && c->e && c->e->a)
            FreeCommonBuffer(c->e->a, (uint32_t)c->len, c->la, c->va, 1);
        c->va = NULL;
        break;
    }
    case WK_DMA: {
        struct wdma *e = (struct wdma *)o;
        if (e->a)
            PutDmaAdapter(e->a);
        e->a = NULL;
        break;
    }
    }
}

static void wobj_free(struct wobj *o)
{
    switch (o->kind) {
    case WK_MEMORY:
        if (((struct wmem *)o)->owned)
            kfree(((struct wmem *)o)->buf);
        break;
    case WK_STRING:
        kfree(((struct wstring *)o)->u.buf);
        break;
    case WK_COLLECTION:
        kfree(((struct wcoll *)o)->items);
        break;
    case WK_RESLIST:
        kfree(((struct wres *)o)->list);
        break;
    case WK_DRIVER:
        if (((struct wdriver *)o)->regpath)
            kfree((uint8_t *)((struct wdriver *)o)->regpath - sizeof(struct ustr));
        break;
    case WK_REQUEST: {
        struct wrequest *r = (struct wrequest *)o;
        if (r->own_irp)
            kfree(r->irp);
        break;
    }
    }
}

/* ---- the dispatch routines of a framework device */

static MS NTSTATUS wdf_sync_done(struct dev_obj *dev, struct irp *irp, void *ctx)
{
    (void)dev, (void)irp;
    *(volatile bool *)ctx = true;
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* the request down the stack, waited for, back at this location afterwards */
static NTSTATUS forward_sync(struct wdevice *d, struct irp *irp)
{
    if (!d->lower)
        return irp->status;
    struct stack_loc *s = irp->current_stack, *n = s - 1;
    *n = *s;
    n->completion = n->context = NULL;
    n->control = 0;
    volatile bool done = false;
    IoSetCompletionRoutineEx(d->lower, irp, (void *)wdf_sync_done, (void *)&done, 1, 1, 1);
    NTSTATUS st = IofCallDriver(d->lower, irp);
    if (st == STATUS_PENDING && !wait_flag((volatile bool *)&done, 5000))
        return STATUS_TIMEOUT;
    return irp->status;
}

static NTSTATUS forward(struct wdevice *d, struct irp *irp)
{
    irp->current_location++;
    irp->current_stack++;
    return IofCallDriver(d->lower, irp);
}

static NTSTATUS complete(struct irp *irp, NTSTATUS st, uint64_t info)
{
    irp->status = st;
    irp->information = info;
    IofCompleteRequest(irp, 0);
    return st;
}

#define PNP_CB(d, off) (*(void **)((d)->pnp + (off)))

/* START: resources, interrupts and the device in D0, as KMDF's PnP and power state machines go through them */
static NTSTATUS device_start(struct wdevice *d, const uint8_t *raw, const uint8_t *translated)
{
    struct wres *r = reslist_new(d, raw), *t = reslist_new(d, translated);
    if (!r || !t)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (d->raw)
        wobj_delete(d->raw);
    if (d->translated)
        wobj_delete(d->translated);
    d->raw = &r->o, d->translated = &t->o;
    NTSTATUS st = STATUS_SUCCESS;
    if (PNP_CB(d, 40)) /* EvtDevicePrepareHardware */
        st = ((ws3)PNP_CB(d, 40))(d, r, t);
    if (st < 0)
        return st;
    /* interrupts made without resources get the device's interrupt resources in order */
    uint32_t count = *(uint32_t *)(t->list + 0x10), next = 0;
    for (struct wobj *c = d->o.children; c; c = c->next) {
        if (c->kind != WK_INTERRUPT)
            continue;
        struct wint *w = (struct wint *)c;
        while (!w->has_res && next < count) {
            const uint8_t *desc = t->list + 0x14 + 20 * next++;
            if (desc[0] == 2) { /* CmResourceTypeInterrupt */
                memcpy(w->res, desc, 20);
                w->has_res = true;
            }
        }
        if (wint_connect(w) < 0)
            klog("ntk: kmdf: %s: an interrupt has no resource to connect to", d->o.g->name);
    }
    if (PNP_CB(d, 8)) /* EvtDeviceD0Entry, from D3Final */
        st = ((ws2)PNP_CB(d, 8))(d, (void *)5);
    if (st < 0)
        return st;
    for (struct wobj *c = d->o.children; c; c = c->next)
        if (c->kind == WK_INTERRUPT)
            w_InterruptEnable(d->o.g, c);
    if (PNP_CB(d, 16)) /* EvtDeviceD0EntryPostInterruptsEnabled */
        st = ((ws2)PNP_CB(d, 16))(d, (void *)5);
    if (st >= 0 && PNP_CB(d, 72)) /* EvtDeviceSelfManagedIoInit */
        st = ((ws1)PNP_CB(d, 72))(d);
    if (st < 0)
        return st;
    for (int i = 0; i < d->nifaces; i++)
        IoSetDeviceInterfaceState(&d->ifaces[i], 1);
    d->started = true;
    return STATUS_SUCCESS;
}

/* removal: what start did, undone in the opposite order */
static void device_stop(struct wdevice *d)
{
    struct wdf_globals *g = d->o.g;
    for (struct wobj *c = d->o.children; c; c = c->next) {
        if (c->kind != WK_QUEUE)
            continue;
        struct wqueue *q = (struct wqueue *)c;
        q->stopped = true;
        queue_purge(q);
        for (struct wrequest *r = q->held, *nx; r; r = nx) { /* EvtIoStop: purge (2) */
            nx = r->held_next;
            if (q->io_stop)
                ((void(MS *)(void *, void *, uint32_t))q->io_stop)(q, r, 2);
        }
    }
    if (d->started && PNP_CB(d, 64)) /* EvtDeviceSelfManagedIoFlush */
        ((wv1)PNP_CB(d, 64))(d);
    if (d->started && PNP_CB(d, 32)) /* EvtDeviceD0ExitPreInterruptsDisabled, to D3Final */
        ((ws2)PNP_CB(d, 32))(d, (void *)5);
    for (struct wobj *c = d->o.children; c; c = c->next)
        if (c->kind == WK_INTERRUPT)
            w_InterruptDisable(g, c);
    if (d->started && PNP_CB(d, 24)) /* EvtDeviceD0Exit */
        ((ws2)PNP_CB(d, 24))(d, (void *)5);
    for (struct wobj *c = d->o.children; c; c = c->next)
        if (c->kind == WK_INTERRUPT)
            wint_disconnect((struct wint *)c);
    for (int i = 0; i < d->nifaces; i++)
        IoSetDeviceInterfaceState(&d->ifaces[i], 0);
    if (PNP_CB(d, 48) && d->translated) /* EvtDeviceReleaseHardware */
        ((ws2)PNP_CB(d, 48))(d, d->translated);
    if (d->started && PNP_CB(d, 56)) /* EvtDeviceSelfManagedIoCleanup */
        ((wv1)PNP_CB(d, 56))(d);
    d->started = false;
}

static NTSTATUS wdf_pnp(struct wdevice *d, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    NTSTATUS st;
    switch (s->minor) {
    case IRP_MN_START_DEVICE:
        st = forward_sync(d, irp);
        if (st >= 0)
            st = device_start(d, (const uint8_t *)(uintptr_t)s->params[0], (const uint8_t *)(uintptr_t)s->params[1]);
        if (st < 0)
            klog("ntk: kmdf: %s: the device did not start: %x", d->o.g->name, (uint32_t)st);
        return complete(irp, st, irp->information);
    case IRP_MN_REMOVE_DEVICE: {
        device_stop(d);
        irp->status = STATUS_SUCCESS;
        st = d->lower ? forward(d, irp) : complete(irp, STATUS_SUCCESS, 0);
        wobj_delete(&d->o); /* cleanup callbacks, then the device object itself */
        return st;
    }
    case 0x17: /* IRP_MN_SURPRISE_REMOVAL */
        if (PNP_CB(d, 96))
            ((wv1)PNP_CB(d, 96))(d);
        /* fall through */
    case 0x01: case 0x03: case 0x04: case 0x05: case 0x06:
        irp->status = STATUS_SUCCESS;
        /* fall through */
    default:
        return d->lower ? forward(d, irp) : complete(irp, irp->status, irp->information);
    }
}

static struct wrequest *request_new(struct wdevice *d, struct irp *irp)
{
    struct wrequest *r = wobj_new(d->o.g, WK_REQUEST, sizeof(*r), d->req_attrs, NULL);
    if (!r)
        return NULL;
    r->irp = irp;
    r->d = d;
    r->from_irp = true;
    r->status = STATUS_PENDING;
    return r;
}

static NTSTATUS wdf_create(struct wdevice *d, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    struct wfile *f = wobj_new(d->o.g, WK_FILE, sizeof(*f), d->file_attrs, &d->o);
    if (!f)
        return complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    f->fo = s->file;
    f->d = d;
    void *create = *(void **)(d->file_cfg + 8);
    struct wqueue *q = d->dispatch[IRP_MJ_CREATE];
    if (!create && !q) {
        if (d->filter && d->lower)
            return forward(d, irp);
        return complete(irp, STATUS_SUCCESS, 0);
    }
    struct wrequest *r = request_new(d, irp);
    if (!r) {
        wobj_delete(&f->o);
        return complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    }
    NTSTATUS st = STATUS_PENDING;
    bool done = false;
    r->sync_status = &st, r->sync_done = &done;
    if (create)
        ((void(MS *)(void *, void *, void *))create)(d, r, f);
    else
        queue_dispatch(q, r);
    if (done)
        return st;
    r->sync_status = NULL, r->sync_done = NULL;
    s->control |= SL_PENDING_RETURNED;
    return STATUS_PENDING;
}

static NTSTATUS wdf_file_close(struct wdevice *d, struct irp *irp, bool close)
{
    struct wfile *f = wfile_of(d, irp->current_stack->file);
    void *fn = *(void **)(d->file_cfg + (close ? 16 : 24));
    if (f && fn)
        ((wv1)fn)(f);
    if (close && f)
        wobj_delete(&f->o);
    if (d->filter && d->lower)
        return forward(d, irp);
    return complete(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS wdf_io(struct wdevice *d, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    struct wqueue *q = queue_for(d, s->major);
    if (!q && !d->in_caller) {
        if (d->filter && d->lower)
            return forward(d, irp);
        return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
    struct wrequest *r = request_new(d, irp);
    if (!r)
        return complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    NTSTATUS st = STATUS_PENDING;
    bool done = false;
    r->sync_status = &st, r->sync_done = &done;
    bool caller = d->in_caller && s->major != IRP_MJ_CREATE;
    if (caller)
        ((wv2)d->in_caller)(d, r);
    else
        queue_dispatch(q, r);
    if (done)
        return st;
    r->sync_status = NULL, r->sync_done = NULL;
    s->control |= SL_PENDING_RETURNED;
    return STATUS_PENDING;
}

static MS NTSTATUS wdf_dispatch(struct dev_obj *dev, struct irp *irp)
{
    struct wdevice *d = wdev_of(dev);
    struct stack_loc *s = irp->current_stack;
    if (!d) /* a device the driver made with IoCreateDevice itself */
        return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    if (d->preprocess && s->major == d->pre_major && d->preprocessed != irp) {
        d->preprocessed = NULL;
        return ((ws2)d->preprocess)(d, irp);
    }
    if (d->preprocessed == irp)
        d->preprocessed = NULL;
    switch (s->major) {
    case IRP_MJ_PNP:
        return wdf_pnp(d, irp);
    case IRP_MJ_POWER:
        PoStartNextPowerIrp(irp);
        if (d->lower)
            return forward(d, irp);
        return complete(irp, STATUS_SUCCESS, 0);
    case IRP_MJ_SYSTEM_CONTROL:
        if (d->lower)
            return forward(d, irp);
        return complete(irp, irp->status, irp->information);
    case IRP_MJ_CREATE:
        return wdf_create(d, irp);
    case IRP_MJ_CLEANUP:
        return wdf_file_close(d, irp, false);
    case IRP_MJ_CLOSE:
        return wdf_file_close(d, irp, true);
    default:
        return wdf_io(d, irp);
    }
}

/* ---- the table */

static const struct {
    uint16_t index;
    void *fn;
} wdf_impl[] = {
#define F(name, fn) {name##TableIndex, (void *)(fn)}
    F(WdfCollectionCreate, w_CollectionCreate),
    F(WdfCollectionGetCount, w_CollectionGetCount),
    F(WdfCollectionAdd, w_CollectionAdd),
    F(WdfCollectionRemove, w_CollectionRemove),
    F(WdfCollectionRemoveItem, w_CollectionRemoveItem),
    F(WdfCollectionGetItem, w_CollectionGetItem),
    F(WdfCollectionGetFirstItem, w_CollectionGetFirstItem),
    F(WdfCollectionGetLastItem, w_CollectionGetLastItem),
    F(WdfCommonBufferCreate, w_CommonBufferCreate),
    F(WdfCommonBufferGetAlignedVirtualAddress, w_CommonBufferGetAlignedVirtualAddress),
    F(WdfCommonBufferGetAlignedLogicalAddress, w_CommonBufferGetAlignedLogicalAddress),
    F(WdfCommonBufferGetLength, w_CommonBufferGetLength),
    F(WdfCommonBufferCreateWithConfig, w_CommonBufferCreateWithConfig),
    F(WdfControlDeviceInitAllocate, w_ControlDeviceInitAllocate),
    F(WdfControlDeviceInitSetShutdownNotification, w_DeviceInitIgnore),
    F(WdfControlFinishInitializing, w_ControlFinishInitializing),
    F(WdfWdmDeviceGetWdfDeviceHandle, w_WdmDeviceGetWdfDeviceHandle),
    F(WdfDeviceWdmGetDeviceObject, w_DeviceWdmGetDeviceObject),
    F(WdfDeviceWdmGetAttachedDevice, w_DeviceWdmGetAttachedDevice),
    F(WdfDeviceWdmGetPhysicalDevice, w_DeviceWdmGetPhysicalDevice),
    F(WdfDeviceWdmDispatchPreprocessedIrp, w_DeviceWdmDispatchPreprocessedIrp),
    F(WdfDeviceGetDriver, w_DeviceGetDriver),
    F(WdfDeviceRetrieveDeviceName, w_DeviceRetrieveDeviceName),
    F(WdfDeviceGetIoTarget, w_DeviceGetIoTarget),
    F(WdfDeviceAssignS0IdleSettings, w_DeviceInitOk),
    F(WdfDeviceAssignSxWakeSettings, w_DeviceInitOk),
    F(WdfDeviceOpenRegistryKey, w_DeviceOpenRegistryKey),
    F(WdfDeviceSetSpecialFileSupport, w_DeviceInitIgnore),
    F(WdfDeviceSetCharacteristics, w_DeviceSetCharacteristics),
    F(WdfDeviceGetCharacteristics, w_DeviceGetCharacteristics),
    F(WdfDeviceGetAlignmentRequirement, w_No),
    F(WdfDeviceSetAlignmentRequirement, w_DeviceInitIgnore),
    F(WdfDeviceInitFree, w_DeviceInitFree),
    F(WdfDeviceInitSetPnpPowerEventCallbacks, w_DeviceInitSetPnpPowerEventCallbacks),
    F(WdfDeviceInitSetPowerPolicyEventCallbacks, w_DeviceInitIgnore),
    F(WdfDeviceInitSetPowerPolicyOwnership, w_DeviceInitIgnore),
    F(WdfDeviceInitRegisterPnpStateChangeCallback, w_DeviceInitOk),
    F(WdfDeviceInitRegisterPowerStateChangeCallback, w_DeviceInitOk),
    F(WdfDeviceInitRegisterPowerPolicyStateChangeCallback, w_DeviceInitOk),
    F(WdfDeviceInitSetIoType, w_DeviceInitSetIoType),
    F(WdfDeviceInitSetExclusive, w_DeviceInitSetExclusive),
    F(WdfDeviceInitSetPowerNotPageable, w_DeviceInitIgnore),
    F(WdfDeviceInitSetPowerPageable, w_DeviceInitIgnore),
    F(WdfDeviceInitSetPowerInrush, w_DeviceInitIgnore),
    F(WdfDeviceInitSetDeviceType, w_DeviceInitSetDeviceType),
    F(WdfDeviceInitAssignName, w_DeviceInitAssignName),
    F(WdfDeviceInitAssignSDDLString, w_DeviceInitOk),
    F(WdfDeviceInitSetDeviceClass, w_DeviceInitIgnore),
    F(WdfDeviceInitSetCharacteristics, w_DeviceInitSetCharacteristics),
    F(WdfDeviceInitSetFileObjectConfig, w_DeviceInitSetFileObjectConfig),
    F(WdfDeviceInitSetRequestAttributes, w_DeviceInitSetRequestAttributes),
    F(WdfDeviceInitAssignWdmIrpPreprocessCallback, w_DeviceInitAssignWdmIrpPreprocessCallback),
    F(WdfDeviceInitSetIoInCallerContextCallback, w_DeviceInitSetIoInCallerContextCallback),
    F(WdfDeviceCreate, w_DeviceCreate),
    F(WdfDeviceSetStaticStopRemove, w_DeviceInitIgnore),
    F(WdfDeviceCreateDeviceInterface, w_DeviceCreateDeviceInterface),
    F(WdfDeviceSetDeviceInterfaceState, w_DeviceSetDeviceInterfaceState),
    F(WdfDeviceRetrieveDeviceInterfaceString, w_DeviceRetrieveDeviceInterfaceString),
    F(WdfDeviceCreateSymbolicLink, w_DeviceCreateSymbolicLink),
    F(WdfDeviceQueryProperty, w_DeviceQueryProperty),
    F(WdfDeviceAllocAndQueryProperty, w_DeviceAllocAndQueryProperty),
    F(WdfDeviceSetPnpCapabilities, w_DeviceInitIgnore),
    F(WdfDeviceSetPowerCapabilities, w_DeviceInitIgnore),
    F(WdfDeviceSetBusInformationForChildren, w_DeviceInitIgnore),
    F(WdfDeviceIndicateWakeStatus, w_DeviceInitOk),
    F(WdfDeviceSetFailed, w_DeviceSetFailed),
    F(WdfDeviceStopIdleNoTrack, w_DeviceInitOk),
    F(WdfDeviceResumeIdleNoTrack, w_DeviceInitIgnore),
    F(WdfDeviceStopIdleActual, w_DeviceInitOk),
    F(WdfDeviceResumeIdleActual, w_DeviceInitIgnore),
    F(WdfDeviceGetFileObject, w_DeviceGetFileObject),
    F(WdfDeviceEnqueueRequest, w_DeviceEnqueueRequest),
    F(WdfDeviceGetDefaultQueue, w_DeviceGetDefaultQueue),
    F(WdfDeviceConfigureRequestDispatching, w_DeviceConfigureRequestDispatching),
    F(WdfDeviceSetDeviceInterfaceStateEx, w_DeviceSetDeviceInterfaceStateEx),
    F(WdfDeviceInitSetIoTypeEx, w_DeviceInitSetIoTypeEx),
    F(WdfDeviceInitSetRemoveLockOptions, w_DeviceInitIgnore),
    F(WdfDeviceInitSetReleaseHardwareOrderOnFailure, w_DeviceInitIgnore),
    F(WdfDmaEnablerCreate, w_DmaEnablerCreate),
    F(WdfDmaEnablerGetMaximumLength, w_DmaEnablerGetMaximumLength),
    F(WdfDmaEnablerGetMaximumScatterGatherElements, w_DmaEnablerGetMaximumScatterGatherElements),
    F(WdfDmaEnablerSetMaximumScatterGatherElements, w_DeviceInitIgnore),
    F(WdfDmaEnablerWdmGetDmaAdapter, w_DmaEnablerWdmGetDmaAdapter),
    F(WdfDpcCreate, w_DpcCreate),
    F(WdfDpcEnqueue, w_DpcEnqueue),
    F(WdfDpcCancel, w_DpcCancel),
    F(WdfDpcGetParentObject, w_GetParentObject),
    F(WdfDpcWdmGetDpc, w_DpcWdmGetDpc),
    F(WdfDriverCreate, w_DriverCreate),
    F(WdfDriverGetRegistryPath, w_DriverGetRegistryPath),
    F(WdfDriverWdmGetDriverObject, w_DriverWdmGetDriverObject),
    F(WdfDriverOpenParametersRegistryKey, w_DriverOpenParametersRegistryKey),
    F(WdfWdmDriverGetWdfDriverHandle, w_WdmDriverGetWdfDriverHandle),
    F(WdfDriverRegisterTraceInfo, w_DriverRegisterTraceInfo),
    F(WdfDriverRetrieveVersionString, w_DriverRetrieveVersionString),
    F(WdfDriverIsVersionAvailable, w_DriverIsVersionAvailable),
    F(WdfFdoInitWdmGetPhysicalDevice, w_FdoInitWdmGetPhysicalDevice),
    F(WdfFdoInitOpenRegistryKey, w_FdoInitOpenRegistryKey),
    F(WdfFdoInitQueryProperty, w_FdoInitQueryProperty),
    F(WdfFdoInitAllocAndQueryProperty, w_FdoInitAllocAndQueryProperty),
    F(WdfFdoInitSetEventCallbacks, w_DeviceInitIgnore),
    F(WdfFdoInitSetFilter, w_FdoInitSetFilter),
    F(WdfFileObjectGetFileName, w_FileObjectGetFileName),
    F(WdfFileObjectGetFlags, w_FileObjectGetFlags),
    F(WdfFileObjectGetDevice, w_FileObjectGetDevice),
    F(WdfFileObjectWdmGetFileObject, w_FileObjectWdmGetFileObject),
    F(WdfFileObjectGetInitiatorProcessId, w_FileObjectGetInitiatorProcessId),
    F(WdfInterruptCreate, w_InterruptCreate),
    F(WdfInterruptQueueDpcForIsr, w_InterruptQueueDpcForIsr),
    F(WdfInterruptQueueWorkItemForIsr, w_InterruptQueueWorkItemForIsr),
    F(WdfInterruptSynchronize, w_InterruptSynchronize),
    F(WdfInterruptAcquireLock, w_InterruptAcquireLock),
    F(WdfInterruptTryToAcquireLock, w_InterruptTryToAcquireLock),
    F(WdfInterruptReleaseLock, w_InterruptReleaseLock),
    F(WdfInterruptEnable, w_InterruptEnable),
    F(WdfInterruptDisable, w_InterruptDisable),
    F(WdfInterruptWdmGetInterrupt, w_InterruptWdmGetInterrupt),
    F(WdfInterruptGetInfo, w_InterruptGetInfo),
    F(WdfInterruptSetPolicy, w_InterruptNothing),
    F(WdfInterruptSetExtendedPolicy, w_InterruptNothing),
    F(WdfInterruptGetDevice, w_InterruptGetDevice),
    F(WdfInterruptReportActive, w_InterruptNothing),
    F(WdfInterruptReportInactive, w_InterruptNothing),
    F(WdfIoQueueCreate, w_IoQueueCreate),
    F(WdfIoQueueGetState, w_IoQueueGetState),
    F(WdfIoQueueStart, w_IoQueueStart),
    F(WdfIoQueueStop, w_IoQueueStop),
    F(WdfIoQueueStopSynchronously, w_IoQueueStopSynchronously),
    F(WdfIoQueueGetDevice, w_IoQueueGetDevice),
    F(WdfIoQueueRetrieveNextRequest, w_IoQueueRetrieveNextRequest),
    F(WdfIoQueueRetrieveRequestByFileObject, w_IoQueueRetrieveRequestByFileObject),
    F(WdfIoQueueFindRequest, w_IoQueueFindRequest),
    F(WdfIoQueueRetrieveFoundRequest, w_IoQueueRetrieveFoundRequest),
    F(WdfIoQueueDrainSynchronously, w_IoQueueDrainSynchronously),
    F(WdfIoQueueDrain, w_IoQueueDrain),
    F(WdfIoQueuePurgeSynchronously, w_IoQueuePurgeSynchronously),
    F(WdfIoQueuePurge, w_IoQueuePurge),
    F(WdfIoQueueReadyNotify, w_IoQueueReadyNotify),
    F(WdfIoQueueStopAndPurge, w_IoQueuePurge),
    F(WdfIoQueueStopAndPurgeSynchronously, w_IoQueuePurgeSynchronously),
    F(WdfIoQueueAssignForwardProgressPolicy, w_DeviceInitOk),
    F(WdfIoTargetGetDevice, w_IoTargetGetDevice),
    F(WdfIoTargetWdmGetTargetDeviceObject, w_IoTargetWdmGetTargetDeviceObject),
    F(WdfIoTargetSendIoctlSynchronously, w_IoTargetSendIoctlSynchronously),
    F(WdfIoTargetSendInternalIoctlSynchronously, w_IoTargetSendInternalIoctlSynchronously),
    F(WdfMemoryCreate, w_MemoryCreate),
    F(WdfMemoryCreatePreallocated, w_MemoryCreatePreallocated),
    F(WdfMemoryGetBuffer, w_MemoryGetBuffer),
    F(WdfMemoryAssignBuffer, w_MemoryAssignBuffer),
    F(WdfMemoryCopyToBuffer, w_MemoryCopyToBuffer),
    F(WdfMemoryCopyFromBuffer, w_MemoryCopyFromBuffer),
    F(WdfLookasideListCreate, w_LookasideListCreate),
    F(WdfMemoryCreateFromLookaside, w_MemoryCreateFromLookaside),
    F(WdfObjectGetTypedContextWorker, w_ObjectGetTypedContextWorker),
    F(WdfObjectAllocateContext, w_ObjectAllocateContext),
    F(WdfObjectContextGetObject, w_ObjectContextGetObject),
    F(WdfObjectReferenceActual, w_ObjectReferenceActual),
    F(WdfObjectDereferenceActual, w_ObjectDereferenceActual),
    F(WdfObjectCreate, w_ObjectCreate),
    F(WdfObjectDelete, w_ObjectDelete),
    F(WdfRegistryOpenKey, w_RegistryOpenKey),
    F(WdfRegistryCreateKey, w_RegistryCreateKey),
    F(WdfRegistryClose, w_RegistryClose),
    F(WdfRegistryWdmGetHandle, w_RegistryWdmGetHandle),
    F(WdfRegistryRemoveValue, w_RegistryRemoveValue),
    F(WdfRegistryQueryValue, w_RegistryQueryValue),
    F(WdfRegistryQueryUnicodeString, w_RegistryQueryUnicodeString),
    F(WdfRegistryQueryString, w_RegistryQueryString),
    F(WdfRegistryQueryULong, w_RegistryQueryULong),
    F(WdfRegistryAssignValue, w_RegistryAssignValue),
    F(WdfRegistryAssignUnicodeString, w_RegistryAssignUnicodeString),
    F(WdfRegistryAssignString, w_RegistryAssignString),
    F(WdfRegistryAssignULong, w_RegistryAssignULong),
    F(WdfRequestCreate, w_RequestCreate),
    F(WdfRequestReuse, w_RequestReuse),
    F(WdfRequestFormatRequestUsingCurrentType, w_RequestFormatRequestUsingCurrentType),
    F(WdfRequestWdmFormatUsingStackLocation, w_RequestWdmFormatUsingStackLocation),
    F(WdfRequestSend, w_RequestSend),
    F(WdfRequestGetStatus, w_RequestGetStatus),
    F(WdfRequestMarkCancelable, w_RequestMarkCancelable),
    F(WdfRequestMarkCancelableEx, w_RequestMarkCancelableEx),
    F(WdfRequestUnmarkCancelable, w_RequestUnmarkCancelable),
    F(WdfRequestIsCanceled, w_RequestIsCanceled),
    F(WdfRequestIsFrom32BitProcess, w_RequestIsFrom32BitProcess),
    F(WdfRequestSetCompletionRoutine, w_RequestSetCompletionRoutine),
    F(WdfRequestGetCompletionParams, w_RequestGetCompletionParams),
    F(WdfRequestComplete, w_RequestComplete),
    F(WdfRequestCompleteWithPriorityBoost, w_RequestCompleteWithPriorityBoost),
    F(WdfRequestCompleteWithInformation, w_RequestCompleteWithInformation),
    F(WdfRequestGetParameters, w_RequestGetParameters),
    F(WdfRequestRetrieveInputMemory, w_RequestRetrieveInputMemory),
    F(WdfRequestRetrieveOutputMemory, w_RequestRetrieveOutputMemory),
    F(WdfRequestRetrieveInputBuffer, w_RequestRetrieveInputBuffer),
    F(WdfRequestRetrieveOutputBuffer, w_RequestRetrieveOutputBuffer),
    F(WdfRequestRetrieveInputWdmMdl, w_RequestRetrieveWdmMdl),
    F(WdfRequestRetrieveOutputWdmMdl, w_RequestRetrieveWdmMdl),
    F(WdfRequestRetrieveUnsafeUserInputBuffer, w_RequestRetrieveUnsafeUserInputBuffer),
    F(WdfRequestRetrieveUnsafeUserOutputBuffer, w_RequestRetrieveUnsafeUserOutputBuffer),
    F(WdfRequestSetInformation, w_RequestSetInformation),
    F(WdfRequestGetInformation, w_RequestGetInformation),
    F(WdfRequestGetFileObject, w_RequestGetFileObject),
    F(WdfRequestProbeAndLockUserBufferForRead, w_RequestProbeAndLock),
    F(WdfRequestProbeAndLockUserBufferForWrite, w_RequestProbeAndLock),
    F(WdfRequestGetRequestorMode, w_RequestGetRequestorMode),
    F(WdfRequestForwardToIoQueue, w_RequestForwardToIoQueue),
    F(WdfRequestGetIoQueue, w_RequestGetIoQueue),
    F(WdfRequestRequeue, w_RequestRequeue),
    F(WdfRequestStopAcknowledge, w_RequestStopAcknowledge),
    F(WdfRequestWdmGetIrp, w_RequestWdmGetIrp),
    F(WdfRequestIsReserved, w_No),
    F(WdfRequestGetRequestorProcessId, w_RequestGetRequestorProcessId),
    F(WdfCmResourceListGetCount, w_CmResourceListGetCount),
    F(WdfCmResourceListGetDescriptor, w_CmResourceListGetDescriptor),
    F(WdfStringCreate, w_StringCreate),
    F(WdfStringGetUnicodeString, w_StringGetUnicodeString),
    F(WdfObjectAcquireLock, w_ObjectNothing),
    F(WdfObjectReleaseLock, w_ObjectNothing),
    F(WdfWaitLockCreate, w_WaitLockCreate),
    F(WdfWaitLockAcquire, w_WaitLockAcquire),
    F(WdfWaitLockRelease, w_ObjectNothing),
    F(WdfSpinLockCreate, w_SpinLockCreate),
    F(WdfSpinLockAcquire, w_ObjectNothing),
    F(WdfSpinLockRelease, w_ObjectNothing),
    F(WdfTimerCreate, w_TimerCreate),
    F(WdfTimerStart, w_TimerStart),
    F(WdfTimerStop, w_TimerStop),
    F(WdfTimerGetParentObject, w_GetParentObject),
    F(WdfWorkItemCreate, w_WorkItemCreate),
    F(WdfWorkItemEnqueue, w_WorkItemEnqueue),
    F(WdfWorkItemGetParentObject, w_GetParentObject),
    F(WdfWorkItemFlush, w_WorkItemFlush),
    F(WdfVerifierDbgBreakPoint, w_ObjectNothing),
#undef F
};

static void wdf_table_init(void)
{
    if (wdf_table[0])
        return;
    for (int i = 0; i < WDF_TABLE; i++) {
        char what[96];
        if (i < WDF_FUNCS)
            ksnprintf(what, sizeof(what), "Wdf01000!%s", wdf_names[i]);
        else
            ksnprintf(what, sizeof(what), "Wdf01000!function %d, newer than KMDF 1.%d", i, WDF_MINOR);
        wdf_table[i] = NULL;
        for (size_t k = 0; k < ARRAY_SIZE(wdf_impl) && !wdf_table[i]; k++)
            if (wdf_impl[k].index == i)
                wdf_table[i] = wdf_impl[k].fn;
        if (!wdf_table[i])
            wdf_table[i] = missing_stub(what);
    }
}
