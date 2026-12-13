/* A test NDIS 6 miniport, built the way virtual adapters (VPN, TAP, virtual switch ports) build theirs: it
   registers with ndis.sys, gets a root-enumerated device the program creates, and behaves like a cable with
   one other computer on the end, 10.77.0.2: it answers that computer's ARP requests and echo requests (ping).
   The answers go up a millisecond later from a timer, the way a card's interrupt would bring them, and come
   back with ReturnNetBufferLists. Its control device, \\.\SynthVnet, gives the program its counters. The
   mingw headers are NDIS 5, so the NDIS 6 types used here are written out. */
#include <ntddk.h>
#include <stddef.h>

#define TAG 0x744e5953u /* "SYNt" */

typedef int NDIS_STATUS;
typedef unsigned int UINT;
typedef PVOID NDIS_HANDLE;
#define NDIS_STATUS_SUCCESS 0
#define NDIS_STATUS_PAUSED ((NDIS_STATUS)0xc023002aL)
#define NDIS_STATUS_NOT_SUPPORTED ((NDIS_STATUS)0xc00000bbL)
#define NDIS_STATUS_RESOURCES ((NDIS_STATUS)0xc000009aL)
#define NDIS_STATUS_INVALID_LENGTH ((NDIS_STATUS)0xc0010014L)
#define NDIS_STATUS_LINK_STATE ((NDIS_STATUS)0x40010017L)

typedef struct {
    UCHAR Type, Revision;
    USHORT Size;
} NDIS_OBJECT_HEADER;

typedef struct _NET_BUFFER {
    struct _NET_BUFFER *Next;
    PMDL CurrentMdl;
    ULONG CurrentMdlOffset;
    SIZE_T DataLength;
    PMDL MdlChain;
    ULONG DataOffset;
    USHORT ChecksumBias;
    NDIS_HANDLE NdisPoolHandle;
    PVOID NdisReserved[2] __attribute__((aligned(16)));
    PVOID ProtocolReserved[6];
    PVOID MiniportReserved[4];
    ULONGLONG DataPhysicalAddress;
    PVOID ScatterGatherList;
} NET_BUFFER;
_Static_assert(offsetof(NET_BUFFER, DataLength) == 0x18 && offsetof(NET_BUFFER, NdisReserved) == 0x40 &&
                   sizeof(NET_BUFFER) == 0xb0,
               "NET_BUFFER");

typedef struct _NET_BUFFER_LIST {
    struct _NET_BUFFER_LIST *Next;
    NET_BUFFER *FirstNetBuffer;
    PVOID Context;
    struct _NET_BUFFER_LIST *ParentNetBufferList;
    NDIS_HANDLE NdisPoolHandle;
    PVOID NdisReserved[2] __attribute__((aligned(16)));
    PVOID ProtocolReserved[4] __attribute__((aligned(16)));
    PVOID MiniportReserved[2];
    PVOID Scratch;
    NDIS_HANDLE SourceHandle;
    ULONG NblFlags;
    LONG ChildRefCount;
    ULONG Flags;
    NDIS_STATUS Status;
    PVOID NetBufferListInfo[20];
} NET_BUFFER_LIST;
_Static_assert(offsetof(NET_BUFFER_LIST, MiniportReserved) == 0x60 &&
                   offsetof(NET_BUFFER_LIST, Status) == 0x8c &&
                   offsetof(NET_BUFFER_LIST, NetBufferListInfo) == 0x90,
               "NET_BUFFER_LIST");

