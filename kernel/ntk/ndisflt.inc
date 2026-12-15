/* NDIS 6 lightweight filters (included by ntk.c after ndis.inc): the drivers that sit between a network card
   and the protocols above it and see, change, drop or add frames on their way: Npcap (Wireshark, nmap),
   traffic shapers, firewalls and VPN clients that work at the frame level, parental controls. A filter driver
   calls NdisFRegisterFilterDriver; ntk then attaches one module of it to every network card, the built-in
   ones (e1000, Realtek, virtio) and the Windows miniports alike, and makes the card's sends and receives go
   through the modules, the newest on top.

   Each card gets a stack: level 0 is the card, levels 1..n the modules from the bottom, n + 1 the SynthOS
   network stack. A frame SynthOS sends becomes a NET_BUFFER_LIST that goes down through each module with a
   send handler, reaches the card as a frame, and its completion goes back up through each module with a
   completion handler. A frame the card receives goes up the same way through the receive handlers, and the
   list comes back down through the return handlers once SynthOS has its copy. Each handler may be absent; a
   module that has one passes on what is not its own, as NDIS requires. OID requests go down to the card: ntk
   answers the general ones (addresses, sizes, link) for every card, and a Windows miniport gets the rest.

   The modules attach after DriverEntry returns, from ntk_service(), as NDIS attaches them after the driver
   has finished starting; cards that come later get them when they appear. A module is in the data path once
   its Restart has finished, and leaves it before Pause; nothing of SynthOS's is out in the stack when it
   attaches or detaches, because the stack's own lists are given back first. */

/* NDIS_FILTER_DRIVER_CHARACTERISTICS: the handlers, x64 offsets */
#define FC_ATTACH 0x50
#define FC_DETACH 0x58
#define FC_RESTART 0x60
#define FC_PAUSE 0x68
#define FC_SEND 0x70
#define FC_SEND_COMPLETE 0x78
#define FC_RECEIVE 0x88
#define FC_RETURN 0x90
#define FC_OID 0x98
#define FC_OID_COMPLETE 0xa0
#define FC_STATUS 0xc0
#define FC_SIZE 0xf0 /* revision 3, NDIS 6.80: the synchronous OID handlers last */

#define NDIS_STATUS_INVALID_LENGTH 0xc0010014u
#define NDIS_STATUS_INVALID_OID 0xc0010017u
#define NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL 0x1u

struct ndis_fdriver {
    struct drv_obj *obj; /* first, as in struct ndis_driver: NdisRegisterDeviceEx takes either */
    void *ctx;
    uint8_t chars[FC_SIZE];
    bool used;
    int slot;
};
static struct ndis_fdriver ndis_fdrivers[4];

#define MAX_FMODS 4
struct ndis_stack;
struct ndis_fmod {
    struct ndis_fdriver *drv;
    struct ndis_stack *st;
    void *ctx; /* the FilterModuleContext NdisFSetAttributes gave */
    bool running;
    volatile bool restarted, paused;
    NDIS_STATUS restart_status;
    struct ustr guid_name, miniport_name, instance_name;
    uint16_t names[3][80];
};

struct ndis_oid_wait { /* a request a module passed down and the level below answered with PENDING */
    void *req;
    int from;   /* the level that sent it */
    void *open; /* at the top: the protocol's open that sent it (ndisprot.inc) */
};

/* protocol drivers' opens at the top of a stack (ndisprot.inc) */
#define MAX_STACK_OPENS 4
#define MAX_NDIS_OPENS 16
struct ndis_open;
struct ndis_stack;
static void ndis_prot_indicate(struct ndis_stack *s, uint8_t *nbls);
static bool ndis_prot_send_done(uint8_t *nbl, uint32_t flags);
static void ndis_prot_status(struct ndis_stack *s, const uint8_t *ind);
static void ndis_prot_oid_done(void *open, uint8_t *r, NDIS_STATUS st);
static void ndis_bind_pending(void);
static void ndis_prot_card_gone(struct ndis_stack *s);
static void *ndis_prot_asking; /* the open whose request is going down now */

struct ndis_stack {
    struct netdev *dev;
    int (*send)(struct netdev *, const void *, size_t); /* the card's own */
    int (*receive)(struct netdev *, void *, size_t);
    struct ndis_adapter *miniport; /* the card is a Windows miniport's adapter, or NULL */
    struct ndis_fmod *mods[MAX_FMODS];
    int nmods;
    bool pulling;
    struct ndis_frame *rx; /* what reached the top, for SynthOS */
    volatile uint32_t rx_head, rx_tail;
    uint8_t *returns; /* lists the top has copied, going back down */
    int sends_out;    /* SynthOS's lists in the stack */
    uint32_t packet_filter;
    uint64_t tx_ok, rx_ok;
    struct ndis_oid_wait waits[8];
    struct ndis_open *opens[MAX_STACK_OPENS]; /* protocols bound to the card, beside SynthOS at the top */
    int nopens;
};
static struct ndis_stack *ndis_stacks[NET_MAX_IFACES];
static uint8_t ndis_stack_tx_pool, ndis_stack_rx_pool; /* the pool handles of the stacks' own lists */

static void *fc(const struct ndis_fdriver *d, int off)
{
    void *p;
    memcpy(&p, d->chars + off, 8);
    return p;
}

