/* The part of the Kernel-Mode Driver Framework 1.15 API that synthkmdf.c uses, for building it with mingw-w64,
   which has no KMDF headers. Names, structure layouts, values and table indices are those of Microsoft's KMDF
   headers (Windows-Driver-Frameworks on GitHub, MIT licensed); the same source also builds against those headers
   (make it with -DREAL_WDF and their directory on the include path). Calls go through the function table that
   WDFLDR.SYS!WdfVersionBind hands back, by each function's index, as in the real headers. */
#pragma once
#include <ntddk.h>

typedef struct WDFOBJECT__ *WDFOBJECT;
typedef WDFOBJECT WDFDRIVER, WDFDEVICE, WDFQUEUE, WDFREQUEST, WDFFILEOBJECT, WDFINTERRUPT, WDFTIMER, WDFWORKITEM,
    WDFKEY, WDFMEMORY, WDFCMRESLIST, WDFIOTARGET;
typedef struct WDFDEVICE_INIT *PWDFDEVICE_INIT;
typedef VOID (*WDFFUNC)(VOID);

typedef struct _WDF_DRIVER_GLOBALS {
    WDFDRIVER Driver;
    ULONG DriverFlags;
    ULONG DriverTag;
    CHAR DriverName[32];
    BOOLEAN DisplaceDriverUnload;
} WDF_DRIVER_GLOBALS, *PWDF_DRIVER_GLOBALS;

extern PWDF_DRIVER_GLOBALS WdfDriverGlobals;
extern const WDFFUNC *WdfFunctions_01015;
#define WdfFunctions WdfFunctions_01015
#define WdfGetDriver() (WdfDriverGlobals->Driver)
#define WDF_NO_OBJECT_ATTRIBUTES NULL
#define WDF_NO_HANDLE NULL
#define WDF_NO_EVENT_CALLBACK NULL
#define WDF_REL_TIMEOUT_IN_MS(ms) (-((LONGLONG)(ms)) * 10000)

typedef enum { WdfFalse = 0, WdfTrue = 1, WdfUseDefault = 2 } WDF_TRI_STATE;
typedef enum { WdfDeviceIoNeither = 1, WdfDeviceIoBuffered = 2, WdfDeviceIoDirect = 3 } WDF_DEVICE_IO_TYPE;
typedef enum { WdfIoQueueDispatchSequential = 1, WdfIoQueueDispatchParallel = 2, WdfIoQueueDispatchManual = 3 }
    WDF_IO_QUEUE_DISPATCH_TYPE;
typedef enum { WdfPowerDeviceD0 = 1, WdfPowerDeviceD3Final = 5 } WDF_POWER_DEVICE_STATE;
#define WdfFileObjectWdfCannotUseFsContexts 4

typedef VOID EVT_WDF_OBJECT_CONTEXT_CLEANUP(WDFOBJECT);
typedef EVT_WDF_OBJECT_CONTEXT_CLEANUP *PFN_WDF_OBJECT_CONTEXT_CLEANUP;
typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef VOID EVT_WDF_DRIVER_UNLOAD(WDFDRIVER);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef VOID EVT_WDF_DEVICE_FILE_CREATE(WDFDEVICE, WDFREQUEST, WDFFILEOBJECT);
typedef VOID EVT_WDF_FILE_CLOSE(WDFFILEOBJECT);
typedef VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(WDFQUEUE, WDFREQUEST, size_t, size_t, ULONG);
typedef BOOLEAN EVT_WDF_INTERRUPT_ISR(WDFINTERRUPT, ULONG);
typedef VOID EVT_WDF_INTERRUPT_DPC(WDFINTERRUPT, WDFOBJECT);
typedef VOID EVT_WDF_TIMER(WDFTIMER);
typedef VOID EVT_WDF_WORKITEM(WDFWORKITEM);

typedef struct _WDF_OBJECT_CONTEXT_TYPE_INFO {
    ULONG Size;
    PCHAR ContextName;
    size_t ContextSize;
    const struct _WDF_OBJECT_CONTEXT_TYPE_INFO *UniqueType;
    PVOID EvtDriverGetUniqueContextType;
} WDF_OBJECT_CONTEXT_TYPE_INFO;