typedef NDIS_STATUS(NTAPI *init_fn)(NDIS_HANDLE, NDIS_HANDLE, PVOID);
typedef struct {
    NDIS_OBJECT_HEADER Header;
    UCHAR MajorNdisVersion, MinorNdisVersion, MajorDriverVersion, MinorDriverVersion;
    ULONG Flags;
    PVOID SetOptionsHandler, InitializeHandlerEx, HaltHandlerEx, UnloadHandler, PauseHandler, RestartHandler,
        OidRequestHandler, SendNetBufferListsHandler, ReturnNetBufferListsHandler, CancelSendHandler,
        CheckForHangHandlerEx, ResetHandlerEx, DevicePnPEventNotifyHandler, ShutdownHandlerEx,
        CancelOidRequestHandler, DirectOidRequestHandler, CancelDirectOidRequestHandler;
} NDIS_MINIPORT_DRIVER_CHARACTERISTICS;
_Static_assert(sizeof(NDIS_MINIPORT_DRIVER_CHARACTERISTICS) == 0x98, "characteristics");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags;
    NDIS_HANDLE MiniportAdapterContext;
    ULONG AttributeFlags, CheckForHangTimeInSeconds, InterfaceType;
} NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags, MediaType, PhysicalMediumType, MtuSize;
    ULONG64 MaxXmitLinkSpeed, XmitLinkSpeed, MaxRcvLinkSpeed, RcvLinkSpeed;
    ULONG MediaConnectState, MediaDuplexState, LookaheadSize;
    PVOID PowerManagementCapabilities;
    ULONG MacOptions, SupportedPacketFilters, MaxMulticastListSize;
    USHORT MacAddressLength;
    UCHAR PermanentMacAddress[32], CurrentMacAddress[32];
    PVOID RecvScaleCapabilities;
    ULONG AccessType, DirectionType, ConnectionType;
    USHORT IfType;
    BOOLEAN IfConnectorPresent;
    ULONG SupportedStatistics, SupportedPauseFunctions, DataBackFillSize, ContextBackFillSize;
    PULONG SupportedOidList;
    ULONG SupportedOidListLength, AutoNegotiationFlags;
    PVOID PowerManagementCapabilitiesEx;
} NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
_Static_assert(offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, MediaConnectState) == 0x38 &&
                   offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, MacAddressLength) == 0x5c &&
                   offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, CurrentMacAddress) == 0x7e &&
                   offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, RecvScaleCapabilities) == 0xa0,
               "general attributes");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG RequestType;
    ULONG PortNumber, Timeout;
    PVOID RequestId;
    NDIS_HANDLE RequestHandle;
    union {
        struct {
            ULONG Oid;
            PVOID InformationBuffer;
            ULONG InformationBufferLength, BytesWritten, BytesNeeded;
        } QUERY_INFORMATION;
        struct {
            ULONG Oid;
            PVOID InformationBuffer;
            ULONG InformationBufferLength, BytesRead, BytesNeeded;
        } SET_INFORMATION;
    } DATA;
} NDIS_OID_REQUEST;
_Static_assert(offsetof(NDIS_OID_REQUEST, DATA) == 0x20, "NDIS_OID_REQUEST");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    NDIS_HANDLE SourceHandle;
    ULONG PortNumber;
    NDIS_STATUS StatusCode;
    ULONG Flags;
    NDIS_HANDLE DestinationHandle;
    PVOID RequestId, StatusBuffer;
    ULONG StatusBufferSize;
    GUID Guid;
    PVOID NdisReserved[4];
} NDIS_STATUS_INDICATION;
_Static_assert(offsetof(NDIS_STATUS_INDICATION, StatusBuffer) == 0x30, "status indication");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG MediaConnectState, MediaDuplexState;
    ULONG64 XmitLinkSpeed, RcvLinkSpeed;
    ULONG PauseFunctions, AutoNegotiationFlags;
} NDIS_LINK_STATE;

typedef struct {
    NDIS_OBJECT_HEADER Header;
    UCHAR ProtocolId;
    BOOLEAN fAllocateNetBuffer;
    USHORT ContextSize;
    ULONG PoolTag, DataSize;
} NET_BUFFER_LIST_POOL_PARAMETERS;

typedef VOID(NTAPI *timer_fn)(PVOID, PVOID, PVOID, PVOID);
typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG AllocationTag;
    timer_fn TimerFunction;
    PVOID FunctionContext;
} NDIS_TIMER_CHARACTERISTICS;

typedef struct {
    NDIS_OBJECT_HEADER Header;
    PUNICODE_STRING DeviceName, SymbolicName;
    PDRIVER_DISPATCH *MajorFunctions;
    ULONG ExtensionSize;
    PCUNICODE_STRING DefaultSDDLString;
    LPCGUID DeviceClassGuid;
} NDIS_DEVICE_OBJECT_ATTRIBUTES;

NDIS_STATUS NTAPI NdisMRegisterMiniportDriver(PDRIVER_OBJECT, PUNICODE_STRING, NDIS_HANDLE,
                                              NDIS_MINIPORT_DRIVER_CHARACTERISTICS *, NDIS_HANDLE *);
VOID NTAPI NdisMDeregisterMiniportDriver(NDIS_HANDLE);
NDIS_STATUS NTAPI NdisMSetMiniportAttributes(NDIS_HANDLE, PVOID);
NDIS_STATUS NTAPI NdisMGetDeviceProperty(NDIS_HANDLE, PDEVICE_OBJECT *, PDEVICE_OBJECT *, PDEVICE_OBJECT *,
                                         PVOID, PVOID);
