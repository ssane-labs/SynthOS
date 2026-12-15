/* A test NDIS 6 lightweight filter, built the way Npcap and frame-level firewalls build theirs: one module on
   each network card, seeing every frame sent and received. On the test miniport's card (synthvnet.sys, the
   adapter 02:53:59:4e:00:01) it counts the echo requests going out and the replies coming in, drops the
   replies when asked (as a firewall rule would), sends a frame of its own (an ARP request, as Npcap's packet
   injection does) and asks the card things with OID requests of its own. Its control device, \\.\SynthLwf,
   takes the program's requests. */
#include "ndis6.h"

#define TAG 0x664c5953u /* "SYLf" */
#define PEER_IP 0x0a4d0002u
static const UCHAR vnet_mac[6] = {0x02, 0x53, 0x59, 0x4e, 0x00, 0x01};

enum {
    C_ATTACHES,
    C_DETACHES,
    C_RESTARTS,
    C_PAUSES,
    C_MODULES,
    C_VNET,
    C_SENDS,
    C_RECEIVES,
    C_ECHO_OUT,
    C_REPLY_IN,
    C_DROPPED,
    C_INJECTED,
    C_ARP_IN,
    C_STATUS,
    C_OPENS,
    C_NAMED,
    C_COUNT
};
static volatile LONG counters[C_COUNT];

typedef struct {
    NDIS_HANDLE handle, pool;
    BOOLEAN running, vnet;
    UCHAR mac[6];
} MODULE;

static NDIS_HANDLE g_driver, g_control;
static MODULE *g_vnet;
static volatile LONG g_drop;
static KEVENT g_oid_done;
static NDIS_STATUS g_oid_status;
static struct {
    NDIS_OID_REQUEST r;
    UCHAR rest[0x100 - sizeof(NDIS_OID_REQUEST)];
} g_req;

#define REQ_SOURCE(r) (*(NDIS_OID_REQUEST **)((UCHAR *)(r) + 0xd8)) /* SourceReserved: the request cloned */

static USHORT be16(const UCHAR *p)
{
    return (USHORT)(p[0] << 8 | p[1]);
}

static ULONG be32(const UCHAR *p)
{
    return (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3];
}

/* 1: an echo request to the peer, 2: an echo reply from it, 3: an ARP reply from it, 0: anything else */
static int classify(NET_BUFFER_LIST *l)
{
    UCHAR storage[42];
    NET_BUFFER *nb = l->FirstNetBuffer;
    if (!nb || nb->DataLength < 42)
        return 0;
    UCHAR *f = NdisGetDataBuffer(nb, 42, storage, 1, 0);
    if (!f)
        return 0;
    if (be16(f + 12) == 0x0806)
        return be16(f + 20) == 2 && be32(f + 28) == PEER_IP ? 3 : 0;
    if (be16(f + 12) != 0x0800 || f[23] != 1)
        return 0;
    ULONG ihl = (f[14] & 15u) * 4;
    if (14 + ihl >= 42)
        return 0;
    UCHAR type = f[14 + ihl];
    if (type == 8 && be32(f + 30) == PEER_IP)
        return 1;
    if (type == 0 && be32(f + 26) == PEER_IP)
        return 2;
    return 0;
}

