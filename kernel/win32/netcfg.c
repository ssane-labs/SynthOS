/* netcfgx.dll's CNetCfg: how installers add network components that are not devices. Npcap's installer, VPN
   clients and firewalls take INetCfg's write lock, ask INetCfgClassSetup to Install a NetService (a filter
   driver) or NetTrans (a protocol) by the id its INF's models give, and Apply. The component's install section
   runs with HKR at its key (HKLM\SYSTEM\CurrentControlSet\Control\Network\{class}\{instance}), its services are
   added, and Apply starts the kernel drivers among them, so a filter attaches to the cards at once. FindComponent
   and EnumComponents read the same keys back; the Net class lists the network cards. One implementation serves
   32-bit programs (a vtable of gate functions) and 64-bit ones (stubs), as WMI does. */

#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/x32k_net.h>

#include "win64.h"

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 32-bit kernel has no driver host for the drivers */

#define S_OK 0u
#define S_FALSE 1u
#define E_NOTIMPL 0x80004001u
#define E_NOINTERFACE 0x80004002u
#define E_POINTER 0x80004003u
#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000eu
#define NETCFG_E_NOT_INITIALIZED 0x8004a020u
#define NETCFG_E_NO_WRITE_LOCK 0x8004a024u
#define NETCFG_S_REBOOT 0x0004a020u
#define HR_FROM_WIN32(e) ((e) ? 0x80070000u | ((e) & 0xffffu) : 0u)

#define NETWORK_KEY "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Network\\"
#define CLASS_NET "{4D36E972-E325-11CE-BFC1-08002BE10318}"
#define MAX_COMPONENTS 32
#define MAX_STARTS 8

static const uint8_t clsid_netcfg[16] = {0x61, 0x52, 0x03, 0x5b, 0xf9, 0x40, 0xd1, 0x11,
                                         0xaa, 0xec, 0x00, 0x80, 0x5f, 0xc1, 0x27, 0x0e};

/* the INetCfg family's interface ids differ only in their first byte: C0E8AE9x-306E-11D1-AACF-00805FC1270E */
enum {
    IID_ENUM = 0x92,
    IID_NETCFG = 0x93,
    IID_CLASS = 0x97,
    IID_COMPONENT = 0x99,
    IID_CLASS_SETUP = 0x9d,
    IID_BINDINGS = 0x9e,
    IID_LOCK = 0x9f
};

enum kind { K_CFG, K_LOCK, K_CLASS, K_SETUP, K_COMP, K_ENUM, K_COUNT };

struct comp {
    char cls[40], inst[40], id[128], desc[128];
    uint32_t characteristics;
    bool adapter;
};

struct nobj {
    uint64_t vt;
    int32_t refs;
    enum kind kind;
    char cls[40];    /* a class object's class; an enumerator's ("" for all) */
    struct comp c;   /* a component */
    char ids[MAX_COMPONENTS][80]; /* an enumerator: each one's "{class}\{instance}" */
    int count, at;
};

/* what Install added and Apply starts: one INetCfg at a time holds the write lock in a process */
static W32_STATE struct {
    char starts[MAX_STARTS][64];
    int nstarts;
    bool initialized, locked;
} cfg;

static void *ptr(uint64_t v)
{
    return w32->win64 ? w64_ptr(v) : (void *)(uintptr_t)(uint32_t)v;
}

static void put_ptr(uint64_t at, uint64_t v)
{
    if (at)
        memcpy(ptr(at), &v, w32->win64 ? 8 : 4);
}

static void put32(uint64_t at, uint32_t v)
{
    if (at)
        memcpy(ptr(at), &v, 4);
}

static uint64_t vtable(enum kind k);

static struct nobj *nnew(enum kind k)
{
    struct nobj *o = w32_zalloc(sizeof(*o));
    if (!o)
        return NULL;
    o->vt = vtable(k);
    if (!o->vt) {
        w32_free(o);
        return NULL;
    }
    o->refs = 1;
    o->kind = k;
    return o;
}