typedef struct _WDF_OBJECT_ATTRIBUTES {
    ULONG Size;
    PFN_WDF_OBJECT_CONTEXT_CLEANUP EvtCleanupCallback;
    PVOID EvtDestroyCallback;
    ULONG ExecutionLevel;
    ULONG SynchronizationScope;
    WDFOBJECT ParentObject;
    size_t ContextSizeOverride;
    const WDF_OBJECT_CONTEXT_TYPE_INFO *ContextTypeInfo;
} WDF_OBJECT_ATTRIBUTES, *PWDF_OBJECT_ATTRIBUTES;

static inline VOID WDF_OBJECT_ATTRIBUTES_INIT(PWDF_OBJECT_ATTRIBUTES a)
{
    RtlZeroMemory(a, sizeof(*a));
    a->Size = sizeof(*a);
    a->ExecutionLevel = 1;       /* WdfExecutionLevelInheritFromParent */
    a->SynchronizationScope = 1; /* WdfSynchronizationScopeInheritFromParent */
}

#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(type, getter)                                                       \
    static const WDF_OBJECT_CONTEXT_TYPE_INFO _WDF_##type##_TYPE_INFO = {                                     \
        sizeof(WDF_OBJECT_CONTEXT_TYPE_INFO), #type, sizeof(type), &_WDF_##type##_TYPE_INFO, NULL};           \
    static inline type *getter(WDFOBJECT h)                                                                    \
    {                                                                                                          \
        return (type *)((PVOID(*)(PWDF_DRIVER_GLOBALS, WDFOBJECT, const WDF_OBJECT_CONTEXT_TYPE_INFO *))     \
                            WdfFunctions[202])(WdfDriverGlobals, h, _WDF_##type##_TYPE_INFO.UniqueType);       \
    }
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a, type)                                                       \
    WDF_OBJECT_ATTRIBUTES_INIT(a);                                                                             \
    (a)->ContextTypeInfo = _WDF_##type##_TYPE_INFO.UniqueType

typedef struct _WDF_DRIVER_CONFIG {
    ULONG Size;
    EVT_WDF_DRIVER_DEVICE_ADD *EvtDriverDeviceAdd;
    EVT_WDF_DRIVER_UNLOAD *EvtDriverUnload;
    ULONG DriverInitFlags;
    ULONG DriverPoolTag;
} WDF_DRIVER_CONFIG, *PWDF_DRIVER_CONFIG;

static inline VOID WDF_DRIVER_CONFIG_INIT(PWDF_DRIVER_CONFIG c, EVT_WDF_DRIVER_DEVICE_ADD *add)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Size = sizeof(*c);
    c->EvtDriverDeviceAdd = add;
}

typedef struct _WDF_PNPPOWER_EVENT_CALLBACKS {
    ULONG Size;
    EVT_WDF_DEVICE_D0_ENTRY *EvtDeviceD0Entry;
    PVOID EvtDeviceD0EntryPostInterruptsEnabled;
    EVT_WDF_DEVICE_D0_EXIT *EvtDeviceD0Exit;
    PVOID EvtDeviceD0ExitPreInterruptsDisabled;
    EVT_WDF_DEVICE_PREPARE_HARDWARE *EvtDevicePrepareHardware;
    EVT_WDF_DEVICE_RELEASE_HARDWARE *EvtDeviceReleaseHardware;
    PVOID EvtDeviceSelfManagedIoCleanup, EvtDeviceSelfManagedIoFlush, EvtDeviceSelfManagedIoInit;
    PVOID EvtDeviceSelfManagedIoSuspend, EvtDeviceSelfManagedIoRestart, EvtDeviceSurpriseRemoval;
    PVOID EvtDeviceQueryRemove, EvtDeviceQueryStop, EvtDeviceUsageNotification, EvtDeviceRelationsQuery;
    PVOID EvtDeviceUsageNotificationEx;
} WDF_PNPPOWER_EVENT_CALLBACKS, *PWDF_PNPPOWER_EVENT_CALLBACKS;