VOID NTAPI NdisMIndicateReceiveNetBufferLists(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG, ULONG, ULONG);
VOID NTAPI NdisMSendNetBufferListsComplete(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG);
VOID NTAPI NdisMIndicateStatusEx(NDIS_HANDLE, NDIS_STATUS_INDICATION *);
NDIS_HANDLE NTAPI NdisAllocateNetBufferListPool(NDIS_HANDLE, NET_BUFFER_LIST_POOL_PARAMETERS *);
VOID NTAPI NdisFreeNetBufferListPool(NDIS_HANDLE);
NET_BUFFER_LIST *NTAPI NdisAllocateNetBufferAndNetBufferList(NDIS_HANDLE, USHORT, USHORT, PMDL, ULONG,
                                                             SIZE_T);
VOID NTAPI NdisFreeNetBufferList(NET_BUFFER_LIST *);
PMDL NTAPI NdisAllocateMdl(NDIS_HANDLE, PVOID, UINT);
VOID NTAPI NdisFreeMdl(PMDL);
PVOID NTAPI NdisGetDataBuffer(NET_BUFFER *, ULONG, PVOID, UINT, UINT);
VOID NTAPI NdisAdvanceNetBufferDataStart(NET_BUFFER *, ULONG, BOOLEAN, PVOID);
NDIS_STATUS NTAPI NdisRetreatNetBufferDataStart(NET_BUFFER *, ULONG, ULONG, PVOID);
PVOID NTAPI NdisAllocateMemoryWithTagPriority(NDIS_HANDLE, UINT, ULONG, ULONG);
VOID NTAPI NdisFreeMemory(PVOID, UINT, UINT);
NDIS_STATUS NTAPI NdisAllocateTimerObject(NDIS_HANDLE, NDIS_TIMER_CHARACTERISTICS *, NDIS_HANDLE *);
BOOLEAN NTAPI NdisSetTimerObject(NDIS_HANDLE, LARGE_INTEGER, LONG, PVOID);
VOID NTAPI NdisFreeTimerObject(NDIS_HANDLE);
NDIS_STATUS NTAPI NdisRegisterDeviceEx(NDIS_HANDLE, NDIS_DEVICE_OBJECT_ATTRIBUTES *, PDEVICE_OBJECT *,
                                       NDIS_HANDLE *);
VOID NTAPI NdisDeregisterDeviceEx(NDIS_HANDLE);

#define PEER_IP 0x0a4d0002u /* 10.77.0.2 */
static const UCHAR peer_mac[6] = {0x02, 0x53, 0x59, 0x4e, 0x00, 0x02};
static const UCHAR own_mac[6] = {0x02, 0x53, 0x59, 0x4e, 0x00, 0x01};

/* what the program reads */
enum {
    C_INITS,
    C_RESTARTS,
    C_PAUSES,
    C_HALTS,
    C_SENT,
    C_ARPS,
    C_ECHOES,
    C_INDICATED,
    C_RETURNED,
    C_FILTER,
    C_OIDS,
    C_TIMERS,
    C_OPENS,
    C_PDO,
    C_RESHAPED,
    C_LINK,
    C_COUNT
};
static volatile LONG counters[C_COUNT];

#define QUEUE 16
#define HEADROOM 64
typedef struct {
    NDIS_HANDLE handle, pool, timer, control;
    BOOLEAN running;
    ULONG queued;
    ULONG length[QUEUE];
    UCHAR frame[QUEUE][1514];
} ADAPTER;

static NDIS_HANDLE g_driver;
static ADAPTER *g_adapter;

static USHORT be16(const UCHAR *p)
{
    return (USHORT)(p[0] << 8 | p[1]);
}

static ULONG be32(const UCHAR *p)
{
    return (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3];
}

