/* A Kernel-Mode Driver Framework (KMDF) test driver, written the way a vendor's KMDF driver for a PCI card is: an
   INF installs it for QEMU's "edu" test device (1234:11e8); the framework calls EvtDriverDeviceAdd, which makes
   the device with its context, file callbacks, queues, interrupt, timer and work item; EvtDevicePrepareHardware
   maps the card's memory, EvtDeviceD0Entry reads its id, and I/O control requests are completed straight away,
   from the interrupt's DPC, from a timer and from a work item. A control device answers on \\.\SynthKmdf, and
   registry values written along the way show what ran.

   It is linked like a real one: FxDriverEntry below stands in for the stub in Microsoft's WdfDriverEntry.lib,
   binding to the framework through WDFLDR.SYS!WdfVersionBind before DriverEntry runs. Build it against
   kmdfmini.h, or against Microsoft's KMDF 1.15 headers with -DREAL_WDF. */
#ifdef REAL_WDF
#include <ntddk.h>
#include <wdf.h>
#else
#include "kmdfmini.h"
#endif
#include <initguid.h>

DEFINE_GUID(GUID_SYNTHKMDF, 0x7d1c3e42, 0x9a5b, 0x4f20, 0x8e, 0x11, 0x6c, 0x2d, 0x43, 0x90, 0xab, 0x17);

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x830, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_RAISE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x831, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TIMER CTL_CODE(FILE_DEVICE_UNKNOWN, 0x832, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WORK CTL_CODE(FILE_DEVICE_UNKNOWN, 0x833, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VERSION CTL_CODE(FILE_DEVICE_UNKNOWN, 0x840, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EDU_ID 0x00
#define EDU_STATUS 0x24
#define EDU_RAISE 0x60
#define EDU_ACK 0x64

typedef struct {
    PUCHAR regs;
    ULONG memory, interrupts, id, d0_from, started, creates, closes;
    volatile LONG isr_status, dpcs, timer_runs, work_runs;
    WDFQUEUE raise_q, timer_q;
    WDFTIMER timer;
    WDFWORKITEM work;
    WDFINTERRUPT interrupt;
    WDFREQUEST work_request;
} DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, device_context)

typedef struct {
    ULONG seen; /* zero when the framework hands the request over */
} REQUEST_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(REQUEST_CONTEXT, request_context)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD on_add;
static EVT_WDF_DRIVER_UNLOAD on_unload;
static EVT_WDF_DEVICE_PREPARE_HARDWARE on_prepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE on_release;
static EVT_WDF_DEVICE_D0_ENTRY on_d0_entry;
static EVT_WDF_DEVICE_D0_EXIT on_d0_exit;
static EVT_WDF_DEVICE_FILE_CREATE on_create;
static EVT_WDF_FILE_CLOSE on_close;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL on_ioctl, on_control_ioctl;
static EVT_WDF_INTERRUPT_ISR on_isr;
static EVT_WDF_INTERRUPT_DPC on_dpc;
static EVT_WDF_TIMER on_timer;
static EVT_WDF_WORKITEM on_work;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP on_device_cleanup;

static PDRIVER_OBJECT driver_object;
static WDFDEVICE control;

static void note(PCWSTR name, ULONG value)
{
    WDFKEY key;
    UNICODE_STRING n;
    RtlInitUnicodeString(&n, name);
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryAssignULong(key, &n, value);
        WdfRegistryClose(key);
    }
}

static ULONG noted(PCWSTR name)
{
    WDFKEY key;
    UNICODE_STRING n;
    ULONG value = 0;
    RtlInitUnicodeString(&n, name);
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryQueryULong(key, &n, &value);
        WdfRegistryClose(key);
    }
    return value;
}

static NTSTATUS on_prepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);
    DEVICE_CONTEXT *x = device_context(dev);
    for (ULONG i = 0; i < WdfCmResourceListGetCount(translated); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);
        if (d->Type == CmResourceTypeMemory) {
            x->memory++;
            if (!x->regs && d->u.Memory.Length >= 0x100)
                x->regs = MmMapIoSpace(d->u.Memory.Start, 0x1000, MmNonCached);
        } else if (d->Type == CmResourceTypeInterrupt) {
            x->interrupts++;
        }
    }
    return x->regs ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

static NTSTATUS on_release(WDFDEVICE dev, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    DEVICE_CONTEXT *x = device_context(dev);
    if (x->regs)
        MmUnmapIoSpace(x->regs, 0x1000);
    x->regs = NULL;
    note(L"Released", 1);
    return STATUS_SUCCESS;
}

