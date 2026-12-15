/* NDIS 6 protocol drivers (included by ntk.c after ndisflt.inc): the drivers that sit on top of a network
   card beside SynthOS's own network stack and send and receive whole frames: WinPcap's NPF and the capture
   and raw-Ethernet drivers built from Microsoft's ndisprot sample, VPN clients that carry their own
   protocol, PPPoE and industrial (PROFINET, EtherCAT) stacks, Wake-on-LAN and diagnostics tools. A protocol
   calls NdisRegisterProtocolDriver; ntk then binds it to every network card as NDIS does from the
   bindings an install makes: its BindAdapterHandlerEx gets each card's bind parameters and opens the card
   with NdisOpenAdapterEx.

   An open sits at the top of the card's stack (ndisflt.inc), beside SynthOS: a frame that reaches the top
   goes to SynthOS and, as a list of its own, to every open whose packet filter takes it (directed,
   broadcast, multicast, or everything when promiscuous), which gives the list back with
   NdisReturnNetBufferLists. A list an open sends goes down through the filter modules to the card, and its
   completion comes back to the open's SendNetBufferListsCompleteHandler. Its OID requests go down the same
   way, except the packet filter, which is the open's own as NDIS keeps it; status indications reach every
   open. Unbinding (the card going, the driver deregistering, NdisUnbindAdapter) pauses the open, calls
   UnbindAdapterHandlerEx, and the protocol closes it with NdisCloseAdapterEx. */

/* NDIS_PROTOCOL_DRIVER_CHARACTERISTICS: the handlers, x64 offsets */
#define PC_NAME 0x10
#define PC_BIND 0x28
#define PC_UNBIND 0x30
#define PC_OPEN_COMPLETE 0x38
#define PC_CLOSE_COMPLETE 0x40
#define PC_PNP 0x48
#define PC_OID_COMPLETE 0x58
#define PC_STATUS 0x60
#define PC_RECEIVE 0x68
#define PC_SEND_COMPLETE 0x70
#define PC_SIZE 0x80 /* revision 2, NDIS 6.30: the direct OID completion last */

#define NDIS_STATUS_UNSUPPORTED_MEDIA 0xc0010019u
#define NDIS_STATUS_ADAPTER_NOT_FOUND 0xc0010006u
#define NDIS_STATUS_PAUSED_ 0xc023002au
#define NDIS_PACKET_TYPE_ALL_MULTICAST 0x4u
#define NDIS_PACKET_TYPE_PROMISCUOUS 0x20u
#define NET_EVENT_PAUSE 8
#define NET_EVENT_RESTART 9
#define NET_EVENT_BINDS_COMPLETE 6

struct ndis_pdriver {
    struct drv_obj *obj; /* first, as in struct ndis_driver: NdisRegisterDeviceEx takes either */
    void *ctx;
    uint8_t chars[PC_SIZE];
    bool used;
    const void *declined[8]; /* cards it left (NdisUnbindAdapter) or would not bind to: not bound again */
};
static struct ndis_pdriver ndis_pdrivers[4];

static bool ndis_declined(const struct ndis_pdriver *d, const void *dev)
{
    for (int i = 0; i < (int)ARRAY_SIZE(d->declined); i++)
        if (d->declined[i] == dev)
            return true;
    return false;
}

static void ndis_decline(struct ndis_pdriver *d, const void *dev)
{
    for (int i = 0; i < (int)ARRAY_SIZE(d->declined) && !ndis_declined(d, dev); i++)
        if (!d->declined[i])
            d->declined[i] = dev;
}

