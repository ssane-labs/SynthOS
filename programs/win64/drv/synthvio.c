/* A test NDIS 6 miniport for a real network card, built the way a vendor's driver for a PCI card is: an INF
   installs it for QEMU's virtio network card (1af4:1000, the legacy interface), and it drives the card itself.
   It finds the card's port range and interrupt in the resources InitializeEx gets, reads the card's identity
   from PCI configuration space, puts its descriptor rings and receive buffers in shared memory the card reaches
   by DMA, sends each frame from its scatter/gather list, and takes the card's interrupt: the ISR acknowledges
   it and the DPC completes sends and brings received frames up. The network it is on (QEMU's own) gives the
   system an address by DHCP. Its control device, \\.\SynthVio, gives the program its counters. */
#include "ndis6.h"

#define TAG 0x6f495953u /* "SYIo" */
#ifndef KeMemoryBarrier
#define KeMemoryBarrier() __sync_synchronize()
#endif

/* the legacy virtio PCI registers, in the card's port range */
#define VIO_HOST_FEATURES 0x00
#define VIO_GUEST_FEATURES 0x04
#define VIO_QUEUE_PFN 0x08
#define VIO_QUEUE_SIZE 0x0c
#define VIO_QUEUE_SELECT 0x0e
#define VIO_QUEUE_NOTIFY 0x10
#define VIO_STATUS 0x12
#define VIO_ISR 0x13
#define VIO_MAC 0x14
#define VIO_ACKNOWLEDGE 1
#define VIO_DRIVER 2
#define VIO_DRIVER_OK 4
#define VIO_NET_F_MAC (1u << 5)
#define DESC_NEXT 1
#define DESC_WRITE 2
#define HDR 10 /* struct virtio_net_hdr, without merged buffers */

#define RXQ 0
#define TXQ 1
#define RX_BUFS 64
#define RX_SIZE 2048
#define TX_SLOTS 32
#define TX_DESCS 8 /* per slot: the header, then up to 7 pieces of the frame */

/* what the program reads */
enum {
    C_INITS,
    C_PORTS,
    C_IRQ,
    C_VENDOR,
    C_DEVICE,
    C_QUEUE,
    C_MAC,
    C_BELOW4G,
    C_ISRS,
    C_DPCS,
    C_SENT,
    C_SENT_DONE,
    C_PIECES,
    C_RECEIVED,
    C_RETURNED,
    C_RESTARTS,
    C_PAUSES,
    C_HALTS,
    C_FILTER,
    C_COUNT
};
static volatile LONG counters[C_COUNT];

struct desc {
    ULONGLONG addr;
    ULONG len;
    USHORT flags, next;
};

typedef struct {
    UCHAR *mem; /* the descriptors, the available ring, then (a page on) the used ring */
    PHYSICAL_ADDRESS phys;
    ULONG bytes;
    USHORT size, last_used, free_head;
    struct desc *desc;
    volatile USHORT *avail; /* flags, idx, ring[size] */
    volatile UCHAR *used;   /* flags, idx, then {id, len} pairs */
} QUEUE;

typedef struct {
    NET_BUFFER_LIST *nbl;
    NET_BUFFER *nb;
    PSCATTER_GATHER_LIST sg;
    UCHAR sgbuf[16 + 24 * 8];
} TX_SLOT;

typedef struct {
    NDIS_HANDLE handle, pool, interrupt, dma, control;
    PUCHAR port;
    ULONG port_base, port_count;
    BOOLEAN running;
    UCHAR mac[6];
    QUEUE q[2];
    UCHAR *rxmem, *hdrmem;
    PHYSICAL_ADDRESS rxphys, hdrphys;
    TX_SLOT tx[TX_SLOTS];
    ULONG tx_busy;
} ADAPTER;

static NDIS_HANDLE g_driver;

static UCHAR in8(ADAPTER *a, ULONG r)
{
    return READ_PORT_UCHAR(a->port + r);
}
static USHORT in16(ADAPTER *a, ULONG r)
{
    return READ_PORT_USHORT((PUSHORT)(a->port + r));
}
static ULONG in32(ADAPTER *a, ULONG r)
{
    return READ_PORT_ULONG((PULONG)(a->port + r));
}
static VOID out8(ADAPTER *a, ULONG r, UCHAR v)
{
    WRITE_PORT_UCHAR(a->port + r, v);
}
static VOID out16(ADAPTER *a, ULONG r, USHORT v)
{
    WRITE_PORT_USHORT((PUSHORT)(a->port + r), v);
}
static VOID out32(ADAPTER *a, ULONG r, ULONG v)
{
    WRITE_PORT_ULONG((PULONG)(a->port + r), v);
}