static NTSTATUS on_d0_entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE from)
{
    DEVICE_CONTEXT *x = device_context(dev);
    x->d0_from = from;
    x->id = READ_REGISTER_ULONG((PULONG)(x->regs + EDU_ID));
    x->started = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS on_d0_exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE to)
{
    DEVICE_CONTEXT *x = device_context(dev);
    x->started = 0;
    note(L"D0Exit", to);
    return STATUS_SUCCESS;
}

static VOID on_device_cleanup(WDFOBJECT dev)
{
    UNREFERENCED_PARAMETER(dev);
    note(L"Cleaned", 1);
}

static VOID on_create(WDFDEVICE dev, WDFREQUEST req, WDFFILEOBJECT file)
{
    UNREFERENCED_PARAMETER(file);
    device_context(dev)->creates++;
    WdfRequestComplete(req, STATUS_SUCCESS);
}

static VOID on_close(WDFFILEOBJECT file)
{
    UNREFERENCED_PARAMETER(file);
    note(L"Closed", 1);
}

static BOOLEAN on_isr(WDFINTERRUPT interrupt, ULONG message)
{
    UNREFERENCED_PARAMETER(message);
    DEVICE_CONTEXT *x = device_context(WdfInterruptGetDevice(interrupt));
    ULONG status = x->regs ? READ_REGISTER_ULONG((PULONG)(x->regs + EDU_STATUS)) : 0;
    if (!status)
        return FALSE;
    WRITE_REGISTER_ULONG((PULONG)(x->regs + EDU_ACK), status);
    x->isr_status = (LONG)status;
    WdfInterruptQueueDpcForIsr(interrupt);
    return TRUE;
}

/* the interrupt's DPC completes the request that raised it, waiting in a manual queue */
static VOID on_dpc(WDFINTERRUPT interrupt, WDFOBJECT device)
{
    DEVICE_CONTEXT *x = device_context(device);
    WDFREQUEST req;
    InterlockedIncrement(&x->dpcs);
    if (WdfInterruptGetDevice(interrupt) != (WDFDEVICE)device)
        return;
    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(x->raise_q, &req)))
        return;
    ULONG *out;
    if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(req, 2 * sizeof(ULONG), (PVOID *)&out, NULL))) {
        out[0] = (ULONG)x->isr_status;
        out[1] = (ULONG)x->dpcs;
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, 2 * sizeof(ULONG));
    } else {
        WdfRequestComplete(req, STATUS_BUFFER_TOO_SMALL);
    }
}

static VOID on_timer(WDFTIMER timer)
{
    WDFDEVICE dev = (WDFDEVICE)WdfTimerGetParentObject(timer);
    DEVICE_CONTEXT *x = device_context(dev);
    WDFREQUEST req;
    InterlockedIncrement(&x->timer_runs);
    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(x->timer_q, &req)))
        return;
    ULONG *out;
    if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&out, NULL))) {
        out[0] = (ULONG)x->timer_runs;
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, sizeof(ULONG));
    } else {
        WdfRequestComplete(req, STATUS_BUFFER_TOO_SMALL);
    }
}

static VOID on_work(WDFWORKITEM item)
{
    WDFDEVICE dev = (WDFDEVICE)WdfWorkItemGetParentObject(item);
    DEVICE_CONTEXT *x = device_context(dev);
    WDFREQUEST req = x->work_request;
    InterlockedIncrement(&x->work_runs);
    x->work_request = NULL;
    if (!req)
        return;
    ULONG *out;
    if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(req, 2 * sizeof(ULONG), (PVOID *)&out, NULL))) {
        out[0] = 0x77;
        out[1] = KeGetCurrentIrql() == PASSIVE_LEVEL;
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, 2 * sizeof(ULONG));
    } else {
        WdfRequestComplete(req, STATUS_BUFFER_TOO_SMALL);
    }
}

