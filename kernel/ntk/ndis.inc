/* ---- ndis.sys: NDIS 6 miniport drivers (network cards, and virtual adapters such as VPN and TAP drivers).

   A miniport registers with NdisMRegisterMiniportDriver from DriverEntry; NDIS takes the driver's AddDevice
   and dispatch routines. Each device installed for it gets a functional device object here; starting the
   device calls the miniport's InitializeEx, then Restart, and turns on receiving with
   OID_GEN_CURRENT_PACKET_FILTER. An Ethernet adapter then becomes one of SynthOS's network interfaces (struct
   netdev): what the network stack sends goes to the miniport as a NET_BUFFER_LIST, and the frames it
   indicates are copied into a ring the stack reads, the miniport's lists going back to it with
   ReturnNetBufferLists afterwards, outside the timer that drains the ring. Removing the device pauses and
   halts the adapter and takes the interface away.

   Also here: the buffer pools and NET_BUFFER helpers miniports use, timers, work items, events, locks,
   memory, configuration reads (none are stored yet: miniports use their defaults) and control devices
   (NdisRegisterDeviceEx), which user programs open to talk to the driver. */

#define NDIS_STATUS_SUCCESS 0
#define NDIS_STATUS_PENDING 0x103
#define NDIS_STATUS_FAILURE 0xc0000001u
#define NDIS_STATUS_RESOURCES 0xc000009au
#define NDIS_STATUS_NOT_SUPPORTED 0xc00000bbu
#define NDIS_STATUS_INVALID_PARAMETER 0xc000000du
#define NDIS_STATUS_LINK_STATE 0x40010017u
#define NDIS_RECEIVE_FLAGS_RESOURCES 0x2u
#define OID_GEN_CURRENT_PACKET_FILTER 0x0001010eu
#define NDIS_PACKET_TYPE_DIRECTED 0x1u
#define NDIS_PACKET_TYPE_MULTICAST 0x2u
#define NDIS_PACKET_TYPE_BROADCAST 0x8u

/* NDIS_MINIPORT_DRIVER_CHARACTERISTICS: the handlers' offsets */
#define MC_SET_OPTIONS 0x10
#define MC_INITIALIZE 0x18
#define MC_HALT 0x20
#define MC_UNLOAD 0x28
#define MC_PAUSE 0x30
#define MC_RESTART 0x38
#define MC_OID 0x40
#define MC_SEND 0x48
#define MC_RETURN 0x50
#define MC_CANCEL_SEND 0x58
#define MC_SIZE 0xa0

/* NET_BUFFER_LIST and NET_BUFFER, x64 */
#define NBL_NEXT 0x00
#define NBL_FIRST_NB 0x08
#define NBL_CONTEXT 0x10
#define NBL_PARENT 0x18
#define NBL_POOL 0x20
#define NBL_SOURCE 0x78
#define NBL_FLAGS 0x88
#define NBL_STATUS 0x8c
#define NBL_INFO 0x90
#define NBL_SIZE 0x190 /* 32 NetBufferListInfo entries, more than any NDIS 6 version has */
#define NB_NEXT 0x00
#define NB_CURRENT_MDL 0x08
#define NB_CURRENT_MDL_OFFSET 0x10
#define NB_DATA_LENGTH 0x18
#define NB_MDL_CHAIN 0x20
#define NB_DATA_OFFSET 0x28
#define NB_POOL 0x38
#define NB_PHYSICAL 0xa0
#define NB_SIZE 0xb0
#define MDL_NDIS_OWNED 0x4000 /* an MDL NdisRetreatNetBufferDataStart made: freed when advanced past */

#define P64(base, off) (*(void **)((uint8_t *)(base) + (off)))
#define U32(base, off) (*(uint32_t *)((uint8_t *)(base) + (off)))

typedef int32_t NDIS_STATUS;

struct ndis_driver {
    struct drv_obj *obj;
    void *ctx;
    uint8_t chars[MC_SIZE];
    bool used;
};
static struct ndis_driver ndis_drivers[4];

#define NDIS_RX_RING 256
struct ndis_frame {
    uint16_t length;
    uint8_t data[NET_FRAME];
};

struct ndis_adapter {
    struct dev_obj *fdo, *pdo, *lower;
    struct ndis_driver *drv;
    void *ctx; /* the MiniportAdapterContext */
    uint32_t media, mtu, connect, if_index;
    uint8_t mac[6];
    bool initialized, running, registered;
    volatile bool restarted, paused, oid_done;
    NDIS_STATUS restart_status, oid_status;
    struct netdev net;
    struct ndis_frame *rx;
    volatile uint32_t rx_head, rx_tail;
    uint8_t *returns; /* lists indicated without NDIS_RECEIVE_FLAGS_RESOURCES, waiting to go back */
    int sends_out;
    const uint8_t *raw, *translated; /* the device's resources while it starts */
    uint64_t rx_frames, rx_dropped, tx_frames;
    char desc[64]; /* the device's description from its INF, which programs look adapters up by */
};
#define MAX_ADAPTERS MAX_PNP
static struct ndis_adapter *ndis_adapters[MAX_ADAPTERS];
/* ndis_returns_waiting (declared before ntk_service): adapters holding lists to give back */
static uint8_t ndis_tx_pool; /* the pool handle of the lists the network stack sends */
static void ndis_stack_status_card(struct netdev *dev, const uint8_t *ind); /* ndisflt.inc */
static void ndis_stacks_service(void);

static struct ndis_driver *ndis_driver_of(const struct drv_obj *obj)
{
    for (int i = 0; obj && i < (int)ARRAY_SIZE(ndis_drivers); i++)
        if (ndis_drivers[i].used && ndis_drivers[i].obj == obj)
            return &ndis_drivers[i];
    return NULL;
}

static void *mc(const struct ndis_driver *d, int off)
{
    void *p;
    memcpy(&p, d->chars + off, 8);
    return p;
}

/* waiting for a miniport to finish something it returned NDIS_STATUS_PENDING for */
static bool ndis_wait(volatile bool *flag, uint32_t ms)
{
    uint64_t end = hal_ticks_ms() + ms;
    while (!*flag && hal_ticks_ms() < end) {
        ntk_service();
        if (!*flag)
            hal_sleep_ms(1);
    }
    return *flag;
}

/* ---- MDLs and NET_BUFFERs */

static uint8_t *ndis_mdl_va(const struct mdl *m)
{
    return m->mapped ? (uint8_t *)m->mapped : (uint8_t *)m->start + m->offset;
}