static uint32_t give(uint64_t out, struct nobj *o)
{
    put_ptr(out, (uintptr_t)o);
    return o ? S_OK : E_OUTOFMEMORY;
}

/* a WCHAR string argument as UTF-8 (the ids and descriptions here are ASCII) */
static void narrow(uint64_t at, char *out, size_t cap)
{
    const WCHAR *w = at ? ptr(at) : NULL;
    size_t n = 0;
    while (w && w[n] && n + 1 < cap) {
        out[n] = w[n] < 0x80 ? (char)w[n] : '?';
        n++;
    }
    out[n] = 0;
}

/* a string the caller frees with CoTaskMemFree */
static uint32_t task_string(uint64_t out, const char *s)
{
    if (!out)
        return E_POINTER;
    void *(WINAPI * alloc)(SIZE_T) = (void *(WINAPI *)(SIZE_T))w32_builtin_lookup("ole32.dll", "CoTaskMemAlloc");
    size_t n = strlen(s);
    WCHAR *w = alloc ? alloc((n + 1) * 2) : NULL;
    put_ptr(out, (uintptr_t)w);
    if (!w)
        return E_OUTOFMEMORY;
    for (size_t i = 0; i <= n; i++)
        w[i] = (uint8_t)s[i];
    return S_OK;
}