static ULONG align_page(ULONG n)
{
    return (n + 4095) & ~4095u;
}

/* a queue's rings, laid out as the legacy interface wants them: page aligned, the used ring on its own page */
static BOOLEAN queue_setup(ADAPTER *a, USHORT index)
{
    QUEUE *q = &a->q[index];
    out16(a, VIO_QUEUE_SELECT, index);
    q->size = in16(a, VIO_QUEUE_SIZE);
    if (!q->size)
        return FALSE;
    ULONG first = align_page(16u * q->size + 6 + 2u * q->size);
    q->bytes = first + align_page(6 + 8u * q->size);
    NdisMAllocateSharedMemory(a->handle, q->bytes, FALSE, (PVOID *)&q->mem, &q->phys);
    if (!q->mem)
        return FALSE;
    RtlZeroMemory(q->mem, q->bytes);
    if ((ULONGLONG)q->phys.QuadPart + q->bytes <= 0x100000000ull)
        InterlockedIncrement(&counters[C_BELOW4G]);
    q->desc = (struct desc *)q->mem;
    q->avail = (volatile USHORT *)(q->mem + 16u * q->size);
    q->used = q->mem + first;
    for (USHORT i = 0; i < q->size; i++)
        q->desc[i].next = (USHORT)(i + 1);
    out32(a, VIO_QUEUE_PFN, (ULONG)(q->phys.QuadPart >> 12));
    return TRUE;
}

static VOID offer(QUEUE *q, USHORT head)
{
    USHORT idx = q->avail[1];
    q->avail[2 + idx % q->size] = head;
    KeMemoryBarrier();
    q->avail[1] = (USHORT)(idx + 1);
    KeMemoryBarrier();
}

/* a receive buffer back on the ring: descriptor i is buffer i */
static VOID rx_post(ADAPTER *a, USHORT i)
{
    QUEUE *q = &a->q[RXQ];
    q->desc[i].addr = (ULONGLONG)a->rxphys.QuadPart + (ULONGLONG)i * RX_SIZE;
    q->desc[i].len = RX_SIZE;
    q->desc[i].flags = DESC_WRITE;
    offer(q, i);
}

static VOID NTAPI on_sg(PDEVICE_OBJECT dev, PVOID reserved, PSCATTER_GATHER_LIST sg, PVOID ctx)
{
    (void)dev, (void)reserved;
    TX_SLOT *s = ctx;
    ADAPTER *a = (ADAPTER *)s->nbl->MiniportReserved[1];
    QUEUE *q = &a->q[TXQ];
    USHORT base = (USHORT)((s - a->tx) * TX_DESCS);
    s->sg = sg;
    q->desc[base].addr = (ULONGLONG)a->hdrphys.QuadPart + (ULONGLONG)(s - a->tx) * 16;
    q->desc[base].len = HDR;
    q->desc[base].flags = DESC_NEXT;
    q->desc[base].next = (USHORT)(base + 1);
    ULONG n = sg->NumberOfElements < TX_DESCS - 1 ? sg->NumberOfElements : TX_DESCS - 1;
    for (ULONG i = 0; i < n; i++) {
        struct desc *d = &q->desc[base + 1 + i];
        d->addr = (ULONGLONG)sg->Elements[i].Address.QuadPart;
        d->len = sg->Elements[i].Length;
        d->flags = i + 1 < n ? DESC_NEXT : 0;
        d->next = (USHORT)(base + 2 + i);
    }
    if ((LONG)n > counters[C_PIECES])
        counters[C_PIECES] = (LONG)n;
    offer(q, base);
    out16(a, VIO_QUEUE_NOTIFY, TXQ);
}

static VOID complete_one(ADAPTER *a, NET_BUFFER_LIST *l)
{
    if (InterlockedDecrement((LONG *)&l->MiniportReserved[0]) == 0) {
        l->Next = NULL;
        NdisMSendNetBufferListsComplete(a->handle, l, 0);
    }
}

