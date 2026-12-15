/* A USB test driver, written the way a vendor's WDM driver for a USB-to-serial adapter is: an INF installs it for
   an FTDI FT232 (0403:6001, which QEMU's usb-serial plays), START reads the device's descriptors, selects its
   configuration through URBs to the bus driver and sets the line up with vendor requests, and the echo request
   sends bytes out on the bulk OUT pipe and waits for them on the bulk IN one, cancelling a read that takes too
   long, as serial drivers do. */
#include <ntddk.h>
#include <usb.h>
#include <usbioctl.h>
#include <usbdlib.h>
#include <initguid.h>
#include <usbbusif.h>

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x830, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ECHO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x831, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_IDLE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x832, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FTDI_RESET 0
#define FTDI_MODEM 1
#define FTDI_FLOW 2
#define FTDI_BAUD 3
#define FTDI_DATA 4
#define FTDI_LATENCY 9

typedef struct {
    PDEVICE_OBJECT self, lower, pdo;
    USBD_CONFIGURATION_HANDLE config;
    USBD_PIPE_HANDLE in, out;
    ULONG in_max;
    ULONG state[16];
    ULONG reads, timeouts, status_bytes;
} EXT;

/* state[]: what START found, for the test program */
enum {
    S_STARTED,
    S_IDS,        /* the device descriptor said 0403:6001 */
    S_SELECT,     /* SELECT_CONFIGURATION's status */
    S_PIPES,      /* bulk pipes found: 2 */
    S_VENDOR,     /* vendor requests that went through, of 6 */
    S_HIGH_SPEED, /* the USBDI interface's IsDeviceHighSpeed */
    S_PORT,       /* GET_PORT_STATUS */
    S_PRODUCT,    /* the product string read through GET_DESCRIPTOR(STRING) */
    S_IFACE,      /* QUERY_INTERFACE for USBDI's status */
    S_FRAME,      /* the frame number moved between two reads of it */
    S_HWID,       /* the PDO's hardware IDs start with USB\VID_0403&PID_6001 */
    S_BUS,        /* the PDO's bus type GUID is GUID_BUS_TYPE_USB */
};

static UNICODE_STRING dev_name = RTL_CONSTANT_STRING(L"\\Device\\SynthUsb0");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthUsb");
DEFINE_GUID(GUID_USB_BUS, 0x9d7debbc, 0xc85d, 0x11d1, 0x9e, 0xb4, 0x00, 0x60, 0x08, 0xc3, 0xa1, 0x9a);
static LONG removed;

static NTSTATUS finish(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS on_lower_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(dev);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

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

/* an internal request to the bus driver on an IRP of the driver's own, waited for at most `ms` (0: no limit); one
   that takes longer is cancelled, and its status is what the bus driver finished it with */
static NTSTATUS internal(EXT *x, ULONG code, PVOID arg, LONG ms)
{
    PIRP irp = IoAllocateIrp(x->lower->StackSize, FALSE);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    KEVENT done;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIO_STACK_LOCATION st = IoGetNextIrpStackLocation(irp);
    st->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    st->Parameters.DeviceIoControl.IoControlCode = code;
    st->Parameters.Others.Argument1 = arg;
    IoSetCompletionRoutine(irp, on_lower_done, &done, TRUE, TRUE, TRUE);
    NTSTATUS s = IoCallDriver(x->lower, irp);
    if (s == STATUS_PENDING) {
        LARGE_INTEGER limit = {.QuadPart = -10000LL * ms};
        if (KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, ms ? &limit : NULL) == STATUS_TIMEOUT) {
            x->timeouts++;
            IoCancelIrp(irp);
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        }
    }
    s = irp->IoStatus.Status;
    IoFreeIrp(irp);
    return s;
}

static NTSTATUS submit(EXT *x, PURB urb, LONG ms)
{
    return internal(x, IOCTL_INTERNAL_USB_SUBMIT_URB, urb, ms);
}