struct ndis_open {
    struct ndis_pdriver *drv;
    struct ndis_stack *st;
    void *ctx;   /* the ProtocolBindingContext NdisOpenAdapterEx gave */
    bool opened; /* NdisOpenAdapterEx has succeeded */
    bool running;
    bool unbind_due;
    bool counted; /* in ndis_modules_running, so ntk_service keeps the stack's frames moving */
    volatile bool bind_done, unbind_done;
    NDIS_STATUS bind_status;
    uint32_t filter;
    int rx_out;
    struct ustr adapter_name, section;
    uint16_t names[2][80];
};
static struct ndis_open *ndis_opens[MAX_NDIS_OPENS];
static uint8_t ndis_prot_rx_pool; /* the pool handle of the lists an open receives */

static void *pc(const struct ndis_pdriver *d, int off)
{
    void *p;
    memcpy(&p, d->chars + off, 8);
    return p;
}

static struct ndis_open *ndis_open_valid(const void *h)
{
    for (int i = 0; h && i < MAX_NDIS_OPENS; i++)
        if (ndis_opens[i] == h)
            return ndis_opens[i];
    return NULL;
}

/* the loaded driver whose image holds an address: a protocol's handlers say whose it is */
static struct drv_obj *ndis_driver_at(const void *p)
{
    for (int i = 0; p && i < MAX_DRIVERS; i++)
        if (drivers[i].used && (const uint8_t *)p >= drivers[i].image &&
            (const uint8_t *)p < drivers[i].image + drivers[i].size)
            return drivers[i].obj;
    return NULL;
}

/* ---- the data path: the top of a card's stack */

static bool ndis_open_takes(const struct ndis_open *o, const uint8_t *frame, size_t n, const uint8_t *mac)
{
    uint32_t f = o->filter;
    if (!f || n < 14)
        return false;
    if (f & NDIS_PACKET_TYPE_PROMISCUOUS)
        return true;
    static const uint8_t all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    if (!memcmp(frame, all, 6))
        return f & NDIS_PACKET_TYPE_BROADCAST;
    if (frame[0] & 1)
        return f & (NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_ALL_MULTICAST);
    return (f & NDIS_PACKET_TYPE_DIRECTED) && !memcmp(frame, mac, 6);
}

/* the lists that reached the top: a copy to each open that takes them, in a list of its own */
static void ndis_prot_indicate(struct ndis_stack *s, uint8_t *nbls)
{
    typedef void(MS * recv_fn)(void *, uint8_t *, uint32_t, uint32_t, uint32_t);
    static uint8_t frame[NET_FRAME];
    for (int i = 0; i < s->nopens; i++) {
        struct ndis_open *o = s->opens[i];
        recv_fn recv = o->running ? pc(o->drv, PC_RECEIVE) : NULL;
        if (!recv)
            continue;
        uint8_t *head = NULL, **tail = &head;
        uint32_t count = 0;
        for (uint8_t *l = nbls; l; l = P64(l, NBL_NEXT))
            for (uint8_t *nb = P64(l, NBL_FIRST_NB); nb; nb = P64(nb, NB_NEXT)) {
                size_t n = nb_copy(nb, frame, sizeof(frame));
                if (!ndis_open_takes(o, frame, n, s->dev->mac))
                    continue;
                struct ndis_tx *t = ndis_tx_new(frame, n, &ndis_prot_rx_pool, o);
                if (!t)
                    continue;
                *tail = t->nbl;
                tail = (uint8_t **)(t->nbl + NBL_NEXT);
                count++;
            }
        if (!head)
            continue;
        o->rx_out += (int)count;
        DRIVER_CALL((recv(o->ctx, head, 0, count, 0), 0));
    }
}

/* at the top of the send path: a list an open sent, back to it; false if not an open's */
static bool ndis_prot_send_done(uint8_t *nbl, uint32_t flags)
{
    typedef void(MS * done_fn)(void *, uint8_t *, uint32_t);
    struct ndis_open *o = ndis_open_valid(P64(nbl, NBL_SOURCE));
    if (!o)
        return false;
    done_fn done = pc(o->drv, PC_SEND_COMPLETE);
    P64(nbl, NBL_NEXT) = NULL;
    if (done)
        DRIVER_CALL((done(o->ctx, nbl, flags), 0));
    return true;
}