static MS struct mdl *NdisAllocateMdl(void *handle, void *va, uint32_t length)
{
    (void)handle;
    struct mdl *m = IoAllocateMdl(va, length, 0, 0, NULL);
    if (m)
        m->flags |= MDL_SOURCE_IS_NONPAGED_POOL;
    return m;
}

static MS void NdisFreeMdl(struct mdl *m)
{
    IoFreeMdl(m);
}

/* the NET_BUFFER's data, copied out: at most cap bytes */
static size_t nb_copy(const uint8_t *nb, uint8_t *out, size_t cap)
{
    const struct mdl *m = P64(nb, NB_CURRENT_MDL);
    size_t off = U32(nb, NB_CURRENT_MDL_OFFSET), left = U32(nb, NB_DATA_LENGTH), n = 0;
    while (m && left && n < cap) {
        if (off < m->count) {
            size_t take = MIN(MIN(m->count - off, left), cap - n);
            memcpy(out + n, ndis_mdl_va(m) + off, take);
            n += take;
            left -= take;
        }
        off = 0;
        m = m->next;
    }
    return n;
}

/* the MDL that holds the byte at offset from the start of the chain, and where in it */
static void nb_locate(uint8_t *nb, uint32_t offset)
{
    struct mdl *m = P64(nb, NB_MDL_CHAIN);
    while (m && m->next && offset >= m->count) {
        offset -= m->count;
        m = m->next;
    }
    P64(nb, NB_CURRENT_MDL) = m;
    U32(nb, NB_CURRENT_MDL_OFFSET) = offset;
}

static void nb_init(uint8_t *nb, struct mdl *chain, uint32_t offset, uint32_t length, void *pool)
{
    P64(nb, NB_MDL_CHAIN) = chain;
    U32(nb, NB_DATA_OFFSET) = offset;
    *(uint64_t *)(nb + NB_DATA_LENGTH) = length;
    P64(nb, NB_POOL) = pool;
    nb_locate(nb, offset);
}

static MS void *NdisGetDataBuffer(uint8_t *nb, uint32_t needed, void *storage, uint32_t align_multiple,
                                  uint32_t align_offset)
{
    struct mdl *m = P64(nb, NB_CURRENT_MDL);
    uint32_t off = U32(nb, NB_CURRENT_MDL_OFFSET);
    if (!m || needed > U32(nb, NB_DATA_LENGTH))
        return NULL;
    uint8_t *p = ndis_mdl_va(m) + off;
    bool aligned = align_multiple <= 1 || (uintptr_t)p % align_multiple == align_offset;
    if (m->count - off >= needed && aligned)
        return p;
    if (!storage)
        return NULL;
    return nb_copy(nb, storage, needed) == needed ? storage : NULL;
}

static MS void NdisAdvanceNetBufferDataStart(uint8_t *nb, uint32_t delta, uint8_t free_mdl,
                                             void *free_handler)
{
    (void)free_handler;
    U32(nb, NB_DATA_OFFSET) += delta;
    *(uint64_t *)(nb + NB_DATA_LENGTH) -= MIN((uint64_t)delta, *(uint64_t *)(nb + NB_DATA_LENGTH));
    struct mdl *m = P64(nb, NB_CURRENT_MDL);
    uint32_t off = U32(nb, NB_CURRENT_MDL_OFFSET) + delta;
    while (m && m->next && off >= m->count) {
        off -= m->count;
        struct mdl *next = m->next;
        if (free_mdl && (m->flags & MDL_NDIS_OWNED) && P64(nb, NB_MDL_CHAIN) == m) {
            P64(nb, NB_MDL_CHAIN) = next;
            U32(nb, NB_DATA_OFFSET) -= m->count;
            kfree(m);
        }
        m = next;
    }
    P64(nb, NB_CURRENT_MDL) = m;
    U32(nb, NB_CURRENT_MDL_OFFSET) = off;
}

static struct mdl *ndis_owned_mdl(uint8_t *data, uint32_t size, bool own_data)
{
    struct mdl *m = kzalloc(sizeof(*m) + 24 + (own_data ? size : 0));
    if (!m)
        return NULL;
    if (own_data)
        data = (uint8_t *)(m + 1) + 24;
    m->size = (int16_t)(sizeof(*m) + 24);
    m->flags = MDL_SOURCE_IS_NONPAGED_POOL | MDL_NDIS_OWNED;
    m->start = (void *)((uintptr_t)data & ~(uintptr_t)0xfff);
    m->offset = (uint32_t)((uintptr_t)data & 0xfff);
    m->mapped = data;
    m->count = size;
    return m;
}

/* room before the data: in the current MDL when it has it, else in a new MDL put in front (and, when the data
   starts inside the current MDL, one more over the rest of it, as the chain is read from each MDL's start) */
static MS NDIS_STATUS NdisRetreatNetBufferDataStart(uint8_t *nb, uint32_t delta, uint32_t backfill,
                                                    void *alloc)
{
    (void)alloc;
    uint32_t off = U32(nb, NB_CURRENT_MDL_OFFSET);
    if (off >= delta) {
        U32(nb, NB_CURRENT_MDL_OFFSET) = off - delta;
        U32(nb, NB_DATA_OFFSET) -= delta;
        *(uint64_t *)(nb + NB_DATA_LENGTH) += delta;
        return NDIS_STATUS_SUCCESS;
    }
    struct mdl *cur = P64(nb, NB_CURRENT_MDL), *rest = cur;
    if (cur && off) {
        rest = ndis_owned_mdl(ndis_mdl_va(cur) + off, cur->count - off, false);
        if (!rest)
            return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
        rest->next = cur->next;
    }
    struct mdl *m = ndis_owned_mdl(NULL, delta + backfill, true);
    if (!m) {
        if (rest != cur)
            kfree(rest);
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    }
    m->next = rest;
    P64(nb, NB_MDL_CHAIN) = m;
    P64(nb, NB_CURRENT_MDL) = m;
    U32(nb, NB_CURRENT_MDL_OFFSET) = backfill;
    U32(nb, NB_DATA_OFFSET) = backfill;
    *(uint64_t *)(nb + NB_DATA_LENGTH) += delta;
    return NDIS_STATUS_SUCCESS;
}

/* ---- pools */

struct ndis_pool {
    uint32_t tag, data_size;
    uint16_t context_size;
    bool with_nb;
};

static MS struct ndis_pool *NdisAllocateNetBufferListPool(void *handle, const uint8_t *params)
{
    (void)handle;
    struct ndis_pool *p = params ? kzalloc(sizeof(*p)) : NULL;
    if (!p)
        return NULL;
    p->with_nb = params[5];
    memcpy(&p->context_size, params + 6, 2);
    memcpy(&p->tag, params + 8, 4);
    memcpy(&p->data_size, params + 12, 4);
    return p;
}

