/* A test driver for what hardware drivers need beyond requests: \Device\SynthHw runs a system thread of its own
   from DriverEntry to DriverUnload, starts more on request, queues work items, and takes interrupts from QEMU's
   "edu" test device (1234:11e8) when the machine has one, the way a driver for a card it finds on PCI would. */
#include <ntddk.h>

NTKERNELAPI BOOLEAN NTAPI PsIsSystemThread(PETHREAD thread);
NTHALAPI ULONG NTAPI HalGetInterruptVector(INTERFACE_TYPE type, ULONG bus, ULONG level, ULONG vector, PKIRQL irql,
                                           PKAFFINITY affinity);

#define IOCTL_THREAD CTL_CODE(FILE_DEVICE_UNKNOWN, 0x810, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HANDSHAKE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x811, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WORK CTL_CODE(FILE_DEVICE_UNKNOWN, 0x812, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_IRQ CTL_CODE(FILE_DEVICE_UNKNOWN, 0x813, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* the edu device's registers: its identity, the interrupt status, raise and acknowledge */
#define EDU_ID 0x00
#define EDU_STATUS 0x24
#define EDU_RAISE 0x60
#define EDU_ACK 0x64

static UNICODE_STRING dev_name = RTL_CONSTANT_STRING(L"\\Device\\SynthHw");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthHw");
static PDEVICE_OBJECT device;
static KEVENT stop, ping, pong, work_done;
static PVOID ticker; /* the KTHREAD of the thread DriverEntry starts */
static volatile LONG ticks, ticker_system, work_value;
static WORK_QUEUE_ITEM ex_item;
static KEVENT irq_done;
static KDPC irq_dpc;
static volatile LONG isr_count, isr_seen, dpc_value;

static BOOLEAN edu_isr(PKINTERRUPT interrupt, PVOID ctx)
{
    UNREFERENCED_PARAMETER(interrupt);
    PUCHAR regs = ctx;
    ULONG status = READ_REGISTER_ULONG((PULONG)(regs + EDU_STATUS));
    if (!status)
        return FALSE; /* someone else's on a shared line */
    WRITE_REGISTER_ULONG((PULONG)(regs + EDU_ACK), status);
    isr_count++;
    isr_seen |= (LONG)status;
    KeInsertQueueDpc(&irq_dpc, (PVOID)(ULONG_PTR)status, NULL);
    return TRUE;
}

static VOID edu_dpc(PKDPC dpc, PVOID ctx, PVOID a1, PVOID a2)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(a2);
    InterlockedAdd(&dpc_value, (LONG)(ULONG_PTR)a1);
    KeSetEvent(&irq_done, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN edu_sync(PVOID ctx)
{
    *(ULONG *)ctx = (ULONG)isr_count + 100;
    return TRUE;
}

/* finds the edu device, connects its line, has it raise an interrupt and waits for the DPC the ISR queues */
static VOID edu_test(ULONG *r)
{
    PCI_COMMON_CONFIG cfg;
    ULONG bus = 0, slot = 0;
    BOOLEAN found = FALSE;
    for (bus = 0; bus < 2 && !found; bus++)
        for (slot = 0; slot < 32 && !found; slot++) {
            PCI_SLOT_NUMBER at = {0};
            at.u.bits.DeviceNumber = slot;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
            if (HalGetBusDataByOffset(PCIConfiguration, bus, at.u.AsULONG, &cfg, 0, 64) == 64 &&
                cfg.VendorID == 0x1234 && cfg.DeviceID == 0x11e8)
                found = TRUE;
#pragma GCC diagnostic pop
        }
    if (!found)
        return;
    bus--, slot--;
    r[0] = 1;
    PHYSICAL_ADDRESS bar = {.QuadPart = cfg.u.type0.BaseAddresses[0] & ~0xfu};
    PUCHAR regs = MmMapIoSpace(bar, 0x1000, MmNonCached);
    if (!regs)
        return;
    if (READ_REGISTER_ULONG((PULONG)(regs + EDU_ID)) == 0x010000ed)
        r[0] |= 2;
    UCHAR line = cfg.u.type0.InterruptLine;
    r[1] = line > 0 && line < 16;
    KIRQL irql;
    KAFFINITY affinity;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    ULONG vector = HalGetInterruptVector(PCIBus, bus, line, line, &irql, &affinity);
#pragma GCC diagnostic pop
    PKINTERRUPT interrupt = NULL;
    KeInitializeDpc(&irq_dpc, edu_dpc, NULL);
    KeClearEvent(&irq_done);
    isr_count = isr_seen = dpc_value = 0;
    NTSTATUS s = IoConnectInterrupt(&interrupt, edu_isr, regs, NULL, vector, irql, irql, LevelSensitive, TRUE,
                                    affinity, FALSE);
    r[2] = (ULONG)s;
    if (NT_SUCCESS(s)) {
        WRITE_REGISTER_ULONG((PULONG)(regs + EDU_RAISE), 5);
        LARGE_INTEGER second = {.QuadPart = -1000 * 10000LL};
        r[6] = (ULONG)KeWaitForSingleObject(&irq_done, Executive, KernelMode, FALSE, &second);
        ULONG sync = 0;
        KeSynchronizeExecution(interrupt, edu_sync, &sync);
        r[7] = sync;
        IoDisconnectInterrupt(interrupt);
    }
    r[3] = (ULONG)isr_count;
    r[4] = (ULONG)isr_seen;
    r[5] = (ULONG)dpc_value;
    MmUnmapIoSpace(regs, 0x1000);
}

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
    case IOCTL_IRQ: /* the edu device's interrupt: found, line, connect, ISR, status, DPC, wait, synchronize */
        if (out < 8 * sizeof(ULONG))
            return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(r, 8 * sizeof(ULONG));
        edu_test(r);
        return finish(irp, STATUS_SUCCESS, 8 * sizeof(ULONG));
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
    KeInitializeEvent(&irq_done, NotificationEvent, FALSE);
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
