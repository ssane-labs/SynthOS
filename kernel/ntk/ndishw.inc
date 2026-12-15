/* ---- ndis.sys for network cards: what a miniport for real hardware calls beyond a virtual adapter's.

   Its card's registers (NdisMMapIoSpace for a memory BAR, NdisMRegisterIoPortRange for a port one), its PCI
   configuration space (NdisMGetBusData), its interrupt (NdisMRegisterInterruptEx: the card's line, its ISR at
   the interrupt and its DPC from ntk_service, which the network stack's polling calls, so frames come up
   while the stack waits for them), memory the card reads and writes itself (NdisMAllocateSharedMemory, below
   4 GiB and physically contiguous, as the heap is) and the scatter/gather lists of the frames it sends
   (NdisMRegisterScatterGatherDma, NdisMAllocateNetBufferSGList). There is no IOMMU: a logical address is the
   physical one. Message-signalled interrupts are not offered: a miniport that asks for them gets its line, as
   on a machine without MSI, and InterruptType says so. */

#define NDIS_CONNECT_LINE_BASED 1
#define NDIS_SG_LIST_WRITE_TO_DEVICE 0x1u
#define MAX_NDIS_INTS 8

struct ndis_int {
    struct ndis_adapter *a;
    void *ctx; /* the MiniportInterruptContext */
    uint8_t(MS *isr)(void *, uint8_t *, uint32_t *);
    void(MS *dpc)(void *, void *, void *, void *);
    void *kint;
    struct kdpc kdpc;
    void *dpc_ctx;
    uint32_t isrs, dpcs;
};
static struct ndis_int *ndis_ints[MAX_NDIS_INTS];

struct ndis_dma {
    struct ndis_adapter *a;
    void(MS *process)(struct dev_obj *, void *, struct sg_list *, void *);
    void(MS *shared_done)(void *, void *, uint64_t, uint32_t, void *);
    uint32_t max_mapping;
};

/* the card's interrupt: the miniport's ISR says whether it was its card and whether its DPC should run */
static MS uint8_t ndis_isr(void *kint, void *c)
{
    (void)kint;
    struct ndis_int *n = c;
    uint8_t queue = 0;
    uint32_t target = 0;
    uint8_t mine = n->isr(n->ctx, &queue, &target);
    if (mine) {
        n->isrs++;
        if (queue)
            KeInsertQueueDpc(&n->kdpc, NULL, NULL);
    }
    return mine;
}

static MS void ndis_int_dpc(struct kdpc *d, void *c, void *a1, void *a2)
{
    (void)d, (void)a1, (void)a2;
    struct ndis_int *n = c;
    uint32_t throttle[2] = {~0u, 0}; /* NDIS_RECEIVE_THROTTLE_PARAMETERS: indicate as many as there are */
    n->dpcs++;
    void *ctx = n->dpc_ctx;
    n->dpc_ctx = NULL;
    n->dpc(n->ctx, ctx, throttle, NULL);
}

/* NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS: the line-based handlers at 8 and 16, InterruptType out at 0x50 */
static MS NDIS_STATUS NdisMRegisterInterruptEx(struct ndis_adapter *a, void *ctx, uint8_t *chars, void **handle)
{
    if (!a || !chars || !handle || !P64(chars, 8) || !P64(chars, 0x10))
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    int line = pdo_line(a->pdo);
    int slot = -1;
    for (int i = 0; i < MAX_NDIS_INTS && slot < 0; i++)
        if (!ndis_ints[i])
            slot = i;
    struct ndis_int *n = line > 0 && slot >= 0 ? kzalloc(sizeof(*n)) : NULL;
    if (!n)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    n->a = a;
    n->ctx = ctx;
    n->isr = P64(chars, 8);
    n->dpc = P64(chars, 0x10);
    KeInitializeDpc(&n->kdpc, ndis_int_dpc, n);
    if (connect_line(&n->kint, ndis_isr, n, line) < 0) {
        kfree(n);
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    }
    if (*(uint16_t *)(chars + 2) >= 0x60) {
        U32(chars, 0x50) = NDIS_CONNECT_LINE_BASED;
        P64(chars, 0x58) = NULL; /* MessageInfoTable */
    }
    ndis_ints[slot] = n;
    *handle = n;
    return NDIS_STATUS_SUCCESS;
}

static void ndis_int_free(struct ndis_int *n)
{
    for (int i = 0; i < MAX_NDIS_INTS; i++)
        if (ndis_ints[i] == n)
            ndis_ints[i] = NULL;
    IoDisconnectInterrupt(n->kint);
    KeRemoveQueueDpc(&n->kdpc);
    kfree(n);
}

