/* A HID minidriver, as virtual game controllers (vJoy, ViGEm's HID half) and vendor devices on other buses are
   written: it registers with hidclass.sys and answers the class driver's internal requests on a root-enumerated
   device. The device is a game pad with 8 buttons, X and Y, and a hat switch (input report 1), a 2-byte vendor
   output report (2) and a 4-byte vendor feature report (3). An output report comes back as input: its first byte
   as the buttons, its second as X and minus it as Y, the hat at 135 degrees. */
#include <ntddk.h>

#define HID_CTL(id, method) CTL_CODE(FILE_DEVICE_KEYBOARD, (id), (method), FILE_ANY_ACCESS)
/* mingw's hidclass.h has the internal codes wrong */
#define HIDM_DEVICE_DESCRIPTOR HID_CTL(0, METHOD_NEITHER)
#define HIDM_REPORT_DESCRIPTOR HID_CTL(1, METHOD_NEITHER)
#define HIDM_READ_REPORT HID_CTL(2, METHOD_NEITHER)
#define HIDM_WRITE_REPORT HID_CTL(3, METHOD_NEITHER)
#define HIDM_GET_STRING HID_CTL(4, METHOD_NEITHER)
#define HIDM_ACTIVATE HID_CTL(7, METHOD_NEITHER)
#define HIDM_DEACTIVATE HID_CTL(8, METHOD_NEITHER)
#define HIDM_ATTRIBUTES HID_CTL(9, METHOD_NEITHER)
#define HIDM_GET_FEATURE HID_CTL(100, METHOD_OUT_DIRECT)
#define HIDM_SET_FEATURE HID_CTL(100, METHOD_IN_DIRECT)
#define HIDM_SET_OUTPUT_REPORT HID_CTL(101, METHOD_IN_DIRECT)
#define HIDM_GET_INPUT_REPORT HID_CTL(104, METHOD_OUT_DIRECT)

typedef struct {
    ULONG Revision;
    PDRIVER_OBJECT DriverObject;
    PUNICODE_STRING RegistryPath;
    ULONG DeviceExtensionSize;
    BOOLEAN DevicesArePolled;
    UCHAR Reserved[3];
} HID_MINIDRIVER_REGISTRATION;

typedef struct {
    PDEVICE_OBJECT PhysicalDeviceObject, NextDeviceObject;
    PVOID MiniDeviceExtension;
} HID_DEVICE_EXTENSION;

typedef struct {
    PUCHAR reportBuffer;
    ULONG reportBufferLen;
    UCHAR reportId;
} HID_XFER_PACKET;

NTSTATUS NTAPI HidRegisterMinidriver(HID_MINIDRIVER_REGISTRATION *reg);

static const UCHAR report_desc[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01,                   /* Generic Desktop, Game Pad, Application */
    0x85, 0x01,                                           /* report 1 */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x08, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, /* buttons */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02, /* X, Y */
    0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3b, 0x01, 0x65, 0x14, 0x75, 0x04, 0x95, 0x01,
    0x81, 0x42,                                           /* hat, with a null state */
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03,                   /* padding */
    0x65, 0x00, 0x35, 0x00, 0x45, 0x00,
    0x85, 0x02, 0x06, 0x00, 0xff, 0x09, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x02,
    0x91, 0x02,                                           /* report 2: output */
    0x85, 0x03, 0x09, 0x02, 0x95, 0x04, 0xb1, 0x02,       /* report 3: feature */
    0xc0,
};

#define RING 8

typedef struct {
    PIRP read;              /* the class driver's read, waiting for a report */
    UCHAR ring[RING][5];    /* input reports not yet read */
    ULONG head, count;
    UCHAR last[5];          /* the latest input report */
    UCHAR feature[4];
    LONG writes, reads;
} EXT;

static EXT *ext_of(PDEVICE_OBJECT d)
{
    return ((HID_DEVICE_EXTENSION *)d->DeviceExtension)->MiniDeviceExtension;
}