static VOID on_ioctl(WDFQUEUE queue, WDFREQUEST req, size_t out_len, size_t in_len, ULONG code)
{
    UNREFERENCED_PARAMETER(in_len);
    WDFDEVICE dev = WdfIoQueueGetDevice(queue);
    DEVICE_CONTEXT *x = device_context(dev);
    REQUEST_CONTEXT *rc = request_context(req);
    ULONG *out = NULL;
    NTSTATUS s = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(s)) {
        WdfRequestComplete(req, s);
        return;
    }
    switch (code) {
    case IOCTL_STATE: {
        if (out_len < 12 * sizeof(ULONG)) {
            WdfRequestComplete(req, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        PDEVICE_OBJECT wdm = WdfDeviceWdmGetDeviceObject(dev);
        out[0] = x->started;
        out[1] = x->memory;
        out[2] = x->interrupts;
        out[3] = x->id == 0x010000ed;
        out[4] = x->d0_from;
        out[5] = x->creates;
        out[6] = rc && !rc->seen;
        out[7] = wdm ? wdm->StackSize : 0;
        out[8] = WdfDriverWdmGetDriverObject(WdfGetDriver()) == driver_object;
        out[9] = noted(L"Loaded");
        out[10] = WdfDeviceGetIoTarget(dev) != NULL;
        out[11] = x->interrupt != NULL;
        if (rc)
            rc->seen = 1;
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, 12 * sizeof(ULONG));
        return;
    }
    case IOCTL_RAISE:
        s = WdfRequestForwardToIoQueue(req, x->raise_q);
        if (!NT_SUCCESS(s)) {
            WdfRequestComplete(req, s);
            return;
        }
        WRITE_REGISTER_ULONG((PULONG)(x->regs + EDU_RAISE), 0x55);
        return;
    case IOCTL_TIMER:
        s = WdfRequestForwardToIoQueue(req, x->timer_q);
        if (!NT_SUCCESS(s)) {
            WdfRequestComplete(req, s);
            return;
        }
        WdfTimerStart(x->timer, WDF_REL_TIMEOUT_IN_MS(20));
        return;
    case IOCTL_WORK:
        if (x->work_request) {
            WdfRequestComplete(req, STATUS_DEVICE_BUSY);
            return;
        }
        x->work_request = req;
        WdfWorkItemEnqueue(x->work);
        return;
    default:
        WdfRequestComplete(req, STATUS_INVALID_DEVICE_REQUEST);
    }
}

static VOID on_control_ioctl(WDFQUEUE queue, WDFREQUEST req, size_t out_len, size_t in_len, ULONG code)
{
    UNREFERENCED_PARAMETER(queue);
    UNREFERENCED_PARAMETER(in_len);
    ULONG *out;
    if (code != IOCTL_VERSION || out_len < 4 * sizeof(ULONG) ||
        !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(req, 4 * sizeof(ULONG), (PVOID *)&out, NULL))) {
        WdfRequestComplete(req, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    WDF_DRIVER_VERSION_AVAILABLE_PARAMS v;
    WDF_DRIVER_VERSION_AVAILABLE_PARAMS_INIT(&v, 1, 15);
    out[0] = WdfDriverIsVersionAvailable(WdfGetDriver(), &v);
    WDF_DRIVER_VERSION_AVAILABLE_PARAMS_INIT(&v, 1, 99);
    out[1] = WdfDriverIsVersionAvailable(WdfGetDriver(), &v);
    WDFMEMORY mem;
    PVOID buf;
    char in[8] = "kmdf-ok", back[8] = {0};
    out[2] = NT_SUCCESS(WdfMemoryCreate(WDF_NO_OBJECT_ATTRIBUTES, NonPagedPool, 0x74737953, 64, &mem, &buf)) &&
             NT_SUCCESS(WdfMemoryCopyFromBuffer(mem, 8, in, 8)) && NT_SUCCESS(WdfMemoryCopyToBuffer(mem, 8, back, 8)) &&
             !memcmp(back, "kmdf-ok", 8) && !memcmp((char *)buf + 8, "kmdf-ok", 8);
    if (out[2])
        WdfObjectDelete(mem);
    out[3] = 0x5eed;
    WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, 4 * sizeof(ULONG));
}

static NTSTATUS on_add(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = on_prepare;
    pnp.EvtDeviceReleaseHardware = on_release;
    pnp.EvtDeviceD0Entry = on_d0_entry;
    pnp.EvtDeviceD0Exit = on_d0_exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WdfDeviceInitSetIoType(init, WdfDeviceIoBuffered);

    WDF_FILEOBJECT_CONFIG files;
    WDF_FILEOBJECT_CONFIG_INIT(&files, on_create, on_close, WDF_NO_EVENT_CALLBACK);
    WdfDeviceInitSetFileObjectConfig(init, &files, WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, REQUEST_CONTEXT);
    WdfDeviceInitSetRequestAttributes(init, &attrs);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    attrs.EvtCleanupCallback = on_device_cleanup;
    WDFDEVICE dev;
    NTSTATUS s = WdfDeviceCreate(&init, &attrs, &dev);
    if (!NT_SUCCESS(s))
        return s;
    DEVICE_CONTEXT *x = device_context(dev);

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_SYNTHKMDF, NULL);
    if (!NT_SUCCESS(s))
        return s;

    WDF_INTERRUPT_CONFIG ic;
    WDF_INTERRUPT_CONFIG_INIT(&ic, on_isr, on_dpc);
    s = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &x->interrupt);
    if (!NT_SUCCESS(s))
        return s;

    WDF_IO_QUEUE_CONFIG qc;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = on_ioctl;
    s = WdfIoQueueCreate(dev, &qc, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (NT_SUCCESS(s)) {
        WDF_IO_QUEUE_CONFIG_INIT(&qc, WdfIoQueueDispatchManual);
        s = WdfIoQueueCreate(dev, &qc, WDF_NO_OBJECT_ATTRIBUTES, &x->raise_q);
    }
    if (NT_SUCCESS(s))
        s = WdfIoQueueCreate(dev, &qc, WDF_NO_OBJECT_ATTRIBUTES, &x->timer_q);
    if (!NT_SUCCESS(s))
        return s;

    WDF_TIMER_CONFIG tc;
    WDF_TIMER_CONFIG_INIT(&tc, on_timer);
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = dev;
    s = WdfTimerCreate(&tc, &attrs, &x->timer);
    if (!NT_SUCCESS(s))
        return s;

    WDF_WORKITEM_CONFIG wc;
    WDF_WORKITEM_CONFIG_INIT(&wc, on_work);
    return WdfWorkItemCreate(&wc, &attrs, &x->work);
}

