/* A test driver for what hardware drivers need beyond requests: \Device\SynthHw runs a system thread of its own
   from DriverEntry to DriverUnload, starts more on request, and queues work items. */
#include <ntddk.h>

NTKERNELAPI BOOLEAN NTAPI PsIsSystemThread(PETHREAD thread);

#define IOCTL_THREAD CTL_CODE(FILE_DEVICE_UNKNOWN, 0x810, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HANDSHAKE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x811, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WORK CTL_CODE(FILE_DEVICE_UNKNOWN, 0x812, METHOD_BUFFERED, FILE_ANY_ACCESS)

static UNICODE_STRING dev_name = RTL_CONSTANT_STRING(L"\\Device\\SynthHw");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthHw");
static PDEVICE_OBJECT device;
static KEVENT stop, ping, pong, work_done;
static PVOID ticker; /* the KTHREAD of the thread DriverEntry starts */
static volatile LONG ticks, ticker_system, work_value;
static WORK_QUEUE_ITEM ex_item;

static VOID tick_thread(PVOID ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    LARGE_INTEGER every = {.QuadPart = -20 * 10000LL}; /* 20 ms */
    ticker_system = (PsIsSystemThread(PsGetCurrentThread()) ? 1 : 0) | (PsGetCurrentProcessId() == (HANDLE)4 ? 2 : 0);
    while (KeWaitForSingleObject(&stop, Executive, KernelMode, FALSE, &every) == STATUS_TIMEOUT)
        InterlockedIncrement(&ticks);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID answer_thread(PVOID ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    KeWaitForSingleObject(&ping, Executive, KernelMode, FALSE, NULL);
    LARGE_INTEGER pause = {.QuadPart = -5 * 10000LL};
    KeDelayExecutionThread(KernelMode, FALSE, &pause);
    KeSetEvent(&pong, IO_NO_INCREMENT, FALSE);
}

static VOID io_work(PDEVICE_OBJECT dev, PVOID ctx)
{
    InterlockedAdd(&work_value, dev == device ? (LONG)(ULONG_PTR)ctx : 1000);
    KeSetEvent(&work_done, IO_NO_INCREMENT, FALSE);
}

static VOID ex_work(PVOID ctx)
{
    InterlockedAdd(&work_value, (LONG)(ULONG_PTR)ctx);
    KeSetEvent(&work_done, IO_NO_INCREMENT, FALSE);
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
    return finish(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS on_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    PIO_STACK_LOCATION st = IoGetCurrentIrpStackLocation(irp);
    ULONG out = st->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG *r = irp->AssociatedIrp.SystemBuffer;
    if (out < 4 * sizeof(ULONG))
        return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
    LARGE_INTEGER second = {.QuadPart = -1000 * 10000LL};
    switch (st->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_THREAD: /* the ticker's count so far, and whether it ran as a system thread */
        r[0] = (ULONG)ticks;
        r[1] = (ULONG)ticker_system;
        r[2] = KeReadStateEvent(&stop);
        r[3] = ticker != NULL;
        return finish(irp, STATUS_SUCCESS, 4 * sizeof(ULONG));
    case IOCTL_HANDSHAKE: { /* a thread answers this request's ping while the request waits */
        HANDLE h;
        CLIENT_ID cid;
        KeClearEvent(&pong);
        NTSTATUS s = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, &cid, answer_thread, NULL);
        PVOID obj = NULL;
        if (NT_SUCCESS(s)) {
            ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, &obj, NULL);
            ZwClose(h);
        }
        KeSetEvent(&ping, IO_NO_INCREMENT, FALSE);
        r[0] = (ULONG)KeWaitForSingleObject(&pong, Executive, KernelMode, FALSE, &second);
        r[1] = obj ? (ULONG)KeWaitForSingleObject(obj, Executive, KernelMode, FALSE, &second) : 99;
        r[2] = cid.UniqueProcess == (HANDLE)4 && cid.UniqueThread != PsGetCurrentThreadId();
        r[3] = (ULONG)s;
        if (obj)
            ObDereferenceObject(obj);
        return finish(irp, STATUS_SUCCESS, 4 * sizeof(ULONG));
    }
    case IOCTL_WORK: { /* an I/O work item, then an executive one */
        work_value = 0;
        KeClearEvent(&work_done);
        PIO_WORKITEM item = IoAllocateWorkItem(device);
        if (item)
            IoQueueWorkItem(item, io_work, DelayedWorkQueue, (PVOID)7);
        r[0] = (ULONG)KeWaitForSingleObject(&work_done, Executive, KernelMode, FALSE, &second);
        if (item)
            IoFreeWorkItem(item);
        KeClearEvent(&work_done);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        ExInitializeWorkItem(&ex_item, ex_work, (PVOID)30);
        ExQueueWorkItem(&ex_item, DelayedWorkQueue);
#pragma GCC diagnostic pop
        r[1] = (ULONG)KeWaitForSingleObject(&work_done, Executive, KernelMode, FALSE, &second);
        r[2] = (ULONG)work_value;
        r[3] = item != NULL;
        return finish(irp, STATUS_SUCCESS, 4 * sizeof(ULONG));
    }
    }
    return finish(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static VOID unload(PDRIVER_OBJECT drv)
{
    UNREFERENCED_PARAMETER(drv);
    KeSetEvent(&stop, IO_NO_INCREMENT, FALSE);
    LARGE_INTEGER second = {.QuadPart = -1000 * 10000LL};
    ULONG waited = ticker ? (ULONG)KeWaitForSingleObject(ticker, Executive, KernelMode, FALSE, &second) : 99;
    if (ticker)
        ObDereferenceObject(ticker);
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"SynthHw", L"ThreadEnd", REG_DWORD, &waited, sizeof(waited));
    IoDeleteSymbolicLink(&link_name);
    IoDeleteDevice(device);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    UNREFERENCED_PARAMETER(path);
    NTSTATUS s = IoCreateDevice(drv, 0, &dev_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device);
    if (!NT_SUCCESS(s))
        return s;
    s = IoCreateSymbolicLink(&link_name, &dev_name);
    if (!NT_SUCCESS(s)) {
        IoDeleteDevice(device);
        return s;
    }
    KeInitializeEvent(&stop, NotificationEvent, FALSE);
    KeInitializeEvent(&ping, SynchronizationEvent, FALSE);
    KeInitializeEvent(&pong, NotificationEvent, FALSE);
    KeInitializeEvent(&work_done, NotificationEvent, FALSE);
    HANDLE h;
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, tick_thread, NULL))) {
        ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, &ticker, NULL);
        ZwClose(h);
    }
    drv->MajorFunction[IRP_MJ_CREATE] = on_create_close;
    drv->MajorFunction[IRP_MJ_CLOSE] = on_create_close;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = on_ioctl;
    drv->DriverUnload = unload;
    return STATUS_SUCCESS;
}