static NDIS_STATUS NTAPI on_attach(NDIS_HANDLE handle, NDIS_HANDLE driver_ctx, PVOID p)
{
    (void)driver_ctx;
    NDIS_FILTER_ATTACH_PARAMETERS *ap = p;
    if (ap->MiniportMediaType != 0 /* NdisMedium802_3 */)
        return NDIS_STATUS_NOT_SUPPORTED;
    MODULE *m = NdisAllocateMemoryWithTagPriority(handle, sizeof(MODULE), TAG, 32);
    if (!m)
        return NDIS_STATUS_RESOURCES;
    RtlZeroMemory(m, sizeof(*m));
    m->handle = handle;
    RtlCopyMemory(m->mac, ap->CurrentMacAddress, 6);
    m->vnet = ap->MacAddressLength == 6 && RtlCompareMemory(m->mac, vnet_mac, 6) == 6;
    /* the names Npcap makes its devices from: \DEVICE\{GUID} and {GUID}-{filter GUID}-0000 */
    if (m->vnet && ap->BaseMiniportName && ap->BaseMiniportName->Length > 16 &&
        ap->BaseMiniportName->Buffer[8] == L'{' && ap->FilterModuleGuidName &&
        ap->FilterModuleGuidName->Buffer[0] == L'{')
        counters[C_NAMED] = 1;
    NET_BUFFER_LIST_POOL_PARAMETERS pp = {{0x80, 1, sizeof(pp)}, 0, TRUE, 0, TAG, 0};
    m->pool = NdisAllocateNetBufferListPool(handle, &pp);
    NDIS_FILTER_ATTRIBUTES fa = {{0x8d /* NDIS_OBJECT_TYPE_FILTER_ATTRIBUTES */, 1, sizeof(fa)}, 0};
    if (!m->pool || NdisFSetAttributes(handle, m, &fa) != NDIS_STATUS_SUCCESS) {
        if (m->pool)
            NdisFreeNetBufferListPool(m->pool);
        NdisFreeMemory(m, 0, 0);
        return NDIS_STATUS_RESOURCES;
    }
    if (m->vnet) {
        g_vnet = m;
        counters[C_VNET] = 1;
    }
    InterlockedIncrement(&counters[C_ATTACHES]);
    InterlockedIncrement(&counters[C_MODULES]);
    return NDIS_STATUS_SUCCESS;
}

static VOID NTAPI on_detach(NDIS_HANDLE ctx)
{
    MODULE *m = ctx;
    if (m == g_vnet) {
        g_vnet = NULL;
        counters[C_VNET] = 0;
    }
    NdisFreeNetBufferListPool(m->pool);
    NdisFreeMemory(m, 0, 0);
    InterlockedIncrement(&counters[C_DETACHES]);
    InterlockedDecrement(&counters[C_MODULES]);
}

