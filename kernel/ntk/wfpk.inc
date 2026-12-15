/* Windows Filtering Platform callout drivers (included by ntk.c after ndisprot.inc): fwpkclnt.sys, which
   firewalls, VPN clients, parental controls and network monitors load to see each connection a program makes.
   The driver registers its callouts with FwpsCalloutRegister and adds the filters that name them through the
   same management calls programs make to fwpuclnt.dll (here with NTSTATUS results); a program's service may
   add such filters too. The engine (kernel/net/wfp.c) then asks the driver's classifyFn about every connect,
   listen and accept of a Windows program that such a filter matches, with that ALE layer's values (the
   application id, addresses, ports, protocol) and the program's process id and path as metadata; the action it
   sets blocks or permits, or lets the next filter decide. Its notifyFn hears of each filter that names the
   callout as it is added (and may refuse it) or deleted.

   Not yet: the transport, stream and IP packet layers (and with them packet injection, whose handles are
   handed out so drivers that create them at load start), pended classifies, flow contexts and IPv6. A
   callout that a driver leaves registered when it unloads is dropped with it. */

#define X64 true
#define w64_ptr(v) ((void *)(uintptr_t)(v))
#include "../win32/wfp_read.h"

#define WFPK_MAX_CALLOUTS 64
#define FWPS_RIGHT_ACTION_WRITE 0x1u
#define FWPS_METADATA_FIELD_PROCESS_PATH 0x8u
#define FWPS_METADATA_FIELD_PROCESS_ID 0x20u
#define FWPM_SERVICE_RUNNING 3u

/* FWPS_CALLOUT0..3 (the same layout in each): the key, flags and the three functions */
#define CALLOUT_FLAGS 0x10
#define CALLOUT_CLASSIFY 0x18
#define CALLOUT_NOTIFY 0x20
#define CALLOUT_FLOW_DELETE 0x28

/* FWPS_FILTER0..3 (the same layout in each), with the 64-bit weight its FWP_VALUE0 points at after it */
#define FS_ID 0x00
#define FS_WEIGHT 0x08
#define FS_SUBLAYER_WEIGHT 0x18
#define FS_FLAGS 0x1a
#define FS_ACTION 0x28
#define FS_CALLOUT_ID 0x2c
#define FS_CONTEXT 0x30
#define FS_SIZE 0x40

/* FWPS_INCOMING_METADATA_VALUES0 and FWPS_CLASSIFY_OUT0 */
#define MD_CURRENT 0x00
#define MD_PROCESS_PATH 0x30
#define MD_PROCESS_ID 0x40
#define MD_SIZE 0x200 /* past its last field on every Windows version */
#define CO_ACTION 0x00
#define CO_FILTER_ID 0x10
#define CO_RIGHTS 0x18
#define CO_OUT_SIZE 0x28

struct wfpk_callout {
    uint8_t key[16];
    uint32_t id;
    int version; /* FwpsCalloutRegister0..3: version 0 has no classify context */
    void *classify, *notify, *flow_delete;
};

static struct wfpk_callout *wfpk_callouts[WFPK_MAX_CALLOUTS];

/* the ALE layers the engine classifies: FWPS_LAYER_* and the FWPS_FIELD_* index of each value (0xff: none) */
#define NO_FIELD 0xff
static const struct wfpk_layer {
    const uint8_t *guid;
    uint16_t id;
    uint8_t count, app, local_ip, local_port, protocol, remote_ip, remote_port, flags, compartment;
} wfpk_layers[] = {
    {WFP_LAYER_ALE_AUTH_LISTEN_V4, 40, 14, 0, 2, 4, NO_FIELD, NO_FIELD, NO_FIELD, 6, 13},
    {WFP_LAYER_ALE_AUTH_RECV_ACCEPT_V4, 44, 39, 0, 2, 4, 5, 6, 7, 11, 34},
    {WFP_LAYER_ALE_AUTH_CONNECT_V4, 48, 41, 0, 2, 4, 5, 6, 7, 12, 36},
};

/* an FWP_VALUE0 */
struct fwp_value {
    uint32_t type, pad;
    uint64_t v;
};

