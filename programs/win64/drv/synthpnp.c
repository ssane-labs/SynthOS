/* A Plug and Play test driver, written the way a WDM function driver for a PCI card is: an INF installs it for
   QEMU's "edu" test device (1234:11e8), AddDevice puts its device on the bus driver's, IRP_MN_START_DEVICE brings
   the device's memory and interrupt, and IRP_MN_REMOVE_DEVICE takes it all down again. */
#include <ntddk.h>
#include <initguid.h>

DEFINE_GUID(GUID_SYNTHPNP, 0x5b2a7e10, 0x4c1d, 0x4f6e, 0x9a, 0x2b, 0x31, 0x7c, 0x55, 0x0e, 0x8d, 0x42);

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x820, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_RAISE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EDU_ID 0x00
#define EDU_STATUS 0x24
#define EDU_RAISE 0x60
#define EDU_ACK 0x64

typedef struct {
    PDEVICE_OBJECT self, lower, pdo;
    PUCHAR regs;
    ULONG regs_len;
    PKINTERRUPT interrupt;
    KEVENT irq_done;
    KDPC dpc;
    volatile LONG isr, dpc_value;
    UNICODE_STRING iface;
    NTSTATUS iface_status, connect_status;
    ULONG memory, interrupts, started, hwid;
    IO_REMOVE_LOCK lock;
} EXT;

static UNICODE_STRING dev_name = RTL_CONSTANT_STRING(L"\\Device\\SynthPnp0");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthPnp");
static LONG removed;

static NTSTATUS finish(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static BOOLEAN isr(PKINTERRUPT interrupt, PVOID ctx)
{
    UNREFERENCED_PARAMETER(interrupt);
    EXT *x = ctx;
    ULONG status = READ_REGISTER_ULONG((PULONG)(x->regs + EDU_STATUS));
    if (!status)
        return FALSE;
    WRITE_REGISTER_ULONG((PULONG)(x->regs + EDU_ACK), status);
    x->isr++;
    IoRequestDpc(x->self, NULL, (PVOID)(ULONG_PTR)status);
    return TRUE;
}

static VOID dpc_routine(PKDPC dpc, PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(irp);
    EXT *x = dev->DeviceExtension;
    InterlockedAdd(&x->dpc_value, (LONG)(ULONG_PTR)ctx);
    KeSetEvent(&x->irq_done, IO_NO_INCREMENT, FALSE);
}

static NTSTATUS AddDevice(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo;
    NTSTATUS s = IoCreateDevice(drv, sizeof(EXT), &dev_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &fdo);
    if (!NT_SUCCESS(s))
        return s;
    EXT *x = fdo->DeviceExtension;
    RtlZeroMemory(x, sizeof(*x));
    x->self = fdo;
    x->pdo = pdo;
    KeInitializeEvent(&x->irq_done, NotificationEvent, FALSE);
    IoInitializeDpcRequest(fdo, dpc_routine);
    IoInitializeRemoveLock(&x->lock, 0x536e7950, 0, 0);
    x->lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!x->lower) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
    x->iface_status = IoRegisterDeviceInterface(pdo, &GUID_SYNTHPNP, NULL, &x->iface);
    IoCreateSymbolicLink(&link_name, &dev_name);
    WCHAR ids[256];
    ULONG len = 0;
    if (NT_SUCCESS(IoGetDeviceProperty(pdo, DevicePropertyHardwareID, sizeof(ids), ids, &len)))
        x->hwid = len > 40 && !_wcsnicmp(ids, L"PCI\\VEN_1234&DEV_11E8", 21);
    fdo->Flags |= DO_BUFFERED_IO;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static NTSTATUS on_lower_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(dev);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* the request to the bus driver first, waited for: how a function driver starts its device */
static NTSTATUS forward_and_wait(EXT *x, PIRP irp)
{
    KEVENT done;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, on_lower_done, &done, TRUE, TRUE, TRUE);
    NTSTATUS s = IoCallDriver(x->lower, irp);
    if (s == STATUS_PENDING) {
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        s = irp->IoStatus.Status;
    }
    return s;
}

static NTSTATUS start(EXT *x, PIO_STACK_LOCATION st)
{
    PCM_RESOURCE_LIST list = st->Parameters.StartDevice.AllocatedResourcesTranslated;
    if (!list || !list->Count)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    PCM_PARTIAL_RESOURCE_LIST part = &list->List[0].PartialResourceList;
    for (ULONG i = 0; i < part->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &part->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory) {
            x->memory++;
            if (!x->regs && d->u.Memory.Length >= 0x100) {
                x->regs = MmMapIoSpace(d->u.Memory.Start, 0x1000, MmNonCached);
                x->regs_len = 0x1000;
            }
        } else if (d->Type == CmResourceTypeInterrupt) {
            x->interrupts++;
        }
    }
    if (!x->regs)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    IO_CONNECT_INTERRUPT_PARAMETERS p;
    RtlZeroMemory(&p, sizeof(p));
    p.Version = CONNECT_LINE_BASED;
    p.LineBased.PhysicalDeviceObject = x->pdo;
    p.LineBased.InterruptObject = &x->interrupt;
    p.LineBased.ServiceRoutine = isr;
    p.LineBased.ServiceContext = x;
    x->connect_status = IoConnectInterruptEx(&p);
    if (NT_SUCCESS(x->iface_status))
        x->iface_status = IoSetDeviceInterfaceState(&x->iface, TRUE);
    x->started = 1;
    return STATUS_SUCCESS;
}