static NTSTATUS descriptor(EXT *x, UCHAR type, UCHAR index, USHORT language, PVOID buf, ULONG *len)
{
    struct _URB_CONTROL_DESCRIPTOR_REQUEST urb;
    RtlZeroMemory(&urb, sizeof(urb));
    UsbBuildGetDescriptorRequest((PURB)&urb, sizeof(urb), type, index, language, buf, NULL, *len, NULL);
    NTSTATUS s = submit(x, (PURB)&urb, 0);
    *len = urb.TransferBufferLength;
    return s;
}

static NTSTATUS vendor(EXT *x, UCHAR request, USHORT value)
{
    struct _URB_CONTROL_VENDOR_OR_CLASS_REQUEST urb;
    RtlZeroMemory(&urb, sizeof(urb));
    UsbBuildVendorRequest((PURB)&urb, URB_FUNCTION_VENDOR_DEVICE, sizeof(urb), 0, 0, request, value, 0, NULL, NULL,
                          0, NULL);
    return submit(x, (PURB)&urb, 0);
}

static NTSTATUS frame_number(EXT *x, ULONG *frame)
{
    struct _URB_GET_CURRENT_FRAME_NUMBER urb;
    RtlZeroMemory(&urb, sizeof(urb));
    urb.Hdr.Length = sizeof(urb);
    urb.Hdr.Function = URB_FUNCTION_GET_CURRENT_FRAME_NUMBER;
    NTSTATUS s = submit(x, (PURB)&urb, 0);
    *frame = urb.FrameNumber;
    return s;
}

static NTSTATUS usbdi(EXT *x, USB_BUS_INTERFACE_USBDI_V1 *bus)
{
    KEVENT done;
    IO_STATUS_BLOCK io;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, x->lower, NULL, 0, NULL, &done, &io);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION st = IoGetNextIrpStackLocation(irp);
    st->MinorFunction = IRP_MN_QUERY_INTERFACE;
    st->Parameters.QueryInterface.InterfaceType = &USB_BUS_INTERFACE_USBDI_GUID;
    st->Parameters.QueryInterface.Size = sizeof(*bus);
    st->Parameters.QueryInterface.Version = USB_BUSIF_USBDI_VERSION_1;
    st->Parameters.QueryInterface.Interface = (PINTERFACE)bus;
    NTSTATUS s = IoCallDriver(x->lower, irp);
    if (s == STATUS_PENDING) {
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        s = io.Status;
    }
    return s;
}