static void ndis_prot_status(struct ndis_stack *s, const uint8_t *ind)
{
    typedef void(MS * status_fn)(void *, const uint8_t *);
    for (int i = 0; i < s->nopens; i++) {
        status_fn fn = s->opens[i]->opened ? pc(s->opens[i]->drv, PC_STATUS) : NULL;
        if (fn)
            DRIVER_CALL((fn(s->opens[i]->ctx, ind), 0));
    }
}

static void ndis_prot_oid_done(void *open, uint8_t *r, NDIS_STATUS st)
{
    typedef void(MS * done_fn)(void *, uint8_t *, NDIS_STATUS);
    struct ndis_open *o = ndis_open_valid(open);
    done_fn done = o ? pc(o->drv, PC_OID_COMPLETE) : NULL;
    if (done)
        DRIVER_CALL((done(o->ctx, r, st), 0));
}

/* ---- binding */

static NDIS_STATUS ndis_open_event(struct ndis_open *o, uint32_t code)
{
    typedef NDIS_STATUS(MS * pnp_fn)(void *, uint8_t *);
    pnp_fn fn = pc(o->drv, PC_PNP);
    if (!fn || !o->opened)
        return NDIS_STATUS_SUCCESS;
    uint8_t ev[0x48] = {0x80, 1, 0x48}; /* NET_PNP_EVENT_NOTIFICATION */
    U32(ev, 8) = code;                  /* NetPnPEvent.NetEvent */
    return DRIVER_CALL(fn(o->ctx, ev));
}

static void ndis_open_remove(struct ndis_open *o)
{
    struct ndis_stack *s = o->st;
    for (int i = 0; i < s->nopens; i++)
        if (s->opens[i] == o) {
            for (int k = i; k + 1 < s->nopens; k++)
                s->opens[k] = s->opens[k + 1];
            s->nopens--;
            break;
        }
    for (int i = 0; i < MAX_NDIS_OPENS; i++)
        if (ndis_opens[i] == o)
            ndis_opens[i] = NULL;
    for (int i = 0; i < (int)ARRAY_SIZE(s->waits); i++)
        if (s->waits[i].open == o)
            s->waits[i].req = NULL;
    if (o->counted)
        ndis_modules_running--;
    kfree(o);
}