static MS struct ndis_pool *NdisAllocateNetBufferPool(void *handle, const uint8_t *params)
{
    (void)handle;
    struct ndis_pool *p = params ? kzalloc(sizeof(*p)) : NULL;
    if (!p)
        return NULL;
    memcpy(&p->tag, params + 4, 4);
    memcpy(&p->data_size, params + 8, 4);
    p->with_nb = true;
    return p;
}

static MS void NdisFreeNetBufferListPool(struct ndis_pool *p)
{
    kfree(p);
}

static MS void NdisFreeNetBufferPool(struct ndis_pool *p)
{
    kfree(p);
}

/* NET_BUFFER_LIST_CONTEXT: Next, Size, Offset, then the data (16-aligned) */
static bool nbl_context(uint8_t *nbl, uint32_t size, uint32_t backfill)
{
    if (!size && !backfill)
        return true;
    uint8_t *c = kzalloc(0x10 + size + backfill);
    if (!c)
        return false;
    P64(c, 0) = P64(nbl, NBL_CONTEXT);
    *(uint16_t *)(c + 8) = (uint16_t)(size + backfill);
    *(uint16_t *)(c + 10) = (uint16_t)backfill;
    P64(nbl, NBL_CONTEXT) = c;
    return true;
}

static MS NDIS_STATUS NdisAllocateNetBufferListContext(uint8_t *nbl, uint16_t size, uint16_t backfill,
                                                       uint32_t tag)
{
    (void)tag;
    return nbl_context(nbl, size, backfill) ? NDIS_STATUS_SUCCESS : (NDIS_STATUS)NDIS_STATUS_RESOURCES;
}

static MS void NdisFreeNetBufferListContext(uint8_t *nbl, uint16_t size)
{
    (void)size;
    uint8_t *c = P64(nbl, NBL_CONTEXT);
    if (c) {
        P64(nbl, NBL_CONTEXT) = P64(c, 0);
        kfree(c);
    }
}

/* one block: the list, a buffer when the pool has them, an MDL and data when the pool has a data size */
static uint8_t *nbl_new(struct ndis_pool *pool, uint16_t ctx_size, uint16_t backfill, bool with_nb)
{
    uint32_t data = pool && with_nb ? pool->data_size : 0;
    size_t size = NBL_SIZE + (with_nb ? NB_SIZE : 0) + (data ? sizeof(struct mdl) + 24 + data : 0);
    uint8_t *nbl = kzalloc(size);
    if (!nbl)
        return NULL;
    P64(nbl, NBL_POOL) = pool;
    if (!nbl_context(nbl, ctx_size, backfill)) {
        kfree(nbl);
        return NULL;
    }
    if (with_nb) {
        uint8_t *nb = nbl + NBL_SIZE;
        P64(nbl, NBL_FIRST_NB) = nb;
        P64(nb, NB_POOL) = pool;
        if (data) {
            struct mdl *m = (struct mdl *)(nb + NB_SIZE);
            uint8_t *buf = (uint8_t *)(m + 1) + 24;
            m->size = (int16_t)(sizeof(*m) + 24);
            m->flags = MDL_SOURCE_IS_NONPAGED_POOL;
            m->start = (void *)((uintptr_t)buf & ~(uintptr_t)0xfff);
            m->offset = (uint32_t)((uintptr_t)buf & 0xfff);
            m->mapped = buf;
            m->count = data;
            nb_init(nb, m, 0, data, pool);
        }
    }
    return nbl;
}

static MS uint8_t *NdisAllocateNetBufferList(struct ndis_pool *pool, uint16_t ctx_size, uint16_t backfill)
{
    return nbl_new(pool, ctx_size, backfill, pool && pool->with_nb);
}

static MS uint8_t *NdisAllocateNetBufferAndNetBufferList(struct ndis_pool *pool, uint16_t ctx_size,
                                                         uint16_t backfill, struct mdl *chain,
                                                         uint32_t offset, uint64_t length)
{
    uint8_t *nbl = nbl_new(NULL, ctx_size, backfill, true);
    if (!nbl)
        return NULL;
    P64(nbl, NBL_POOL) = pool;
    nb_init(nbl + NBL_SIZE, chain, offset, (uint32_t)length, pool);
    return nbl;
}

static MS void NdisFreeNetBufferList(uint8_t *nbl)
{
    while (P64(nbl, NBL_CONTEXT))
        NdisFreeNetBufferListContext(nbl, 0);
    kfree(nbl);
}

static MS uint8_t *NdisAllocateNetBuffer(struct ndis_pool *pool, struct mdl *chain, uint32_t offset,
                                         uint64_t length)
{
    uint8_t *nb = kzalloc(NB_SIZE);
    if (nb)
        nb_init(nb, chain, offset, (uint32_t)length, pool);
    return nb;
}

static MS uint8_t *NdisAllocateNetBufferMdlAndData(struct ndis_pool *pool)
{
    uint32_t data = pool ? pool->data_size : 0;
    uint8_t *nb = kzalloc(NB_SIZE + sizeof(struct mdl) + 24 + data);
    if (!nb)
        return NULL;
    struct mdl *m = (struct mdl *)(nb + NB_SIZE);
    uint8_t *buf = (uint8_t *)(m + 1) + 24;
    m->size = (int16_t)(sizeof(*m) + 24);
    m->flags = MDL_SOURCE_IS_NONPAGED_POOL;
    m->start = (void *)((uintptr_t)buf & ~(uintptr_t)0xfff);
    m->offset = (uint32_t)((uintptr_t)buf & 0xfff);
    m->mapped = buf;
    m->count = data;
    nb_init(nb, m, 0, data, pool);
    return nb;
}

static MS void NdisFreeNetBuffer(uint8_t *nb)
{
    kfree(nb);
}

/* ---- memory, locks, events, time */

static MS void *NdisAllocateMemoryWithTagPriority(void *handle, uint32_t length, uint32_t tag, int priority)
{
    (void)handle, (void)tag, (void)priority;
    return kzalloc(length ? length : 1);
}

static MS NDIS_STATUS NdisAllocateMemoryWithTag(void **out, uint32_t length, uint32_t tag)
{
    (void)tag;
    *out = kzalloc(length ? length : 1);
    return *out ? NDIS_STATUS_SUCCESS : (NDIS_STATUS)NDIS_STATUS_FAILURE;
}

static MS void NdisFreeMemory(void *p, uint32_t length, uint32_t flags)
{
    (void)length, (void)flags;
    kfree(p);
}

static MS void NdisFreeMemoryWithTagPriority(void *handle, void *p, uint32_t tag)
{
    (void)handle, (void)tag;
    kfree(p);
}