static struct ndis_stack *ndis_stack_of(const struct netdev *dev)
{
    for (int i = 0; dev && i < NET_MAX_IFACES; i++)
        if (ndis_stacks[i] && ndis_stacks[i]->dev == dev)
            return ndis_stacks[i];
    return NULL;
}

static int fmod_level(const struct ndis_fmod *m)
{
    for (int i = 0; m && m->st && i < m->st->nmods; i++)
        if (m->st->mods[i] == m)
            return i + 1;
    return -1;
}

static int net_index_of(const struct netdev *dev)
{
    for (int i = 0; i < net_interface_count(); i++) {
        struct net_iface *f = net_interface(i);
        if (f && f->dev == dev)
            return i;
    }
    return -1;
}

/* ---- the send path */

static void ndis_stack_send_down(struct ndis_stack *s, int from, uint8_t *nbls, uint32_t port,
                                 uint32_t flags);
static void ndis_stack_complete_up(struct ndis_stack *s, int from, uint8_t *nbls, uint32_t flags);

/* level 0: each NET_BUFFER goes to the card as a frame, and the lists complete at once, as many miniports do
 */
static void ndis_card_send(struct ndis_stack *s, uint8_t *nbls)
{
    static uint8_t frame[NET_FRAME];
    for (uint8_t *l = nbls; l; l = P64(l, NBL_NEXT)) {
        NDIS_STATUS st = NDIS_STATUS_SUCCESS;
        for (uint8_t *nb = P64(l, NBL_FIRST_NB); nb; nb = P64(nb, NB_NEXT)) {
            size_t n = nb_copy(nb, frame, sizeof(frame));
            if (!n || s->send(s->dev, frame, n) < 0)
                st = (NDIS_STATUS)NDIS_STATUS_FAILURE;
            else
                s->tx_ok++;
        }
        U32(l, NBL_STATUS) = (uint32_t)st;
    }
}

static void ndis_stack_send_down(struct ndis_stack *s, int from, uint8_t *nbls, uint32_t port, uint32_t flags)
{
    typedef void(MS * send_fn)(void *, uint8_t *, uint32_t, uint32_t);
    for (int l = from - 1; l >= 1; l--) {
        struct ndis_fmod *m = s->mods[l - 1];
        send_fn send = fc(m->drv, FC_SEND);
        if (m->running && send) {
            DRIVER_CALL((send(m->ctx, nbls, port, flags), 0));
            return;
        }
    }
    ndis_card_send(s, nbls);
    ndis_stack_complete_up(s, 0, nbls, flags & 1);
}

static void ndis_stack_complete_up(struct ndis_stack *s, int from, uint8_t *nbls, uint32_t flags)
{
    typedef void(MS * done_fn)(void *, uint8_t *, uint32_t);
    for (int l = from + 1; l <= s->nmods; l++) {
        struct ndis_fmod *m = s->mods[l - 1];
        done_fn done = fc(m->drv, FC_SEND_COMPLETE);
        if (done) {
            DRIVER_CALL((done(m->ctx, nbls, flags), 0));
            return;
        }
    }
    while (nbls) { /* the top: SynthOS's own lists */
        uint8_t *next = P64(nbls, NBL_NEXT);
        if (P64(nbls, NBL_POOL) == &ndis_stack_tx_pool) {
            kfree(nbls); /* struct ndis_tx starts with the list */
            s->sends_out--;
        } else if (!ndis_prot_send_done(nbls, flags)) {
            klog("ntk: ndis: a filter completed a list that was not SynthOS's to the top");
        }
        nbls = next;
    }
}

/* ---- the receive path */

static void ndis_stack_return_down(struct ndis_stack *s, int from, uint8_t *nbls, uint32_t flags);

static void ndis_stack_indicate_up(struct ndis_stack *s, int from, uint8_t *nbls, uint32_t port,
                                   uint32_t count, uint32_t flags)
{
    typedef void(MS * recv_fn)(void *, uint8_t *, uint32_t, uint32_t, uint32_t);
    for (int l = from + 1; l <= s->nmods; l++) {
        struct ndis_fmod *m = s->mods[l - 1];
        recv_fn recv = fc(m->drv, FC_RECEIVE);
        if (m->running && recv) {
            DRIVER_CALL((recv(m->ctx, nbls, port, count, flags), 0));
            return;
        }
    }
    if (s->nopens)
        ndis_prot_indicate(s, nbls);
    uint8_t *last = NULL;
    for (uint8_t *l = nbls; l; l = P64(l, NBL_NEXT)) {
        for (uint8_t *nb = P64(l, NBL_FIRST_NB); nb; nb = P64(nb, NB_NEXT)) {
            uint32_t head = s->rx_head;
            if (head - __atomic_load_n(&s->rx_tail, __ATOMIC_ACQUIRE) >= NDIS_RX_RING)
                continue;
            struct ndis_frame *f = &s->rx[head % NDIS_RX_RING];
            f->length = (uint16_t)nb_copy(nb, f->data, sizeof(f->data));
            if (f->length)
                __atomic_store_n(&s->rx_head, head + 1, __ATOMIC_RELEASE);
        }
        U32(l, NBL_STATUS) = NDIS_STATUS_SUCCESS;
        last = l;
    }
    if ((flags & NDIS_RECEIVE_FLAGS_RESOURCES) || !last)
        return;
    P64(last, NBL_NEXT) = s->returns;
    if (!s->returns)
        ndis_returns_waiting++;
    s->returns = nbls;
}