static void ndis_bind_one(struct ndis_stack *s, struct ndis_pdriver *d)
{
    typedef NDIS_STATUS(MS * bind_fn)(void *, void *, uint8_t *);
    for (int i = 0; i < s->nopens; i++)
        if (s->opens[i]->drv == d)
            return;
    if (ndis_declined(d, s->dev))
        return;
    bind_fn bind = pc(d, PC_BIND);
    int slot = -1;
    for (int i = 0; i < MAX_NDIS_OPENS && slot < 0; i++)
        if (!ndis_opens[i])
            slot = i;
    struct ndis_open *o = bind && slot >= 0 && s->nopens < MAX_STACK_OPENS ? kzalloc(sizeof(*o)) : NULL;
    if (!o)
        return;
    int index = net_index_of(s->dev);
    char text[80];
    ksnprintf(text, sizeof(text), "\\DEVICE\\{5A1E0000-0000-4000-8000-0000000000%02X}", index + 1);
    fmod_name(&o->adapter_name, o->names[0], text);
    fmod_name(&o->section, o->names[1], "Linkage");
    o->drv = d;
    o->st = s;
    ndis_opens[slot] = o;
    s->opens[s->nopens++] = o;

    /* NDIS_BIND_PARAMETERS: the card as the protocol sees it */
    bool link = !s->dev->link || s->dev->link(s->dev);
    uint64_t luid = (uint64_t)6 << 48 | (uint32_t)(index + 1);
    uint8_t bp[0x110] = {0x86, 1}; /* NDIS_OBJECT_TYPE_BIND_PARAMETERS, revision 1 */
    *(uint16_t *)(bp + 2) = 0xd8;
    P64(bp, 0x08) = &o->section;
    P64(bp, 0x10) = &o->adapter_name;
    U32(bp, 0x20) = 0;    /* NdisMedium802_3 */
    U32(bp, 0x24) = 1500; /* MtuSize */
    *(uint64_t *)(bp + 0x28) = *(uint64_t *)(bp + 0x30) = 1000000000ull;
    *(uint64_t *)(bp + 0x38) = *(uint64_t *)(bp + 0x40) = 1000000000ull;
    U32(bp, 0x48) = link ? 1 : 2; /* MediaConnectState */
    U32(bp, 0x4c) = 2;            /* full duplex */
    U32(bp, 0x50) = 1500;         /* LookaheadSize */
    U32(bp, 0x60) = 0x2f;         /* SupportedPacketFilters */
    U32(bp, 0x64) = 32;           /* MaxMulticastListSize */
    *(uint16_t *)(bp + 0x68) = 6;
    memcpy(bp + 0x6a, s->dev->mac, 6); /* CurrentMacAddress */
    memcpy(bp + 0x8a, s->dev->mac, 6); /* PermanentMacAddress */
    U32(bp, 0xac) = s->dev->wireless ? 9 : 0;
    *(uint64_t *)(bp + 0xb8) = luid; /* BoundIfNetluid */
    U32(bp, 0xc0) = (uint32_t)(index + 1);
    *(uint64_t *)(bp + 0xc8) = luid; /* LowestIfNetluid */
    U32(bp, 0xd0) = (uint32_t)(index + 1);

    NDIS_STATUS st = DRIVER_CALL(bind(d->ctx, o, bp));
    if (st == NDIS_STATUS_PENDING)
        st = ndis_wait(&o->bind_done, 5000) ? o->bind_status : (NDIS_STATUS)NDIS_STATUS_FAILURE;
    if (st != NDIS_STATUS_SUCCESS || !o->opened) {
        klog("ntk: ndis: protocol did not bind to %s: %x", s->dev->name, (uint32_t)st);
        ndis_decline(d, s->dev);
        ndis_open_remove(o);
        return;
    }
    o->running = o->counted = true;
    ndis_modules_running++;
    klog("ntk: ndis: protocol bound to %s", s->dev->name);
}

static void ndis_unbind_one(struct ndis_open *o)
{
    typedef NDIS_STATUS(MS * unbind_fn)(void *, void *);
    struct ndis_stack *s = o->st;
    ndis_stack_quiet(s);
    if (o->opened) {
        ndis_open_event(o, NET_EVENT_PAUSE);
        o->running = false;
        unbind_fn unbind = pc(o->drv, PC_UNBIND);
        o->unbind_done = false;
        NDIS_STATUS st = unbind ? DRIVER_CALL(unbind(o, o->ctx)) : NDIS_STATUS_SUCCESS;
        if (st == NDIS_STATUS_PENDING)
            ndis_wait(&o->unbind_done, 5000);
        if (o->opened)
            klog("ntk: ndis: protocol unbound from %s without closing it", s->dev->name);
    }
    klog("ntk: ndis: protocol unbound from %s", s->dev->name);
    ndis_open_remove(o);
}

/* from ndis_attach_pending(): every registered protocol on every card it is not bound to yet, and the unbinds asked */
static void ndis_bind_pending(void)
{
    for (int i = 0; i < MAX_NDIS_OPENS; i++)
        if (ndis_opens[i] && ndis_opens[i]->unbind_due) {
            ndis_decline(ndis_opens[i]->drv, ndis_opens[i]->st->dev);
            ndis_unbind_one(ndis_opens[i]);
        }
    for (int k = 0; k < (int)ARRAY_SIZE(ndis_pdrivers); k++) {
        if (!ndis_pdrivers[k].used)
            continue;
        for (int i = 0; i < net_interface_count(); i++) {
            struct net_iface *f = net_interface(i);
            if (!f || !f->dev || net_dev_gone(f->dev))
                continue;
            struct ndis_stack *s = ndis_stack_new(f->dev);
            if (s)
                ndis_bind_one(s, &ndis_pdrivers[k]);
        }
    }
}

