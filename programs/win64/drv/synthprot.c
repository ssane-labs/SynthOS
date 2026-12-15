/* A test NDIS 6 protocol driver, built the way Microsoft's ndisprot sample and WinPcap's NPF are: it binds to
   every network card, opens it, sets its own packet filter, and sends and receives whole Ethernet frames beside
   the system's own network stack. On the test miniport's card (synthvnet.sys, the adapter 02:53:59:4e:00:01)
   it counts the echo replies the system's pings get, sends an ARP request of its own and sees the answer,
   asks the card its address with an OID request, and unbinds from the card when asked (NdisUnbindAdapter).
   Its control device, \\.\SynthProt, made with NdisRegisterDeviceEx on the protocol's handle, takes the
   program's requests. */
#include "ndis6.h"

#define TAG 0x72505953u /* "SYPr" */
#define PEER_IP 0x0a4d0002u
static const UCHAR vnet_mac[6] = {0x02, 0x53, 0x59, 0x4e, 0x00, 0x01};

enum {
    C_BINDS,
    C_UNBINDS,
    C_VNET,
    C_RECEIVES,
    C_ECHO_IN,
    C_ARP_IN,
    C_SENT,
    C_COMPLETED,
    C_STATUS,
    C_PAUSES,
    C_NAMED,
    C_OPENS,
    C_COUNT
};
static volatile LONG counters[C_COUNT];

typedef struct {
    NDIS_HANDLE binding, pool, unbind_ctx;
    BOOLEAN vnet;
    UCHAR mac[6];
} BINDING;

static NDIS_HANDLE g_proto, g_control;
static BINDING *g_vnet;
static KEVENT g_oid_done;
static NDIS_STATUS g_oid_status;
static NDIS_OID_REQUEST g_req;

static USHORT be16(const UCHAR *p)
{
    return (USHORT)(p[0] << 8 | p[1]);
}

static ULONG be32(const UCHAR *p)
{
    return (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3];
}

/* 2: an echo reply from the peer, 3: an ARP reply from it, 0: anything else */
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
    return 14 + ihl < 42 && f[14 + ihl] == 0 && be32(f + 26) == PEER_IP ? 2 : 0;
}

static NDIS_STATUS request(BINDING *b, ULONG type, ULONG oid, PVOID buf, ULONG len, ULONG *done)
{
    RtlZeroMemory(&g_req, sizeof(g_req));
    g_req.Header.Type = 0x96; /* NDIS_OBJECT_TYPE_OID_REQUEST */
    g_req.Header.Revision = 1;
    g_req.Header.Size = sizeof(g_req);
    g_req.RequestType = type;
    g_req.DATA.QUERY_INFORMATION.Oid = oid;
    g_req.DATA.QUERY_INFORMATION.InformationBuffer = buf;
    g_req.DATA.QUERY_INFORMATION.InformationBufferLength = len;
    KeClearEvent(&g_oid_done);
    NDIS_STATUS st = NdisOidRequest(b->binding, &g_req);
    if (st == 0x103 /* NDIS_STATUS_PENDING */) {
        KeWaitForSingleObject(&g_oid_done, Executive, KernelMode, FALSE, NULL);
        st = g_oid_status;
    }
    if (done)
        *done = type ? g_req.DATA.SET_INFORMATION.BytesRead : g_req.DATA.QUERY_INFORMATION.BytesWritten;
    return st;
}

static NDIS_STATUS set_filter(BINDING *b, ULONG filter)
{
    return request(b, 1, 0x0001010e /* OID_GEN_CURRENT_PACKET_FILTER */, &filter, 4, NULL);
}

