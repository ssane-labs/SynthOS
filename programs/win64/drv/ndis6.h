/* The NDIS 6 types and calls the test network drivers use: the mingw headers are NDIS 5, so they are written
   out here, x64 layouts, with the offsets ndis.sys (kernel/ntk/ndis.inc) reads checked. */
#ifndef SYNTH_NDIS6_H
#define SYNTH_NDIS6_H
#include <ntddk.h>
#include <stddef.h>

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

/* for network cards (synthvio.c): their registers, interrupt and DMA */
typedef BOOLEAN(NTAPI *isr_fn)(NDIS_HANDLE, PBOOLEAN, PULONG);
typedef VOID(NTAPI *int_dpc_fn)(NDIS_HANDLE, PVOID, PVOID, PVOID);
typedef struct {
    NDIS_OBJECT_HEADER Header;
    isr_fn InterruptHandler;
    int_dpc_fn InterruptDpcHandler;
    PVOID DisableInterruptHandler, EnableInterruptHandler;
    BOOLEAN MsiSupported, MsiSyncWithAllMessages;
    PVOID MessageInterruptHandler, MessageInterruptDpcHandler, DisableMessageInterruptHandler,
        EnableMessageInterruptHandler;
    ULONG InterruptType;
    PVOID MessageInfoTable;
} NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS;
_Static_assert(offsetof(NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS, InterruptType) == 0x50 &&
                   sizeof(NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS) == 0x60,
               "interrupt characteristics");

typedef VOID(NTAPI *process_sg_fn)(PDEVICE_OBJECT, PVOID, PSCATTER_GATHER_LIST, PVOID);
typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags, MaximumPhysicalMapping;
    process_sg_fn ProcessSGListHandler;
    PVOID SharedMemAllocateCompleteHandler;
    ULONG ScatterGatherListSize;
} NDIS_SG_DMA_DESCRIPTION;
_Static_assert(offsetof(NDIS_SG_DMA_DESCRIPTION, ScatterGatherListSize) == 0x20, "SG DMA description");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags;
    PCM_PARTIAL_RESOURCE_LIST AllocatedResources;
} NDIS_MINIPORT_INIT_PARAMETERS;

typedef struct {
    KSPIN_LOCK SpinLock;
    KIRQL OldIrql;
} NDIS_SPIN_LOCK;

NDIS_STATUS NTAPI NdisMRegisterInterruptEx(NDIS_HANDLE, NDIS_HANDLE, NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS *,
                                           NDIS_HANDLE *);
VOID NTAPI NdisMDeregisterInterruptEx(NDIS_HANDLE);
BOOLEAN NTAPI NdisMSynchronizeWithInterruptEx(NDIS_HANDLE, ULONG, PVOID, PVOID);
NDIS_STATUS NTAPI NdisMRegisterIoPortRange(PVOID *, NDIS_HANDLE, UINT, UINT);
VOID NTAPI NdisMDeregisterIoPortRange(NDIS_HANDLE, UINT, UINT, PVOID);
ULONG NTAPI NdisMGetBusData(NDIS_HANDLE, ULONG, ULONG, PVOID, ULONG);
VOID NTAPI NdisMAllocateSharedMemory(NDIS_HANDLE, ULONG, BOOLEAN, PVOID *, PHYSICAL_ADDRESS *);
VOID NTAPI NdisMFreeSharedMemory(NDIS_HANDLE, ULONG, BOOLEAN, PVOID, PHYSICAL_ADDRESS);
NDIS_STATUS NTAPI NdisMRegisterScatterGatherDma(NDIS_HANDLE, NDIS_SG_DMA_DESCRIPTION *, NDIS_HANDLE *);
VOID NTAPI NdisMDeregisterScatterGatherDma(NDIS_HANDLE);
NDIS_STATUS NTAPI NdisMAllocateNetBufferSGList(NDIS_HANDLE, NET_BUFFER *, PVOID, ULONG, PVOID, ULONG);
VOID NTAPI NdisMFreeNetBufferSGList(NDIS_HANDLE, PSCATTER_GATHER_LIST, NET_BUFFER *);
VOID NTAPI NdisAllocateSpinLock(NDIS_SPIN_LOCK *);
VOID NTAPI NdisFreeSpinLock(NDIS_SPIN_LOCK *);
VOID NTAPI NdisAcquireSpinLock(NDIS_SPIN_LOCK *);
VOID NTAPI NdisReleaseSpinLock(NDIS_SPIN_LOCK *);