static VOID start(EXT *x)
{
    ULONG *r = x->state;
    USB_DEVICE_DESCRIPTOR dd;
    ULONG len = sizeof(dd);
    RtlZeroMemory(&dd, sizeof(dd));
    if (!NT_SUCCESS(descriptor(x, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, &dd, &len)) || len != sizeof(dd))
        return;
    r[S_IDS] = dd.idVendor == 0x0403 && dd.idProduct == 0x6001;

    /* the configuration's header, then all of it */
    USB_CONFIGURATION_DESCRIPTOR head;
    len = sizeof(head);
    if (!NT_SUCCESS(descriptor(x, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, &head, &len)) || len < sizeof(head))
        return;
    ULONG total = head.wTotalLength;
    PUSB_CONFIGURATION_DESCRIPTOR cd = ExAllocatePoolWithTag(NonPagedPool, total, 0x53627355);
    if (!cd)
        return;
    len = total;
    if (NT_SUCCESS(descriptor(x, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, cd, &len)) && len == total) {
        USBD_INTERFACE_LIST_ENTRY list[2];
        RtlZeroMemory(list, sizeof(list));
        list[0].InterfaceDescriptor = USBD_ParseConfigurationDescriptorEx(cd, cd, -1, -1, -1, -1, -1);
        PURB urb = list[0].InterfaceDescriptor ? USBD_CreateConfigurationRequestEx(cd, list) : NULL;
        if (urb) {
            NTSTATUS s = submit(x, urb, 0);
            r[S_SELECT] = (ULONG)s;
            PUSBD_INTERFACE_INFORMATION info = list[0].Interface;
            if (NT_SUCCESS(s) && info) {
                x->config = urb->UrbSelectConfiguration.ConfigurationHandle;
                for (ULONG i = 0; i < info->NumberOfPipes; i++) {
                    PUSBD_PIPE_INFORMATION p = &info->Pipes[i];
                    if (p->PipeType != UsbdPipeTypeBulk)
                        continue;
                    if (p->EndpointAddress & 0x80) {
                        x->in = p->PipeHandle;
                        x->in_max = p->MaximumPacketSize;
                    } else
                        x->out = p->PipeHandle;
                    r[S_PIPES]++;
                }
            }
            ExFreePool(urb);
        }
    }
    ExFreePoolWithTag(cd, 0x53627355);

    /* the line: reset, DTR and RTS up, no flow control, 115200 8N1, 1 ms latency */
    r[S_VENDOR] = NT_SUCCESS(vendor(x, FTDI_RESET, 0)) + NT_SUCCESS(vendor(x, FTDI_MODEM, 0x0303)) +
                  NT_SUCCESS(vendor(x, FTDI_FLOW, 0)) + NT_SUCCESS(vendor(x, FTDI_BAUD, 0x001a)) +
                  NT_SUCCESS(vendor(x, FTDI_DATA, 8)) + NT_SUCCESS(vendor(x, FTDI_LATENCY, 1));

    /* the product string, in the device's first language */
    UCHAR strings[64];
    len = sizeof(strings);
    if (dd.iProduct && NT_SUCCESS(descriptor(x, USB_STRING_DESCRIPTOR_TYPE, 0, 0, strings, &len)) && len >= 4) {
        USHORT language = (USHORT)(strings[2] | strings[3] << 8);
        UCHAR product[128];
        len = sizeof(product);
        if (NT_SUCCESS(descriptor(x, USB_STRING_DESCRIPTOR_TYPE, dd.iProduct, language, product, &len)) && len > 2) {
            static const WCHAR want[] = L"QEMU USB SERIAL";
            r[S_PRODUCT] = len - 2 == sizeof(want) - 2 && RtlCompareMemory(product + 2, want, len - 2) == len - 2;
        }
    }

    USB_BUS_INTERFACE_USBDI_V1 bus;
    RtlZeroMemory(&bus, sizeof(bus));
    NTSTATUS s = usbdi(x, &bus);
    r[S_IFACE] = (ULONG)s;
    if (NT_SUCCESS(s)) {
        r[S_HIGH_SPEED] = bus.IsDeviceHighSpeed ? bus.IsDeviceHighSpeed(bus.BusContext) : 7;
        if (bus.InterfaceDereference)
            bus.InterfaceDereference(bus.BusContext);
    }
    ULONG port = 0;
    if (NT_SUCCESS(internal(x, IOCTL_INTERNAL_USB_GET_PORT_STATUS, &port, 0)))
        r[S_PORT] = port;

    ULONG f1 = 0, f2 = 0;
    LARGE_INTEGER wait = {.QuadPart = -20 * 10000LL};
    frame_number(x, &f1);
    KeDelayExecutionThread(KernelMode, FALSE, &wait);
    frame_number(x, &f2);
    r[S_FRAME] = f2 != f1;

    WCHAR ids[256];
    len = 0;
    if (NT_SUCCESS(IoGetDeviceProperty(x->pdo, DevicePropertyHardwareID, sizeof(ids), ids, &len)))
        r[S_HWID] = len > 50 && !_wcsnicmp(ids, L"USB\\VID_0403&PID_6001", 21);
    GUID type;
    if (NT_SUCCESS(IoGetDeviceProperty(x->pdo, DevicePropertyBusTypeGuid, sizeof(type), &type, &len)))
        r[S_BUS] = IsEqualGUID(&type, &GUID_USB_BUS);
    r[S_STARTED] = x->in && x->out;
}