/* the engine's FWP_E_* as the kernel's STATUS_FWP_* */
static NTSTATUS wfpk_status(uint32_t st)
{
    if (!st)
        return STATUS_SUCCESS;
    if ((st & 0xffff0000u) == 0x80320000u)
        return (NTSTATUS)(0xc0220000u | (st & 0xffffu));
    if (st == WFP_E_OUTOFMEMORY)
        return STATUS_INSUFFICIENT_RESOURCES;
    return (NTSTATUS)st;
}

/* the FWPS_FILTER a callout is shown for f (FS_SIZE + 8 bytes) */
static void wfpk_filter(const struct wfpk_callout *c, const struct wfp_filter *f, uint8_t *out)
{
    memset(out, 0, FS_SIZE + 8);
    memcpy(out + FS_ID, &f->id, 8);
    memcpy(out + FS_SIZE, &f->weight, 8);
    struct fwp_value w = {WFP_UINT64, 0, (uint64_t)(uintptr_t)(out + FS_SIZE)};
    memcpy(out + FS_WEIGHT, &w, sizeof(w));
    struct wfp_object sub;
    uint16_t sw = wfp_sublayer_get(f->sublayer, &sub) ? 0 : (uint16_t)sub.weight;
    memcpy(out + FS_SUBLAYER_WEIGHT, &sw, 2);
    uint16_t flags = (f->flags & WFP_FILTER_CLEAR_ACTION_RIGHT ? 0x1 : 0) |
                     (f->flags & WFP_FILTER_PERMIT_IF_CALLOUT_UNREGISTERED ? 0x2 : 0);
    memcpy(out + FS_FLAGS, &flags, 2);
    memcpy(out + FS_ACTION, &f->action, 4);
    memcpy(out + FS_CALLOUT_ID, &c->id, 4);
    memcpy(out + FS_CONTEXT, &f->context, 8);
}

typedef MS void (*classify0_fn)(const void *in, const void *meta, void *layer_data, const void *filter,
                                uint64_t flow_context, void *out);
typedef MS void (*classify1_fn)(const void *in, const void *meta, void *layer_data, const void *classify_context,
                                const void *filter, uint64_t flow_context, void *out);
typedef MS NTSTATUS (*notify_fn)(uint32_t type, const uint8_t *filter_key, void *filter);

struct wfpk_classify_data {
    struct fwp_value values[48];
    uint8_t in[16], meta[MD_SIZE], filter[FS_SIZE + 8], out[CO_OUT_SIZE];
    struct {
        uint32_t size, pad;
        uint64_t data;
    } path;
    uint16_t app[WFP_TEXT];
};

static void wfpk_set(struct fwp_value *vals, uint8_t field, uint32_t type, uint64_t v)
{
    if (field != NO_FIELD)
        vals[field] = (struct fwp_value){type, 0, v};
}