static VOID NTAPI on_send(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG port, ULONG flags)
{
    ADAPTER *a = ctx;
    (void)port, (void)flags;
    while (nbls) {
        NET_BUFFER_LIST *l = nbls;
        nbls = l->Next;
        l->Next = NULL;
        l->Status = NDIS_STATUS_SUCCESS;
        l->MiniportReserved[0] = (PVOID)1; /* one for this loop, then one per frame out */
        l->MiniportReserved[1] = a;
        for (NET_BUFFER *nb = l->FirstNetBuffer; nb; nb = nb->Next) {
            ULONG slot = TX_SLOTS;
            for (ULONG i = 0; i < TX_SLOTS && a->running; i++)
                if (!(a->tx_busy & (1u << i))) {
                    slot = i;
                    break;
                }
            if (slot == TX_SLOTS) {
                l->Status = a->running ? NDIS_STATUS_RESOURCES : NDIS_STATUS_PAUSED;
                break;
            }
            TX_SLOT *s = &a->tx[slot];
            a->tx_busy |= 1u << slot;
            s->nbl = l;
            s->nb = nb;
            InterlockedIncrement((LONG *)&l->MiniportReserved[0]);
            InterlockedIncrement(&counters[C_SENT]);
            if (NdisMAllocateNetBufferSGList(a->dma, nb, s, 0, s->sgbuf, sizeof(s->sgbuf)) != NDIS_STATUS_SUCCESS) {
                a->tx_busy &= ~(1u << slot);
                InterlockedDecrement((LONG *)&l->MiniportReserved[0]);
                l->Status = NDIS_STATUS_RESOURCES;
            }
        }
        complete_one(a, l);
    }
}

/* the card's interrupt: reading the ISR register acknowledges it */
static BOOLEAN NTAPI on_isr(NDIS_HANDLE ctx, PBOOLEAN queue_dpc, PULONG target)
{
    ADAPTER *a = ctx;
    (void)target;
    if (!(in8(a, VIO_ISR) & 1))
        return FALSE;
    InterlockedIncrement(&counters[C_ISRS]);
    *queue_dpc = TRUE;
    return TRUE;
}

static VOID NTAPI on_dpc(NDIS_HANDLE ctx, PVOID dpc_ctx, PVOID throttle, PVOID reserved)
{
    ADAPTER *a = ctx;
    (void)dpc_ctx, (void)throttle, (void)reserved;
    InterlockedIncrement(&counters[C_DPCS]);
    /* sends the card is done with */
    QUEUE *t = &a->q[TXQ];
    while (t->last_used != *(volatile USHORT *)(t->used + 2)) {
        KeMemoryBarrier();
        ULONG id = *(volatile ULONG *)(t->used + 4 + 8u * (t->last_used % t->size));
        t->last_used++;
        ULONG slot = id / TX_DESCS;
        if (slot >= TX_SLOTS || !(a->tx_busy & (1u << slot)))
            continue;
        TX_SLOT *s = &a->tx[slot];
        NdisMFreeNetBufferSGList(a->dma, s->sg, s->nb);
        a->tx_busy &= ~(1u << slot);
        InterlockedIncrement(&counters[C_SENT_DONE]);
        complete_one(a, s->nbl);
    }
    /* frames the card wrote: each goes up in a list of its own, its buffer staying out until it comes back */
    QUEUE *r = &a->q[RXQ];
    NET_BUFFER_LIST *head = NULL, **tail = &head;
    ULONG count = 0;
    while (a->running && r->last_used != *(volatile USHORT *)(r->used + 2)) {
        KeMemoryBarrier();
        volatile UCHAR *e = r->used + 4 + 8u * (r->last_used % r->size);
        USHORT id = (USHORT)*(volatile ULONG *)e;
        ULONG len = *(volatile ULONG *)(e + 4);
        r->last_used++;
        if (id >= RX_BUFS)
            continue;
        UCHAR *buf = a->rxmem + (ULONG)id * RX_SIZE;
        PMDL mdl = len > HDR + 14 ? NdisAllocateMdl(a->handle, buf, RX_SIZE) : NULL;
        NET_BUFFER_LIST *l = mdl ? NdisAllocateNetBufferAndNetBufferList(a->pool, 0, 0, mdl, HDR, len - HDR) : NULL;
        if (!l) {
            if (mdl)
                NdisFreeMdl(mdl);
            rx_post(a, id);
            continue;
        }
        l->SourceHandle = a->handle;
        l->MiniportReserved[0] = (PVOID)(ULONG_PTR)id;
        *tail = l;
        tail = &l->Next;
        count++;
    }
    if (head) {
        InterlockedExchangeAdd(&counters[C_RECEIVED], (LONG)count);
        NdisMIndicateReceiveNetBufferLists(a->handle, head, 0, count, 0);
    }
}