static inline VOID WDF_PNPPOWER_EVENT_CALLBACKS_INIT(PWDF_PNPPOWER_EVENT_CALLBACKS c)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Size = sizeof(*c);
}

typedef struct _WDF_FILEOBJECT_CONFIG {
    ULONG Size;
    EVT_WDF_DEVICE_FILE_CREATE *EvtDeviceFileCreate;
    EVT_WDF_FILE_CLOSE *EvtFileClose;
    PVOID EvtFileCleanup;
    WDF_TRI_STATE AutoForwardCleanupClose;
    ULONG FileObjectClass;
} WDF_FILEOBJECT_CONFIG, *PWDF_FILEOBJECT_CONFIG;

static inline VOID WDF_FILEOBJECT_CONFIG_INIT(PWDF_FILEOBJECT_CONFIG c, EVT_WDF_DEVICE_FILE_CREATE *create,
                                              EVT_WDF_FILE_CLOSE *close, PVOID cleanup)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Size = sizeof(*c);
    c->EvtDeviceFileCreate = create;
    c->EvtFileClose = close;
    c->EvtFileCleanup = cleanup;
    c->FileObjectClass = WdfFileObjectWdfCannotUseFsContexts;
    c->AutoForwardCleanupClose = WdfUseDefault;
}

typedef struct _WDF_IO_QUEUE_CONFIG {
    ULONG Size;
    WDF_IO_QUEUE_DISPATCH_TYPE DispatchType;
    WDF_TRI_STATE PowerManaged;
    BOOLEAN AllowZeroLengthRequests;
    BOOLEAN DefaultQueue;
    PVOID EvtIoDefault, EvtIoRead, EvtIoWrite;
    EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL *EvtIoDeviceControl;
    PVOID EvtIoInternalDeviceControl, EvtIoStop, EvtIoResume, EvtIoCanceledOnQueue;
    union {
        struct {
            ULONG NumberOfPresentedRequests;
        } Parallel;
    } Settings;
    WDFDRIVER Driver;
} WDF_IO_QUEUE_CONFIG, *PWDF_IO_QUEUE_CONFIG;

static inline VOID WDF_IO_QUEUE_CONFIG_INIT(PWDF_IO_QUEUE_CONFIG c, WDF_IO_QUEUE_DISPATCH_TYPE type)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Size = sizeof(*c);
    c->PowerManaged = WdfUseDefault;
    c->DispatchType = type;
    if (type == WdfIoQueueDispatchParallel)
        c->Settings.Parallel.NumberOfPresentedRequests = (ULONG)-1;
}

static inline VOID WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(PWDF_IO_QUEUE_CONFIG c, WDF_IO_QUEUE_DISPATCH_TYPE type)
{
    WDF_IO_QUEUE_CONFIG_INIT(c, type);
    c->DefaultQueue = TRUE;
}

typedef struct _WDF_INTERRUPT_CONFIG {
    ULONG Size;
    WDFOBJECT SpinLock;
    WDF_TRI_STATE ShareVector;
    BOOLEAN FloatingSave;
    BOOLEAN AutomaticSerialization;
    EVT_WDF_INTERRUPT_ISR *EvtInterruptIsr;
    EVT_WDF_INTERRUPT_DPC *EvtInterruptDpc;
    PVOID EvtInterruptEnable, EvtInterruptDisable, EvtInterruptWorkItem;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR InterruptRaw, InterruptTranslated;
    WDFOBJECT WaitLock;
    BOOLEAN PassiveHandling;
    WDF_TRI_STATE ReportInactiveOnPowerDown;
    BOOLEAN CanWakeDevice;
} WDF_INTERRUPT_CONFIG, *PWDF_INTERRUPT_CONFIG;

static inline VOID WDF_INTERRUPT_CONFIG_INIT(PWDF_INTERRUPT_CONFIG c, EVT_WDF_INTERRUPT_ISR *isr,
                                             EVT_WDF_INTERRUPT_DPC *dpc)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Size = sizeof(*c);
    c->ShareVector = WdfUseDefault;
    c->EvtInterruptIsr = isr;
    c->EvtInterruptDpc = dpc;
    c->ReportInactiveOnPowerDown = WdfUseDefault;
}