static MS void NdisMDeregisterInterruptEx(struct ndis_int *n)
{
    if (n)
        ndis_int_free(n);
}

/* the routine runs with the card's interrupt held off, as it would at the interrupt's level */
static MS uint8_t NdisMSynchronizeWithInterruptEx(struct ndis_int *n, uint32_t message, uint8_t(MS *fn)(void *),
                                                  void *ctx)
{
    (void)n, (void)message;
    uint32_t flags = hal_irq_save();
    uint8_t r = fn(ctx);
    hal_irq_restore(flags);
    return r;
}

static MS uint32_t NdisMQueueDpcEx(struct ndis_int *n, uint32_t message, void *target, void *ctx)
{
    (void)message, (void)target;
    if (!n)
        return 0;
    n->dpc_ctx = ctx;
    KeInsertQueueDpc(&n->kdpc, NULL, NULL);
    return 1; /* the processors it was queued for: the first */
}

static MS uint32_t NdisMQueueDpc(struct ndis_int *n, uint32_t message, uint32_t target, void *ctx)
{
    (void)target;
    return NdisMQueueDpcEx(n, message, NULL, ctx);
}

/* a card's registers */
static MS NDIS_STATUS NdisMMapIoSpace(void **va, struct ndis_adapter *a, uint64_t phys, uint32_t length)
{
    (void)a;
    if (!va)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    *va = MmMapIoSpace(phys, length, 0 /* MmNonCached */);
    return *va ? NDIS_STATUS_SUCCESS : (NDIS_STATUS)NDIS_STATUS_RESOURCES;
}

static MS void NdisMUnmapIoSpace(struct ndis_adapter *a, void *va, uint32_t length)
{
    (void)a;
    (void)va, (void)length; /* the mapping stays, as MmUnmapIoSpace leaves it */
}