static void ndis_stack_return_down(struct ndis_stack *s, int from, uint8_t *nbls, uint32_t flags)
{
    typedef void(MS * ret_fn)(void *, uint8_t *, uint32_t);
    for (int l = from - 1; l >= 1; l--) {
        struct ndis_fmod *m = s->mods[l - 1];
        ret_fn ret = fc(m->drv, FC_RETURN);
        if (ret) {
            DRIVER_CALL((ret(m->ctx, nbls, flags), 0));
            return;
        }
    }
    while (nbls) { /* the card's level: the lists ndis_stack_pull made */
        uint8_t *next = P64(nbls, NBL_NEXT);
        if (P64(nbls, NBL_POOL) == &ndis_stack_rx_pool)
            kfree(nbls);
        else
            klog("ntk: ndis: a filter returned a list that was not the card's to it");
        nbls = next;
    }
}

static void ndis_stack_give_back(struct ndis_stack *s)
{
    uint8_t *chain = s->returns;
    if (!chain)
        return;
    s->returns = NULL;
    ndis_returns_waiting--;
    ndis_stack_return_down(s, s->nmods + 1, chain, 0);
}

static bool ndis_stack_filters_receive(const struct ndis_stack *s)
{
    if (s->nopens) /* the protocols bound get the frames from the top of the stack */
        return true;
    for (int i = 0; i < s->nmods; i++)
        if (s->mods[i]->running && fc(s->mods[i]->drv, FC_RECEIVE))
            return true;
    return false;
}

static bool ndis_stack_filters_send(const struct ndis_stack *s)
{
    for (int i = 0; i < s->nmods; i++)
        if (s->mods[i]->running && fc(s->mods[i]->drv, FC_SEND))
            return true;
    return false;
}

/* frames from the card go up through the modules, each in a list of its own the modules may keep a while */
static void ndis_stack_pull(struct ndis_stack *s)
{
    if (hal_in_interrupt() || __atomic_exchange_n(&s->pulling, true, __ATOMIC_ACQUIRE))
        return; /* one puller at a time: the card's receive is not made to be called twice at once */
    static uint8_t frame[NET_FRAME + 64];
    for (int k = 0; k < 64 && s->rx_head - s->rx_tail < NDIS_RX_RING; k++) {
        int n = s->receive(s->dev, frame, sizeof(frame));
        if (n == 0)
            break;
        if (n < 0 || n > NET_FRAME)
            continue;
        s->rx_ok++;
        struct ndis_tx *t = ndis_tx_new(frame, (size_t)n, &ndis_stack_rx_pool, s);
        if (t)
            ndis_stack_indicate_up(s, 0, t->nbl, 0, 1, 0);
    }
    __atomic_store_n(&s->pulling, false, __ATOMIC_RELEASE);
}

/* ---- the card's functions while it has a stack */

static int ndis_stack_net_send(struct netdev *dev, const void *frame, size_t length)
{
    struct ndis_stack *s = ndis_stack_of(dev);
    if (!s)
        return E_UNREACH;
    if (!ndis_stack_filters_send(s) || hal_in_interrupt())
        return s->send(dev, frame, length);
    if (length > NET_FRAME)
        return E_UNREACH;
    struct ndis_tx *t = ndis_tx_new(frame, length, &ndis_stack_tx_pool, s);
    if (!t)
        return E_NOMEM;
    s->sends_out++;
    ndis_stack_send_down(s, s->nmods + 1, t->nbl, 0, 0);
    return 0;
}

static int ndis_stack_net_receive(struct netdev *dev, void *frame, size_t cap)
{
    struct ndis_stack *s = ndis_stack_of(dev);
    if (!s)
        return 0;
    if (s->rx_tail == s->rx_head) {
        if (!ndis_stack_filters_receive(s))
            return s->receive(dev, frame, cap);
        ndis_stack_pull(s);
        if (s->rx_tail == s->rx_head)
            return 0;
    }
    struct ndis_frame *f = &s->rx[s->rx_tail % NDIS_RX_RING];
    int n = f->length <= cap ? f->length : -1;
    if (n > 0)
        memcpy(frame, f->data, (size_t)n);
    __atomic_store_n(&s->rx_tail, s->rx_tail + 1, __ATOMIC_RELEASE);
    return n;
}

/* ---- OID requests */

static bool oid_put(uint8_t *r, const void *data, uint32_t length, NDIS_STATUS *st)
{
    uint32_t cap = U32(r, 0x30);
    if (cap < length) {
        U32(r, 0x38) = length; /* BytesNeeded */
        *st = (NDIS_STATUS)NDIS_STATUS_INVALID_LENGTH;
        return true;
    }
    memcpy(P64(r, 0x28), data, length);
    U32(r, 0x34) = length; /* BytesWritten */
    *st = NDIS_STATUS_SUCCESS;
    return true;
}