/* one processor runs the drivers and nothing preempts them, so a lock is never held by another */
static MS void NdisAllocateSpinLock(uint64_t *lock)
{
    lock[0] = lock[1] = 0;
}

static MS void ndis_lock_nothing(void *lock)
{
    (void)lock;
}

static MS void *NdisAllocateRWLock(void *handle)
{
    (void)handle;
    return kzalloc(64);
}

static MS void NdisFreeRWLock(void *lock)
{
    kfree(lock);
}

static MS void NdisAcquireRWLock(void *lock, void *state, uint32_t flags)
{
    (void)lock, (void)state, (void)flags;
}

static MS void NdisReleaseRWLock(void *lock, void *state)
{
    (void)lock, (void)state;
}

static MS void NdisInitializeEvent(struct dispatcher_header *e)
{
    KeInitializeEvent(e, 0, 0);
}

static MS void NdisSetEvent(struct dispatcher_header *e)
{
    KeSetEvent(e, 0, 0);
}

static MS void NdisResetEvent(struct dispatcher_header *e)
{
    e->signal = 0;
}

static MS uint8_t NdisWaitEvent(struct dispatcher_header *e, uint32_t ms)
{
    int64_t t = -(int64_t)ms * 10000;
    return KeWaitForSingleObject(e, 0, 0, 0, ms ? &t : NULL) == STATUS_SUCCESS;
}

static MS uint32_t NdisGetVersion(void)
{
    return 0x00060052u; /* NDIS 6.82, Windows 10 22H2 */
}

static MS void NdisMSleep(uint32_t us)
{
    KeStallExecutionProcessor(us);
}

static MS void NdisGetCurrentSystemTime(uint64_t *t)
{
    KeQuerySystemTimePrecise(t);
}

static MS uint32_t NdisGroupMaxProcessorCount(uint16_t group)
{
    (void)group;
    return v_processors ? v_processors : 1;
}

static MS uint32_t NdisSystemProcessorCount(void)
{
    return v_processors ? v_processors : 1;
}

static MS NDIS_STATUS ndis_success(void)
{
    return NDIS_STATUS_SUCCESS;
}

static MS void ndis_nothing(void)
{
}

static MS void *NdisGetRoutineAddress(const struct ustr *name)
{
    return MmGetSystemRoutineAddress(name);
}

/* ---- timers and work items */

struct ndis_timer {
    uint8_t timer[64]; /* KTIMER */
    struct kdpc dpc;
};

static MS NDIS_STATUS NdisAllocateTimerObject(void *handle, const uint8_t *chars, struct ndis_timer **out)
{
    (void)handle;
    struct ndis_timer *t = chars ? kzalloc(sizeof(*t)) : NULL;
    if (!t)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    KeInitializeTimerEx((struct dispatcher_header *)t->timer, 0);
    KeInitializeDpc(&t->dpc, P64(chars, 8), P64(chars, 0x10));
    *out = t;
    return NDIS_STATUS_SUCCESS;
}

static MS uint8_t NdisSetTimerObject(struct ndis_timer *t, int64_t due, int32_t period, void *ctx)
{
    if (ctx)
        t->dpc.context = ctx;
    return KeSetTimerEx((struct dispatcher_header *)t->timer, due, period, &t->dpc);
}

static MS uint8_t NdisCancelTimerObject(struct ndis_timer *t)
{
    return KeCancelTimer((struct dispatcher_header *)t->timer);
}

static MS void NdisFreeTimerObject(struct ndis_timer *t)
{
    if (!t)
        return;
    KeCancelTimer((struct dispatcher_header *)t->timer);
    kfree(t);
}

struct ndis_work {
    struct io_work *io;
    void(MS *routine)(void *ctx, void *handle);
    void *ctx;
};

static MS void ndis_work_run(void *dev, struct ndis_work *w)
{
    (void)dev;
    w->routine(w->ctx, w);
}

static MS struct ndis_work *NdisAllocateIoWorkItem(void *handle)
{
    (void)handle;
    struct ndis_work *w = kzalloc(sizeof(*w));
    if (w && !(w->io = IoAllocateWorkItem(NULL))) {
        kfree(w);
        return NULL;
    }
    return w;
}

static MS void NdisQueueIoWorkItem(struct ndis_work *w, void *routine, void *ctx)
{
    w->routine = routine;
    w->ctx = ctx;
    IoQueueWorkItem(w->io, (void *)ndis_work_run, 0, w);
}

static MS void NdisFreeIoWorkItem(struct ndis_work *w)
{
    if (w) {
        IoFreeWorkItem(w->io);
        kfree(w);
    }
}

/* ---- configuration: nothing is stored for adapters yet, so a miniport reads its defaults */