/* a card going away: its opens are unbound first */
static void ndis_prot_card_gone(struct ndis_stack *s)
{
    while (s->nopens)
        ndis_unbind_one(s->opens[s->nopens - 1]);
    for (int k = 0; k < (int)ARRAY_SIZE(ndis_pdrivers); k++)
        for (int i = 0; i < (int)ARRAY_SIZE(ndis_pdrivers[k].declined); i++)
            if (ndis_pdrivers[k].declined[i] == s->dev)
                ndis_pdrivers[k].declined[i] = NULL;
}

/* ---- the protocol driver's calls */

static MS NDIS_STATUS NdisRegisterProtocolDriver(void *ctx, const uint8_t *chars, struct ndis_pdriver **out)
{
    if (!chars || !out || chars[0] != 0x95 /* NDIS_OBJECT_TYPE_PROTOCOL_DRIVER_CHARACTERISTICS */)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    uint16_t size = *(const uint16_t *)(chars + 2);
    if (size < 0x78)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    for (int i = 0; i < (int)ARRAY_SIZE(ndis_pdrivers); i++) {
        struct ndis_pdriver *d = &ndis_pdrivers[i];
        if (d->used)
            continue;
        memset(d, 0, sizeof(*d));
        memcpy(d->chars, chars, MIN((size_t)size, sizeof(d->chars)));
        d->ctx = ctx;
        d->obj = ndis_driver_at(pc(d, PC_BIND));
        if (!d->obj)
            return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
        for (int j = 0; j < IRP_MJ_COUNT; j++) /* its control devices: NdisRegisterDeviceEx's dispatch table */
            if (ndis_default_major(d->obj->major[j]))
                d->obj->major[j] = (void *)ndis_dispatch;
        d->used = true;
        *out = d;
        ndis_attach_due = true; /* NDIS binds it once DriverEntry has returned */
        return NDIS_STATUS_SUCCESS;
    }
    return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
}

static MS void NdisDeregisterProtocolDriver(struct ndis_pdriver *d)
{
    if (!d || d < ndis_pdrivers || d >= ndis_pdrivers + ARRAY_SIZE(ndis_pdrivers) || !d->used)
        return;
    for (int i = 0; i < MAX_NDIS_OPENS; i++)
        if (ndis_opens[i] && ndis_opens[i]->drv == d)
            ndis_unbind_one(ndis_opens[i]);
    d->used = false;
}