typedef struct _WDF_TIMER_CONFIG {
    ULONG Size;
    EVT_WDF_TIMER *EvtTimerFunc;
    ULONG Period;
    BOOLEAN AutomaticSerialization;
    ULONG TolerableDelay;
    BOOLEAN UseHighResolutionTimer;
} WDF_TIMER_CONFIG, *PWDF_TIMER_CONFIG;

static inline VOID WDF_TIMER_CONFIG_INIT(PWDF_TIMER_CONFIG c, EVT_WDF_TIMER *fn)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Size = sizeof(*c);
    c->EvtTimerFunc = fn;
    c->AutomaticSerialization = TRUE;
}

typedef struct _WDF_WORKITEM_CONFIG {
    ULONG Size;
    EVT_WDF_WORKITEM *EvtWorkItemFunc;
    BOOLEAN AutomaticSerialization;
} WDF_WORKITEM_CONFIG, *PWDF_WORKITEM_CONFIG;

static inline VOID WDF_WORKITEM_CONFIG_INIT(PWDF_WORKITEM_CONFIG c, EVT_WDF_WORKITEM *fn)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Size = sizeof(*c);
    c->EvtWorkItemFunc = fn;
    c->AutomaticSerialization = TRUE;
}

typedef struct _WDF_DRIVER_VERSION_AVAILABLE_PARAMS {
    ULONG Size;
    ULONG MajorVersion;
    ULONG MinorVersion;
} WDF_DRIVER_VERSION_AVAILABLE_PARAMS, *PWDF_DRIVER_VERSION_AVAILABLE_PARAMS;

static inline VOID WDF_DRIVER_VERSION_AVAILABLE_PARAMS_INIT(PWDF_DRIVER_VERSION_AVAILABLE_PARAMS p, ULONG major,
                                                            ULONG minor)
{
    RtlZeroMemory(p, sizeof(*p));
    p->Size = sizeof(*p);
    p->MajorVersion = major;
    p->MinorVersion = minor;
}

#define WDF_FN(index, ret, ...) ((ret(*)(PWDF_DRIVER_GLOBALS, __VA_ARGS__))WdfFunctions[index])
#define WDF_FN0(index, ret) ((ret(*)(PWDF_DRIVER_GLOBALS))WdfFunctions[index])