static VOID NTAPI on_return(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG flags)
{
    ADAPTER *a = ctx;
    (void)flags;
    while (nbls) {
        NET_BUFFER_LIST *next = nbls->Next;
        USHORT id = (USHORT)(ULONG_PTR)nbls->MiniportReserved[0];
        NdisFreeMdl(nbls->FirstNetBuffer->MdlChain);
        NdisFreeNetBufferList(nbls);
        rx_post(a, id);
        InterlockedIncrement(&counters[C_RETURNED]);
        nbls = next;
    }
    out16(a, VIO_QUEUE_NOTIFY, RXQ);
}

static NDIS_STATUS NTAPI on_oid(NDIS_HANDLE ctx, NDIS_OID_REQUEST *r)
{
    (void)ctx;
    if (r->RequestType == 1 && r->DATA.SET_INFORMATION.Oid == 0x0001010e) { /* OID_GEN_CURRENT_PACKET_FILTER */
        if (r->DATA.SET_INFORMATION.InformationBufferLength < 4)
            return NDIS_STATUS_INVALID_LENGTH;
        counters[C_FILTER] = *(LONG *)r->DATA.SET_INFORMATION.InformationBuffer;
        r->DATA.SET_INFORMATION.BytesRead = 4;
        return NDIS_STATUS_SUCCESS;
    }
    return NDIS_STATUS_NOT_SUPPORTED;
}