/* the general requests NDIS answers itself from what it knows of the card: false if not one of them */
static bool ndis_card_oid(struct ndis_stack *s, uint8_t *r, NDIS_STATUS *st)
{
    uint32_t type = U32(r, 4), oid = U32(r, 0x20);
    bool link = !s->dev->link || s->dev->link(s->dev);
    if (type == 1 /* set */) {
        switch (oid) {
        case OID_GEN_CURRENT_PACKET_FILTER:
            if (U32(r, 0x30) < 4) {
                U32(r, 0x38) = 4;
                *st = (NDIS_STATUS)NDIS_STATUS_INVALID_LENGTH;
                return true;
            }
            s->packet_filter = *(uint32_t *)P64(r, 0x28);
            break;
        case 0x0001010f: /* OID_GEN_CURRENT_LOOKAHEAD */
        case 0x01010103: /* OID_802_3_MULTICAST_LIST */
            break;
        default:
            return false;
        }
        U32(r, 0x34) = U32(r, 0x30); /* BytesRead */
        *st = NDIS_STATUS_SUCCESS;
        return true;
    }
    if (type != 0 /* query */ && type != 2 /* query statistics */)
        return false;
    uint32_t v;
    uint64_t q;
    switch (oid) {
    case 0x00010103: /* OID_GEN_MEDIA_SUPPORTED */
    case 0x00010104: /* OID_GEN_MEDIA_IN_USE */
    case 0x00010202: /* OID_GEN_PHYSICAL_MEDIUM */
    case 0x00010113: /* OID_GEN_MAC_OPTIONS */
        v = 0;
        return oid_put(r, &v, 4, st);
    case 0x00010106: /* OID_GEN_MAXIMUM_FRAME_SIZE */
    case 0x00010105: /* OID_GEN_MAXIMUM_LOOKAHEAD */
    case 0x0001010f: /* OID_GEN_CURRENT_LOOKAHEAD */
        v = 1500;
        return oid_put(r, &v, 4, st);
    case 0x00010111: /* OID_GEN_MAXIMUM_TOTAL_SIZE */
        v = 1514;
        return oid_put(r, &v, 4, st);
    case 0x00010107: /* OID_GEN_LINK_SPEED, in 100 bit/s */
        v = 10000000;
        return oid_put(r, &v, 4, st);
    case 0x00010114: /* OID_GEN_MEDIA_CONNECT_STATUS */
        v = link ? 0 : 1;
        return oid_put(r, &v, 4, st);
    case OID_GEN_CURRENT_PACKET_FILTER:
        return oid_put(r, &s->packet_filter, 4, st);
    case 0x01010101: /* OID_802_3_PERMANENT_ADDRESS */
    case 0x01010102: /* OID_802_3_CURRENT_ADDRESS */
        return oid_put(r, s->dev->mac, 6, st);
    case 0x01010104: /* OID_802_3_MAXIMUM_LIST_SIZE */
        v = 32;
        return oid_put(r, &v, 4, st);
    case 0x0001010d: { /* OID_GEN_VENDOR_DESCRIPTION */
        const char *d = s->dev->description ? s->dev->description : s->dev->driver;
        return oid_put(r, d, (uint32_t)strlen(d) + 1, st);
    }
    case 0x00010247: { /* OID_GEN_LINK_STATE: NDIS_LINK_STATE */
        uint8_t ls[0x28] = {0x80, 1, 0x28};
        U32(ls, 4) = link ? 1 : 2;
        U32(ls, 8) = 2; /* full duplex */
        *(uint64_t *)(ls + 0x10) = *(uint64_t *)(ls + 0x18) = 1000000000ull;
        return oid_put(r, ls, sizeof(ls), st);
    }
    case 0x00020101: /* OID_GEN_XMIT_OK */
    case 0x00020102: /* OID_GEN_RCV_OK */
        q = oid == 0x00020101 ? s->tx_ok : s->rx_ok;
        return oid_put(r, &q, U32(r, 0x30) >= 8 ? 8 : 4, st);
    case 0x00020103: /* OID_GEN_XMIT_ERROR */
    case 0x00020104: /* OID_GEN_RCV_ERROR */
    case 0x00020105: /* OID_GEN_RCV_NO_BUFFER */
        q = 0;
        return oid_put(r, &q, U32(r, 0x30) >= 8 ? 8 : 4, st);
    default:
        return false;
    }
}

/* level 0: a miniport answers first, and NDIS answers the general requests it does not; always at once */
static NDIS_STATUS ndis_card_request(struct ndis_stack *s, uint8_t *r)
{
    NDIS_STATUS st = (NDIS_STATUS)NDIS_STATUS_NOT_SUPPORTED;
    if (s->miniport) {
        st = ndis_oid_call(s->miniport, r);
        if (st == NDIS_STATUS_SUCCESS && U32(r, 4) == 1 && U32(r, 0x20) == OID_GEN_CURRENT_PACKET_FILTER)
            s->packet_filter = *(uint32_t *)P64(r, 0x28);
        if (st != (NDIS_STATUS)NDIS_STATUS_NOT_SUPPORTED && st != (NDIS_STATUS)NDIS_STATUS_INVALID_OID)
            return st;
    }
    NDIS_STATUS mine;
    return ndis_card_oid(s, r, &mine) ? mine : st;
}