static void guid_text(const uint8_t *g, char *out, size_t cap)
{
    uint32_t d1;
    uint16_t d2, d3;
    memcpy(&d1, g, 4);
    memcpy(&d2, g + 4, 2);
    memcpy(&d3, g + 6, 2);
    ksnprintf(out, cap, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", d1, d2, d3, g[8], g[9], g[10], g[11],
              g[12], g[13], g[14], g[15]);
}

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool guid_parse(const char *s, uint8_t *g)
{
    static const int8_t at[16] = {7, 5, 3, 1, 12, 10, 17, 15, 20, 22, 25, 27, 29, 31, 33, 35};
    if (strlen(s) != 38 || s[0] != '{')
        return false;
    for (int i = 0; i < 16; i++) {
        int hi = hex(s[at[i]]), lo = hex(s[at[i] + 1]);
        if (hi < 0 || lo < 0)
            return false;
        g[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

static void put_guid(uint64_t out, const char *text)
{
    uint8_t g[16] = {0};
    guid_parse(text, g);
    if (out)
        memcpy(ptr(out), g, 16);
}

static bool same_iid(uint64_t iid, int which)
{
    static const uint8_t tail[14] = {0xe8, 0xc0, 0x6e, 0x30, 0xd1, 0x11, 0xaa, 0xcf, 0x00, 0x80, 0x5f, 0xc1, 0x27, 0x0e};
    const uint8_t *g = iid ? ptr(iid) : NULL;
    return g && g[0] == which && g[1] == 0xae && !memcmp(g + 2, tail, 14);
}

static bool iid_unknown(uint64_t iid)
{
    static const uint8_t unk[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    return iid && !memcmp(ptr(iid), unk, 16);
}

/* ---- components in the registry */

static void comp_key(const struct comp *c, char *out, size_t cap)
{
    ksnprintf(out, cap, NETWORK_KEY "%s\\%s", c->cls, c->inst);
}

static bool comp_read(const char *cls, const char *inst, struct comp *c)
{
    memset(c, 0, sizeof(*c));
    str_copy(c->cls, cls, sizeof(c->cls));
    str_copy(c->inst, inst, sizeof(c->inst));
    if (!str_casecmp(cls, CLASS_NET) && inst[0] == '{' && !str_ncasecmp(inst, "{5A1E0000-", 10)) {
        /* a network card: {5A1E0000-0000-4000-8000-0000000000XX}, XX its index from 1 (iphlpapi's names) */
        struct x32k_net_info info;
        int index = hex(inst[35]) * 16 + hex(inst[36]) - 1;
        if (index < 0 || !x32k_net_info(index, &info))
            return false;
        c->adapter = true;
        c->characteristics = 0x4; /* NCF_PHYSICAL */
        ksnprintf(c->id, sizeof(c->id), "synth\\%s", info.name);
        str_copy(c->desc, info.desc[0] ? info.desc : "Ethernet", sizeof(c->desc));
        return true;
    }
    char key[200], text[16];
    comp_key(c, key, sizeof(key));
    if (!w32_reg_read(key, "ComponentId", c->id, sizeof(c->id)) || !c->id[0])
        return false;
    if (!w32_reg_read(key, "Description", c->desc, sizeof(c->desc)))
        str_copy(c->desc, c->id, sizeof(c->desc));
    if (w32_reg_read(key, "Characteristics", text, sizeof(text)))
        c->characteristics = (uint32_t)str_to_long(text, NULL, 10);
    return true;
}

struct collect {
    struct nobj *e;
    const char *cls;
    const char *id; /* FindComponent: stop at this id */
    struct comp *found;
};

static void collect_one(const char *inst, void *ctx)
{
    struct collect *k = ctx;
    struct comp c;
    if (k->found && k->found->id[0])
        return;
    if (!comp_read(k->cls, inst, &c))
        return;
    if (k->id) {
        if (!str_casecmp(c.id, k->id))
            *k->found = c;
        return;
    }
    if (k->e->count < MAX_COMPONENTS)
        ksnprintf(k->e->ids[k->e->count++], sizeof(k->e->ids[0]), "%s", c.inst);
}

/* the components of a class (NULL: of every class) into an enumerator, or the one with an id */
static const char *const classes[] = {CLASS_NET, "{4D36E973-E325-11CE-BFC1-08002BE10318}",
                                      "{4D36E974-E325-11CE-BFC1-08002BE10318}",
                                      "{4D36E975-E325-11CE-BFC1-08002BE10318}"};

static void walk(const char *cls, struct collect *k)
{
    for (size_t i = 0; i < ARRAY_SIZE(classes); i++) {
        if (cls && cls[0] && str_casecmp(cls, classes[i]))
            continue;
        k->cls = classes[i];
        if (!str_casecmp(classes[i], CLASS_NET)) {
            struct x32k_net_info info;
            for (int n = 0; n < 8 && x32k_net_info(n, &info); n++) {
                char inst[40];
                ksnprintf(inst, sizeof(inst), "{5A1E0000-0000-4000-8000-0000000000%02X}", n + 1);
                if (k->e && k->e->count < MAX_COMPONENTS)
                    ksnprintf(k->e->ids[k->e->count++], sizeof(k->e->ids[0]), "%s\\%s", classes[i], inst);
                else if (k->id)
                    collect_one(inst, k);
            }
            continue;
        }
        char key[160];
        ksnprintf(key, sizeof(key), NETWORK_KEY "%s", classes[i]);
        int before = k->e ? k->e->count : 0;
        w32_reg_subkeys(key, collect_one, k);
        for (int n = before; k->e && n < k->e->count; n++) { /* collect_one gave the instance alone */
            char inst[40];
            str_copy(inst, k->e->ids[n], sizeof(inst));
            ksnprintf(k->e->ids[n], sizeof(k->e->ids[0]), "%s\\%s", classes[i], inst);
        }
    }
}

static bool find_component(const char *cls, const char *id, struct comp *out)
{
    memset(out, 0, sizeof(*out));
    struct collect k = {.id = id, .found = out};
    walk(cls, &k);
    return out->id[0] != 0;
}

static uint32_t new_enum(const char *cls, uint64_t out)
{
    struct nobj *e = nnew(K_ENUM);
    if (!e)
        return give(out, NULL);
    str_copy(e->cls, cls ? cls : "", sizeof(e->cls));
    struct collect k = {.e = e};
    walk(cls, &k);
    return give(out, e);
}

static uint32_t new_component(const struct comp *c, uint64_t out)
{
    struct nobj *o = nnew(K_COMP);
    if (o)
        o->c = *c;
    return give(out, o);
}

/* ---- services: started on Apply, stopped and removed on DeInstall */

static void services_do(const char *name, bool start, bool remove)
{
    typedef HANDLE(WINAPI * open_scm_fn)(const char *, const char *, DWORD);
    typedef HANDLE(WINAPI * open_fn)(HANDLE, const char *, DWORD);
    typedef BOOL(WINAPI * start_fn)(HANDLE, DWORD, const char **);
    typedef BOOL(WINAPI * control_fn)(HANDLE, DWORD, void *);
    typedef BOOL(WINAPI * handle_fn)(HANDLE);
    open_scm_fn open_scm = (open_scm_fn)w32_builtin_lookup("advapi32.dll", "OpenSCManagerA");
    open_fn open = (open_fn)w32_builtin_lookup("advapi32.dll", "OpenServiceA");
    start_fn startfn = (start_fn)w32_builtin_lookup("advapi32.dll", "StartServiceA");
    control_fn control = (control_fn)w32_builtin_lookup("advapi32.dll", "ControlService");
    handle_fn del = (handle_fn)w32_builtin_lookup("advapi32.dll", "DeleteService");
    handle_fn close = (handle_fn)w32_builtin_lookup("advapi32.dll", "CloseServiceHandle");
    if (!open_scm || !open || !startfn || !control || !del || !close)
        return;
    HANDLE scm = open_scm(NULL, NULL, 0xf003f);
    HANDLE s = scm ? open(scm, name, 0xf01ff) : NULL;
    if (s) {
        uint32_t status[7];
        if (start)
            startfn(s, 0, NULL);
        else
            control(s, 1 /* SERVICE_CONTROL_STOP */, status);
        if (remove)
            del(s);
        close(s);
    }
    if (scm)
        close(scm);
}

/* only kernel drivers start on Apply: a NetService's user-mode service starts as its configuration says */
static bool kernel_driver(const char *name)
{
    char key[160], text[16];
    ksnprintf(key, sizeof(key), "HKLM\\SYSTEM\\CurrentControlSet\\Services\\%s", name);
    return w32_reg_read(key, "Type", text, sizeof(text)) && (str_to_long(text, NULL, 10) & 0x0b) != 0;
}

static void new_instance(char *out, size_t cap)
{
    uint64_t t = hal_ticks_ms() ^ ((uint64_t)hal_ticks_ms() << 21);
    static W32_STATE uint32_t serial;
    serial++;
    ksnprintf(out, cap, "{%08X-%04X-4%03X-8%03X-%012llX}", (uint32_t)(t * 2654435761u) ^ serial,
              (uint32_t)(t >> 7) & 0xffff, serial & 0xfff, (uint32_t)(t >> 3) & 0xfff,
              (unsigned long long)((t << 13) ^ serial) & 0xffffffffffffull);
}

/* INetCfgClassSetup::Install(id, obo, setup flags, upgrade from, flags, answer file, sections, component) */
static uint32_t m_install(const struct nobj *o, const uint64_t *a)
{
    char id[128];
    narrow(a[1], id, sizeof(id));
    if (!id[0])
        return E_INVALIDARG;
    if (!cfg.locked)
        return NETCFG_E_NO_WRITE_LOCK;
    struct comp c;
    if (find_component(o->cls, id, &c)) /* already there: Windows hands back the one installed */
        return a[8] ? new_component(&c, a[8]) : S_OK;
    struct w32_net_component nc;
    uint32_t err = w32_inf_find_component(id, &nc);
    if (err)
        return HR_FROM_WIN32(err);
    memset(&c, 0, sizeof(c));
    str_copy(c.cls, nc.cls[0] ? nc.cls : o->cls, sizeof(c.cls));
    new_instance(c.inst, sizeof(c.inst));
    str_copy(c.id, id, sizeof(c.id));
    char key[200];
    comp_key(&c, key, sizeof(key));
    w32_reg_key(key, true);
    err = w32_inf_install_component(id, key, &nc);
    if (err) {
        w32_reg_delete_key(key);
        return HR_FROM_WIN32(err);
    }
    str_copy(c.desc, nc.desc, sizeof(c.desc));
    c.characteristics = nc.characteristics;
    w32_reg_write(key, "ComponentId", id);
    w32_reg_write(key, "Description", nc.desc);
    w32_reg_write(key, "InfPath", nc.inf);
    w32_reg_write(key, "InfSection", nc.section);
    char text[16];
    ksnprintf(text, sizeof(text), "%u", nc.characteristics);
    w32_reg_write(key, "Characteristics", text);
    for (int i = 0; i < nc.nservices; i++) {
        if (i == 0)
            w32_reg_write(key, "Service", nc.services[0]);
        if (kernel_driver(nc.services[i]) && cfg.nstarts < MAX_STARTS)
            str_copy(cfg.starts[cfg.nstarts++], nc.services[i], sizeof(cfg.starts[0]));
    }
    klog("netcfg: %s installed (%s, %d services)", id, nc.inf, nc.nservices);
    return a[8] ? new_component(&c, a[8]) : S_OK;
}

/* INetCfgClassSetup::DeInstall(component, obo, refs) */
static uint32_t m_deinstall(const uint64_t *a)
{
    const struct nobj *c = a[1] ? ptr(a[1]) : NULL;
    if (!c || c->kind != K_COMP)
        return E_INVALIDARG;
    if (!cfg.locked)
        return NETCFG_E_NO_WRITE_LOCK;
    if (c->c.adapter)
        return E_INVALIDARG;
    char key[200], service[64];
    comp_key(&c->c, key, sizeof(key));
    if (w32_reg_read(key, "Service", service, sizeof(service)) && service[0])
        services_do(service, false, true);
    w32_reg_delete_key(key);
    put32(a[3], 0);
    klog("netcfg: %s removed", c->c.id);
    return S_OK;
}

static uint32_t m_qi(struct nobj *o, const uint64_t *a)
{
    if (!a[2])
        return E_POINTER;
    put_ptr(a[2], 0);
    static const int iid_of[K_COUNT] = {IID_NETCFG, IID_LOCK, IID_CLASS, IID_CLASS_SETUP, IID_COMPONENT, IID_ENUM};
    if (iid_unknown(a[1]) || same_iid(a[1], iid_of[o->kind])) {
        o->refs++;
        put_ptr(a[2], (uintptr_t)o);
        return S_OK;
    }
    /* the configuration object is also its own lock; a class is also its own setup */
    if ((o->kind == K_CFG && same_iid(a[1], IID_LOCK)) || (o->kind == K_CLASS && same_iid(a[1], IID_CLASS_SETUP)) ||
        (o->kind == K_SETUP && same_iid(a[1], IID_CLASS))) {
        struct nobj *n = nnew(o->kind == K_CFG ? K_LOCK : o->kind == K_CLASS ? K_SETUP : K_CLASS);
        if (n)
            str_copy(n->cls, o->cls, sizeof(n->cls));
        return give(a[2], n);
    }
    return E_NOINTERFACE;
}

static uint32_t dispatch(int k, int s, const uint64_t *a)
{
    struct nobj *o = ptr(a[0]);
    if (s == 0)
        return m_qi(o, a);
    if (s == 1)
        return (uint32_t)++o->refs;
    if (s == 2) {
        int32_t left = --o->refs;
        if (left <= 0)
            w32_free(o);
        return (uint32_t)(left < 0 ? 0 : left);
    }
    char text[128];
    struct comp c;
    switch (k) {
    case K_CFG:
        switch (s) {
        case 3: /* Initialize */
            cfg.initialized = true;
            return S_OK;
        case 4: /* Uninitialize */
            cfg.initialized = false;
            cfg.nstarts = 0;
            return S_OK;
        case 5: { /* Apply: the kernel drivers installed start now, so filters attach at once */
            if (!cfg.initialized)
                return NETCFG_E_NOT_INITIALIZED;
            for (int i = 0; i < cfg.nstarts; i++)
                services_do(cfg.starts[i], true, false);
            cfg.nstarts = 0;
            return S_OK;
        }
        case 6: /* Cancel */
            cfg.nstarts = 0;
            return S_OK;
        case 7: { /* EnumComponents(class, enum) */
            if (!cfg.initialized)
                return NETCFG_E_NOT_INITIALIZED;
            char cls[40] = "";
            if (a[1])
                guid_text(ptr(a[1]), cls, sizeof(cls));
            return new_enum(cls, a[2]);
        }
        case 8: /* FindComponent(id, component): S_FALSE when there is none */
            if (!cfg.initialized)
                return NETCFG_E_NOT_INITIALIZED;
            narrow(a[1], text, sizeof(text));
            put_ptr(a[2], 0);
            return find_component(NULL, text, &c) ? (a[2] ? new_component(&c, a[2]) : S_OK) : S_FALSE;
        case 9: { /* QueryNetCfgClass(class, iid, out) */
            if (!cfg.initialized)
                return NETCFG_E_NOT_INITIALIZED;
            put_ptr(a[3], 0);
            if (!a[1] || !a[3])
                return E_POINTER;
            enum kind want = same_iid(a[2], IID_CLASS) ? K_CLASS : same_iid(a[2], IID_CLASS_SETUP) ? K_SETUP : K_COUNT;
            if (want == K_COUNT)
                return E_NOINTERFACE;
            struct nobj *n = nnew(want);
            if (n)
                guid_text(ptr(a[1]), n->cls, sizeof(n->cls));
            return give(a[3], n);
        }
        }
        break;
    case K_LOCK:
        switch (s) {
        case 3: /* AcquireWriteLock(timeout, client, holder) */
            put_ptr(a[3], 0);
            cfg.locked = true;
            return S_OK;
        case 4: /* ReleaseWriteLock */
            cfg.locked = false;
            return S_OK;
        case 5: /* IsWriteLocked(holder): S_FALSE, nobody else holds it */
            put_ptr(a[1], 0);
            return cfg.locked ? S_OK : S_FALSE;
        }
        break;
    case K_CLASS:
        if (s == 3) { /* FindComponent(id, component) */
            narrow(a[1], text, sizeof(text));
            put_ptr(a[2], 0);
            return find_component(o->cls, text, &c) ? (a[2] ? new_component(&c, a[2]) : S_OK) : S_FALSE;
        }
        if (s == 4) /* EnumComponents(enum) */
            return new_enum(o->cls, a[1]);
        break;
    case K_SETUP:
        if (s == 3) /* SelectAndInstall: there is no dialog to pick from */
            return E_NOTIMPL;
        if (s == 4)
            return m_install(o, a);
        if (s == 5)
            return m_deinstall(a);
        break;
    case K_COMP:
        switch (s) {
        case 3: /* GetDisplayName */
            return task_string(a[1], o->c.desc);
        case 4: /* SetDisplayName */
            narrow(a[1], o->c.desc, sizeof(o->c.desc));
            return S_OK;
        case 5: /* GetHelpText */
            return task_string(a[1], o->c.desc);
        case 6: /* GetId */
            return task_string(a[1], o->c.id);
        case 7: /* GetCharacteristics */
            put32(a[1], o->c.characteristics);
            return a[1] ? S_OK : E_POINTER;
        case 8: /* GetInstanceGuid */
            put_guid(a[1], o->c.inst);
            return a[1] ? S_OK : E_POINTER;
        case 9: /* GetPnpDevNodeId: a card's, for SetupDi */
            if (!o->c.adapter)
                return E_NOTIMPL;
            ksnprintf(text, sizeof(text), "ROOT\\NET\\%s", o->c.inst + 35);
            return task_string(a[1], text);
        case 10: /* GetClassGuid */
            put_guid(a[1], o->c.cls);
            return a[1] ? S_OK : E_POINTER;
        case 11: /* GetBindName: the instance GUID, as \Device\{...} names the binding */
            return task_string(a[1], o->c.inst);
        case 12: /* GetDeviceStatus */
            put32(a[1], 0);
            return o->c.adapter ? S_OK : E_NOTIMPL;
        case 13: { /* OpenParamKey: the component's Parameters key */
            typedef LONG(WINAPI * create_fn)(HANDLE, const char *, DWORD, char *, DWORD, DWORD, void *, HANDLE *,
                                             DWORD *);
            create_fn create = (create_fn)w32_builtin_lookup("advapi32.dll", "RegCreateKeyExA");
            char sub[200];
            ksnprintf(sub, sizeof(sub), "SYSTEM\\CurrentControlSet\\Control\\Network\\%s\\%s\\Parameters", o->c.cls,
                      o->c.inst);
            HANDLE h = 0;
            LONG err = create ? create((HANDLE)(uintptr_t)0x80000002u, sub, 0, NULL, 0, 0xf003f, NULL, &h, NULL) : 1;
            put_ptr(a[1], err ? 0 : (uint64_t)(uintptr_t)h);
            return HR_FROM_WIN32((uint32_t)err);
        }
        case 14: /* RaisePropertyUi */
            return E_NOTIMPL;
        }
        break;
    case K_ENUM:
        switch (s) {
        case 3: { /* Next(count, components, fetched) */
            uint32_t want = (uint32_t)a[1], got = 0;
            while (got < want && o->at < o->count) {
                char cls[40];
                const char *slash = strchr(o->ids[o->at], '\\');
                size_t n = slash ? (size_t)(slash - o->ids[o->at]) : 0;
                str_copy(cls, o->ids[o->at], MIN(n + 1, sizeof(cls)));
                o->at++;
                if (!slash || !comp_read(cls, slash + 1, &c))
                    continue;
                struct nobj *n2 = nnew(K_COMP);
                if (!n2)
                    break;
                n2->c = c;
                put_ptr(a[2] + got * (w32->win64 ? 8 : 4), (uintptr_t)n2);
                got++;
            }
            put32(a[3], got);
            return got == want ? S_OK : S_FALSE;
        }
        case 4: /* Skip */
            o->at = MIN(o->count, o->at + (int)(uint32_t)a[1]);
            return o->at < o->count ? S_OK : S_FALSE;
        case 5: /* Reset */
            o->at = 0;
            return S_OK;
        case 6: { /* Clone */
            struct nobj *n = nnew(K_ENUM);
            if (n) {
                memcpy(n->ids, o->ids, sizeof(n->ids));
                n->count = o->count;
                n->at = o->at;
            }
            return give(a[1], n);
        }
        }
        break;
    default:
        break;
    }
    return E_NOTIMPL;
}

/* ---- 32-bit programs: a gate function for each slot, with the slot's argument count */

#define P0 uint32_t t
#define P1 P0, uint32_t a1
#define P2 P1, uint32_t a2
#define P3 P2, uint32_t a3
#define P4 P3, uint32_t a4
#define P5 P4, uint32_t a5
#define P6 P5, uint32_t a6
#define P7 P6, uint32_t a7
#define P8 P7, uint32_t a8
#define V0 t
#define V1 V0, a1
#define V2 V1, a2
#define V3 V2, a3
#define V4 V3, a4
#define V5 V4, a5
#define V6 V5, a6
#define V7 V6, a7
#define V8 V7, a8
#define M(k, s, n)                                                                                           \
    static uint32_t WINAPI k##_##s(P##n)                                                                     \
    {                                                                                                        \
        const uint64_t a[] = {V##n};                                                                         \
        return dispatch(k, s, a);                                                                            \
    }
#define UNK(k) M(k, 0, 2) M(k, 1, 0) M(k, 2, 0)

UNK(K_CFG)
M(K_CFG, 3, 1)
M(K_CFG, 4, 0)
M(K_CFG, 5, 0)
M(K_CFG, 6, 0)
M(K_CFG, 7, 2)
M(K_CFG, 8, 2)
M(K_CFG, 9, 3)
static const void *const cfg_vt[] W32_VTABLE = {K_CFG_0, K_CFG_1, K_CFG_2, K_CFG_3, K_CFG_4,
                                                K_CFG_5, K_CFG_6, K_CFG_7, K_CFG_8, K_CFG_9};

UNK(K_LOCK)
M(K_LOCK, 3, 3)
M(K_LOCK, 4, 0)
M(K_LOCK, 5, 1)
static const void *const lock_vt[] W32_VTABLE = {K_LOCK_0, K_LOCK_1, K_LOCK_2, K_LOCK_3, K_LOCK_4, K_LOCK_5};

UNK(K_CLASS)
M(K_CLASS, 3, 2)
M(K_CLASS, 4, 1)
static const void *const class_vt[] W32_VTABLE = {K_CLASS_0, K_CLASS_1, K_CLASS_2, K_CLASS_3, K_CLASS_4};

UNK(K_SETUP)
M(K_SETUP, 3, 3)
M(K_SETUP, 4, 8)
M(K_SETUP, 5, 3)
static const void *const setup_vt[] W32_VTABLE = {K_SETUP_0, K_SETUP_1, K_SETUP_2, K_SETUP_3, K_SETUP_4, K_SETUP_5};

UNK(K_COMP)
M(K_COMP, 3, 1)
M(K_COMP, 4, 1)
M(K_COMP, 5, 1)
M(K_COMP, 6, 1)
M(K_COMP, 7, 1)
M(K_COMP, 8, 1)
M(K_COMP, 9, 1)
M(K_COMP, 10, 1)
M(K_COMP, 11, 1)
M(K_COMP, 12, 1)
M(K_COMP, 13, 1)
M(K_COMP, 14, 3)
static const void *const comp_vt[] W32_VTABLE = {K_COMP_0, K_COMP_1, K_COMP_2,  K_COMP_3,  K_COMP_4,
                                                 K_COMP_5, K_COMP_6, K_COMP_7,  K_COMP_8,  K_COMP_9,
                                                 K_COMP_10, K_COMP_11, K_COMP_12, K_COMP_13, K_COMP_14};

UNK(K_ENUM)
M(K_ENUM, 3, 3)
M(K_ENUM, 4, 1)
M(K_ENUM, 5, 0)
M(K_ENUM, 6, 1)
static const void *const enum_vt[] W32_VTABLE = {K_ENUM_0, K_ENUM_1, K_ENUM_2, K_ENUM_3, K_ENUM_4, K_ENUM_5, K_ENUM_6};

/* ---- 64-bit programs: a stub per slot that names the interface and the slot */

static uint64_t h_slot(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    uint32_t code = (uint32_t)(uintptr_t)t;
    return dispatch((int)(code >> 8), (int)(code & 255), a);
}

static W32_STATE uint64_t *vt64[K_COUNT];

static uint64_t vtable(enum kind k)
{
    static const uint8_t slots[K_COUNT] = {10, 6, 5, 6, 15, 7};
    static const void *const *const vt32[K_COUNT] = {cfg_vt, lock_vt, class_vt, setup_vt, comp_vt, enum_vt};
    if (!w32->win64)
        return (uintptr_t)vt32[k];
    if (vt64[k])
        return (uintptr_t)vt64[k];
    uint64_t *t = w32_zalloc(sizeof(uint64_t) * slots[k]);
    for (int i = 0; t && i < slots[k]; i++) {
        void *stub = w64_target_stub(h_slot, (void *)(uintptr_t)((uint32_t)k << 8 | (uint32_t)i));
        if (!stub) {
            w32_free(t);
            return 0;
        }
        t[i] = (uintptr_t)stub;
    }
    vt64[k] = t;
    return (uintptr_t)t;
}

/* CoCreateInstance(CLSID_CNetCfg): true when the class is this one, with the result in *hr */
bool w32_netcfg_create(const void *clsid, uint64_t out, uint32_t *hr)
{
    if (!clsid || memcmp(clsid, clsid_netcfg, 16))
        return false;
    *hr = out ? give(out, nnew(K_CFG)) : E_POINTER;
    return true;
}

#else

bool w32_netcfg_create(const void *clsid, uint64_t out, uint32_t *hr)
{
    UNUSED(clsid);
    UNUSED(out);
    UNUSED(hr);
    return false;
}

#endif