static NDIS_STATUS NTAPI on_restart(NDIS_HANDLE ctx, PVOID params)
{
    ADAPTER *a = ctx;
    (void)params;
    a->running = TRUE;
    InterlockedIncrement(&counters[C_RESTARTS]);
    NDIS_LINK_STATE link = {
        {0x80, 1, sizeof(link)}, 1 /* connected */, 2 /* full duplex */, 1000000000ull, 1000000000ull, 0, 0};
    NDIS_STATUS_INDICATION s = {{0x98, 1, sizeof(s)}};
    s.SourceHandle = a->handle;
    s.StatusCode = NDIS_STATUS_LINK_STATE;
    s.StatusBuffer = &link;
    s.StatusBufferSize = sizeof(link);
    NdisMIndicateStatusEx(a->handle, &s);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI on_pause(NDIS_HANDLE ctx, PVOID params)
{
    ADAPTER *a = ctx;
    (void)params;
    a->running = FALSE;
    InterlockedIncrement(&counters[C_PAUSES]);
    return NDIS_STATUS_SUCCESS;
}

static NTSTATUS NTAPI ctl_open_close(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI ctl_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    irp->IoStatus.Information = 0;
    if (s->Parameters.DeviceIoControl.IoControlCode == CTL_CODE(FILE_DEVICE_NETWORK, 0x800, METHOD_BUFFERED, 0)) {
        ULONG n = s->Parameters.DeviceIoControl.OutputBufferLength;
        n = n < sizeof(counters) ? n : sizeof(counters);
        RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, (const void *)counters, n);
        irp->IoStatus.Information = n;
        st = STATUS_SUCCESS;
    }
    irp->IoStatus.Status = st;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static VOID release(ADAPTER *a)
{
    if (a->control)
        NdisDeregisterDeviceEx(a->control);
    if (a->interrupt)
        NdisMDeregisterInterruptEx(a->interrupt);
    if (a->port)
        out8(a, VIO_STATUS, 0); /* the card resets and stops reaching memory */
    for (int i = 0; i < 2; i++)
        if (a->q[i].mem)
            NdisMFreeSharedMemory(a->handle, a->q[i].bytes, FALSE, a->q[i].mem, a->q[i].phys);
    if (a->rxmem)
        NdisMFreeSharedMemory(a->handle, RX_BUFS * RX_SIZE, TRUE, a->rxmem, a->rxphys);
    if (a->hdrmem)
        NdisMFreeSharedMemory(a->handle, TX_SLOTS * 16, TRUE, a->hdrmem, a->hdrphys);
    if (a->dma)
        NdisMDeregisterScatterGatherDma(a->dma);
    if (a->port)
        NdisMDeregisterIoPortRange(a->handle, a->port_base, a->port_count, a->port);
    if (a->pool)
        NdisFreeNetBufferListPool(a->pool);
    NdisFreeMemory(a, 0, 0);
}

static VOID NTAPI on_halt(NDIS_HANDLE ctx, ULONG action)
{
    (void)action;
    InterlockedIncrement(&counters[C_HALTS]);
    release(ctx);
}

static NDIS_STATUS NTAPI on_initialize(NDIS_HANDLE handle, NDIS_HANDLE driver_ctx, PVOID params)
{
    (void)driver_ctx;
    NDIS_MINIPORT_INIT_PARAMETERS *ip = params;
    ADAPTER *a = NdisAllocateMemoryWithTagPriority(handle, sizeof(ADAPTER), TAG, 32);
    if (!a)
        return NDIS_STATUS_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));
    a->handle = handle;

    /* the card's ports and interrupt, as the bus driver gave them */
    BOOLEAN irq = FALSE;
    PCM_PARTIAL_RESOURCE_LIST res = ip ? ip->AllocatedResources : NULL;
    for (ULONG i = 0; res && i < res->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &res->PartialDescriptors[i];
        if (d->Type == CmResourceTypePort && !a->port_base) {
            a->port_base = d->u.Port.Start.LowPart;
            a->port_count = d->u.Port.Length;
        } else if (d->Type == CmResourceTypeInterrupt) {
            irq = TRUE;
        }
    }
    counters[C_PORTS] = a->port_count >= 0x20;
    counters[C_IRQ] = irq;
    USHORT id[2] = {0, 0};
    NdisMGetBusData(handle, 0 /* PCI_WHICHSPACE_CONFIG */, 0, id, 4);
    counters[C_VENDOR] = id[0];
    counters[C_DEVICE] = id[1];

    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES reg = {{0x9e, 1, 0x1c}};
    reg.MiniportAdapterContext = a;
    reg.AttributeFlags = 0x20 | 0x8; /* NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE, SURPRISE_REMOVE_OK */
    reg.InterfaceType = 5;           /* NdisInterfacePci */
    NDIS_STATUS st = NdisMSetMiniportAttributes(handle, &reg);
    if (st != NDIS_STATUS_SUCCESS || !a->port_count ||
        NdisMRegisterIoPortRange((PVOID *)&a->port, handle, a->port_base, a->port_count) != NDIS_STATUS_SUCCESS) {
        a->port = NULL;
        release(a);
        return NDIS_STATUS_RESOURCES;
    }

    /* reset, then the handshake: acknowledged, a driver, the features it takes */
    out8(a, VIO_STATUS, 0);
    out8(a, VIO_STATUS, VIO_ACKNOWLEDGE);
    out8(a, VIO_STATUS, VIO_ACKNOWLEDGE | VIO_DRIVER);
    ULONG features = in32(a, VIO_HOST_FEATURES);
    out32(a, VIO_GUEST_FEATURES, features & VIO_NET_F_MAC);
    for (int i = 0; i < 6; i++)
        a->mac[i] = (features & VIO_NET_F_MAC) ? in8(a, VIO_MAC + i) : (UCHAR)(i ? i : 2);

    NDIS_SG_DMA_DESCRIPTION dd = {{0x83 /* NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION */, 1, sizeof(dd)}};
    dd.Flags = 1; /* NDIS_SG_DMA_64_BIT_ADDRESS */
    dd.MaximumPhysicalMapping = 1514;
    dd.ProcessSGListHandler = on_sg;
    NET_BUFFER_LIST_POOL_PARAMETERS pp = {{0x80, 1, sizeof(pp)}, 0, TRUE, 0, TAG, 0};
    a->pool = NdisAllocateNetBufferListPool(handle, &pp);
    NdisMAllocateSharedMemory(handle, RX_BUFS * RX_SIZE, TRUE, (PVOID *)&a->rxmem, &a->rxphys);
    NdisMAllocateSharedMemory(handle, TX_SLOTS * 16, TRUE, (PVOID *)&a->hdrmem, &a->hdrphys);
    if (!a->pool || !a->rxmem || !a->hdrmem ||
        NdisMRegisterScatterGatherDma(handle, &dd, &a->dma) != NDIS_STATUS_SUCCESS ||
        dd.ScatterGatherListSize > sizeof(a->tx[0].sgbuf) || !queue_setup(a, RXQ) || !queue_setup(a, TXQ)) {
        release(a);
        return NDIS_STATUS_RESOURCES;
    }
    RtlZeroMemory(a->hdrmem, TX_SLOTS * 16);
    counters[C_QUEUE] = a->q[RXQ].size;
    counters[C_MAC] = (features & VIO_NET_F_MAC) != 0;
    for (USHORT i = 0; i < RX_BUFS && i < a->q[RXQ].size; i++)
        rx_post(a, i);

    NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS ic = {{0x84 /* NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT */, 1, sizeof(ic)}};
    ic.InterruptHandler = on_isr;
    ic.InterruptDpcHandler = on_dpc;
    if (NdisMRegisterInterruptEx(handle, a, &ic, &a->interrupt) != NDIS_STATUS_SUCCESS ||
        ic.InterruptType != 1 /* NDIS_CONNECT_LINE_BASED */) {
        release(a);
        return NDIS_STATUS_RESOURCES;
    }

    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES gen = {{0x9f, 2, sizeof(gen)}};
    gen.MediaType = 0; /* NdisMedium802_3 */
    gen.MtuSize = 1500;
    gen.MaxXmitLinkSpeed = gen.XmitLinkSpeed = gen.MaxRcvLinkSpeed = gen.RcvLinkSpeed = 1000000000ull;
    gen.MediaDuplexState = 2;
    gen.LookaheadSize = 1500;
    gen.SupportedPacketFilters = 0xb;
    gen.MaxMulticastListSize = 32;
    gen.MacAddressLength = 6;
    RtlCopyMemory(gen.PermanentMacAddress, a->mac, 6);
    RtlCopyMemory(gen.CurrentMacAddress, a->mac, 6);
    gen.AccessType = 1;
    gen.ConnectionType = 1;
    gen.IfType = 6;
    gen.IfConnectorPresent = TRUE;
    if (NdisMSetMiniportAttributes(handle, &gen) != NDIS_STATUS_SUCCESS) {
        release(a);
        return NDIS_STATUS_RESOURCES;
    }

    out8(a, VIO_STATUS, VIO_ACKNOWLEDGE | VIO_DRIVER | VIO_DRIVER_OK);
    out16(a, VIO_QUEUE_NOTIFY, RXQ);

    static UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\SynthVio");
    static UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthVio");
    static PDRIVER_DISPATCH majors[IRP_MJ_MAXIMUM_FUNCTION + 1];
    majors[IRP_MJ_CREATE] = majors[IRP_MJ_CLOSE] = majors[IRP_MJ_CLEANUP] = ctl_open_close;
    majors[IRP_MJ_DEVICE_CONTROL] = ctl_ioctl;
    NDIS_DEVICE_OBJECT_ATTRIBUTES da = {{0x87, 1, sizeof(da)}};
    da.DeviceName = &name;
    da.SymbolicName = &link;
    da.MajorFunctions = majors;
    PDEVICE_OBJECT ctl = NULL;
    NdisRegisterDeviceEx(g_driver, &da, &ctl, &a->control);
    InterlockedIncrement(&counters[C_INITS]);
    return NDIS_STATUS_SUCCESS;
}

static VOID NTAPI on_unload(PDRIVER_OBJECT drv)
{
    (void)drv;
    NdisMDeregisterMiniportDriver(g_driver);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS c;
    RtlZeroMemory(&c, sizeof(c));
    c.Header.Type = 0x8a;
    c.Header.Revision = 2;
    c.Header.Size = sizeof(c);
    c.MajorNdisVersion = 6;
    c.MinorNdisVersion = 30;
    c.MajorDriverVersion = 1;
    c.InitializeHandlerEx = on_initialize;
    c.HaltHandlerEx = on_halt;
    c.UnloadHandler = on_unload;
    c.PauseHandler = on_pause;
    c.RestartHandler = on_restart;
    c.OidRequestHandler = on_oid;
    c.SendNetBufferListsHandler = on_send;
    c.ReturnNetBufferListsHandler = on_return;
    return NdisMRegisterMiniportDriver(drv, reg, NULL, &c, &g_driver);
}