/* the engine asks a driver's callout about a connection */
static void wfpk_classify(void *ctx, const struct wfp_values *v, const struct wfp_filter *f,
                          struct wfp_classify *answer)
{
    struct wfpk_callout *c = ctx;
    const struct wfpk_layer *l = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(wfpk_layers); i++)
        if (!memcmp(wfpk_layers[i].guid, v->layer, 16))
            l = &wfpk_layers[i];
    struct wfpk_classify_data *d = l ? kzalloc(sizeof(*d)) : NULL;
    if (!d)
        return; /* a layer this host does not describe to drivers: the next filter decides */
    size_t n = 0;
    for (; v->app[n] && n + 1 < WFP_TEXT; n++)
        d->app[n] = (uint8_t)v->app[n];
    d->path.size = (uint32_t)(n + 1) * 2;
    d->path.data = (uint64_t)(uintptr_t)d->app;
    if (n)
        wfpk_set(d->values, l->app, WFP_BYTE_BLOB, (uint64_t)(uintptr_t)&d->path);
    wfpk_set(d->values, l->local_ip, WFP_UINT32, v->local_ip);
    wfpk_set(d->values, l->local_port, WFP_UINT16, v->local_port);
    wfpk_set(d->values, l->protocol, WFP_UINT8, v->protocol);
    wfpk_set(d->values, l->remote_ip, WFP_UINT32, v->remote_ip);
    wfpk_set(d->values, l->remote_port, WFP_UINT16, v->remote_port);
    wfpk_set(d->values, l->flags, WFP_UINT32, v->flags);
    wfpk_set(d->values, l->compartment, WFP_UINT32, 1); /* the default network compartment */
    uint32_t count = l->count;
    uint64_t values = (uint64_t)(uintptr_t)d->values;
    memcpy(d->in, &l->id, 2);
    memcpy(d->in + 4, &count, 4);
    memcpy(d->in + 8, &values, 8);
    uint32_t present = FWPS_METADATA_FIELD_PROCESS_ID | (n ? FWPS_METADATA_FIELD_PROCESS_PATH : 0);
    uint64_t path = n ? (uint64_t)(uintptr_t)&d->path : 0, pid = v->pid;
    memcpy(d->meta + MD_CURRENT, &present, 4);
    memcpy(d->meta + MD_PROCESS_PATH, &path, 8);
    memcpy(d->meta + MD_PROCESS_ID, &pid, 8);
    wfpk_filter(c, f, d->filter);
    uint32_t action = WFP_ACTION_CONTINUE, rights = FWPS_RIGHT_ACTION_WRITE;
    memcpy(d->out + CO_ACTION, &action, 4);
    memcpy(d->out + CO_FILTER_ID, &f->id, 8);
    memcpy(d->out + CO_RIGHTS, &rights, 4);
    if (c->version == 0)
        DRIVER_CALL((((classify0_fn)c->classify)(d->in, d->meta, NULL, d->filter, 0, d->out), 0));
    else
        DRIVER_CALL((((classify1_fn)c->classify)(d->in, d->meta, NULL, NULL, d->filter, 0, d->out), 0));
    memcpy(&action, d->out + CO_ACTION, 4);
    memcpy(&rights, d->out + CO_RIGHTS, 4);
    answer->action = action;
    answer->hard = !(rights & FWPS_RIGHT_ACTION_WRITE);
    kfree(d);
}

/* the engine tells a driver of a filter that names its callout: added (0) or deleted (1) */
static uint32_t wfpk_notify(void *ctx, int type, const struct wfp_filter *f)
{
    struct wfpk_callout *c = ctx;
    if (!c->notify)
        return WFP_OK;
    uint8_t filter[FS_SIZE + 8];
    wfpk_filter(c, f, filter);
    NTSTATUS st = DRIVER_CALL(((notify_fn)c->notify)((uint32_t)type, f->key, filter));
    return type == 0 && st < 0 ? (uint32_t)st : WFP_OK;
}