static NDIS_STATUS ndis_stack_request_down(struct ndis_stack *s, int from, uint8_t *r)
{
    typedef NDIS_STATUS(MS * oid_fn)(void *, uint8_t *);
    for (int l = from - 1; l >= 1; l--) {
        struct ndis_fmod *m = s->mods[l - 1];
        oid_fn fn = fc(m->drv, FC_OID);
        if (!fn)
            continue;
        struct ndis_oid_wait *w = NULL;
        for (int i = 0; i < (int)ARRAY_SIZE(s->waits) && !w; i++)
            if (!s->waits[i].req)
                w = &s->waits[i];
        if (!w)
            return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
        w->req = r;
        w->from = from;
        w->open = from > s->nmods ? ndis_prot_asking : NULL;
        NDIS_STATUS st = DRIVER_CALL(fn(m->ctx, r));
        if (st != NDIS_STATUS_PENDING && w->req == r)
            w->req = NULL; /* answered at once: no completion follows */
        return st;
    }
    return ndis_card_request(s, r);
}

/* a module finished a request it had answered with PENDING: it goes to the level that sent it */
static void ndis_stack_request_done(struct ndis_stack *s, uint8_t *r, NDIS_STATUS st)
{
    typedef void(MS * done_fn)(void *, uint8_t *, NDIS_STATUS);
    for (int i = 0; i < (int)ARRAY_SIZE(s->waits); i++) {
        if (s->waits[i].req != r)
            continue;
        int from = s->waits[i].from;
        void *open = s->waits[i].open;
        s->waits[i].req = NULL;
        struct ndis_fmod *m = from >= 1 && from <= s->nmods ? s->mods[from - 1] : NULL;
        done_fn done = m ? fc(m->drv, FC_OID_COMPLETE) : NULL;
        if (done)
            DRIVER_CALL((done(m->ctx, r, st), 0));
        else if (!m && open)
            ndis_prot_oid_done(open, r, st);
        return;
    }
}

/* ---- status indications: up from the card through each module's status handler */

static void ndis_stack_status_up(struct ndis_stack *s, int from, const uint8_t *ind)
{
    typedef void(MS * status_fn)(void *, const uint8_t *);
    for (int l = from + 1; l <= s->nmods; l++) {
        struct ndis_fmod *m = s->mods[l - 1];
        status_fn fn = fc(m->drv, FC_STATUS);
        if (fn) {
            DRIVER_CALL((fn(m->ctx, ind), 0));
            return;
        }
    }
    ndis_prot_status(s, ind);
}

/* a Windows miniport's status indication: SynthOS has followed it, the card's modules see it next */
static void ndis_stack_status_card(struct netdev *dev, const uint8_t *ind)
{
    struct ndis_stack *s = ndis_stack_of(dev);
    if (s)
        ndis_stack_status_up(s, 0, ind);
}

/* ---- the stacks */

static struct ndis_stack *ndis_stack_new(struct netdev *dev)
{
    struct ndis_stack *s = ndis_stack_of(dev);
    if (s)
        return s;
    int slot = -1;
    for (int i = 0; i < NET_MAX_IFACES && slot < 0; i++)
        if (!ndis_stacks[i])
            slot = i;
    if (slot < 0 || !(s = kzalloc(sizeof(*s))) || !(s->rx = kzalloc(sizeof(*s->rx) * NDIS_RX_RING))) {
        kfree(s);
        return NULL;
    }
    s->dev = dev;
    s->send = dev->send;
    s->receive = dev->receive;
    s->packet_filter = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_BROADCAST;
    for (int i = 0; i < MAX_ADAPTERS && !s->miniport; i++)
        if (ndis_adapters[i] && &ndis_adapters[i]->net == dev)
            s->miniport = ndis_adapters[i];
    ndis_stacks[slot] = s;
    dev->send = ndis_stack_net_send;
    dev->receive = ndis_stack_net_receive;
    return s;
}

/* before a module comes or goes: nothing of SynthOS's in the stack */
static void ndis_stack_quiet(struct ndis_stack *s)
{
    ndis_stack_give_back(s);
    uint64_t end = hal_ticks_ms() + 1000;
    while (s->sends_out > 0 && hal_ticks_ms() < end) {
        ntk_service();
        hal_sleep_ms(1);
    }
}

static void fmod_name(struct ustr *u, uint16_t *buf, const char *s)
{
    size_t n = 0;
    for (; s[n] && n < 79; n++)
        buf[n] = (uint8_t)s[n];
    u->buf = buf;
    u->len = (uint16_t)(n * 2);
    u->max = 160;
}