static USHORT checksum(const UCHAR *p, ULONG n)
{
    ULONG sum = 0;
    for (ULONG i = 0; i + 1 < n; i += 2)
        sum += (ULONG)(p[i] << 8 | p[i + 1]);
    if (n & 1)
        sum += (ULONG)p[n - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (USHORT)~sum;
}

/* the computer at the other end: the frame it sends back, without its Ethernet header, or 0 */
static ULONG answer(const UCHAR *f, ULONG n, UCHAR *out, USHORT *type)
{
    USHORT t = be16(f + 12);
    if (t == 0x0806 && n >= 42 && be16(f + 20) == 1 && be32(f + 38) == PEER_IP) { /* who has 10.77.0.2? */
        RtlCopyMemory(out, f + 14, 8);
        out[7] = 2; /* reply */
        RtlCopyMemory(out + 8, peer_mac, 6);
        RtlCopyMemory(out + 14, f + 38, 4);
        RtlCopyMemory(out + 18, f + 22, 10); /* the asker's address and IP */
        *type = t;
        InterlockedIncrement(&counters[C_ARPS]);
        return 28;
    }
    const UCHAR *ip = f + 14;
    if (t != 0x0800 || n < 34 || ip[9] != 1 || be32(ip + 16) != PEER_IP)
        return 0;
    ULONG ihl = (ip[0] & 15u) * 4, total = be16(ip + 2);
    if (total > n - 14 || total < ihl + 8 || ip[ihl] != 8)
        return 0;
    RtlCopyMemory(out, ip, total);
    RtlCopyMemory(out + 12, ip + 16, 4);
    RtlCopyMemory(out + 16, ip + 12, 4);
    out[8] = 64;
    out[10] = out[11] = 0;
    USHORT c = checksum(out, ihl);
    out[10] = (UCHAR)(c >> 8), out[11] = (UCHAR)c;
    out[ihl] = 0; /* echo reply */
    out[ihl + 2] = out[ihl + 3] = 0;
    c = checksum(out + ihl, total - ihl);
    out[ihl + 2] = (UCHAR)(c >> 8), out[ihl + 3] = (UCHAR)c;
    *type = t;
    InterlockedIncrement(&counters[C_ECHOES]);
    return total;
}

static VOID NTAPI on_send(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG port, ULONG flags)
{
    ADAPTER *a = ctx;
    (void)port;
    UCHAR storage[1514];
    for (NET_BUFFER_LIST *l = nbls; l; l = l->Next) {
        l->Status = a->running ? NDIS_STATUS_SUCCESS : NDIS_STATUS_PAUSED;
        for (NET_BUFFER *nb = l->FirstNetBuffer; a->running && nb; nb = nb->Next) {
            ULONG n = (ULONG)nb->DataLength;
            UCHAR *f = n <= sizeof(storage) ? NdisGetDataBuffer(nb, n, storage, 1, 0) : NULL;
            if (!f)
                continue;
            InterlockedIncrement(&counters[C_SENT]);
            /* past the Ethernet header and back, as a protocol driver above would do */
            UCHAR first = f[14];
            NdisAdvanceNetBufferDataStart(nb, 14, FALSE, NULL);
            UCHAR *after = NdisGetDataBuffer(nb, 1, NULL, 1, 0);
            BOOLEAN ok = after && *after == first;
            ok = ok && NdisRetreatNetBufferDataStart(nb, 14, 0, NULL) == NDIS_STATUS_SUCCESS;
            UCHAR *again = NdisGetDataBuffer(nb, 14, NULL, 1, 0);
            if (ok && again && RtlCompareMemory(again, f, 14) == 14)
                InterlockedIncrement(&counters[C_RESHAPED]);
            if (a->queued < QUEUE) {
                USHORT type = 0;
                ULONG m = answer(f, n, a->frame[a->queued] + 14, &type);
                if (m) {
                    UCHAR *e = a->frame[a->queued];
                    RtlCopyMemory(e, f + 6, 6);
                    RtlCopyMemory(e + 6, peer_mac, 6);
                    e[12] = (UCHAR)(type >> 8), e[13] = (UCHAR)type;
                    a->length[a->queued++] = m + 14 < 60 ? 60 : m + 14;
                }
            }
        }
    }
    NdisMSendNetBufferListsComplete(a->handle, nbls, flags & 1 /* at dispatch level */);
    if (a->queued) {
        LARGE_INTEGER due = {.QuadPart = -10000}; /* a millisecond */
        NdisSetTimerObject(a->timer, due, 0, NULL);
    }
}

/* the answers go up: each in its own buffer, the Ethernet header put in front with
 * NdisRetreatNetBufferDataStart */
static VOID NTAPI on_timer(PVOID s1, PVOID ctx, PVOID s2, PVOID s3)
{
    ADAPTER *a = ctx;
    (void)s1, (void)s2, (void)s3;
    InterlockedIncrement(&counters[C_TIMERS]);
    NET_BUFFER_LIST *head = NULL, **tail = &head;
    ULONG count = 0;
    for (ULONG i = 0; i < a->queued; i++) {
        ULONG n = a->length[i];
        UCHAR *buf = NdisAllocateMemoryWithTagPriority(a->handle, HEADROOM + n, TAG, 32);
        PMDL mdl = buf ? NdisAllocateMdl(a->handle, buf, HEADROOM + n) : NULL;
        NET_BUFFER_LIST *l =
            mdl ? NdisAllocateNetBufferAndNetBufferList(a->pool, 0, 0, mdl, HEADROOM + 14, n - 14) : NULL;
        if (!l) {
            if (mdl)
                NdisFreeMdl(mdl);
            if (buf)
                NdisFreeMemory(buf, 0, 0);
            continue;
        }
        RtlCopyMemory(buf + HEADROOM + 14, a->frame[i] + 14, n - 14);
        NdisRetreatNetBufferDataStart(l->FirstNetBuffer, 14, 0, NULL);
        UCHAR *e = NdisGetDataBuffer(l->FirstNetBuffer, 14, NULL, 1, 0);
        if (e)
            RtlCopyMemory(e, a->frame[i], 14);
        l->SourceHandle = a->handle;
        l->MiniportReserved[0] = buf;
        *tail = l;
        tail = &l->Next;
        count++;
    }
    a->queued = 0;
    if (head) {
        InterlockedExchangeAdd(&counters[C_INDICATED], (LONG)count);
        NdisMIndicateReceiveNetBufferLists(a->handle, head, 0, count, 0);
    }
}

static VOID NTAPI on_return(NDIS_HANDLE ctx, NET_BUFFER_LIST *nbls, ULONG flags)
{
    (void)ctx, (void)flags;
    while (nbls) {
        NET_BUFFER_LIST *next = nbls->Next;
        NdisFreeMdl(nbls->FirstNetBuffer->MdlChain);
        NdisFreeMemory(nbls->MiniportReserved[0], 0, 0);
        NdisFreeNetBufferList(nbls);
        InterlockedIncrement(&counters[C_RETURNED]);
        nbls = next;
    }
}

static NDIS_STATUS NTAPI on_oid(NDIS_HANDLE ctx, NDIS_OID_REQUEST *r)
{
    (void)ctx;
    InterlockedIncrement(&counters[C_OIDS]);
    if (r->RequestType == 1 &&
        r->DATA.SET_INFORMATION.Oid == 0x0001010e) { /* OID_GEN_CURRENT_PACKET_FILTER */
        if (r->DATA.SET_INFORMATION.InformationBufferLength < 4)
            return NDIS_STATUS_INVALID_LENGTH;
        counters[C_FILTER] = *(LONG *)r->DATA.SET_INFORMATION.InformationBuffer;
        r->DATA.SET_INFORMATION.BytesRead = 4;
        return NDIS_STATUS_SUCCESS;
    }
    if (r->RequestType == 0 && r->DATA.QUERY_INFORMATION.Oid == 0x00010106) { /* OID_GEN_MAXIMUM_FRAME_SIZE */
        if (r->DATA.QUERY_INFORMATION.InformationBufferLength < 4)
            return NDIS_STATUS_INVALID_LENGTH;
        *(ULONG *)r->DATA.QUERY_INFORMATION.InformationBuffer = 1500;
        r->DATA.QUERY_INFORMATION.BytesWritten = 4;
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
    NDIS_STATUS_INDICATION s = {{0x98 /* NDIS_OBJECT_TYPE_STATUS_INDICATION */, 1, sizeof(s)}};
    s.SourceHandle = a->handle;
    s.StatusCode = NDIS_STATUS_LINK_STATE;
    s.StatusBuffer = &link;
    s.StatusBufferSize = sizeof(link);
    NdisMIndicateStatusEx(a->handle, &s);
    counters[C_LINK] = 1;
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

/* the control device: open, close, and the counters */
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

static NTSTATUS NTAPI ctl_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    irp->IoStatus.Information = 0;
    if (s->Parameters.DeviceIoControl.IoControlCode ==
        CTL_CODE(FILE_DEVICE_NETWORK, 0x800, METHOD_BUFFERED, 0)) {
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

static VOID NTAPI on_halt(NDIS_HANDLE ctx, ULONG action)
{
    ADAPTER *a = ctx;
    (void)action;
    InterlockedIncrement(&counters[C_HALTS]);
    if (a->control)
        NdisDeregisterDeviceEx(a->control);
    NdisFreeTimerObject(a->timer);
    NdisFreeNetBufferListPool(a->pool);
    g_adapter = NULL;
    NdisFreeMemory(a, 0, 0);
}

static NDIS_STATUS NTAPI on_initialize(NDIS_HANDLE handle, NDIS_HANDLE driver_ctx, PVOID params)
{
    (void)driver_ctx, (void)params;
    ADAPTER *a = NdisAllocateMemoryWithTagPriority(handle, sizeof(ADAPTER), TAG, 32);
    if (!a)
        return NDIS_STATUS_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));
    a->handle = handle;

    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES reg = {{0x9e, 1, 0x1c}};
    reg.MiniportAdapterContext = a;
    reg.AttributeFlags = 0x8; /* NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK */
    reg.InterfaceType = 0;    /* NdisInterfaceInternal */
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES gen = {{0x9f, 2, sizeof(gen)}};
    gen.MediaType = 0; /* NdisMedium802_3 */
    gen.PhysicalMediumType = 0;
    gen.MtuSize = 1500;
    gen.MaxXmitLinkSpeed = gen.XmitLinkSpeed = gen.MaxRcvLinkSpeed = gen.RcvLinkSpeed = 1000000000ull;
    gen.MediaConnectState = 0; /* unknown until Restart says connected */
    gen.MediaDuplexState = 2;
    gen.LookaheadSize = 1500;
    gen.SupportedPacketFilters = 0xb;
    gen.MaxMulticastListSize = 32;
    gen.MacAddressLength = 6;
    RtlCopyMemory(gen.PermanentMacAddress, own_mac, 6);
    RtlCopyMemory(gen.CurrentMacAddress, own_mac, 6);
    gen.AccessType = 1;     /* NET_IF_ACCESS_BROADCAST */
    gen.DirectionType = 0;  /* NET_IF_DIRECTION_SENDRECEIVE */
    gen.ConnectionType = 1; /* NET_IF_CONNECTION_DEDICATED */
    gen.IfType = 6;         /* IF_TYPE_ETHERNET_CSMACD */
    if (NdisMSetMiniportAttributes(handle, &reg) != NDIS_STATUS_SUCCESS ||
        NdisMSetMiniportAttributes(handle, &gen) != NDIS_STATUS_SUCCESS) {
        NdisFreeMemory(a, 0, 0);
        return NDIS_STATUS_RESOURCES;
    }

    NET_BUFFER_LIST_POOL_PARAMETERS pp = {{0x80, 1, sizeof(pp)}, 0, TRUE, 0, TAG, 0};
    a->pool = NdisAllocateNetBufferListPool(handle, &pp);
    NDIS_TIMER_CHARACTERISTICS tc = {{0x97, 1, sizeof(tc)}, TAG, on_timer, a};
    if (!a->pool || NdisAllocateTimerObject(handle, &tc, &a->timer) != NDIS_STATUS_SUCCESS) {
        if (a->pool)
            NdisFreeNetBufferListPool(a->pool);
        NdisFreeMemory(a, 0, 0);
        return NDIS_STATUS_RESOURCES;
    }
    PDEVICE_OBJECT pdo = NULL, fdo = NULL, next = NULL;
    NdisMGetDeviceProperty(handle, &pdo, &fdo, &next, NULL, NULL);
    counters[C_PDO] = pdo && fdo && next == pdo;

    static UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\SynthVnet");
    static UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthVnet");
    static PDRIVER_DISPATCH majors[IRP_MJ_MAXIMUM_FUNCTION + 1];
    majors[IRP_MJ_CREATE] = majors[IRP_MJ_CLOSE] = majors[IRP_MJ_CLEANUP] = ctl_open_close;
    majors[IRP_MJ_DEVICE_CONTROL] = ctl_ioctl;
    NDIS_DEVICE_OBJECT_ATTRIBUTES da = {
        {0x87 /* NDIS_OBJECT_TYPE_DEVICE_OBJECT_ATTRIBUTES */, 1, sizeof(da)}};
    da.DeviceName = &name;
    da.SymbolicName = &link;
    da.MajorFunctions = majors;
    PDEVICE_OBJECT ctl = NULL;
    NdisRegisterDeviceEx(g_driver, &da, &ctl, &a->control);
    g_adapter = a;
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
    c.Header.Type = 0x8a; /* NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS */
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