static MS NDIS_STATUS NdisOpenConfigurationEx(const uint8_t *object, void **out)
{
    (void)object;
    *out = (void *)&ndis_tx_pool;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisReadConfiguration(NDIS_STATUS *status, void **param, void *handle, const struct ustr *key,
                                     int type)
{
    (void)handle, (void)key, (void)type;
    *param = NULL;
    *status = (NDIS_STATUS)NDIS_STATUS_FAILURE;
}

static MS void NdisReadNetworkAddress(NDIS_STATUS *status, void **address, uint32_t *length, void *handle)
{
    (void)handle;
    *address = NULL;
    *length = 0;
    *status = (NDIS_STATUS)NDIS_STATUS_FAILURE;
}

static MS void NdisWriteConfiguration(NDIS_STATUS *status, void *handle, const struct ustr *key,
                                      const void *param)
{
    (void)handle, (void)key, (void)param;
    *status = NDIS_STATUS_SUCCESS;
}

/* ---- the adapter as a network interface */

static void ndis_give_back(struct ndis_adapter *a)
{
    uint8_t *chain = a->returns;
    if (!chain)
        return;
    a->returns = NULL;
    ndis_returns_waiting--;
    typedef void(MS * return_fn)(void *, uint8_t *, uint32_t);
    return_fn ret = mc(a->drv, MC_RETURN);
    if (ret)
        DRIVER_CALL((ret(a->ctx, chain, 0), 0));
}

/* from ntk_service(): lists the miniport indicated go back to it */
static void ndis_service(void)
{
    for (int i = 0; ndis_returns_waiting && i < MAX_ADAPTERS; i++)
        if (ndis_adapters[i])
            ndis_give_back(ndis_adapters[i]);
    ndis_stacks_service(); /* the filter stacks' lists, and filters waiting to attach */
}

struct ndis_tx { /* a frame the network stack sends: the list, its buffer, an MDL over the data */
    uint8_t nbl[NBL_SIZE];
    uint8_t nb[NB_SIZE];
    struct mdl mdl;
    uint64_t pfn[2];
    uint8_t data[NET_FRAME + 2];
};

/* a list of one buffer holding a copy of the frame; freed with kfree on the list */
static struct ndis_tx *ndis_tx_new(const void *frame, size_t length, void *pool, void *source)
{
    struct ndis_tx *t = kzalloc(sizeof(*t));
    if (!t)
        return NULL;
    memcpy(t->data, frame, length);
    t->mdl.size = (int16_t)(sizeof(t->mdl) + sizeof(t->pfn));
    t->mdl.flags = MDL_SOURCE_IS_NONPAGED_POOL;
    t->mdl.start = (void *)((uintptr_t)t->data & ~(uintptr_t)0xfff);
    t->mdl.offset = (uint32_t)((uintptr_t)t->data & 0xfff);
    t->mdl.mapped = t->data;
    t->mdl.count = (uint32_t)length;
    mdl_pages(&t->mdl, false, false);
    nb_init(t->nb, &t->mdl, 0, (uint32_t)length, pool);
    *(uint64_t *)(t->nb + NB_PHYSICAL) = vmm_phys(t->data);
    P64(t->nbl, NBL_FIRST_NB) = t->nb;
    P64(t->nbl, NBL_POOL) = pool;
    P64(t->nbl, NBL_SOURCE) = source;
    return t;
}

static int ndis_net_send(struct netdev *dev, const void *frame, size_t length)
{
    struct ndis_adapter *a = dev->priv;
    if (!a->running || length > NET_FRAME)
        return E_UNREACH;
    ndis_give_back(a);
    struct ndis_tx *t = ndis_tx_new(frame, length, &ndis_tx_pool, a);
    if (!t)
        return E_NOMEM;
    a->sends_out++;
    a->tx_frames++;
    typedef void(MS * send_fn)(void *, uint8_t *, uint32_t, uint32_t);
    send_fn send = mc(a->drv, MC_SEND);
    DRIVER_CALL((send(a->ctx, t->nbl, 0, 0), 0));
    return 0;
}

/* the timer drains the ring too, so this only takes what the miniport put there */
static int ndis_net_receive(struct netdev *dev, void *frame, size_t cap)
{
    struct ndis_adapter *a = dev->priv;
    if (a->rx_tail == a->rx_head)
        return 0;
    struct ndis_frame *f = &a->rx[a->rx_tail % NDIS_RX_RING];
    int n = f->length <= cap ? f->length : -1;
    if (n > 0)
        memcpy(frame, f->data, (size_t)n);
    __atomic_store_n(&a->rx_tail, a->rx_tail + 1, __ATOMIC_RELEASE);
    return n;
}

static bool ndis_net_link(struct netdev *dev)
{
    struct ndis_adapter *a = dev->priv;
    return a->running && a->connect != 2; /* MediaConnectStateDisconnected */
}

static MS void NdisMIndicateReceiveNetBufferLists(struct ndis_adapter *a, uint8_t *nbls, uint32_t port,
                                                  uint32_t count, uint32_t flags)
{
    (void)port, (void)count;
    uint8_t *last = NULL;
    for (uint8_t *nbl = nbls; nbl; nbl = P64(nbl, NBL_NEXT)) {
        for (uint8_t *nb = P64(nbl, NBL_FIRST_NB); nb; nb = P64(nb, NB_NEXT)) {
            uint32_t head = a->rx_head;
            if (!a->rx || !a->registered ||
                head - __atomic_load_n(&a->rx_tail, __ATOMIC_ACQUIRE) >= NDIS_RX_RING) {
                a->rx_dropped++;
                continue;
            }
            struct ndis_frame *f = &a->rx[head % NDIS_RX_RING];
            f->length = (uint16_t)nb_copy(nb, f->data, sizeof(f->data));
            __atomic_store_n(&a->rx_head, head + 1, __ATOMIC_RELEASE);
            a->rx_frames++;
        }
        U32(nbl, NBL_STATUS) = NDIS_STATUS_SUCCESS;
        last = nbl;
    }
    if ((flags & NDIS_RECEIVE_FLAGS_RESOURCES) || !last)
        return;
    P64(last, NBL_NEXT) = a->returns;
    if (!a->returns)
        ndis_returns_waiting++;
    a->returns = nbls;
}

static MS void NdisMSendNetBufferListsComplete(struct ndis_adapter *a, uint8_t *nbls, uint32_t flags)
{
    (void)flags;
    while (nbls) {
        uint8_t *next = P64(nbls, NBL_NEXT);
        if (P64(nbls, NBL_POOL) == &ndis_tx_pool) {
            kfree(nbls); /* struct ndis_tx starts with the list */
            if (a->sends_out > 0)
                a->sends_out--;
        }
        nbls = next;
    }
}

/* NDIS_STATUS_INDICATION: the link state is what SynthOS follows */
static MS void NdisMIndicateStatusEx(struct ndis_adapter *a, const uint8_t *s)
{
    uint32_t code = U32(s, 0x14);
    const uint8_t *buf = P64(s, 0x30);
    if (code == NDIS_STATUS_LINK_STATE && buf && U32(s, 0x38) >= 8)
        a->connect = U32(buf, 4);
    ndis_stack_status_card(&a->net, s); /* and up through the card's filters */
}

static MS void NdisMOidRequestComplete(struct ndis_adapter *a, void *request, NDIS_STATUS status)
{
    (void)request;
    a->oid_status = status;
    a->oid_done = true;
}

static MS void NdisMRestartComplete(struct ndis_adapter *a, NDIS_STATUS status)
{
    a->restart_status = status;
    a->restarted = true;
}

static MS void NdisMPauseComplete(struct ndis_adapter *a)
{
    a->paused = true;
}

static MS void NdisMResetComplete(struct ndis_adapter *a, NDIS_STATUS status, uint8_t addressing)
{
    (void)a, (void)status, (void)addressing;
}

/* an NDIS_OID_REQUEST to the miniport, waited for if it answers PENDING */
static NDIS_STATUS ndis_oid_call(struct ndis_adapter *a, uint8_t *r)
{
    typedef NDIS_STATUS(MS * oid_fn)(void *, uint8_t *);
    oid_fn fn = mc(a->drv, MC_OID);
    if (!fn || !a->initialized)
        return (NDIS_STATUS)NDIS_STATUS_NOT_SUPPORTED;
    a->oid_done = false;
    NDIS_STATUS st = DRIVER_CALL(fn(a->ctx, r));
    if (st == NDIS_STATUS_PENDING)
        st = ndis_wait(&a->oid_done, 5000) ? a->oid_status : (NDIS_STATUS)NDIS_STATUS_PENDING;
    return st;
}

static NDIS_STATUS ndis_oid(struct ndis_adapter *a, uint32_t type, uint32_t oid, void *buf, uint32_t length)
{
    uint8_t *r = kzalloc(0x100);
    if (!r)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    r[0] = 0x96; /* NDIS_OBJECT_TYPE_OID_REQUEST */
    r[1] = 1;
    *(uint16_t *)(r + 2) = 0xec;
    U32(r, 4) = type;
    U32(r, 0x20) = oid;
    P64(r, 0x28) = buf;
    U32(r, 0x30) = length;
    NDIS_STATUS st = ndis_oid_call(a, r);
    if (st != NDIS_STATUS_PENDING) /* one never finished stays the miniport's */
        kfree(r);
    return st == NDIS_STATUS_PENDING ? (NDIS_STATUS)NDIS_STATUS_FAILURE : st;
}

static MS NDIS_STATUS NdisMSetMiniportAttributes(struct ndis_adapter *a, const uint8_t *attrs)
{
    switch (attrs[0]) {
    case 0x9e: /* registration attributes: the adapter's context */
        a->ctx = P64(attrs, 8);
        break;
    case 0x9f: /* general attributes */
        a->media = U32(attrs, 8);
        a->mtu = U32(attrs, 0x10);
        a->connect = U32(attrs, 0x38);
        if (*(const uint16_t *)(attrs + 0x5c) == 6)
            memcpy(a->mac, attrs + 0x7e, 6);
        break;
    default: /* offload, power management, 802.11 and the rest: taken */
        break;
    }
    return NDIS_STATUS_SUCCESS;
}

static MS NDIS_STATUS NdisMGetDeviceProperty(struct ndis_adapter *a, struct dev_obj **pdo,
                                             struct dev_obj **fdo, struct dev_obj **next, const uint8_t **raw,
                                             const uint8_t **translated)
{
    if (pdo)
        *pdo = a->pdo;
    if (fdo)
        *fdo = a->fdo;
    if (next)
        *next = a->lower;
    if (raw)
        *raw = a->raw;
    if (translated)
        *translated = a->translated;
    return NDIS_STATUS_SUCCESS;
}

/* InitializeEx, Restart, receive on, then the interface */
static NDIS_STATUS ndis_start(struct ndis_adapter *a)
{
    typedef NDIS_STATUS(MS * init_fn)(void *, void *, uint8_t *);
    typedef NDIS_STATUS(MS * restart_fn)(void *, uint8_t *);
    init_fn init = mc(a->drv, MC_INITIALIZE);
    restart_fn restart = mc(a->drv, MC_RESTART);
    uint8_t params[0x60] = {0};
    params[0] = 0x81; /* NDIS_OBJECT_TYPE_MINIPORT_INIT_PARAMETERS */
    params[1] = 1;
    *(uint16_t *)(params + 2) = 0x40;
    P64(params, 8) = a->translated ? (void *)(a->translated + 0x0c) : NULL; /* the partial resource list */
    U32(params, 0x20) = a->if_index;
    *(uint64_t *)(params + 0x28) = (uint64_t)6 << 48 | a->if_index; /* NET_LUID: IF_TYPE_ETHERNET_CSMACD */
    NDIS_STATUS st = init ? init(a, a->drv->ctx, params) : (NDIS_STATUS)NDIS_STATUS_FAILURE;
    a->raw = a->translated = NULL;
    if (st != NDIS_STATUS_SUCCESS) {
        klog("ntk: ndis: %s: InitializeEx failed: %x", a->drv->obj->name.buf ? "adapter" : "?", (uint32_t)st);
        return st;
    }
    a->initialized = true;
    if (restart) {
        uint8_t rp[0x60] = {0};
        rp[0] = 0x83; /* NDIS_OBJECT_TYPE_MINIPORT_RESTART_PARAMETERS */
        rp[1] = 1;
        *(uint16_t *)(rp + 2) = 0x50;
        U32(rp, 0x18) = a->media;
        U32(rp, 0x28) = a->if_index;
        *(uint64_t *)(rp + 0x30) = (uint64_t)6 << 48 | a->if_index;
        a->restarted = false;
        st = restart(a->ctx, rp);
        if (st == NDIS_STATUS_PENDING)
            st = ndis_wait(&a->restarted, 5000) ? a->restart_status : (NDIS_STATUS)NDIS_STATUS_FAILURE;
        if (st != NDIS_STATUS_SUCCESS)
            return st;
    }
    a->running = true;
    uint32_t filter = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST | NDIS_PACKET_TYPE_BROADCAST;
    ndis_oid(a, 1 /* NdisRequestSetInformation */, OID_GEN_CURRENT_PACKET_FILTER, &filter, 4);
    if (a->media == 0 /* NdisMedium802_3 */ && (a->rx = kzalloc(sizeof(*a->rx) * NDIS_RX_RING)) != NULL) {
        a->net = (struct netdev){.driver = "ndis",
                                 .send = ndis_net_send,
                                 .receive = ndis_net_receive,
                                 .link = ndis_net_link,
                                 .priv = a};
        memcpy(a->net.mac, a->mac, 6);
        const struct pnp_dev *p = pnp_of(a->pdo);
        if (p && w32_dev_property(p->index, 0 /* SPDRP_DEVICEDESC */, a->desc, sizeof(a->desc)) && a->desc[0])
            a->net.description = a->desc;
        a->registered = true;
        net_register(&a->net);
        if (p && !p->root)
            net_autoconfig(&a->net); /* a card on the bus gets its address from the network, as on Windows */
    }
    return NDIS_STATUS_SUCCESS;
}

static void ndis_halt(struct ndis_adapter *a)
{
    if (a->registered) {
        a->registered = false;
        net_unregister(&a->net);
    }
    typedef NDIS_STATUS(MS * pause_fn)(void *, uint8_t *);
    typedef void(MS * halt_fn)(void *, int);
    if (a->running) {
        ndis_give_back(a);
        pause_fn pause = mc(a->drv, MC_PAUSE);
        uint8_t pp[0x10] = {0x82, 1, 0x0c}; /* NDIS_OBJECT_TYPE_MINIPORT_PAUSE_PARAMETERS */
        U32(pp, 8) = 1;                     /* NDIS_PAUSE_NDIS_INTERNAL */
        a->paused = false;
        if (pause && pause(a->ctx, pp) == NDIS_STATUS_PENDING)
            ndis_wait(&a->paused, 5000);
        a->running = false;
        ndis_give_back(a);
    }
    if (a->initialized) {
        halt_fn halt = mc(a->drv, MC_HALT);
        if (halt)
            halt(a->ctx, 0 /* NdisHaltDeviceDisabled */);
        a->initialized = false;
    }
    if (a->sends_out)
        klog("ntk: ndis: %d frames the miniport never completed", a->sends_out);
}

static MS NTSTATUS ndis_forward_done(struct dev_obj *d, struct irp *irp, void *ctx)
{
    (void)d, (void)irp;
    *(volatile bool *)ctx = true;
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* the request to the device below, waited for: it is back at this level afterwards */
static NTSTATUS ndis_forward_wait(struct ndis_adapter *a, struct irp *irp)
{
    volatile bool done = false;
    struct stack_loc *next = irp->current_stack - 1;
    *next = *irp->current_stack;
    next->completion = (void *)ndis_forward_done;
    next->context = (void *)&done;
    next->control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
    IofCallDriver(a->lower, irp);
    ndis_wait(&done, 10000);
    return irp->status;
}

static NTSTATUS ndis_forward(struct ndis_adapter *a, struct irp *irp)
{
    struct stack_loc *next = irp->current_stack - 1;
    *next = *irp->current_stack;
    next->completion = next->context = NULL;
    next->control = 0;
    return IofCallDriver(a->lower, irp);
}

static MS NTSTATUS ndis_add_device(struct drv_obj *obj, struct dev_obj *pdo)
{
    struct ndis_driver *d = ndis_driver_of(obj);
    int slot = -1;
    for (int i = 0; i < MAX_ADAPTERS && slot < 0; i++)
        if (!ndis_adapters[i])
            slot = i;
    if (!d || slot < 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct ndis_adapter *a = kzalloc(sizeof(*a));
    struct dev_obj *fdo = NULL;
    if (!a || IoCreateDevice(obj, 8, NULL, 0x17 /* FILE_DEVICE_PHYSICAL_NETCARD */, 0, 0, &fdo) < 0) {
        kfree(a);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memcpy(fdo->extension, &a, 8);
    a->fdo = fdo;
    a->pdo = pdo;
    a->drv = d;
    a->if_index = 100 + (uint32_t)slot;
    a->lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    fdo->flags &= ~0x80u;
    ndis_adapters[slot] = a;
    return STATUS_SUCCESS;
}

static struct ndis_adapter *ndis_adapter_of(const struct dev_obj *dev)
{
    for (int i = 0; dev && i < MAX_ADAPTERS; i++)
        if (ndis_adapters[i] && ndis_adapters[i]->fdo == dev)
            return ndis_adapters[i];
    return NULL;
}

static void ndishw_drop(struct ndis_adapter *a); /* ndishw.inc */

static void ndis_adapter_free(struct ndis_adapter *a)
{
    ndishw_drop(a);
    for (int i = 0; i < MAX_ADAPTERS; i++)
        if (ndis_adapters[i] == a)
            ndis_adapters[i] = NULL;
    kfree(a->rx);
    kfree(a);
}

static NTSTATUS ndis_pnp(struct ndis_adapter *a, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    NTSTATUS st;
    switch (s->minor) {
    case IRP_MN_START_DEVICE:
        st = ndis_forward_wait(a, irp);
        if (st >= 0) {
            a->raw = (const uint8_t *)(uintptr_t)s->params[0];
            a->translated = (const uint8_t *)(uintptr_t)s->params[1];
            st = ndis_start(a) == NDIS_STATUS_SUCCESS ? STATUS_SUCCESS : (NTSTATUS)0xc0000001u;
        }
        irp->status = st;
        IofCompleteRequest(irp, 0);
        return st;
    case IRP_MN_REMOVE_DEVICE: {
        ndis_halt(a);
        irp->status = STATUS_SUCCESS;
        struct dev_obj *lower = a->lower, *fdo = a->fdo;
        ndis_adapter_free(a);
        struct stack_loc *next = irp->current_stack - 1;
        *next = *irp->current_stack;
        next->completion = next->context = NULL;
        next->control = 0;
        st = IofCallDriver(lower, irp);
        IoDetachDevice(lower);
        IoDeleteDevice(fdo);
        return st;
    }
    case 0x01:
    case 0x03:
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x17:
        irp->status = STATUS_SUCCESS;
        return ndis_forward(a, irp);
    default:
        return ndis_forward(a, irp);
    }
}

/* ---- control devices (NdisRegisterDeviceEx) */

#define MAX_NDIS_CONTROL 8
static struct ndis_control {
    struct dev_obj *dev;
    void *major[IRP_MJ_COUNT];
    char link[64];
} ndis_controls[MAX_NDIS_CONTROL];

static struct ndis_control *ndis_control_of(const struct dev_obj *dev)
{
    for (int i = 0; dev && i < MAX_NDIS_CONTROL; i++)
        if (ndis_controls[i].dev == dev)
            return &ndis_controls[i];
    return NULL;
}

/* the handle is a miniport's or a filter's driver handle: both start with the driver object */
static MS NDIS_STATUS NdisRegisterDeviceEx(struct ndis_driver *d, const uint8_t *attrs, struct dev_obj **out,
                                           struct ndis_control **handle)
{
    struct ndis_control *c = NULL;
    for (int i = 0; i < MAX_NDIS_CONTROL && !c; i++)
        if (!ndis_controls[i].dev)
            c = &ndis_controls[i];
    if (!d || !attrs || !c)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    const struct ustr *name = P64(attrs, 8), *link = P64(attrs, 0x10);
    void *const *majors = P64(attrs, 0x18);
    struct dev_obj *dev = NULL;
    NTSTATUS st = IoCreateDevice(d->obj, U32(attrs, 0x20), name, 0x12 /* FILE_DEVICE_NETWORK */, 0, 0, &dev);
    if (st < 0)
        return st;
    memset(c, 0, sizeof(*c));
    if (link && IoCreateSymbolicLink(link, name) >= 0)
        narrow(link, c->link, sizeof(c->link));
    for (int i = 0; majors && i < IRP_MJ_COUNT; i++)
        c->major[i] = majors[i];
    dev->flags &= ~0x80u;
    c->dev = dev;
    *out = dev;
    *handle = c;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisDeregisterDeviceEx(struct ndis_control *c)
{
    if (!c || !c->dev)
        return;
    if (c->link[0]) {
        struct ustr *l = widen(c->link);
        if (l)
            IoDeleteSymbolicLink(l);
        kfree(l);
    }
    IoDeleteDevice(c->dev);
    memset(c, 0, sizeof(*c));
}

static MS void *NdisGetDeviceReservedExtension(struct dev_obj *dev)
{
    return dev->extension;
}

/* every request to a miniport driver's devices: its control devices' own routines, PnP for adapters */
static MS NTSTATUS ndis_dispatch(struct dev_obj *dev, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    struct ndis_control *c = ndis_control_of(dev);
    typedef NTSTATUS(MS * dispatch_fn)(struct dev_obj *, struct irp *);
    if (c && s->major < IRP_MJ_COUNT && c->major[s->major])
        return ((dispatch_fn)c->major[s->major])(dev, irp);
    struct ndis_adapter *a = ndis_adapter_of(dev);
    if (a && s->major == IRP_MJ_PNP)
        return ndis_pnp(a, irp);
    if (a && s->major == IRP_MJ_POWER) {
        irp->status = STATUS_SUCCESS;
        return ndis_forward(a, irp);
    }
    NTSTATUS st = s->major == 0 /* CREATE */ || s->major == 2 /* CLOSE */ || s->major == 0x12 /* CLEANUP */
                      ? STATUS_SUCCESS
                      : (NTSTATUS)0xc0000010u; /* STATUS_INVALID_DEVICE_REQUEST */
    irp->status = st;
    irp->information = 0;
    IofCompleteRequest(irp, 0);
    return st;
}

/* ---- the driver */

static MS void ndis_unload(struct drv_obj *obj)
{
    struct ndis_driver *d = ndis_driver_of(obj);
    typedef void(MS * unload_fn)(struct drv_obj *);
    unload_fn unload = d ? mc(d, MC_UNLOAD) : NULL;
    if (unload)
        unload(obj);
    if (d) /* a miniport that forgot NdisMDeregisterMiniportDriver */
        d->used = false;
}

static MS NDIS_STATUS NdisMRegisterMiniportDriver(struct drv_obj *obj, const struct ustr *reg, void *ctx,
                                                  const uint8_t *chars, struct ndis_driver **handle)
{
    (void)reg;
    struct ndis_driver *d = NULL;
    for (int i = 0; i < (int)ARRAY_SIZE(ndis_drivers) && !d; i++)
        if (!ndis_drivers[i].used)
            d = &ndis_drivers[i];
    if (!obj || !chars || !d)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    memset(d, 0, sizeof(*d));
    memcpy(d->chars, chars, MIN((size_t) * (const uint16_t *)(chars + 2), sizeof(d->chars)));
    if (!mc(d, MC_INITIALIZE) || !mc(d, MC_HALT) || !mc(d, MC_SEND) || !mc(d, MC_RETURN) || !mc(d, MC_OID))
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    d->obj = obj;
    d->ctx = ctx;
    d->used = true;
    for (int i = 0; i < IRP_MJ_COUNT; i++)
        obj->major[i] = (void *)ndis_dispatch;
    memcpy((uint8_t *)obj->extension + 8, &(void *){(void *)ndis_add_device}, 8);
    obj->unload = (void *)ndis_unload;
    klog("ntk: ndis: miniport driver registered, NDIS %u.%u", chars[4], chars[5]);
    if (handle)
        *handle = d;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisMDeregisterMiniportDriver(struct ndis_driver *d)
{
    if (d)
        d->used = false;
}

#define NDIS_EXPORTS                                                                                         \
    E(NdisMRegisterMiniportDriver), E(NdisMDeregisterMiniportDriver), E(NdisMSetMiniportAttributes),         \
        E(NdisMGetDeviceProperty), E(NdisMIndicateReceiveNetBufferLists),                                    \
        E(NdisMSendNetBufferListsComplete), E(NdisMIndicateStatusEx), E(NdisMOidRequestComplete),            \
        E(NdisMRestartComplete), E(NdisMPauseComplete), E(NdisMResetComplete), E(NdisRegisterDeviceEx),      \
        E(NdisDeregisterDeviceEx), E(NdisGetDeviceReservedExtension), E(NdisAllocateNetBufferListPool),      \
        E(NdisAllocateNetBufferPool), E(NdisFreeNetBufferListPool), E(NdisFreeNetBufferPool),                \
        E(NdisAllocateNetBufferList), E(NdisAllocateNetBufferAndNetBufferList), E(NdisFreeNetBufferList),    \
        E(NdisAllocateNetBuffer), E(NdisAllocateNetBufferMdlAndData), E(NdisFreeNetBuffer),                  \
        E(NdisAllocateNetBufferListContext), E(NdisFreeNetBufferListContext), E(NdisAllocateMdl),            \
        E(NdisFreeMdl), E(NdisGetDataBuffer), E(NdisAdvanceNetBufferDataStart),                              \
        E(NdisRetreatNetBufferDataStart), E(NdisAllocateMemoryWithTagPriority),                              \
        E(NdisAllocateMemoryWithTag), E(NdisFreeMemory), E(NdisFreeMemoryWithTagPriority),                   \
        E(NdisAllocateSpinLock), A("NdisFreeSpinLock", ndis_lock_nothing),                                   \
        A("NdisAcquireSpinLock", ndis_lock_nothing), A("NdisReleaseSpinLock", ndis_lock_nothing),            \
        A("NdisDprAcquireSpinLock", ndis_lock_nothing), A("NdisDprReleaseSpinLock", ndis_lock_nothing),      \
        E(NdisAllocateRWLock), E(NdisFreeRWLock), A("NdisAcquireRWLockRead", NdisAcquireRWLock),             \
        A("NdisAcquireRWLockWrite", NdisAcquireRWLock), E(NdisReleaseRWLock), E(NdisInitializeEvent),        \
        E(NdisSetEvent), E(NdisResetEvent), E(NdisWaitEvent), E(NdisGetVersion), E(NdisMSleep),              \
        A("NdisStallExecution", KeStallExecutionProcessor), E(NdisGetCurrentSystemTime),                     \
        E(NdisGroupMaxProcessorCount), A("NdisGroupActiveProcessorCount", NdisGroupMaxProcessorCount),       \
        E(NdisSystemProcessorCount), E(NdisGetRoutineAddress), E(NdisAllocateTimerObject),                   \
        E(NdisSetTimerObject), E(NdisCancelTimerObject), E(NdisFreeTimerObject), E(NdisAllocateIoWorkItem),  \
        E(NdisQueueIoWorkItem), E(NdisFreeIoWorkItem), E(NdisOpenConfigurationEx), E(NdisReadConfiguration), \
        E(NdisReadNetworkAddress), E(NdisWriteConfiguration), A("NdisCloseConfiguration", ndis_nothing),     \
        A("NdisWriteEventLogEntry", ndis_success), A("NdisWriteErrorLogEntry", ndis_nothing)