static void ndis_attach_one(struct ndis_stack *s, struct ndis_fdriver *d)
{
    typedef NDIS_STATUS(MS * attach_fn)(void *, void *, uint8_t *);
    typedef NDIS_STATUS(MS * restart_fn)(void *, uint8_t *);
    typedef void(MS * detach_fn)(void *);
    for (int i = 0; i < s->nmods; i++)
        if (s->mods[i]->drv == d)
            return;
    attach_fn attach = fc(d, FC_ATTACH);
    struct ndis_fmod *m = s->nmods < MAX_FMODS && attach ? kzalloc(sizeof(*m)) : NULL;
    if (!m)
        return;
    ndis_stack_quiet(s);
    int index = net_index_of(s->dev);
    char text[96];
    ksnprintf(text, sizeof(text),
              "{5A1E0000-0000-4000-8000-0000000000%02X}-{5A1EF000-0000-4000-8000-0000000000%02X}-0000",
              index + 1, d->slot + 1);
    fmod_name(&m->guid_name, m->names[0], text);
    ksnprintf(text, sizeof(text), "\\DEVICE\\{5A1E0000-0000-4000-8000-0000000000%02X}", index + 1);
    fmod_name(&m->miniport_name, m->names[1], text);
    fmod_name(&m->instance_name, m->names[2],
              s->dev->description ? s->dev->description : "SynthOS Ethernet Adapter");
    m->drv = d;
    m->st = s;
    s->mods[s->nmods++] = m; /* in the stack from here, out of the data path until Restart ends */

    bool link = !s->dev->link || s->dev->link(s->dev);
    uint64_t luid = (uint64_t)6 << 48 | (uint32_t)(index + 1);
    uint8_t ap[0x100] = {0x99, 1, 0xa8}; /* NDIS_FILTER_ATTACH_PARAMETERS, revision 1 */
    U32(ap, 4) = (uint32_t)(index + 1);  /* IfIndex */
    *(uint64_t *)(ap + 8) = luid;
    P64(ap, 0x10) = &m->guid_name;
    U32(ap, 0x18) = (uint32_t)(index + 1); /* BaseMiniportIfIndex */
    P64(ap, 0x20) = &m->instance_name;
    P64(ap, 0x28) = &m->miniport_name;
    U32(ap, 0x30) = link ? 1 : 2; /* MediaConnectState */
    U32(ap, 0x34) = 2;            /* full duplex */
    *(uint64_t *)(ap + 0x38) = *(uint64_t *)(ap + 0x40) = 1000000000ull;
    U32(ap, 0x48) = 0; /* NdisMedium802_3 */
    U32(ap, 0x4c) = s->dev->wireless ? 9 /* NdisPhysicalMediumNative802_11 */ : 0;
    *(uint16_t *)(ap + 0x60) = 6;
    memcpy(ap + 0x62, s->dev->mac, 6);
    *(uint64_t *)(ap + 0x88) = luid; /* BaseMiniportNetLuid */
    U32(ap, 0x90) = (uint32_t)(index + 1);
    *(uint64_t *)(ap + 0x98) = luid;

    NDIS_STATUS st = DRIVER_CALL(attach(m, d->ctx, ap));
    if (st != NDIS_STATUS_SUCCESS) {
        klog("ntk: ndis: filter did not attach to %s: %x", s->dev->name, (uint32_t)st);
        s->nmods--;
        kfree(m);
        return;
    }
    restart_fn restart = fc(d, FC_RESTART);
    if (restart) {
        /* NDIS_RESTART_ATTRIBUTES with NDIS_RESTART_GENERAL_ATTRIBUTES: the card as the module sees it */
        uint8_t ra[0x10 + 0x90] = {0};
        U32(ra, 8) = 0x0001021d; /* OID_GEN_MINIPORT_RESTART_ATTRIBUTES */
        U32(ra, 0xc) = 0x90;
        uint8_t *g = ra + 0x10;
        g[0] = 0x80, g[1] = 1, *(uint16_t *)(g + 2) = 0x90;
        U32(g, 4) = 1500;                                               /* MtuSize */
        *(uint64_t *)(g + 8) = *(uint64_t *)(g + 0x10) = 1000000000ull; /* link speeds */
        U32(g, 0x18) = 1500;                                            /* LookaheadSize */
        U32(g, 0x20) = 0x2f;                                            /* packet filters */
        U32(g, 0x24) = 32;                                              /* multicast list */
        *(uint16_t *)(g + 0x28) = 6;
        memcpy(g + 0x2a, s->dev->mac, 6);
        U32(g, 0x50) = 1, U32(g, 0x58) = 1, *(uint16_t *)(g + 0x5c) = 6,
               g[0x5e] = 1;                 /* broadcast, dedicated */
        uint8_t rp[0x30] = {0x9b, 1, 0x30}; /* NDIS_FILTER_RESTART_PARAMETERS */
        U32(rp, 4) = 0;
        U32(rp, 8) = U32(ap, 0x4c);
        P64(rp, 0x10) = ra;
        U32(rp, 0x18) = (uint32_t)(index + 1);
        *(uint64_t *)(rp + 0x20) = luid;
        m->restarted = false;
        st = DRIVER_CALL(restart(m->ctx, rp));
        if (st == NDIS_STATUS_PENDING)
            st = ndis_wait(&m->restarted, 5000) ? m->restart_status : (NDIS_STATUS)NDIS_STATUS_FAILURE;
        if (st != NDIS_STATUS_SUCCESS) {
            klog("ntk: ndis: filter did not restart on %s: %x", s->dev->name, (uint32_t)st);
            detach_fn detach = fc(d, FC_DETACH);
            if (detach)
                DRIVER_CALL((detach(m->ctx), 0));
            s->nmods--;
            kfree(m);
            return;
        }
    }
    m->running = true;
    ndis_modules_running++;
    klog("ntk: ndis: filter attached to %s", s->dev->name);
}