/* lightweight filters */
typedef struct {
    NDIS_OBJECT_HEADER Header;
    UCHAR MajorNdisVersion, MinorNdisVersion, MajorDriverVersion, MinorDriverVersion;
    ULONG Flags;
    UNICODE_STRING FriendlyName, UniqueName, ServiceName;
    PVOID SetOptionsHandler, SetFilterModuleOptionsHandler, AttachHandler, DetachHandler, RestartHandler,
        PauseHandler, SendNetBufferListsHandler, SendNetBufferListsCompleteHandler,
        CancelSendNetBufferListsHandler, ReceiveNetBufferListsHandler, ReturnNetBufferListsHandler,
        OidRequestHandler, OidRequestCompleteHandler, CancelOidRequestHandler, DevicePnPEventNotifyHandler,
        NetPnPEventHandler, StatusHandler, DirectOidRequestHandler, DirectOidRequestCompleteHandler,
        CancelDirectOidRequestHandler;
} NDIS_FILTER_DRIVER_CHARACTERISTICS;
_Static_assert(offsetof(NDIS_FILTER_DRIVER_CHARACTERISTICS, AttachHandler) == 0x50 &&
                   offsetof(NDIS_FILTER_DRIVER_CHARACTERISTICS, ReceiveNetBufferListsHandler) == 0x88 &&
                   offsetof(NDIS_FILTER_DRIVER_CHARACTERISTICS, StatusHandler) == 0xc0 &&
                   sizeof(NDIS_FILTER_DRIVER_CHARACTERISTICS) == 0xe0,
               "filter characteristics");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG IfIndex;
    ULONG64 NetLuid;
    PUNICODE_STRING FilterModuleGuidName;
    ULONG BaseMiniportIfIndex;
    PUNICODE_STRING BaseMiniportInstanceName, BaseMiniportName;
    ULONG MediaConnectState, MediaDuplexState;
    ULONG64 XmitLinkSpeed, RcvLinkSpeed;
    ULONG MiniportMediaType, MiniportPhysicalMediaType;
    PVOID MiniportMediaSpecificAttributes, DefaultOffloadConfiguration;
    USHORT MacAddressLength;
    UCHAR CurrentMacAddress[32];
    ULONG64 BaseMiniportNetLuid;
    ULONG LowerIfIndex;
    ULONG64 LowerIfNetLuid;
    ULONG Flags;
} NDIS_FILTER_ATTACH_PARAMETERS;
_Static_assert(offsetof(NDIS_FILTER_ATTACH_PARAMETERS, BaseMiniportName) == 0x28 &&
                   offsetof(NDIS_FILTER_ATTACH_PARAMETERS, MiniportMediaType) == 0x48 &&
                   offsetof(NDIS_FILTER_ATTACH_PARAMETERS, CurrentMacAddress) == 0x62 &&
                   offsetof(NDIS_FILTER_ATTACH_PARAMETERS, BaseMiniportNetLuid) == 0x88 &&
                   offsetof(NDIS_FILTER_ATTACH_PARAMETERS, Flags) == 0xa0,
               "attach parameters");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG Flags;
} NDIS_FILTER_ATTRIBUTES;

NDIS_STATUS NTAPI NdisFRegisterFilterDriver(PDRIVER_OBJECT, NDIS_HANDLE, NDIS_FILTER_DRIVER_CHARACTERISTICS *,
                                            NDIS_HANDLE *);
VOID NTAPI NdisFDeregisterFilterDriver(NDIS_HANDLE);
NDIS_STATUS NTAPI NdisFSetAttributes(NDIS_HANDLE, NDIS_HANDLE, NDIS_FILTER_ATTRIBUTES *);
VOID NTAPI NdisFSendNetBufferLists(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG, ULONG);
VOID NTAPI NdisFSendNetBufferListsComplete(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG);
VOID NTAPI NdisFIndicateReceiveNetBufferLists(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG, ULONG, ULONG);
VOID NTAPI NdisFReturnNetBufferLists(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG);
NDIS_STATUS NTAPI NdisFOidRequest(NDIS_HANDLE, NDIS_OID_REQUEST *);
VOID NTAPI NdisFOidRequestComplete(NDIS_HANDLE, NDIS_OID_REQUEST *, NDIS_STATUS);
VOID NTAPI NdisFIndicateStatus(NDIS_HANDLE, NDIS_STATUS_INDICATION *);
NDIS_STATUS NTAPI NdisAllocateCloneOidRequest(NDIS_HANDLE, NDIS_OID_REQUEST *, ULONG, NDIS_OID_REQUEST **);
VOID NTAPI NdisFreeCloneOidRequest(NDIS_HANDLE, NDIS_OID_REQUEST *);