static NDIS_STATUS NTAPI on_bind(NDIS_HANDLE driver_ctx, NDIS_HANDLE bind_ctx, PVOID p)
{
    (void)driver_ctx;
    NDIS_BIND_PARAMETERS *bp = p;
    if (bp->MediaType != 0 /* NdisMedium802_3 */)
        return NDIS_STATUS_NOT_SUPPORTED;
    BINDING *b = ExAllocatePoolWithTag(NonPagedPool, sizeof(BINDING), TAG);
    if (!b)
        return NDIS_STATUS_RESOURCES;
    RtlZeroMemory(b, sizeof(*b));
    RtlCopyMemory(b->mac, bp->CurrentMacAddress, 6);
    b->vnet = bp->MacAddressLength == 6 && RtlCompareMemory(b->mac, vnet_mac, 6) == 6;
    /* NPF names its devices from the adapter's: \DEVICE\{GUID} */
    if (b->vnet && bp->AdapterName && bp->AdapterName->Length > 16 && bp->AdapterName->Buffer[8] == L'{')
        counters[C_NAMED] = 1;
    NET_BUFFER_LIST_POOL_PARAMETERS pp = {{0x80, 1, sizeof(pp)}, 0, TRUE, 0, TAG, 0};
    b->pool = NdisAllocateNetBufferListPool(g_proto, &pp);
    ULONG media[2] = {3 /* NdisMediumWan, not this card's */, 0 /* NdisMedium802_3 */};
    UINT selected = 99;
    NDIS_OPEN_PARAMETERS op = {{0x87 /* NDIS_OBJECT_TYPE_OPEN_PARAMETERS */, 1, sizeof(op)}};
    op.AdapterName = bp->AdapterName;
    op.MediumArray = media;
    op.MediumArraySize = 2;
    op.SelectedMediumIndex = &selected;
    NDIS_STATUS st = b->pool ? NdisOpenAdapterEx(g_proto, b, &op, bind_ctx, &b->binding) : NDIS_STATUS_RESOURCES;
    if (st != NDIS_STATUS_SUCCESS || selected != 1) {
        if (b->pool)
            NdisFreeNetBufferListPool(b->pool);
        ExFreePoolWithTag(b, TAG);
        return st != NDIS_STATUS_SUCCESS ? st : NDIS_STATUS_NOT_SUPPORTED;
    }
    set_filter(b, 0x9 /* directed, broadcast */);
    if (b->vnet) {
        g_vnet = b;
        counters[C_VNET] = 1;
    }
    InterlockedIncrement(&counters[C_BINDS]);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS NTAPI on_unbind(NDIS_HANDLE unbind_ctx, NDIS_HANDLE ctx)
{
    BINDING *b = ctx;
    b->unbind_ctx = unbind_ctx;
    if (b == g_vnet) {
        g_vnet = NULL;
        counters[C_VNET] = 0;
    }
    NdisCloseAdapterEx(b->binding);
    NdisFreeNetBufferListPool(b->pool);
    ExFreePoolWithTag(b, TAG);
    InterlockedIncrement(&counters[C_UNBINDS]);
    return NDIS_STATUS_SUCCESS;
}

static VOID NTAPI on_open_complete(NDIS_HANDLE ctx, NDIS_STATUS st)
{
    (void)ctx, (void)st;
}

static VOID NTAPI on_close_complete(NDIS_HANDLE ctx)
{
    (void)ctx;
}

static NDIS_STATUS NTAPI on_pnp(NDIS_HANDLE ctx, NET_PNP_EVENT_NOTIFICATION *ev)
{
    if (ctx && ev->NetPnPEvent.NetEvent == 8 /* NetEventPause */)
        InterlockedIncrement(&counters[C_PAUSES]);
    return NDIS_STATUS_SUCCESS;
}

static VOID NTAPI on_oid_complete(NDIS_HANDLE ctx, NDIS_OID_REQUEST *r, NDIS_STATUS st)
{
    (void)ctx, (void)r;
    g_oid_status = st;
    KeSetEvent(&g_oid_done, 0, FALSE);
}

static VOID NTAPI on_status(NDIS_HANDLE ctx, NDIS_STATUS_INDICATION *s)
{
    (void)ctx, (void)s;
    InterlockedIncrement(&counters[C_STATUS]);
}

static VOID NTAPI on_receive(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG port, ULONG count, ULONG flags)
{
    (void)port, (void)count;
    BINDING *b = ctx;
    for (NET_BUFFER_LIST *l = nbls; l; l = l->Next) {
        InterlockedIncrement(&counters[C_RECEIVES]);
        int c = b->vnet ? classify(l) : 0;
        if (c == 2)
            InterlockedIncrement(&counters[C_ECHO_IN]);
        if (c == 3)
            InterlockedIncrement(&counters[C_ARP_IN]);
    }
    if (!(flags & 2 /* NDIS_RECEIVE_FLAGS_RESOURCES */))
        NdisReturnNetBufferLists(b->binding, nbls, 0);
}

static VOID NTAPI on_send_complete(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG flags)
{
    (void)ctx, (void)flags;
    while (nbls) {
        NET_BUFFER_LIST *next = nbls->Next;
        if (nbls->Status == NDIS_STATUS_SUCCESS)
            InterlockedIncrement(&counters[C_COMPLETED]);
        PMDL mdl = nbls->FirstNetBuffer->MdlChain;
        PVOID buf = nbls->MiniportReserved[0];
        NdisFreeNetBufferList(nbls);
        NdisFreeMdl(mdl);
        ExFreePoolWithTag(buf, TAG);
        nbls = next;
    }
}

/* a raw frame of the protocol's own: who has 10.77.0.2, tell 10.77.0.1 */
static NTSTATUS send_arp(BINDING *b)
{
    UCHAR *buf = ExAllocatePoolWithTag(NonPagedPool, 60, TAG);
    PMDL mdl = buf ? NdisAllocateMdl(b->binding, buf, 60) : NULL;
    NET_BUFFER_LIST *l = mdl ? NdisAllocateNetBufferAndNetBufferList(b->pool, 0, 0, mdl, 0, 60) : NULL;
    if (!l) {
        if (mdl)
            NdisFreeMdl(mdl);
        if (buf)
            ExFreePoolWithTag(buf, TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    static const UCHAR arp[42] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x53, 0x59, 0x4e, 0x00,
                                  0x01, 0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 6,    4,    0x00, 0x01,
                                  0x02, 0x53, 0x59, 0x4e, 0x00, 0x01, 10,   77,   0,    1,    0,
                                  0,    0,    0,    0,    0,    10,   77,   0,    2};
    RtlZeroMemory(buf, 60);
    RtlCopyMemory(buf, arp, sizeof(arp));
    l->MiniportReserved[0] = buf;
    InterlockedIncrement(&counters[C_SENT]);
    NdisSendNetBufferLists(b->binding, l, 0, 0);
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
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    irp->IoStatus.Information = 0;
    if (code == IOCTL(0x800)) { /* the counters */
        ULONG n = out < sizeof(counters) ? out : sizeof(counters);
        RtlCopyMemory(buf, (const void *)counters, n);
        irp->IoStatus.Information = n;
        st = STATUS_SUCCESS;
    } else if (code == IOCTL(0x801)) { /* an ARP request of the protocol's own */
        if (g_vnet)
            st = send_arp(g_vnet);
    } else if (code == IOCTL(0x802) && in >= 4 && out >= 8) { /* the packet filter set, then read back */
        if (g_vnet) {
            ULONG filter = *(ULONG *)buf, back = 0xffffffffu, done = 0;
            LONG *r = (LONG *)buf;
            r[0] = set_filter(g_vnet, filter);
            NDIS_STATUS q = request(g_vnet, 0, 0x0001010e, &back, 4, &done);
            r[1] = q == NDIS_STATUS_SUCCESS && done == 4 ? (LONG)back : -1;
            irp->IoStatus.Information = 8;
            st = STATUS_SUCCESS;
        }
    } else if (code == IOCTL(0x803) && out >= 16) { /* the card's address, asked through the binding */
        if (g_vnet) {
            LONG *r = (LONG *)buf;
            UCHAR mac[8] = {0};
            ULONG done = 0;
            RtlZeroMemory(buf, 16);
            r[0] = request(g_vnet, 0, 0x01010102 /* OID_802_3_CURRENT_ADDRESS */, mac, 6, &done);
            r[1] = (LONG)done;
            RtlCopyMemory(&r[2], mac, 6);
            irp->IoStatus.Information = 16;
            st = STATUS_SUCCESS;
        }
    } else if (code == IOCTL(0x804)) { /* the protocol leaves the card itself, as a capture closing does */
        if (g_vnet)
            st = NdisUnbindAdapter(g_vnet->binding) == NDIS_STATUS_SUCCESS ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
    } else {
        st = STATUS_INVALID_DEVICE_REQUEST;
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
    NdisDeregisterProtocolDriver(g_proto);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    (void)reg;
    KeInitializeEvent(&g_oid_done, NotificationEvent, FALSE);
    NDIS_PROTOCOL_DRIVER_CHARACTERISTICS c;
    RtlZeroMemory(&c, sizeof(c));
    c.Header.Type = 0x95; /* NDIS_OBJECT_TYPE_PROTOCOL_DRIVER_CHARACTERISTICS */
    c.Header.Revision = 2;
    c.Header.Size = sizeof(c);
    c.MajorNdisVersion = 6;
    c.MinorNdisVersion = 30;
    c.MajorDriverVersion = 1;
    RtlInitUnicodeString(&c.Name, L"SynthProt");
    c.BindAdapterHandlerEx = on_bind;
    c.UnbindAdapterHandlerEx = on_unbind;
    c.OpenAdapterCompleteHandlerEx = on_open_complete;
    c.CloseAdapterCompleteHandlerEx = on_close_complete;
    c.NetPnPEventHandler = on_pnp;
    c.OidRequestCompleteHandler = on_oid_complete;
    c.StatusHandlerEx = on_status;
    c.ReceiveNetBufferListsHandler = on_receive;
    c.SendNetBufferListsCompleteHandler = on_send_complete;
    drv->DriverUnload = on_unload;
    NDIS_STATUS st = NdisRegisterProtocolDriver(NULL, &c, &g_proto);
    if (st != NDIS_STATUS_SUCCESS)
        return st;
    static UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\SynthProt");
    static UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthProt");
    static PDRIVER_DISPATCH majors[IRP_MJ_MAXIMUM_FUNCTION + 1];
    majors[IRP_MJ_CREATE] = majors[IRP_MJ_CLOSE] = majors[IRP_MJ_CLEANUP] = ctl_open_close;
    majors[IRP_MJ_DEVICE_CONTROL] = ctl_ioctl;
    NDIS_DEVICE_OBJECT_ATTRIBUTES da = {{0x87, 1, sizeof(da)}};
    da.DeviceName = &name;
    da.SymbolicName = &link;
    da.MajorFunctions = majors;
    PDEVICE_OBJECT ctl = NULL;
    NdisRegisterDeviceEx(g_proto, &da, &ctl, &g_control);
    return STATUS_SUCCESS;
}