static void ndis_detach_one(struct ndis_stack *s, struct ndis_fmod *m)
{
    typedef NDIS_STATUS(MS * pause_fn)(void *, uint8_t *);
    typedef void(MS * detach_fn)(void *);
    ndis_stack_quiet(s);
    if (m->running) {
        pause_fn pause = fc(m->drv, FC_PAUSE);
        uint8_t pp[0x10] = {0x9a, 1, 0x0c}; /* NDIS_FILTER_PAUSE_PARAMETERS */
        U32(pp, 8) = 0x2;                   /* NDIS_PAUSE_FILTER_DETACH */
        m->paused = false;
        if (pause && DRIVER_CALL(pause(m->ctx, pp)) == NDIS_STATUS_PENDING)
            ndis_wait(&m->paused, 5000);
        m->running = false;
        ndis_modules_running--;
        ndis_stack_give_back(s);
    }
    detach_fn detach = fc(m->drv, FC_DETACH);
    if (detach)
        DRIVER_CALL((detach(m->ctx), 0));
    int at = fmod_level(m) - 1;
    for (int i = at; at >= 0 && i + 1 < s->nmods; i++)
        s->mods[i] = s->mods[i + 1];
    if (at >= 0)
        s->nmods--;
    for (int i = 0; i < (int)ARRAY_SIZE(s->waits); i++)
        if (s->waits[i].from > at)
            s->waits[i].req = NULL;
    klog("ntk: ndis: filter detached from %s", s->dev->name);
    kfree(m);
}

/* from ntk_service(): every registered filter on every card that has not got it yet */
static void ndis_attach_pending(void)
{
    ndis_attach_due = false;
    for (int i = 0; i < net_interface_count(); i++) {
        struct net_iface *f = net_interface(i);
        if (!f || !f->dev || net_dev_gone(f->dev))
            continue;
        for (int k = 0; k < (int)ARRAY_SIZE(ndis_fdrivers); k++) {
            if (!ndis_fdrivers[k].used)
                continue;
            struct ndis_stack *s = ndis_stack_new(f->dev);
            if (s)
                ndis_attach_one(s, &ndis_fdrivers[k]);
        }
    }
    ndis_bind_pending(); /* the protocols bind on top, over the modules */
}

/* from ntk_service(): lists back down, and frames up through the modules even when SynthOS is not reading the
   card, so a capture sees them when they arrive */
static void ndis_stacks_service(void)
{
    for (int i = 0; i < NET_MAX_IFACES; i++) {
        struct ndis_stack *s = ndis_stacks[i];
        if (!s)
            continue;
        ndis_stack_give_back(s);
        if (ndis_stack_filters_receive(s))
            ndis_stack_pull(s);
    }
    if (ndis_attach_due)
        ndis_attach_pending();
}

void ntk_net_added(struct netdev *dev)
{
    (void)dev;
    ndis_attach_due = true; /* the filters attach to it and the protocols bind, if any are registered */
}

void ntk_net_removed(struct netdev *dev)
{
    struct ndis_stack *s = ndis_stack_of(dev);
    if (!s)
        return;
    ndis_prot_card_gone(s);
    while (s->nmods)
        ndis_detach_one(s, s->mods[s->nmods - 1]);
    ndis_stack_give_back(s);
    dev->send = s->send;
    dev->receive = s->receive;
    for (int i = 0; i < NET_MAX_IFACES; i++)
        if (ndis_stacks[i] == s)
            ndis_stacks[i] = NULL;
    kfree(s->rx);
    kfree(s);
}

/* ---- the filter driver's calls */

/* a dispatch routine the loader put there (missing_stub's thunk), not one the driver set */
static bool ndis_default_major(const void *p)
{
    const uint8_t *b = p;
    return !b || (b[0] == 0x48 && b[1] == 0xb9 && b[10] == 0x48 && b[11] == 0xb8 && b[20] == 0xff &&
                  b[21] == 0xe0 && !strcmp((const char *)b + 32, "an IRP the driver does not handle"));
}

