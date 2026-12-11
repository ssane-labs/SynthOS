/* A small Windows kernel driver for the driver host: \Device\SynthTest (\\.\SynthTest) answers IOCTLs in the
   three buffer methods, and keeps what is written to it for the next read. */
#include <ntddk.h>

#define IOCTL_ECHO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SUM_DIRECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_NEITHER, FILE_ANY_ACCESS)
#define IOCTL_TIMER CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

static UNICODE_STRING dev_name = RTL_CONSTANT_STRING(L"\\Device\\SynthTest");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthTest");
static char stored[64];
static ULONG stored_len, opens;
static KEVENT event;
static FAST_MUTEX lock;
static KTIMER ticker, once;
static KDPC tick_dpc;
static volatile LONG ticks;

static void on_tick(PKDPC dpc, PVOID ctx, PVOID a, PVOID b)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(a);
    UNREFERENCED_PARAMETER(b);
    InterlockedIncrement((LONG *)ctx);
}

static NTSTATUS finish(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS on_create_close(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    if (IoGetCurrentIrpStackLocation(irp)->MajorFunction == IRP_MJ_CREATE)
        InterlockedIncrement((LONG *)&opens);
    return finish(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS on_rw(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(irp);
    char *buf = irp->AssociatedIrp.SystemBuffer;
    ExAcquireFastMutex(&lock);
    ULONG n;
    if (st->MajorFunction == IRP_MJ_WRITE) {
        n = min(st->Parameters.Write.Length, sizeof(stored));
        RtlCopyMemory(stored, buf, n);
        stored_len = n;
    } else {
        n = min(st->Parameters.Read.Length, stored_len);
        RtlCopyMemory(buf, stored, n);
    }
    ExReleaseFastMutex(&lock);
    return finish(irp, STATUS_SUCCESS, n);
}

static NTSTATUS on_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(irp);
    ULONG in = st->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out = st->Parameters.DeviceIoControl.OutputBufferLength;
    switch (st->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_ECHO: { /* the input, reversed, in the same system buffer */
        char *b = irp->AssociatedIrp.SystemBuffer;
        ULONG n = min(in, out);
        for (ULONG i = 0; i < n / 2; i++) {
            char t = b[i];
            b[i] = b[n - 1 - i];
            b[n - 1 - i] = t;
        }
        return finish(irp, STATUS_SUCCESS, n);
    }
    case IOCTL_SUM_DIRECT: { /* sum of the input bytes, written through the output MDL */
        ULONG *dst = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority);
        if (!dst || out < 4)
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        ULONG sum = 0;
        for (ULONG i = 0; i < in; i++)
            sum += ((UCHAR *)irp->AssociatedIrp.SystemBuffer)[i];
        *dst = sum;
        return finish(irp, STATUS_SUCCESS, 4);
    }
    case IOCTL_INFO: { /* the caller's buffer as it is: process id, opens, a pool round trip, the time */
        ULONG *dst = irp->UserBuffer;
        if (out < 16)
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        void *p = ExAllocatePoolWithTag(NonPagedPool, 4096, 0x53797374);
        LARGE_INTEGER t;
        KeQuerySystemTime(&t);
        dst[0] = (ULONG)(ULONG_PTR)PsGetCurrentProcessId();
        dst[1] = opens;
        dst[2] = p != NULL;
        dst[3] = t.QuadPart > 0;
        if (p)
            ExFreePoolWithTag(p, 0x53797374);
        KeSetEvent(&event, 0, FALSE);
        return finish(irp, STATUS_SUCCESS, 16);
    }
    case IOCTL_TIMER: { /* 0: a 10 ms periodic timer starts; 1: it stops, and a 20 ms one-shot is waited for
                         */
        ULONG *b = irp->AssociatedIrp.SystemBuffer;
        if (in < 4 || out < 8)
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        if (b[0] == 0) {
            LARGE_INTEGER due;
            due.QuadPart = -10 * 10000;
            ticks = 0;
            KeSetTimerEx(&ticker, due, 10, &tick_dpc);
            b[0] = b[1] = 0;
            return finish(irp, STATUS_SUCCESS, 8);
        }
        BOOLEAN was = KeCancelTimer(&ticker);
        b[0] = (ULONG)ticks;
        LARGE_INTEGER due, limit;
        due.QuadPart = -20 * 10000;
        limit.QuadPart = -2000 * 10000;
        KeSetTimer(&once, due, NULL);
        NTSTATUS w = KeWaitForSingleObject(&once, Executive, KernelMode, FALSE, &limit);
        b[1] = (w == STATUS_SUCCESS) | (was ? 2 : 0) | (KeReadStateTimer(&once) ? 4 : 0);
        return finish(irp, STATUS_SUCCESS, 8);
    }
    }
    return finish(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static void on_unload(PDRIVER_OBJECT drv)
{
    KeCancelTimer(&ticker);
    IoDeleteSymbolicLink(&link_name);
    IoDeleteDevice(drv->DeviceObject);
    DbgPrint("synthtst: unloaded\n");
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING registry)
{
    UNREFERENCED_PARAMETER(registry);
    PDEVICE_OBJECT dev;
    NTSTATUS s = IoCreateDevice(drv, 0, &dev_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &dev);
    if (!NT_SUCCESS(s))
        return s;
    s = IoCreateSymbolicLink(&link_name, &dev_name);
    if (!NT_SUCCESS(s)) {
        IoDeleteDevice(dev);
        return s;
    }
    dev->Flags |= DO_BUFFERED_IO;
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    ExInitializeFastMutex(&lock);
    KeInitializeTimer(&ticker);
    KeInitializeTimer(&once);
    KeInitializeDpc(&tick_dpc, on_tick, (PVOID)&ticks);
    drv->MajorFunction[IRP_MJ_CREATE] = on_create_close;
    drv->MajorFunction[IRP_MJ_CLOSE] = on_create_close;
    drv->MajorFunction[IRP_MJ_READ] = on_rw;
    drv->MajorFunction[IRP_MJ_WRITE] = on_rw;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = on_ioctl;
    drv->DriverUnload = on_unload;
    DbgPrint("synthtst: loaded, device %wZ\n", &dev_name);
    return STATUS_SUCCESS;
}