static VOID on_unload(WDFDRIVER driver)
{
    UNREFERENCED_PARAMETER(driver);
    note(L"Unloaded", 1);
    if (control)
        WdfObjectDelete(control);
    control = NULL;
}

/* a control device, outside Plug and Play, as many drivers keep for their tools */
static NTSTATUS make_control(WDFDRIVER driver)
{
    PWDFDEVICE_INIT init = WdfControlDeviceInitAllocate(driver, NULL);
    if (!init)
        return STATUS_INSUFFICIENT_RESOURCES;
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\SynthKmdf");
    UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthKmdf");
    WdfDeviceInitAssignName(init, &name);
    WdfDeviceInitSetIoType(init, WdfDeviceIoBuffered);
    NTSTATUS s = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &control);
    if (!NT_SUCCESS(s))
        return s;
    s = WdfDeviceCreateSymbolicLink(control, &link);
    WDF_IO_QUEUE_CONFIG qc;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchSequential);
    qc.EvtIoDeviceControl = on_control_ioctl;
    if (NT_SUCCESS(s))
        s = WdfIoQueueCreate(control, &qc, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) {
        WdfObjectDelete(control);
        control = NULL;
        return s;
    }
    WdfControlFinishInitializing(control);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT obj, PUNICODE_STRING path)
{
    driver_object = obj;
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, on_add);
    config.EvtDriverUnload = on_unload;
    WDFDRIVER driver;
    NTSTATUS s = WdfDriverCreate(obj, path, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(s))
        return s;
    note(L"Loaded", 1);
    note(L"Globals", WdfGetDriver() == driver);
    return make_control(driver);
}

/* ---- what WdfDriverEntry.lib gives a real KMDF driver: binding to the framework around DriverEntry */

typedef struct {
    ULONG Size;
    PWCHAR Component;
    struct {
        ULONG Major, Minor, Build;
    } Version;
    ULONG FuncCount;
    const WDFFUNC **FuncTable;
    PVOID Module;
} BIND_INFO;

PWDF_DRIVER_GLOBALS WdfDriverGlobals;
const WDFFUNC *WdfFunctions_01015;
static BIND_INFO bind_info = {sizeof(BIND_INFO), L"KmdfLibrary", {1, 15, 0}, 444, &WdfFunctions_01015, NULL};
static UNICODE_STRING registry_path;
static WCHAR registry_buf[260];
static PDRIVER_UNLOAD displaced_unload;

__declspec(dllimport) NTSTATUS WdfVersionBind(PDRIVER_OBJECT, PUNICODE_STRING, BIND_INFO *, PWDF_DRIVER_GLOBALS *);
__declspec(dllimport) NTSTATUS WdfVersionUnbind(PUNICODE_STRING, BIND_INFO *, PWDF_DRIVER_GLOBALS);
NTSTATUS FxDriverEntry(PDRIVER_OBJECT obj, PUNICODE_STRING path);

static VOID FxStubDriverUnload(PDRIVER_OBJECT obj)
{
    if (displaced_unload)
        displaced_unload(obj);
    WdfVersionUnbind(&registry_path, &bind_info, WdfDriverGlobals);
}

NTSTATUS FxDriverEntry(PDRIVER_OBJECT obj, PUNICODE_STRING path)
{
    registry_path.Buffer = registry_buf;
    registry_path.MaximumLength = sizeof(registry_buf);
    RtlCopyUnicodeString(&registry_path, path);
    NTSTATUS s = WdfVersionBind(obj, &registry_path, &bind_info, &WdfDriverGlobals);
    if (!NT_SUCCESS(s))
        return s;
    s = DriverEntry(obj, path);
    if (!NT_SUCCESS(s)) {
        WdfVersionUnbind(&registry_path, &bind_info, WdfDriverGlobals);
        return s;
    }
    if (WdfDriverGlobals->DisplaceDriverUnload) {
        displaced_unload = obj->DriverUnload;
        obj->DriverUnload = FxStubDriverUnload;
    }
    return s;
}