#define WdfObjectGetTypedContext(h, type)                                                                      \
    WDF_FN(202, PVOID, WDFOBJECT, const WDF_OBJECT_CONTEXT_TYPE_INFO *)(WdfDriverGlobals, (WDFOBJECT)(h),   \
                                                                        _WDF_##type##_TYPE_INFO.UniqueType)
#define WdfControlDeviceInitAllocate(d, sddl)                                                                  \
    WDF_FN(25, PWDFDEVICE_INIT, WDFDRIVER, PCUNICODE_STRING)(WdfDriverGlobals, d, sddl)
#define WdfControlFinishInitializing(d) WDF_FN(27, VOID, WDFDEVICE)(WdfDriverGlobals, d)
#define WdfDeviceWdmGetDeviceObject(d) WDF_FN(31, PDEVICE_OBJECT, WDFDEVICE)(WdfDriverGlobals, d)
#define WdfDeviceGetIoTarget(d) WDF_FN(42, WDFIOTARGET, WDFDEVICE)(WdfDriverGlobals, d)
#define WdfDeviceInitSetPnpPowerEventCallbacks(i, c)                                                           \
    WDF_FN(55, VOID, PWDFDEVICE_INIT, PWDF_PNPPOWER_EVENT_CALLBACKS)(WdfDriverGlobals, i, c)
#define WdfDeviceInitSetIoType(i, t) WDF_FN(61, VOID, PWDFDEVICE_INIT, WDF_DEVICE_IO_TYPE)(WdfDriverGlobals, i, t)
#define WdfDeviceInitAssignName(i, n)                                                                          \
    WDF_FN(67, NTSTATUS, PWDFDEVICE_INIT, PCUNICODE_STRING)(WdfDriverGlobals, i, n)
#define WdfDeviceInitSetFileObjectConfig(i, c, a)                                                              \
    WDF_FN(71, VOID, PWDFDEVICE_INIT, PWDF_FILEOBJECT_CONFIG, PWDF_OBJECT_ATTRIBUTES)(WdfDriverGlobals, i, c, a)
#define WdfDeviceInitSetRequestAttributes(i, a)                                                                \
    WDF_FN(72, VOID, PWDFDEVICE_INIT, PWDF_OBJECT_ATTRIBUTES)(WdfDriverGlobals, i, a)
#define WdfDeviceCreate(i, a, d)                                                                               \
    WDF_FN(75, NTSTATUS, PWDFDEVICE_INIT *, PWDF_OBJECT_ATTRIBUTES, WDFDEVICE *)(WdfDriverGlobals, i, a, d)
#define WdfDeviceCreateDeviceInterface(d, g, r)                                                                \
    WDF_FN(77, NTSTATUS, WDFDEVICE, const GUID *, PCUNICODE_STRING)(WdfDriverGlobals, d, g, r)
#define WdfDeviceCreateSymbolicLink(d, n)                                                                      \
    WDF_FN(80, NTSTATUS, WDFDEVICE, PCUNICODE_STRING)(WdfDriverGlobals, d, n)
#define WdfDriverCreate(o, p, a, c, d)                                                                         \
    WDF_FN(116, NTSTATUS, PDRIVER_OBJECT, PCUNICODE_STRING, PWDF_OBJECT_ATTRIBUTES, PWDF_DRIVER_CONFIG,      \
           WDFDRIVER *)(WdfDriverGlobals, o, p, a, c, d)
#define WdfDriverWdmGetDriverObject(d) WDF_FN(118, PDRIVER_OBJECT, WDFDRIVER)(WdfDriverGlobals, d)
#define WdfDriverOpenParametersRegistryKey(d, m, a, k)                                                         \
    WDF_FN(119, NTSTATUS, WDFDRIVER, ACCESS_MASK, PWDF_OBJECT_ATTRIBUTES, WDFKEY *)(WdfDriverGlobals, d, m, a, k)
#define WdfDriverIsVersionAvailable(d, p)                                                                      \
    WDF_FN(123, BOOLEAN, WDFDRIVER, PWDF_DRIVER_VERSION_AVAILABLE_PARAMS)(WdfDriverGlobals, d, p)
#define WdfInterruptCreate(d, c, a, i)                                                                         \
    WDF_FN(141, NTSTATUS, WDFDEVICE, PWDF_INTERRUPT_CONFIG, PWDF_OBJECT_ATTRIBUTES, WDFINTERRUPT *)(           \
        WdfDriverGlobals, d, c, a, i)
#define WdfInterruptQueueDpcForIsr(i) WDF_FN(142, BOOLEAN, WDFINTERRUPT)(WdfDriverGlobals, i)
#define WdfInterruptGetDevice(i) WDF_FN(151, WDFDEVICE, WDFINTERRUPT)(WdfDriverGlobals, i)
#define WdfIoQueueCreate(d, c, a, q)                                                                           \
    WDF_FN(152, NTSTATUS, WDFDEVICE, PWDF_IO_QUEUE_CONFIG, PWDF_OBJECT_ATTRIBUTES, WDFQUEUE *)(WdfDriverGlobals, \
                                                                                               d, c, a, q)
#define WdfIoQueueGetDevice(q) WDF_FN(157, WDFDEVICE, WDFQUEUE)(WdfDriverGlobals, q)
#define WdfIoQueueRetrieveNextRequest(q, r)                                                                    \
    WDF_FN(158, NTSTATUS, WDFQUEUE, WDFREQUEST *)(WdfDriverGlobals, q, r)
#define WdfMemoryCreate(a, p, t, s, m, b)                                                                      \
    WDF_FN(192, NTSTATUS, PWDF_OBJECT_ATTRIBUTES, POOL_TYPE, ULONG, size_t, WDFMEMORY *, PVOID *)(            \
        WdfDriverGlobals, a, p, t, s, m, b)
#define WdfMemoryCopyToBuffer(m, o, b, n)                                                                      \
    WDF_FN(196, NTSTATUS, WDFMEMORY, size_t, PVOID, size_t)(WdfDriverGlobals, m, o, b, n)
#define WdfMemoryCopyFromBuffer(m, o, b, n)                                                                    \
    WDF_FN(197, NTSTATUS, WDFMEMORY, size_t, PVOID, size_t)(WdfDriverGlobals, m, o, b, n)
#define WdfObjectDelete(o) WDF_FN(208, VOID, WDFOBJECT)(WdfDriverGlobals, (WDFOBJECT)(o))
#define WdfRegistryClose(k) WDF_FN(231, VOID, WDFKEY)(WdfDriverGlobals, k)
#define WdfRegistryQueryULong(k, n, v)                                                                         \
    WDF_FN(240, NTSTATUS, WDFKEY, PCUNICODE_STRING, PULONG)(WdfDriverGlobals, k, n, v)
#define WdfRegistryAssignULong(k, n, v)                                                                        \
    WDF_FN(246, NTSTATUS, WDFKEY, PCUNICODE_STRING, ULONG)(WdfDriverGlobals, k, n, v)
#define WdfRequestComplete(r, s) WDF_FN(263, VOID, WDFREQUEST, NTSTATUS)(WdfDriverGlobals, r, s)
#define WdfRequestCompleteWithInformation(r, s, i)                                                             \
    WDF_FN(265, VOID, WDFREQUEST, NTSTATUS, ULONG_PTR)(WdfDriverGlobals, r, s, i)
#define WdfRequestRetrieveInputBuffer(r, m, b, l)                                                              \
    WDF_FN(269, NTSTATUS, WDFREQUEST, size_t, PVOID *, size_t *)(WdfDriverGlobals, r, m, b, l)
#define WdfRequestRetrieveOutputBuffer(r, m, b, l)                                                             \
    WDF_FN(270, NTSTATUS, WDFREQUEST, size_t, PVOID *, size_t *)(WdfDriverGlobals, r, m, b, l)
#define WdfRequestForwardToIoQueue(r, q) WDF_FN(281, NTSTATUS, WDFREQUEST, WDFQUEUE)(WdfDriverGlobals, r, q)
#define WdfCmResourceListGetCount(l) WDF_FN(304, ULONG, WDFCMRESLIST)(WdfDriverGlobals, l)
#define WdfCmResourceListGetDescriptor(l, i)                                                                   \
    WDF_FN(305, PCM_PARTIAL_RESOURCE_DESCRIPTOR, WDFCMRESLIST, ULONG)(WdfDriverGlobals, l, i)
#define WdfTimerCreate(c, a, t)                                                                                \
    WDF_FN(318, NTSTATUS, PWDF_TIMER_CONFIG, PWDF_OBJECT_ATTRIBUTES, WDFTIMER *)(WdfDriverGlobals, c, a, t)
#define WdfTimerStart(t, d) WDF_FN(319, BOOLEAN, WDFTIMER, LONGLONG)(WdfDriverGlobals, t, d)
#define WdfTimerGetParentObject(t) WDF_FN(321, WDFOBJECT, WDFTIMER)(WdfDriverGlobals, t)
#define WdfWorkItemCreate(c, a, w)                                                                             \
    WDF_FN(379, NTSTATUS, PWDF_WORKITEM_CONFIG, PWDF_OBJECT_ATTRIBUTES, WDFWORKITEM *)(WdfDriverGlobals, c, a, w)
#define WdfWorkItemEnqueue(w) WDF_FN(380, VOID, WDFWORKITEM)(WdfDriverGlobals, w)
#define WdfWorkItemGetParentObject(w) WDF_FN(381, WDFOBJECT, WDFWORKITEM)(WdfDriverGlobals, w)