static NDIS_STATUS NTAPI on_restart(NDIS_HANDLE ctx, PVOID params)
{
    (void)params;
    ((MODULE *)ctx)->running = TRUE;
    InterlockedIncrement(&counters[C_RESTARTS]);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI on_pause(NDIS_HANDLE ctx, PVOID params)
{
    (void)params;
    ((MODULE *)ctx)->running = FALSE;
    InterlockedIncrement(&counters[C_PAUSES]);
    return NDIS_STATUS_SUCCESS;
}

static VOID NTAPI on_send(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG port, ULONG flags)
{
    MODULE *m = ctx;
    for (NET_BUFFER_LIST *l = nbls; l; l = l->Next) {
        InterlockedIncrement(&counters[C_SENDS]);
        if (m->vnet && classify(l) == 1)
            InterlockedIncrement(&counters[C_ECHO_OUT]);
    }
    NdisFSendNetBufferLists(m->handle, nbls, port, flags);
}

/* the module's own frames end here; the rest go on up */
static VOID NTAPI on_send_complete(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG flags)
{
    MODULE *m = ctx;
    NET_BUFFER_LIST *others = NULL, **tail = &others;
    while (nbls) {
        NET_BUFFER_LIST *next = nbls->Next;
        nbls->Next = NULL;
        if (nbls->NdisPoolHandle == m->pool) {
            if (nbls->Status == NDIS_STATUS_SUCCESS)
                InterlockedIncrement(&counters[C_INJECTED]);
            PMDL mdl = nbls->FirstNetBuffer->MdlChain;
            PVOID buf = nbls->MiniportReserved[0];
            NdisFreeNetBufferList(nbls);
            NdisFreeMdl(mdl);
            NdisFreeMemory(buf, 0, 0);
        } else {
            *tail = nbls;
            tail = &nbls->Next;
        }
        nbls = next;
    }
    if (others)
        NdisFSendNetBufferListsComplete(m->handle, others, flags);
}

/* echo replies from the peer are dropped while the rule is on: given back at once, or, when the card lent
   them only for the call (NDIS_RECEIVE_FLAGS_RESOURCES), left out of what goes up with the chain put back
   after */
static VOID NTAPI on_receive(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG port, ULONG count, ULONG flags)
{
    MODULE *m = ctx;
    BOOLEAN lent = (flags & 2) != 0;
    NET_BUFFER_LIST *keep = NULL, **kt = &keep, *drop = NULL, **dt = &drop, *order[64];
    ULONG kept = 0, n = 0;
    for (NET_BUFFER_LIST *l = nbls; l; l = l->Next)
        if (n < 64)
            order[n++] = l;
    for (ULONG i = 0; i < n; i++) {
        NET_BUFFER_LIST *l = order[i];
        l->Next = NULL;
        InterlockedIncrement(&counters[C_RECEIVES]);
        int c = m->vnet ? classify(l) : 0;
        if (c == 3)
            InterlockedIncrement(&counters[C_ARP_IN]);
        if (c == 2) {
            InterlockedIncrement(&counters[C_REPLY_IN]);
            if (g_drop) {
                InterlockedIncrement(&counters[C_DROPPED]);
                *dt = l;
                dt = &l->Next;
                continue;
            }
        }
        *kt = l;
        kt = &l->Next;
        kept++;
    }
    (void)count;
    if (keep)
        NdisFIndicateReceiveNetBufferLists(m->handle, keep, port, kept, flags);
    if (lent) {
        for (ULONG i = 0; i < n; i++)
            order[i]->Next = i + 1 < n ? order[i + 1] : NULL;
    } else if (drop) {
        NdisFReturnNetBufferLists(m->handle, drop, 0);
    }
}

static VOID NTAPI on_return(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG flags)
{
    NdisFReturnNetBufferLists(((MODULE *)ctx)->handle, nbls, flags);
}

static VOID NTAPI on_status(NDIS_HANDLE ctx, NDIS_STATUS_INDICATION *s)
{
    InterlockedIncrement(&counters[C_STATUS]);
    NdisFIndicateStatus(((MODULE *)ctx)->handle, s);
}

static VOID NTAPI on_oid_complete(NDIS_HANDLE ctx, NDIS_OID_REQUEST *r, NDIS_STATUS st);

/* a request from above: passed down as a clone, the way the NDIS samples do */
static NDIS_STATUS NTAPI on_oid(NDIS_HANDLE ctx, NDIS_OID_REQUEST *r)
{
    MODULE *m = ctx;
    NDIS_OID_REQUEST *clone = NULL;
    if (NdisAllocateCloneOidRequest(m->handle, r, TAG, &clone) != NDIS_STATUS_SUCCESS)
        return NDIS_STATUS_RESOURCES;
    REQ_SOURCE(clone) = r;
    NDIS_STATUS st = NdisFOidRequest(m->handle, clone);
    if (st != 0x103 /* NDIS_STATUS_PENDING */)
        on_oid_complete(ctx, clone, st);
    return 0x103;
}

static VOID NTAPI on_oid_complete(NDIS_HANDLE ctx, NDIS_OID_REQUEST *r, NDIS_STATUS st)
{
    MODULE *m = ctx;
    if (r == &g_req.r) {
        g_oid_status = st;
        KeSetEvent(&g_oid_done, 0, FALSE);
        return;
    }
    NDIS_OID_REQUEST *orig = REQ_SOURCE(r);
    if (orig) {
        orig->DATA.QUERY_INFORMATION.BytesWritten = r->DATA.QUERY_INFORMATION.BytesWritten;
        orig->DATA.QUERY_INFORMATION.BytesNeeded = r->DATA.QUERY_INFORMATION.BytesNeeded;
    }
    NdisFreeCloneOidRequest(m->handle, r);
    if (orig)
        NdisFOidRequestComplete(m->handle, orig, st);
}

/* an OID request of the module's own, to the card below it */
static NDIS_STATUS own_oid(MODULE *m, ULONG type, ULONG oid, PVOID buf, ULONG len, ULONG *done)
{
    RtlZeroMemory(&g_req, sizeof(g_req));
    g_req.r.Header.Type = 0x96;
    g_req.r.Header.Revision = 1;
    g_req.r.Header.Size = 0xec;
    g_req.r.RequestType = type;
    g_req.r.DATA.QUERY_INFORMATION.Oid = oid;
    g_req.r.DATA.QUERY_INFORMATION.InformationBuffer = buf;
    g_req.r.DATA.QUERY_INFORMATION.InformationBufferLength = len;
    KeClearEvent(&g_oid_done);
    NDIS_STATUS st = NdisFOidRequest(m->handle, &g_req.r);
    if (st == 0x103) {
        KeWaitForSingleObject(&g_oid_done, Executive, KernelMode, FALSE, NULL);
        st = g_oid_status;
    }
    *done = g_req.r.DATA.QUERY_INFORMATION.BytesWritten;
    return st;
}

/* Npcap's packet injection: a frame of the module's own, sent down to the card */
static NTSTATUS inject_arp(MODULE *m)
{
    UCHAR *buf = NdisAllocateMemoryWithTagPriority(m->handle, 60, TAG, 32);
    PMDL mdl = buf ? NdisAllocateMdl(m->handle, buf, 60) : NULL;
    NET_BUFFER_LIST *l = mdl ? NdisAllocateNetBufferAndNetBufferList(m->pool, 0, 0, mdl, 0, 60) : NULL;
    if (!l) {
        if (mdl)
            NdisFreeMdl(mdl);
        if (buf)
            NdisFreeMemory(buf, 0, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    static const UCHAR arp[42] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x53, 0x59, 0x4e, 0x00,
                                  0x01, 0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 6,    4,    0x00, 0x01,
                                  0x02, 0x53, 0x59, 0x4e, 0x00, 0x01, 10,   77,   0,    1,    0,
                                  0,    0,    0,    0,    0,    10,   77,   0,    2};
    RtlZeroMemory(buf, 60);
    RtlCopyMemory(buf, arp, sizeof(arp));
    l->MiniportReserved[0] = buf;
    l->SourceHandle = m->handle;
    NdisFSendNetBufferLists(m->handle, l, 0, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI ctl_open_close(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    if (IoGetCurrentIrpStackLocation(irp)->MajorFunction == IRP_MJ_CREATE)
        InterlockedIncrement(&counters[C_OPENS]);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

#define IOCTL(n) CTL_CODE(FILE_DEVICE_NETWORK, (n), METHOD_BUFFERED, 0)

static NTSTATUS NTAPI ctl_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    ULONG code = s->Parameters.DeviceIoControl.IoControlCode;
    ULONG in = s->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out = s->Parameters.DeviceIoControl.OutputBufferLength;
    UCHAR *buf = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    irp->IoStatus.Information = 0;
    if (code == IOCTL(0x800)) { /* the counters */
        ULONG n = out < sizeof(counters) ? out : sizeof(counters);
        RtlCopyMemory(buf, (const void *)counters, n);
        irp->IoStatus.Information = n;
        st = STATUS_SUCCESS;
    } else if (code == IOCTL(0x801) && in >= 4) { /* the drop rule on or off */
        g_drop = *(LONG *)buf;
        st = STATUS_SUCCESS;
    } else if (code == IOCTL(0x802)) { /* an ARP request of the filter's own */
        st = g_vnet && g_vnet->running ? inject_arp(g_vnet) : STATUS_DEVICE_NOT_READY;
    } else if (code == IOCTL(0x803) && out >= 32) { /* the card asked: address, frame size, packet filter */
        LONG *r = (LONG *)buf;
        RtlZeroMemory(buf, 32);
        st = STATUS_DEVICE_NOT_READY;
        if (g_vnet) {
            ULONG done = 0, filter = 0x2b /* directed, multicast, broadcast, promiscuous */;
            UCHAR mac[8] = {0};
            r[0] = own_oid(g_vnet, 0, 0x01010102 /* OID_802_3_CURRENT_ADDRESS */, mac, 6, &done);
            r[1] = (LONG)done;
            RtlCopyMemory(&r[2], mac, 6);
            ULONG frame = 0;
            r[4] = own_oid(g_vnet, 0, 0x00010106 /* OID_GEN_MAXIMUM_FRAME_SIZE */, &frame, 4, &done);
            r[5] = (LONG)frame;
            r[6] = own_oid(g_vnet, 1, 0x0001010e /* OID_GEN_CURRENT_PACKET_FILTER */, &filter, 4, &done);
            r[7] = own_oid(g_vnet, 0, 0x00010114 /* OID_GEN_MEDIA_CONNECT_STATUS */, &frame, 4, &done) == 0 &&
                   frame == 0;
            irp->IoStatus.Information = 32;
            st = STATUS_SUCCESS;
        }
    }
    irp->IoStatus.Status = st;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static VOID NTAPI on_unload(PDRIVER_OBJECT drv)
{
    (void)drv;
    if (g_control)
        NdisDeregisterDeviceEx(g_control);
    NdisFDeregisterFilterDriver(g_driver);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    (void)reg;
    KeInitializeEvent(&g_oid_done, NotificationEvent, FALSE);
    NDIS_FILTER_DRIVER_CHARACTERISTICS c;
    RtlZeroMemory(&c, sizeof(c));
    c.Header.Type = 0x8b; /* NDIS_OBJECT_TYPE_FILTER_DRIVER_CHARACTERISTICS */
    c.Header.Revision = 2;
    c.Header.Size = sizeof(c);
    c.MajorNdisVersion = 6;
    c.MinorNdisVersion = 30;
    c.MajorDriverVersion = 1;
    RtlInitUnicodeString(&c.FriendlyName, L"SynthOS LWF test filter");
    RtlInitUnicodeString(&c.UniqueName, L"{5A1EF000-0000-4000-8000-000000000001}");
    RtlInitUnicodeString(&c.ServiceName, L"SynthLwf");
    c.AttachHandler = on_attach;
    c.DetachHandler = on_detach;
    c.RestartHandler = on_restart;
    c.PauseHandler = on_pause;
    c.SendNetBufferListsHandler = on_send;
    c.SendNetBufferListsCompleteHandler = on_send_complete;
    c.ReceiveNetBufferListsHandler = on_receive;
    c.ReturnNetBufferListsHandler = on_return;
    c.OidRequestHandler = on_oid;
    c.OidRequestCompleteHandler = on_oid_complete;
    c.StatusHandler = on_status;
    drv->DriverUnload = on_unload;
    NDIS_STATUS st = NdisFRegisterFilterDriver(drv, NULL, &c, &g_driver);
    if (st != NDIS_STATUS_SUCCESS)
        return st;
    static UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\SynthLwf");
    static UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthLwf");
    static PDRIVER_DISPATCH majors[IRP_MJ_MAXIMUM_FUNCTION + 1];
    majors[IRP_MJ_CREATE] = majors[IRP_MJ_CLOSE] = majors[IRP_MJ_CLEANUP] = ctl_open_close;
    majors[IRP_MJ_DEVICE_CONTROL] = ctl_ioctl;
    NDIS_DEVICE_OBJECT_ATTRIBUTES da = {{0x87, 1, sizeof(da)}};
    da.DeviceName = &name;
    da.SymbolicName = &link;
    da.MajorFunctions = majors;
    PDEVICE_OBJECT ctl = NULL;
    NdisRegisterDeviceEx(g_driver, &da, &ctl, &g_control);
    return STATUS_SUCCESS;
}