/* protocol drivers */
typedef struct {
    NDIS_OBJECT_HEADER Header;
    UCHAR MajorNdisVersion, MinorNdisVersion, MajorDriverVersion, MinorDriverVersion;
    ULONG Flags;
    UNICODE_STRING Name;
    PVOID SetOptionsHandler, BindAdapterHandlerEx, UnbindAdapterHandlerEx, OpenAdapterCompleteHandlerEx,
        CloseAdapterCompleteHandlerEx, NetPnPEventHandler, UninstallHandler, OidRequestCompleteHandler,
        StatusHandlerEx, ReceiveNetBufferListsHandler, SendNetBufferListsCompleteHandler,
        DirectOidRequestCompleteHandler;
} NDIS_PROTOCOL_DRIVER_CHARACTERISTICS;
_Static_assert(offsetof(NDIS_PROTOCOL_DRIVER_CHARACTERISTICS, BindAdapterHandlerEx) == 0x28 &&
                   offsetof(NDIS_PROTOCOL_DRIVER_CHARACTERISTICS, ReceiveNetBufferListsHandler) == 0x68 &&
                   sizeof(NDIS_PROTOCOL_DRIVER_CHARACTERISTICS) == 0x80,
               "protocol characteristics");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    PUNICODE_STRING ProtocolSection, AdapterName;
    PDEVICE_OBJECT PhysicalDeviceObject;
    ULONG MediaType, MtuSize;
    ULONG64 MaxXmitLinkSpeed, XmitLinkSpeed, MaxRcvLinkSpeed, RcvLinkSpeed;
    ULONG MediaConnectState, MediaDuplexState, LookaheadSize;
    PVOID PowerManagementCapabilities;
    ULONG SupportedPacketFilters, MaxMulticastListSize;
    USHORT MacAddressLength;
    UCHAR CurrentMacAddress[32], PermanentMacAddress[32];
    ULONG PhysicalMediumType;
    PVOID RcvScaleCapabilities;
    ULONG64 BoundIfNetluid;
    ULONG BoundIfIndex;
    ULONG64 LowestIfNetluid;
    ULONG LowestIfIndex;
} NDIS_BIND_PARAMETERS;
_Static_assert(offsetof(NDIS_BIND_PARAMETERS, MediaConnectState) == 0x48 &&
                   offsetof(NDIS_BIND_PARAMETERS, MacAddressLength) == 0x68 &&
                   offsetof(NDIS_BIND_PARAMETERS, CurrentMacAddress) == 0x6a &&
                   offsetof(NDIS_BIND_PARAMETERS, PhysicalMediumType) == 0xac &&
                   offsetof(NDIS_BIND_PARAMETERS, BoundIfIndex) == 0xc0 &&
                   offsetof(NDIS_BIND_PARAMETERS, LowestIfIndex) == 0xd0,
               "bind parameters");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    PUNICODE_STRING AdapterName;
    PULONG MediumArray;
    UINT MediumArraySize;
    UINT *SelectedMediumIndex;
    PUSHORT FrameTypeArray;
    UINT FrameTypeArraySize;
} NDIS_OPEN_PARAMETERS;
_Static_assert(offsetof(NDIS_OPEN_PARAMETERS, MediumArraySize) == 0x18 &&
                   offsetof(NDIS_OPEN_PARAMETERS, SelectedMediumIndex) == 0x20,
               "open parameters");

typedef struct {
    NDIS_OBJECT_HEADER Header;
    ULONG PortNumber;
    struct {
        ULONG NetEvent;
        PVOID Buffer;
        ULONG BufferLength;
        ULONG_PTR NdisReserved[4];
    } NetPnPEvent;
} NET_PNP_EVENT_NOTIFICATION;
_Static_assert(offsetof(NET_PNP_EVENT_NOTIFICATION, NetPnPEvent) == 0x08, "pnp event");

NDIS_STATUS NTAPI NdisRegisterProtocolDriver(NDIS_HANDLE, NDIS_PROTOCOL_DRIVER_CHARACTERISTICS *,
                                             NDIS_HANDLE *);
VOID NTAPI NdisDeregisterProtocolDriver(NDIS_HANDLE);
NDIS_STATUS NTAPI NdisOpenAdapterEx(NDIS_HANDLE, NDIS_HANDLE, NDIS_OPEN_PARAMETERS *, NDIS_HANDLE, NDIS_HANDLE *);
VOID NTAPI NdisCompleteBindAdapterEx(NDIS_HANDLE, NDIS_STATUS, NDIS_STATUS);
NDIS_STATUS NTAPI NdisCloseAdapterEx(NDIS_HANDLE);
VOID NTAPI NdisCompleteUnbindAdapterEx(NDIS_HANDLE);
NDIS_STATUS NTAPI NdisUnbindAdapter(NDIS_HANDLE);
VOID NTAPI NdisSendNetBufferLists(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG, ULONG);
VOID NTAPI NdisReturnNetBufferLists(NDIS_HANDLE, NET_BUFFER_LIST *, ULONG);
NDIS_STATUS NTAPI NdisOidRequest(NDIS_HANDLE, NDIS_OID_REQUEST *);

#endif