static NTSTATUS wfpk_register(int version, const uint8_t *callout, uint32_t *id)
{
    if (!callout)
        return STATUS_INVALID_PARAMETER;
    int slot = -1;
    for (int i = 0; i < WFPK_MAX_CALLOUTS && slot < 0; i++)
        if (!wfpk_callouts[i])
            slot = i;
    struct wfpk_callout *c = slot >= 0 ? kzalloc(sizeof(*c)) : NULL;
    if (!c)
        return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(c->key, callout, 16);
    c->version = version;
    memcpy(&c->classify, callout + CALLOUT_CLASSIFY, 8);
    memcpy(&c->notify, callout + CALLOUT_NOTIFY, 8);
    memcpy(&c->flow_delete, callout + CALLOUT_FLOW_DELETE, 8);
    wfpk_callouts[slot] = c;
    uint32_t st = wfp_callout_register(c->key, wfpk_classify, wfpk_notify, c, &c->id);
    if (st) {
        wfpk_callouts[slot] = NULL;
        kfree(c);
        return wfpk_status(st);
    }
    if (id)
        *id = c->id;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FwpsCalloutRegister0(void *device, const uint8_t *callout, uint32_t *id)
{
    UNUSED(device);
    return wfpk_register(0, callout, id);
}

static MS NTSTATUS FwpsCalloutRegister1(void *device, const uint8_t *callout, uint32_t *id)
{
    UNUSED(device);
    return wfpk_register(1, callout, id);
}

static MS NTSTATUS FwpsCalloutRegister2(void *device, const uint8_t *callout, uint32_t *id)
{
    UNUSED(device);
    return wfpk_register(2, callout, id);
}

static MS NTSTATUS FwpsCalloutRegister3(void *device, const uint8_t *callout, uint32_t *id)
{
    UNUSED(device);
    return wfpk_register(3, callout, id);
}

static NTSTATUS wfpk_unregister(const uint8_t *key, uint32_t id)
{
    for (int i = 0; i < WFPK_MAX_CALLOUTS; i++) {
        struct wfpk_callout *c = wfpk_callouts[i];
        if (!c || (key ? memcmp(c->key, key, 16) : c->id != id))
            continue;
        NTSTATUS st = wfpk_status(wfp_callout_unregister(c->key, 0));
        wfpk_callouts[i] = NULL;
        kfree(c);
        return st;
    }
    return wfpk_status(WFP_E_CALLOUT_NOT_FOUND);
}

static MS NTSTATUS FwpsCalloutUnregisterById0(uint32_t id)
{
    return wfpk_unregister(NULL, id);
}

static MS NTSTATUS FwpsCalloutUnregisterByKey0(const uint8_t *key)
{
    return key ? wfpk_unregister(key, 0) : STATUS_INVALID_PARAMETER;
}

/* a driver that unloads with callouts registered: they go, without calling into it */
static void wfpk_drop(const uint8_t *image, uint32_t size)
{
    for (int i = 0; i < WFPK_MAX_CALLOUTS; i++) {
        struct wfpk_callout *c = wfpk_callouts[i];
        uintptr_t f = c ? (uintptr_t)c->classify : 0;
        if (c && f >= (uintptr_t)image && f < (uintptr_t)image + size) {
            c->notify = NULL;
            wfpk_unregister(c->key, 0);
        }
    }
}

/* ---- the management calls in the kernel: an engine handle is the engine's session number */

static uint32_t wfpk_session(void *engine)
{
    return (uint32_t)(uintptr_t)engine;
}

static MS NTSTATUS FwpmEngineOpen0(const uint16_t *server, uint32_t authn, void *identity, const uint8_t *session,
                                   void **engine)
{
    UNUSED(server);
    UNUSED(authn);
    UNUSED(identity);
    if (!engine)
        return STATUS_INVALID_PARAMETER;
    uint32_t s = wfp_session_open(session ? u32_at(session, O_FLAGS) : 0);
    if (!s)
        return STATUS_INSUFFICIENT_RESOURCES;
    *engine = (void *)(uintptr_t)s;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FwpmEngineClose0(void *engine)
{
    wfp_session_close(wfpk_session(engine));
    return STATUS_SUCCESS;
}

static MS NTSTATUS FwpmTransactionBegin0(void *engine, uint32_t flags)
{
    UNUSED(flags);
    return wfpk_status(wfp_txn_begin(wfpk_session(engine)));
}

static MS NTSTATUS FwpmTransactionCommit0(void *engine)
{
    return wfpk_status(wfp_txn_commit(wfpk_session(engine)));
}

static MS NTSTATUS FwpmTransactionAbort0(void *engine)
{
    return wfpk_status(wfp_txn_abort(wfpk_session(engine)));
}

static MS NTSTATUS FwpmProviderAdd0(void *engine, const uint8_t *p, void *sd)
{
    UNUSED(sd);
    if (!p)
        return STATUS_INVALID_PARAMETER;
    struct wfp_object o;
    read_provider(p, &o);
    return wfpk_status(wfp_provider_add(wfpk_session(engine), &o));
}

static MS NTSTATUS FwpmProviderDeleteByKey0(void *engine, const uint8_t *key)
{
    return key ? wfpk_status(wfp_provider_delete(wfpk_session(engine), key)) : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS FwpmSubLayerAdd0(void *engine, const uint8_t *s, void *sd)
{
    UNUSED(sd);
    if (!s)
        return STATUS_INVALID_PARAMETER;
    struct wfp_object o;
    read_sublayer(s, &o);
    return wfpk_status(wfp_sublayer_add(wfpk_session(engine), &o));
}

static MS NTSTATUS FwpmSubLayerDeleteByKey0(void *engine, const uint8_t *key)
{
    return key ? wfpk_status(wfp_sublayer_delete(wfpk_session(engine), key)) : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS FwpmCalloutAdd0(void *engine, const uint8_t *c, void *sd, uint32_t *id)
{
    UNUSED(sd);
    if (!c)
        return STATUS_INVALID_PARAMETER;
    struct wfp_object o;
    read_callout(c, &o);
    uint32_t st = wfp_callout_add(wfpk_session(engine), &o);
    if (!st && id)
        *id = o.id;
    return wfpk_status(st);
}

static MS NTSTATUS FwpmCalloutDeleteByKey0(void *engine, const uint8_t *key)
{
    return key ? wfpk_status(wfp_callout_delete(wfpk_session(engine), key, 0)) : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS FwpmCalloutDeleteById0(void *engine, uint32_t id)
{
    return wfpk_status(wfp_callout_delete(wfpk_session(engine), NULL, id));
}

static MS NTSTATUS FwpmFilterAdd0(void *engine, const uint8_t *filter, void *sd, uint64_t *id)
{
    UNUSED(sd);
    if (!filter)
        return STATUS_INVALID_PARAMETER;
    struct wfp_filter *f = kzalloc(sizeof(*f));
    if (!f)
        return STATUS_INSUFFICIENT_RESOURCES;
    uint32_t st = read_filter(filter, f);
    if (!st)
        st = wfp_filter_add(wfpk_session(engine), f);
    if (!st && id)
        *id = f->id;
    kfree(f);
    return wfpk_status(st);
}

static MS NTSTATUS FwpmFilterDeleteById0(void *engine, uint64_t id)
{
    return wfpk_status(wfp_filter_delete(wfpk_session(engine), NULL, id));
}

static MS NTSTATUS FwpmFilterDeleteByKey0(void *engine, const uint8_t *key)
{
    return key ? wfpk_status(wfp_filter_delete(wfpk_session(engine), key, 0)) : STATUS_INVALID_PARAMETER;
}

/* nothing the kernel calls here hands back memory */
static MS void FwpmFreeMemory0(void **p)
{
    if (p)
        *p = NULL;
}

/* the Base Filtering Engine is always running, so a driver that waits for it never waits */
static MS uint32_t FwpmBfeStateGet0(void)
{
    return FWPM_SERVICE_RUNNING;
}

static MS NTSTATUS FwpmBfeStateSubscribeChanges0(void *device, void *callback, void *context, void **handle)
{
    UNUSED(device);
    UNUSED(callback);
    UNUSED(context);
    if (!handle)
        return STATUS_INVALID_PARAMETER;
    *handle = (void *)(uintptr_t)0x5746504bu;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FwpmBfeStateUnsubscribeChanges0(void *handle)
{
    UNUSED(handle);
    return STATUS_SUCCESS;
}

/* injection handles: drivers create them when they load; nothing is injected yet */
static MS NTSTATUS FwpsInjectionHandleCreate0(uint16_t family, uint32_t flags, void **handle)
{
    UNUSED(family);
    UNUSED(flags);
    if (!handle)
        return STATUS_INVALID_PARAMETER;
    *handle = (void *)(uintptr_t)0x57465049u;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FwpsInjectionHandleDestroy0(void *handle)
{
    UNUSED(handle);
    return STATUS_SUCCESS;
}

/* no packet a driver sees was injected (FWPS_PACKET_NOT_INJECTED) */
static MS uint32_t FwpsQueryPacketInjectionState0(void *handle, void *nbl, void **context)
{
    UNUSED(handle);
    UNUSED(nbl);
    if (context)
        *context = NULL;
    return 0;
}

#define WFPK_EXPORTS                                                                                         \
    E(FwpsCalloutRegister0), E(FwpsCalloutRegister1), E(FwpsCalloutRegister2), E(FwpsCalloutRegister3),      \
        E(FwpsCalloutUnregisterById0), E(FwpsCalloutUnregisterByKey0), E(FwpmEngineOpen0),                   \
        E(FwpmEngineClose0), E(FwpmTransactionBegin0), E(FwpmTransactionCommit0), E(FwpmTransactionAbort0),  \
        E(FwpmProviderAdd0), E(FwpmProviderDeleteByKey0), E(FwpmSubLayerAdd0), E(FwpmSubLayerDeleteByKey0),  \
        E(FwpmCalloutAdd0), E(FwpmCalloutDeleteByKey0), E(FwpmCalloutDeleteById0), E(FwpmFilterAdd0),        \
        E(FwpmFilterDeleteById0), E(FwpmFilterDeleteByKey0), E(FwpmFreeMemory0), E(FwpmBfeStateGet0),        \
        E(FwpmBfeStateSubscribeChanges0), E(FwpmBfeStateUnsubscribeChanges0), E(FwpsInjectionHandleCreate0), \
        E(FwpsInjectionHandleDestroy0), E(FwpsQueryPacketInjectionState0)
