/* A small Windows kernel driver for the tests: a device \Device\SynthTest with the link \DosDevices\SynthTest,
   create and close, and four control codes (buffered, neither, direct output, information). Built with
   mingw-w64's driver headers as a native PE32+ image. */

#include <ntddk.h>

#define IOCTL_SYNTH_REVERSE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SYNTH_SUM CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_NEITHER, FILE_ANY_ACCESS)
#define IOCTL_SYNTH_FILL CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_SYNTH_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define SYNTH_TAG 0x746e7953u /* 'Synt' */

struct synth_ext {
    LONG opens;
    LONG closes;
    USHORT registry_length;
    PVOID pool;
};

static PDEVICE_OBJECT device;

static NTSTATUS finish(PIRP irp, NTSTATUS status, ULONG_PTR information)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = information;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS NTAPI create_close(PDEVICE_OBJECT dev, PIRP irp)
{
    struct synth_ext *ext = dev->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
    if (stack->MajorFunction == IRP_MJ_CREATE)
        ext->opens++;
    else if (stack->MajorFunction == IRP_MJ_CLOSE)
        ext->closes++;
    return finish(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS NTAPI control(PDEVICE_OBJECT dev, PIRP irp)
{
    struct synth_ext *ext = dev->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
    ULONG in = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out = stack->Parameters.DeviceIoControl.OutputBufferLength;
    switch (stack->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_SYNTH_REVERSE: {
        UCHAR *buf = irp->AssociatedIrp.SystemBuffer, tmp[64];
        if (!buf || in > sizeof(tmp) || out < in)
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlCopyMemory(tmp, buf, in);
        for (ULONG i = 0; i < in; i++)
            buf[i] = tmp[in - 1 - i];
        return finish(irp, STATUS_SUCCESS, in);
    }
    case IOCTL_SYNTH_SUM: {
        ULONG *values = stack->Parameters.DeviceIoControl.Type3InputBuffer, *result = irp->UserBuffer, sum = 0;
        if (!values || !result || out < sizeof(ULONG))
            return finish(irp, STATUS_INVALID_PARAMETER, 0);
        for (ULONG i = 0; i < in / sizeof(ULONG); i++)
            sum += values[i];
        *result = sum;
        return finish(irp, STATUS_SUCCESS, sizeof(ULONG));
    }
    case IOCTL_SYNTH_FILL: {
        UCHAR *buf = irp->MdlAddress ? MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority) : NULL;
        if (!buf)
            return finish(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
        RtlFillMemory(buf, MmGetMdlByteCount(irp->MdlAddress), 'x');
        return finish(irp, STATUS_SUCCESS, MmGetMdlByteCount(irp->MdlAddress));
    }
    case IOCTL_SYNTH_INFO: {
        ULONG *buf = irp->AssociatedIrp.SystemBuffer;
        RTL_OSVERSIONINFOW version;
        if (out < 5 * sizeof(ULONG))
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(&version, sizeof(version));
        version.dwOSVersionInfoSize = sizeof(version);
        RtlGetVersion(&version);
        buf[0] = (ULONG)ext->opens;
        buf[1] = (ULONG)ext->closes;
        buf[2] = ext->registry_length;
        buf[3] = version.dwMajorVersion;
        buf[4] = ext->pool != NULL;
        return finish(irp, STATUS_SUCCESS, 5 * sizeof(ULONG));
    }
    }
    return finish(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static VOID NTAPI unload(PDRIVER_OBJECT driver)
{
    UNICODE_STRING link;
    struct synth_ext *ext = device->DeviceExtension;
    UNREFERENCED_PARAMETER(driver);
    if (ext->pool)
        ExFreePoolWithTag(ext->pool, SYNTH_TAG);
    RtlInitUnicodeString(&link, L"\\DosDevices\\SynthTest");
    IoDeleteSymbolicLink(&link);
    IoDeleteDevice(device);
    DbgPrint("synthdrv: unloaded\n");
}

/* a table of function pointers, as most drivers have: the image needs base relocations */
static PDRIVER_DISPATCH volatile dispatch[IRP_MJ_MAXIMUM_FUNCTION + 1] = {
    [IRP_MJ_CREATE] = create_close, [IRP_MJ_CLOSE] = create_close, [IRP_MJ_DEVICE_CONTROL] = control};

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    UNICODE_STRING name, link;
    RtlInitUnicodeString(&name, L"\\Device\\SynthTest");
    NTSTATUS status = IoCreateDevice(driver, sizeof(struct synth_ext), &name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
    if (!NT_SUCCESS(status))
        return status;
    struct synth_ext *ext = device->DeviceExtension;
    RtlZeroMemory(ext, sizeof(*ext));
    ext->registry_length = registry ? registry->Length : 0;
    ext->pool = ExAllocatePoolWithTag(NonPagedPool, 256, SYNTH_TAG);
    RtlInitUnicodeString(&link, L"\\DosDevices\\SynthTest");
    status = IoCreateSymbolicLink(&link, &name);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(device);
        return status;
    }
    for (unsigned i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        if (dispatch[i])
            driver->MajorFunction[i] = dispatch[i];
    driver->DriverUnload = unload;
    device->Flags &= ~DO_DEVICE_INITIALIZING;
    DbgPrint("synthdrv: loaded for %wZ, %d bytes of pool\n", registry, 256);
    return STATUS_SUCCESS;
}