/* ports need no mapping: the offset is the port, which READ_PORT_* and WRITE_PORT_* take */
static MS NDIS_STATUS NdisMRegisterIoPortRange(void **offset, struct ndis_adapter *a, uint32_t port, uint32_t count)
{
    (void)a;
    if (!offset || !count || port + count > 0x10000)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    *offset = (void *)(uintptr_t)port;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisMDeregisterIoPortRange(struct ndis_adapter *a, uint32_t port, uint32_t count, void *offset)
{
    (void)a, (void)port, (void)count, (void)offset;
}

/* PCI configuration space (PCI_WHICHSPACE_CONFIG): the bytes read or written */
static MS uint32_t NdisMGetBusData(struct ndis_adapter *a, uint32_t space, uint32_t offset, void *buf, uint32_t len)
{
    return a && !space ? bus_get(a->pdo, 4, buf, offset, len) : 0;
}

static MS uint32_t NdisMSetBusData(struct ndis_adapter *a, uint32_t space, uint32_t offset, const void *buf,
                                   uint32_t len)
{
    return a && !space ? bus_set(a->pdo, 4, buf, offset, len) : 0;
}

/* NDIS 5's names for the same, with a slot the adapter already knows */
static MS uint32_t NdisReadPciSlotInformation(struct ndis_adapter *a, uint32_t slot, uint32_t offset, void *buf,
                                              uint32_t len)
{
    (void)slot;
    return a ? bus_get(a->pdo, 4, buf, offset, len) : 0;
}

static MS uint32_t NdisWritePciSlotInformation(struct ndis_adapter *a, uint32_t slot, uint32_t offset,
                                               const void *buf, uint32_t len)
{
    (void)slot;
    return a ? bus_set(a->pdo, 4, buf, offset, len) : 0;
}

/* memory the card reaches itself: its descriptor rings and receive buffers */
static MS void NdisMAllocateSharedMemory(struct ndis_adapter *a, uint32_t length, uint8_t cached, void **va,
                                         uint64_t *phys)
{
    (void)a, (void)cached;
    void *p = length ? AllocateCommonBuffer(NULL, length, phys, cached) : NULL;
    if (va)
        *va = p;
    if (!p && phys)
        *phys = 0;
}

static MS void NdisMFreeSharedMemory(struct ndis_adapter *a, uint32_t length, uint8_t cached, void *va,
                                     uint64_t phys)
{
    (void)a;
    if (va)
        FreeCommonBuffer(NULL, length, phys, va, cached);
}

/* NDIS_SG_DMA_DESCRIPTION: Flags at 4, MaximumPhysicalMapping at 8, the handlers at 0x10 and 0x18, and
   ScatterGatherListSize out at 0x20 */
static MS NDIS_STATUS NdisMRegisterScatterGatherDma(struct ndis_adapter *a, uint8_t *desc, struct ndis_dma **out)
{
    if (!a || !desc || !out || !P64(desc, 0x10))
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    struct ndis_dma *d = kzalloc(sizeof(*d));
    if (!d)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    d->a = a;
    d->process = P64(desc, 0x10);
    d->shared_done = P64(desc, 0x18);
    d->max_mapping = U32(desc, 8) ? U32(desc, 8) : 0x10000;
    U32(desc, 0x20) = (uint32_t)(sizeof(struct sg_list) + sizeof(struct sg_elem) * ((d->max_mapping >> 12) + 2));
    *out = d;
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisMDeregisterScatterGatherDma(struct ndis_dma *d)
{
    kfree(d);
}

static MS uint32_t NdisMGetDmaAlignment(struct ndis_adapter *a)
{
    (void)a;
    return 64; /* a cache line */
}

/* the list given to the miniport is in its buffer when that is large enough, and ours otherwise (reserved = 1
   in the list says to free it) */
static MS NDIS_STATUS NdisMAllocateNetBufferSGList(struct ndis_dma *d, uint8_t *nb, void *ctx, uint32_t flags,
                                                   void *buf, uint32_t size)
{
    (void)flags;
    if (!d || !nb)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    const struct mdl *m = P64(nb, NB_CURRENT_MDL);
    uint32_t len = U32(nb, NB_DATA_LENGTH);
    if (!m)
        return (NDIS_STATUS)NDIS_STATUS_INVALID_PARAMETER;
    const uint8_t *va = ndis_mdl_va(m) + U32(nb, NB_CURRENT_MDL_OFFSET);
    uint32_t count = sg_fill(m, va, len, NULL, 0);
    size_t need = sizeof(struct sg_list) + sizeof(struct sg_elem) * count;
    struct sg_list *list = buf && size >= need ? buf : kzalloc(need);
    if (!list)
        return (NDIS_STATUS)NDIS_STATUS_RESOURCES;
    sg_fill(m, va, len, list, count);
    list->reserved = list != buf;
    d->process(d->a->pdo, NULL, list, ctx);
    return NDIS_STATUS_SUCCESS;
}

static MS void NdisMFreeNetBufferSGList(struct ndis_dma *d, struct sg_list *list, uint8_t *nb)
{
    (void)d, (void)nb;
    if (list && list->reserved)
        kfree(list);
}

/* the memory comes at once; the miniport hears of it from its handler, as it would later on Windows */
static MS NDIS_STATUS NdisMAllocateSharedMemoryAsyncEx(struct ndis_dma *d, uint32_t length, uint8_t cached,
                                                       void *ctx)
{
    if (!d || !d->shared_done)
        return (NDIS_STATUS)NDIS_STATUS_FAILURE;
    uint64_t phys = 0;
    void *va = AllocateCommonBuffer(NULL, length, &phys, cached);
    d->shared_done(d->a->ctx, va, phys, va ? length : 0, ctx);
    return NDIS_STATUS_PENDING;
}

/* interrupts a removed adapter's miniport left connected */
static void ndishw_drop(struct ndis_adapter *a)
{
    for (int i = 0; i < MAX_NDIS_INTS; i++)
        if (ndis_ints[i] && ndis_ints[i]->a == a)
            ndis_int_free(ndis_ints[i]);
}

#define NDISHW_EXPORTS                                                                                           \
    E(NdisMRegisterInterruptEx), E(NdisMDeregisterInterruptEx), E(NdisMSynchronizeWithInterruptEx),          \
        E(NdisMQueueDpcEx), E(NdisMQueueDpc), E(NdisMMapIoSpace), E(NdisMUnmapIoSpace),                        \
        E(NdisMRegisterIoPortRange), E(NdisMDeregisterIoPortRange), E(NdisMGetBusData), E(NdisMSetBusData),    \
        E(NdisReadPciSlotInformation), E(NdisWritePciSlotInformation), E(NdisMAllocateSharedMemory),           \
        E(NdisMFreeSharedMemory), E(NdisMRegisterScatterGatherDma), E(NdisMDeregisterScatterGatherDma),        \
        E(NdisMGetDmaAlignment), E(NdisMAllocateNetBufferSGList), E(NdisMFreeNetBufferSGList),                 \
        E(NdisMAllocateSharedMemoryAsyncEx)