static VOID stop(EXT *x)
{
    if (x->interrupt) {
        IO_DISCONNECT_INTERRUPT_PARAMETERS p;
        RtlZeroMemory(&p, sizeof(p));
        p.Version = CONNECT_LINE_BASED;
        p.ConnectionContext.InterruptObject = x->interrupt;
        IoDisconnectInterruptEx(&p);
        x->interrupt = NULL;
    }
    if (x->regs) {
        MmUnmapIoSpace(x->regs, x->regs_len);
        x->regs = NULL;
    }
    x->started = 0;
}

static NTSTATUS on_pnp(PDEVICE_OBJECT dev, PIRP irp)
{
    EXT *x = dev->DeviceExtension;
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS s;
    switch (st->MinorFunction) {
    case IRP_MN_START_DEVICE:
        s = forward_and_wait(x, irp);
        if (NT_SUCCESS(s))
            s = start(x, st);
        return finish(irp, s, 0);
    case IRP_MN_REMOVE_DEVICE:
        IoAcquireRemoveLock(&x->lock, irp);
        IoReleaseRemoveLockAndWait(&x->lock, irp);
        if (x->iface.Buffer) {
            IoSetDeviceInterfaceState(&x->iface, FALSE);
            RtlFreeUnicodeString(&x->iface);
        }
        stop(x);
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        s = IoCallDriver(x->lower, irp);
        IoDetachDevice(x->lower);
        IoDeleteSymbolicLink(&link_name);
        IoDeleteDevice(dev);
        removed++;
        return s;
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    }
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(x->lower, irp);
}

static NTSTATUS on_power(PDEVICE_OBJECT dev, PIRP irp)
{
    EXT *x = dev->DeviceExtension;
    PoStartNextPowerIrp(irp);
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(x->lower, irp);
}

static NTSTATUS on_create_close(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    return finish(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS on_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    EXT *x = dev->DeviceExtension;
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(irp);
    ULONG *r = irp->AssociatedIrp.SystemBuffer;
    if (st->Parameters.DeviceIoControl.OutputBufferLength < 8 * sizeof(ULONG))
        return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
    NTSTATUS s = IoAcquireRemoveLock(&x->lock, irp);
    if (!NT_SUCCESS(s))
        return finish(irp, s, 0);
    RtlZeroMemory(r, 8 * sizeof(ULONG));
    switch (st->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_STATE: /* started, resources, the device answering, interrupt, interface, stack, hardware id */
        r[0] = x->started;
        r[1] = x->memory;
        r[2] = x->interrupts;
        r[3] = x->regs && READ_REGISTER_ULONG((PULONG)(x->regs + EDU_ID)) == 0x010000ed;
        r[4] = (ULONG)x->connect_status;
        r[5] = (ULONG)x->iface_status;
        r[6] = (ULONG)dev->StackSize;
        r[7] = x->hwid;
        break;
    case IOCTL_RAISE: { /* the device raises its interrupt; the ISR's DPC sets the event */
        LARGE_INTEGER second = {.QuadPart = -1000 * 10000LL};
        KeClearEvent(&x->irq_done);
        x->isr = x->dpc_value = 0;
        if (x->regs && x->interrupt)
            WRITE_REGISTER_ULONG((PULONG)(x->regs + EDU_RAISE), 9);
        r[0] = (ULONG)KeWaitForSingleObject(&x->irq_done, Executive, KernelMode, FALSE, &second);
        r[1] = (ULONG)x->isr;
        r[2] = (ULONG)x->dpc_value;
        break;
    }
    default:
        IoReleaseRemoveLock(&x->lock, irp);
        return finish(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
    IoReleaseRemoveLock(&x->lock, irp);
    return finish(irp, STATUS_SUCCESS, 8 * sizeof(ULONG));
}

static NTSTATUS on_other(PDEVICE_OBJECT dev, PIRP irp)
{
    EXT *x = dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(x->lower, irp);
}

static VOID unload(PDRIVER_OBJECT drv)
{
    UNREFERENCED_PARAMETER(drv);
    ULONG n = (ULONG)removed;
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"SynthPnp", L"Removed", REG_DWORD, &n, sizeof(n));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    UNREFERENCED_PARAMETER(path);
    drv->DriverExtension->AddDevice = AddDevice;
    drv->DriverUnload = unload;
    drv->MajorFunction[IRP_MJ_PNP] = on_pnp;
    drv->MajorFunction[IRP_MJ_POWER] = on_power;
    drv->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = on_other;
    drv->MajorFunction[IRP_MJ_CREATE] = on_create_close;
    drv->MajorFunction[IRP_MJ_CLOSE] = on_create_close;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = on_ioctl;
    return STATUS_SUCCESS;
}