static NTSTATUS bulk(EXT *x, USBD_PIPE_HANDLE pipe, PVOID buf, ULONG *len, LONG ms)
{
    struct _URB_BULK_OR_INTERRUPT_TRANSFER urb;
    RtlZeroMemory(&urb, sizeof(urb));
    ULONG flags = pipe == x->in ? USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK : 0;
    UsbBuildInterruptOrBulkTransferRequest((PURB)&urb, sizeof(urb), pipe, buf, NULL, *len, flags, NULL);
    NTSTATUS s = submit(x, (PURB)&urb, ms);
    *len = urb.TransferBufferLength;
    return s;
}

/* bytes out, then back: each packet in starts with the adapter's two status bytes */
static ULONG echo(EXT *x, const UCHAR *data, ULONG len, UCHAR *back, ULONG cap)
{
    ULONG n = len;
    if (!x->out || !NT_SUCCESS(bulk(x, x->out, (PVOID)data, &n, 1000)) || n != len)
        return 0;
    ULONG got = 0;
    for (int tries = 0; got < len && tries < 40; tries++) {
        UCHAR packet[64];
        ULONG m = sizeof(packet);
        NTSTATUS s = bulk(x, x->in, packet, &m, 250);
        x->reads++;
        if (s == STATUS_DEVICE_NOT_CONNECTED) /* unplugged */
            break;
        if (!NT_SUCCESS(s) || m < 2)
            continue;
        x->status_bytes += 2;
        for (ULONG i = 2; i < m && got < cap; i++)
            back[got++] = packet[i];
    }
    return got;
}

static NTSTATUS on_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    EXT *x = dev->DeviceExtension;
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(irp);
    ULONG in = st->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out = st->Parameters.DeviceIoControl.OutputBufferLength;
    PUCHAR buf = irp->AssociatedIrp.SystemBuffer;
    switch (st->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_STATE:
        if (out < sizeof(x->state))
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        x->state[12] = x->reads;
        x->state[13] = x->timeouts;
        x->state[14] = x->status_bytes;
        RtlCopyMemory(buf, x->state, sizeof(x->state));
        return finish(irp, STATUS_SUCCESS, sizeof(x->state));
    case IOCTL_ECHO: {
        UCHAR data[256], back[256];
        if (in > sizeof(data))
            return finish(irp, STATUS_INVALID_PARAMETER, 0);
        RtlCopyMemory(data, buf, in);
        ULONG got = echo(x, data, in, back, sizeof(back));
        got = got < out ? got : out;
        RtlCopyMemory(buf, back, got);
        return finish(irp, got ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR, got);
    }
    case IOCTL_IDLE: {
        /* a read with nothing sent: it waits until cancelled, or brings only the status bytes */
        UCHAR packet[64];
        ULONG m = sizeof(packet), before = x->timeouts;
        NTSTATUS s = x->in ? bulk(x, x->in, packet, &m, 200) : STATUS_DEVICE_NOT_READY;
        ULONG r[3] = {(ULONG)s, m, x->timeouts - before};
        if (out < sizeof(r))
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlCopyMemory(buf, r, sizeof(r));
        return finish(irp, STATUS_SUCCESS, sizeof(r));
    }
    }
    return finish(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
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
    x->lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!x->lower) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
    IoCreateSymbolicLink(&link_name, &dev_name);
    fdo->Flags |= DO_BUFFERED_IO;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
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
            start(x);
        return finish(irp, s, 0);
    case IRP_MN_REMOVE_DEVICE:
        if (x->config) { /* the device back to unconfigured, as drivers leave it */
            struct _URB_SELECT_CONFIGURATION urb;
            RtlZeroMemory(&urb, sizeof(urb));
            UsbBuildSelectConfigurationRequest((PURB)&urb, sizeof(urb), NULL);
            submit(x, (PURB)&urb, 0);
        }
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
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"SynthUsb", L"Removed", REG_DWORD, &n, sizeof(n));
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