/* NDIS_OPEN_PARAMETERS: the media the protocol takes; the card is 802.3 */
static MS NDIS_STATUS NdisOpenAdapterEx(struct ndis_pdriver *d, void *binding_ctx, const uint8_t *params,
                                        struct ndis_open *o, struct ndis_open **out)
{
    if (!ndis_open_valid(o) || o->drv != d || !params || !out)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    if (o->opened)
        return (NDIS_STATUS)NDIS_STATUS_FAILURE;
    const uint32_t *media = P64(params, 0x10);
    uint32_t count = U32(params, 0x18);
    uint32_t *selected = P64(params, 0x20);
    uint32_t i = 0;
    while (media && i < count && media[i] != 0 /* NdisMedium802_3 */)
        i++;
    if (!media || i == count)
        return (NDIS_STATUS)NDIS_STATUS_UNSUPPORTED_MEDIA;
    if (selected)
        *selected = i;
    o->ctx = binding_ctx;
    o->opened = true;
    *out = o;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisCompleteBindAdapterEx(struct ndis_open *o, NDIS_STATUS st, NDIS_STATUS open_st)
{
    (void)open_st;
    if (!ndis_open_valid(o))
        return;
    o->bind_status = st;
    o->bind_done = true;
}

static MS NDIS_STATUS NdisCloseAdapterEx(struct ndis_open *o)
{
    if (!ndis_open_valid(o) || !o->opened)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    o->running = false;
    o->opened = false; /* lists still out come back to the pool, which does not need the open */
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisCompleteUnbindAdapterEx(struct ndis_open *o)
{
    if (ndis_open_valid(o))
        o->unbind_done = true;
}

static MS NDIS_STATUS NdisUnbindAdapter(struct ndis_open *o)
{
    if (!ndis_open_valid(o))
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    o->unbind_due = true; /* NDIS unbinds it a moment later, from its own thread */
    ndis_attach_due = true;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisSendNetBufferLists(struct ndis_open *o, uint8_t *nbls, uint32_t port, uint32_t flags)
{
    typedef void(MS * done_fn)(void *, uint8_t *, uint32_t);
    o = ndis_open_valid(o);
    if (!o || !nbls)
        return;
    for (uint8_t *l = nbls; l; l = P64(l, NBL_NEXT))
        P64(l, NBL_SOURCE) = o;
    if (!o->running) { /* NDIS completes what a paused binding sends at once */
        for (uint8_t *l = nbls; l; l = P64(l, NBL_NEXT))
            U32(l, NBL_STATUS) = NDIS_STATUS_PAUSED_;
        done_fn done = pc(o->drv, PC_SEND_COMPLETE);
        if (done)
            DRIVER_CALL((done(o->ctx, nbls, flags & 1), 0));
        return;
    }
    ndis_stack_send_down(o->st, o->st->nmods + 1, nbls, port, flags);
}

static MS void NdisReturnNetBufferLists(void *h, uint8_t *nbls, uint32_t flags)
{
    (void)flags;
    struct ndis_open *o = ndis_open_valid(h);
    while (nbls) {
        uint8_t *next = P64(nbls, NBL_NEXT);
        if (P64(nbls, NBL_POOL) == &ndis_prot_rx_pool) {
            if (o && P64(nbls, NBL_SOURCE) == o)
                o->rx_out--;
            kfree(nbls);
        } else {
            klog("ntk: ndis: a protocol returned a list that was not its own");
        }
        nbls = next;
    }
}

static MS NDIS_STATUS NdisOidRequest(struct ndis_open *o, uint8_t *r)
{
    o = ndis_open_valid(o);
    if (!o || !r || !o->opened)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    uint32_t type = U32(r, 4), oid = U32(r, 0x20);
    if (oid == OID_GEN_CURRENT_PACKET_FILTER) { /* the open's own, as NDIS keeps one for each binding */
        NDIS_STATUS st;
        if (type != 1)
            return oid_put(r, &o->filter, 4, &st), st;
        if (U32(r, 0x30) < 4) {
            U32(r, 0x3c) = 4; /* BytesNeeded */
            return (NDIS_STATUS)NDIS_STATUS_INVALID_LENGTH;
        }
        o->filter = *(const uint32_t *)P64(r, 0x28);
        U32(r, 0x38) = 4; /* BytesRead */
        return NDIS_STATUS_SUCCESS;
    }
    ndis_prot_asking = o;
    NDIS_STATUS st = ndis_stack_request_down(o->st, o->st->nmods + 1, r);
    ndis_prot_asking = NULL;
    return st;
}

#define NDISPROT_EXPORTS                                                                                     \
    E(NdisRegisterProtocolDriver), E(NdisDeregisterProtocolDriver), E(NdisOpenAdapterEx),                    \
        E(NdisCompleteBindAdapterEx), E(NdisCloseAdapterEx), E(NdisCompleteUnbindAdapterEx),                 \
        E(NdisUnbindAdapter), E(NdisSendNetBufferLists), E(NdisReturnNetBufferLists), E(NdisOidRequest),     \
        A("NdisCancelSendNetBufferLists", ndis_nothing), A("NdisCancelOidRequest", ndis_nothing)