static NTSTATUS complete(PIRP irp, NTSTATUS st, ULONG_PTR info)
{
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static VOID NTAPI read_cancel(PDEVICE_OBJECT d, PIRP irp)
{
    IoReleaseCancelSpinLock(irp->CancelIrql);
    EXT *e = ext_of(d);
    if (e->read == irp)
        e->read = NULL;
    complete(irp, STATUS_CANCELLED, 0);
}

/* the waiting read gets the oldest report */
static void deliver(EXT *e)
{
    while (e->read && e->count) {
        PIRP irp = e->read;
        if (!IoSetCancelRoutine(irp, NULL))
            return; /* being cancelled */
        e->read = NULL;
        PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
        ULONG len = s->Parameters.DeviceIoControl.OutputBufferLength;
        ULONG n = len < 5 ? len : 5;
        RtlCopyMemory(irp->UserBuffer, e->ring[e->head], n);
        e->head = (e->head + 1) % RING;
        e->count--;
        e->reads++;
        complete(irp, STATUS_SUCCESS, n);
    }
}

static void report_in(EXT *e, UCHAR buttons, UCHAR x)
{
    UCHAR r[5] = {1, buttons, x, (UCHAR)-(CHAR)x, 3};
    RtlCopyMemory(e->last, r, 5);
    if (e->count == RING) {
        e->head = (e->head + 1) % RING;
        e->count--;
    }
    RtlCopyMemory(e->ring[(e->head + e->count) % RING], r, 5);
    e->count++;
    deliver(e);
}

static NTSTATUS copy_out(PIRP irp, const void *data, ULONG size)
{
    ULONG len = IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.OutputBufferLength;
    if (!irp->UserBuffer || len < size)
        return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
    RtlCopyMemory(irp->UserBuffer, data, size);
    return complete(irp, STATUS_SUCCESS, size);
}

static NTSTATUS NTAPI internal_ioctl(PDEVICE_OBJECT d, PIRP irp)
{
    EXT *e = ext_of(d);
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    HID_XFER_PACKET *x = irp->UserBuffer;
    switch (s->Parameters.DeviceIoControl.IoControlCode) {
    case HIDM_DEVICE_DESCRIPTOR: {
        UCHAR hd[9] = {9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(report_desc), 0};
        return copy_out(irp, hd, sizeof(hd));
    }
    case HIDM_REPORT_DESCRIPTOR:
        return copy_out(irp, report_desc, sizeof(report_desc));
    case HIDM_ATTRIBUTES: {
        USHORT a[16] = {0};
        a[0] = 32, a[2] = 0x1209, a[3] = 0x5348, a[4] = 0x0102;
        return copy_out(irp, a, sizeof(a));
    }
    case HIDM_GET_STRING: {
        ULONG id = (ULONG)(ULONG_PTR)s->Parameters.DeviceIoControl.Type3InputBuffer & 0xffff;
        const WCHAR *text = id == 14 ? L"SynthOS Labs" : id == 15 ? L"SynthOS Gamepad" : id == 16 ? L"SH-0001" : NULL;
        if (!text)
            return complete(irp, STATUS_INVALID_PARAMETER, 0);
        ULONG size = 0;
        while (text[size / 2])
            size += 2;
        return copy_out(irp, text, size + 2);
    }
    case HIDM_ACTIVATE:
    case HIDM_DEACTIVATE:
        return complete(irp, STATUS_SUCCESS, 0);
    case HIDM_READ_REPORT:
        if (e->read)
            return complete(irp, STATUS_DEVICE_BUSY, 0);
        IoMarkIrpPending(irp);
        e->read = irp;
        IoSetCancelRoutine(irp, read_cancel);
        if (irp->Cancel && IoSetCancelRoutine(irp, NULL)) {
            e->read = NULL;
            complete(irp, STATUS_CANCELLED, 0);
            return STATUS_PENDING;
        }
        deliver(e);
        return STATUS_PENDING;
    case HIDM_WRITE_REPORT:
    case HIDM_SET_OUTPUT_REPORT:
        if (!x || x->reportId != 2 || x->reportBufferLen < 3)
            return complete(irp, STATUS_INVALID_PARAMETER, 0);
        e->writes++;
        report_in(e, x->reportBuffer[1], x->reportBuffer[2]);
        return complete(irp, STATUS_SUCCESS, 3);
    case HIDM_GET_FEATURE:
        if (!x || x->reportId != 3 || x->reportBufferLen < 5)
            return complete(irp, STATUS_INVALID_PARAMETER, 0);
        x->reportBuffer[0] = 3;
        RtlCopyMemory(x->reportBuffer + 1, e->feature, 4);
        return complete(irp, STATUS_SUCCESS, 5);
    case HIDM_SET_FEATURE:
        if (!x || x->reportId != 3 || x->reportBufferLen < 5)
            return complete(irp, STATUS_INVALID_PARAMETER, 0);
        RtlCopyMemory(e->feature, x->reportBuffer + 1, 4);
        return complete(irp, STATUS_SUCCESS, 5);
    case HIDM_GET_INPUT_REPORT:
        if (!x || x->reportId != 1 || x->reportBufferLen < 5)
            return complete(irp, STATUS_INVALID_PARAMETER, 0);
        RtlCopyMemory(x->reportBuffer, e->last, 5);
        return complete(irp, STATUS_SUCCESS, 5);
    default:
        return complete(irp, STATUS_NOT_SUPPORTED, 0);
    }
}

static NTSTATUS NTAPI pnp(PDEVICE_OBJECT d, PIRP irp)
{
    EXT *e = ext_of(d);
    if (IoGetCurrentIrpStackLocation(irp)->MinorFunction == IRP_MN_REMOVE_DEVICE && e->read) {
        PIRP r = e->read;
        if (IoSetCancelRoutine(r, NULL)) {
            e->read = NULL;
            complete(r, STATUS_DEVICE_NOT_CONNECTED, 0);
        }
    }
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(((HID_DEVICE_EXTENSION *)d->DeviceExtension)->NextDeviceObject, irp);
}

static NTSTATUS NTAPI power(PDEVICE_OBJECT d, PIRP irp)
{
    PoStartNextPowerIrp(irp);
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(((HID_DEVICE_EXTENSION *)d->DeviceExtension)->NextDeviceObject, irp);
}

static NTSTATUS NTAPI add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT fdo)
{
    UNREFERENCED_PARAMETER(drv);
    EXT *e = ext_of(fdo);
    RtlZeroMemory(e, sizeof(*e));
    e->last[0] = 1, e->last[4] = 0xf; /* the hat in its null state */
    e->feature[0] = 0x11, e->feature[1] = 0x22, e->feature[2] = 0x33, e->feature[3] = 0x44;
    return STATUS_SUCCESS;
}

static VOID NTAPI unload(PDRIVER_OBJECT drv)
{
    UNREFERENCED_PARAMETER(drv);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    drv->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = internal_ioctl;
    drv->MajorFunction[IRP_MJ_PNP] = pnp;
    drv->MajorFunction[IRP_MJ_POWER] = power;
    drv->DriverExtension->AddDevice = add_device;
    drv->DriverUnload = unload;
    HID_MINIDRIVER_REGISTRATION reg = {0};
    reg.Revision = 1;
    reg.DriverObject = drv;
    reg.RegistryPath = path;
    reg.DeviceExtensionSize = sizeof(EXT);
    reg.DevicesArePolled = FALSE;
    return HidRegisterMinidriver(&reg);
}