static MS NDIS_STATUS NdisFRegisterFilterDriver(struct drv_obj *obj, void *ctx, const uint8_t *chars,
                                                struct ndis_fdriver **handle)
{
    struct ndis_fdriver *d = NULL;
    for (int i = 0; i < (int)ARRAY_SIZE(ndis_fdrivers) && !d; i++)
        if (!ndis_fdrivers[i].used)
            d = &ndis_fdrivers[i];
    if (!obj || !chars || !d)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    int slot = (int)(d - ndis_fdrivers);
    memset(d, 0, sizeof(*d));
    memcpy(d->chars, chars, MIN((size_t) * (const uint16_t *)(chars + 2), sizeof(d->chars)));
    if (!fc(d, FC_ATTACH) || !fc(d, FC_DETACH) || !fc(d, FC_RESTART) || !fc(d, FC_PAUSE))
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    d->obj = obj;
    d->ctx = ctx;
    d->slot = slot;
    d->used = true;
    for (int i = 0; i < IRP_MJ_COUNT; i++) /* its control devices: NdisRegisterDeviceEx's dispatch table */
        if (ndis_default_major(obj->major[i]))
            obj->major[i] = (void *)ndis_dispatch;
    if (handle)
        *handle = d;
    ndis_attach_due = true; /* after DriverEntry, from ntk_service() */
    klog("ntk: ndis: filter driver registered, NDIS %u.%u", chars[4], chars[5]);
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisFDeregisterFilterDriver(struct ndis_fdriver *d)
{
    if (!d || !d->used)
        return;
    for (int i = 0; i < NET_MAX_IFACES; i++) {
        struct ndis_stack *s = ndis_stacks[i];
        for (int k = s ? s->nmods - 1 : -1; k >= 0; k--)
            if (s->mods[k]->drv == d)
                ndis_detach_one(s, s->mods[k]);
    }
    d->used = false;
}

static MS NDIS_STATUS NdisFSetAttributes(struct ndis_fmod *m, void *ctx, const uint8_t *attrs)
{
    (void)attrs;
    if (!m)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    m->ctx = ctx;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisFRestartComplete(struct ndis_fmod *m, NDIS_STATUS st)
{
    m->restart_status = st;
    m->restarted = true;
}

static MS void NdisFPauseComplete(struct ndis_fmod *m)
{
    m->paused = true;
}

static MS NDIS_STATUS NdisFRestartFilter(struct ndis_fmod *m)
{
    (void)m;
    return NDIS_STATUS_SUCCESS; /* nothing it changed needs the stack restarted here */
}

static MS void NdisFSendNetBufferLists(struct ndis_fmod *m, uint8_t *nbls, uint32_t port, uint32_t flags)
{
    int l = fmod_level(m);
    if (l > 0)
        ndis_stack_send_down(m->st, l, nbls, port, flags);
}

static MS void NdisFSendNetBufferListsComplete(struct ndis_fmod *m, uint8_t *nbls, uint32_t flags)
{
    int l = fmod_level(m);
    if (l > 0)
        ndis_stack_complete_up(m->st, l, nbls, flags);
}

static MS void NdisFIndicateReceiveNetBufferLists(struct ndis_fmod *m, uint8_t *nbls, uint32_t port,
                                                  uint32_t count, uint32_t flags)
{
    int l = fmod_level(m);
    if (l > 0)
        ndis_stack_indicate_up(m->st, l, nbls, port, count, flags);
}

static MS void NdisFReturnNetBufferLists(struct ndis_fmod *m, uint8_t *nbls, uint32_t flags)
{
    int l = fmod_level(m);
    if (l > 0)
        ndis_stack_return_down(m->st, l, nbls, flags);
}

static MS NDIS_STATUS NdisFOidRequest(struct ndis_fmod *m, uint8_t *r)
{
    int l = fmod_level(m);
    return l > 0 && r ? ndis_stack_request_down(m->st, l, r) : (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
}

static MS void NdisFOidRequestComplete(struct ndis_fmod *m, uint8_t *r, NDIS_STATUS st)
{
    if (m && m->st)
        ndis_stack_request_done(m->st, r, st);
}

static MS void NdisFIndicateStatus(struct ndis_fmod *m, const uint8_t *ind)
{
    int l = fmod_level(m);
    if (l > 0)
        ndis_stack_status_up(m->st, l, ind);
}

static MS NDIS_STATUS NdisFNetPnPEvent(struct ndis_fmod *m, void *event)
{
    (void)m, (void)event;
    return NDIS_STATUS_SUCCESS; /* nothing above ntk's stack waits on a PnP event */
}

/* NdisAllocateCloneOidRequest: the request copied, for the module to pass down in its own name */
static MS NDIS_STATUS NdisAllocateCloneOidRequest(void *handle, const uint8_t *r, uint32_t tag,
                                                  uint8_t **clone)
{
    (void)handle, (void)tag;
    uint16_t size = r ? *(const uint16_t *)(r + 2) : 0;
    uint8_t *c = kzalloc(0x100);
    if (!c || !clone) {
        kfree(c);
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    }
    memcpy(c, r, MIN((size_t)size ? size : 0xec, (size_t)0x100));
    memset(c + 0x48, 0, 0x80); /* NdisReserved */
    *clone = c;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisFreeCloneOidRequest(void *handle, uint8_t *clone)
{
    (void)handle;
    kfree(clone);
}

static MS void *NdisGetPoolFromNetBufferList(const uint8_t *nbl)
{
    return P64(nbl, NBL_POOL);
}

#define NDISFLT_EXPORTS                                                                                      \
    E(NdisFRegisterFilterDriver), E(NdisFDeregisterFilterDriver), E(NdisFSetAttributes),                     \
        E(NdisFRestartComplete), E(NdisFPauseComplete), E(NdisFRestartFilter), E(NdisFSendNetBufferLists),   \
        E(NdisFSendNetBufferListsComplete), E(NdisFIndicateReceiveNetBufferLists),                           \
        E(NdisFReturnNetBufferLists), E(NdisFOidRequest), E(NdisFOidRequestComplete),                        \
        E(NdisFIndicateStatus), E(NdisFNetPnPEvent), A("NdisFDevicePnPEventNotify", ndis_nothing),           \
        A("NdisFCancelSendNetBufferLists", ndis_nothing), A("NdisFCancelOidRequest", ndis_nothing),          \
        E(NdisAllocateCloneOidRequest), E(NdisFreeCloneOidRequest), E(NdisGetPoolFromNetBufferList)
