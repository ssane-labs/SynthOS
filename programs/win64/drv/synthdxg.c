/* A stand-in for a Windows display miniport: what dispmprt.lib's DxgkInitialize does (ask \Device\DxgKrnl for
   the registration function and call it), and the other things a real one (nvlddmkm.sys) needs of the kernel
   on its way there. Given a card (gpudriver), it is added and started, and calls back into the graphics kernel
   as a miniport does at a start. DriverEntry and StartDevice fail, saying which step, if something does not
   work. */
#include <ntddk.h>

#define IOCTL_DXGK_GET_INITIALIZE 0x230047
#define TAG 0x67786453u /* "SdxG" */

typedef NTSTATUS(NTAPI *dxg_initialize_fn)(PDRIVER_OBJECT, PUNICODE_STRING, void *);
NTSYSAPI WCHAR NTAPI RtlAnsiCharToUnicodeChar(PUCHAR *source);
NTSYSAPI NTSTATUS NTAPI ZwLoadDriver(PUNICODE_STRING service);

/* DXGKRNL_INTERFACE: the calls back by their place after the size, version and handle */
typedef struct {
    ULONG size, version;
    HANDLE handle;
    void *call[70];
} dxg_interface;
enum {
    CB_GET_DEVICE_INFORMATION = 1,
    CB_MAP_MEMORY = 3,
    CB_QUEUE_DPC = 4,
    CB_QUERY_SERVICES = 5,
    CB_READ_DEVICE_SPACE = 6,
    CB_SYNCHRONIZE_EXECUTION = 7,
    CB_UNMAP_MEMORY = 8,
    CB_IS_DEVICE_PRESENT = 10,
    CB_GET_HANDLE_DATA = 11,
    CB_ACQUIRE_POST_DISPLAY = 25
};

typedef struct {
    PVOID context;
    PDEVICE_OBJECT device;
    UNICODE_STRING registry_path;
    PCM_RESOURCE_LIST resources;
    LARGE_INTEGER memory;
    PHYSICAL_ADDRESS highest, agp_base;
    SIZE_T agp_size;
    ULONG docking;
} dxg_device_info;

static struct card {
    PDEVICE_OBJECT device;
    dxg_interface dxgk;
    int dpcs;
} card;

static int step_ansi_and_version(void)
{
    UCHAR text[] = "AB", *p = text;
    if (RtlAnsiCharToUnicodeChar(&p) != L'A' || p != text + 1)
        return 1;
    RTL_OSVERSIONINFOEXW v;
    RtlZeroMemory(&v, sizeof(v));
    v.dwOSVersionInfoSize = sizeof(v);
    if (RtlGetVersion((PRTL_OSVERSIONINFOW)&v) || v.dwMajorVersion != 10 || v.wProductType != VER_NT_WORKSTATION)
        return 2;
    return 0;
}

/* kernel memory must look like kernel memory, and a block of a page or more must start on a page */
static int step_memory(void)
{
    int bad = 0;
    static const SIZE_T sizes[] = {4096, 5000, 65536};
    for (int i = 0; i < 3; i++) {
        UCHAR *block = ExAllocatePoolWithTag(NonPagedPool, sizes[i], TAG);
        if (!block)
            return 3;
        if ((ULONG_PTR)block & 4095)
            bad = 4;
        if ((ULONG_PTR)block < (ULONG_PTR)MmSystemRangeStart || (ULONG_PTR)block < (ULONG_PTR)MmUserProbeAddress ||
            (ULONG_PTR)block <= (ULONG_PTR)MmHighestUserAddress)
            bad = 5;
        ExFreePoolWithTag(block, TAG);
    }
    return bad;
}

/* the PCI bus's device objects by the names Windows gives them */
static int step_pci(void)
{
    WCHAR name[] = L"\\Device\\NTPNP_PCI0000";
    for (int i = 0; i < 32; i++) {
        name[19] = (WCHAR)(L'0' + i / 10), name[20] = (WCHAR)(L'0' + i % 10);
        UNICODE_STRING n;
        RtlInitUnicodeString(&n, name);
        PFILE_OBJECT file;
        PDEVICE_OBJECT device;
        if (IoGetDeviceObjectPointer(&n, FILE_ALL_ACCESS, &file, &device))
            continue;
        ULONG bus = 0, len = 0;
        NTSTATUS st = IoGetDeviceProperty(device, DevicePropertyBusNumber, sizeof(bus), &bus, &len);
        ObDereferenceObject(file);
        return st || len != sizeof(bus) ? 7 : 0;
    }
    return 6;
}

static NTSTATUS NTAPI add_device(PDEVICE_OBJECT device, void **context)
{
    card.device = device;
    *context = &card;
    return STATUS_SUCCESS;
}

static BOOLEAN NTAPI synchronized(PVOID context)
{
    return context == &card;
}

static VOID NTAPI dpc(void *context)
{
    ((struct card *)context)->dpcs++;
}

/* DXGK_TIMED_OPERATION_INTERFACE and the operation it works on */
typedef struct {
    USHORT size;
    ULONG_PTR owner;
    BOOLEAN os_handled, triggered;
    LARGE_INTEGER timeout, started;
} dxg_timed;
typedef struct {
    USHORT size, version;
    PVOID context, reference, dereference;
    NTSTATUS(NTAPI *start)(dxg_timed *, const LARGE_INTEGER *, BOOLEAN);
    NTSTATUS(NTAPI *delay)(dxg_timed *, KPROCESSOR_MODE, BOOLEAN, const LARGE_INTEGER *);
    void *wait;
} dxg_timed_interface;

/* delays inside an operation of 30 ms run out of time, and say so */
static int step_timed(dxg_interface *dxgk)
{
    static dxg_timed_interface timed;
    timed.size = sizeof(timed);
    timed.version = 1;
    NTSTATUS(NTAPI * query)(HANDLE, ULONG, void *) = (void *)dxgk->call[CB_QUERY_SERVICES];
    if (query(dxgk->handle, 2 /* timed operations */, &timed) || !timed.start || !timed.delay || !timed.wait)
        return 31;
    dxg_timed op;
    LARGE_INTEGER limit, interval;
    limit.QuadPart = -30 * 10000;
    interval.QuadPart = -10 * 10000;
    if (timed.start(&op, &limit, FALSE) || op.size != sizeof(op))
        return 32;
    NTSTATUS st = STATUS_SUCCESS;
    int delays = 0;
    while (st == STATUS_SUCCESS && delays < 100)
        st = timed.delay(&op, KernelMode, FALSE, &interval), delays++;
    return st == STATUS_TIMEOUT && op.triggered && delays < 100 ? 0 : 33;
}

/* what a miniport asks of the graphics kernel while it starts */
static int step_start(dxg_interface *dxgk)
{
    HANDLE h = dxgk->handle;
    if (dxgk->version != 0x11007 || dxgk->size != sizeof(*dxgk) || !h)
        return 20;
    static dxg_device_info info;
    NTSTATUS(NTAPI * get)(HANDLE, dxg_device_info *) = (void *)dxgk->call[CB_GET_DEVICE_INFORMATION];
    if (get(h, &info) || info.context != &card || info.device != card.device || !info.resources ||
        !info.registry_path.Length || !info.memory.QuadPart)
        return 21;
    CM_PARTIAL_RESOURCE_DESCRIPTOR *memory = NULL;
    CM_PARTIAL_RESOURCE_LIST *list = &info.resources->List[0].PartialResourceList;
    for (ULONG i = 0; i < list->Count && !memory; i++)
        if (list->PartialDescriptors[i].Type == CmResourceTypeMemory)
            memory = &list->PartialDescriptors[i];
    if (!memory)
        return 22;
    NTSTATUS(NTAPI * map)(HANDLE, PHYSICAL_ADDRESS, ULONG, BOOLEAN, BOOLEAN, MEMORY_CACHING_TYPE, PVOID *) =
        (void *)dxgk->call[CB_MAP_MEMORY];
    NTSTATUS(NTAPI * unmap)(HANDLE, PVOID) = (void *)dxgk->call[CB_UNMAP_MEMORY];
    volatile ULONG *registers = NULL;
    if (map(h, memory->u.Memory.Start, 4096, FALSE, FALSE, MmNonCached, (PVOID *)&registers) || !registers)
        return 23;
    (void)registers[0];
    if (unmap(h, (PVOID)registers))
        return 24;
    NTSTATUS(NTAPI * read)(HANDLE, ULONG, PVOID, ULONG, ULONG, ULONG *) = (void *)dxgk->call[CB_READ_DEVICE_SPACE];
    USHORT id[2] = {0, 0};
    ULONG done = 0;
    if (read(h, 0 /* configuration space */, id, 0, 4, &done) || done != 4 || id[0] == 0 || id[0] == 0xffff)
        return 25;
    NTSTATUS(NTAPI * present)(HANDLE, void *, BOOLEAN *) = (void *)dxgk->call[CB_IS_DEVICE_PRESENT];
    USHORT wanted[12] = {sizeof(wanted), id[0], id[1]};
    BOOLEAN there = FALSE;
    if (present(h, wanted, &there) || !there)
        return 26;
    BOOLEAN(NTAPI * queue)(HANDLE) = (void *)dxgk->call[CB_QUEUE_DPC];
    queue(h);
    if (card.dpcs != 1)
        return 27;
    NTSTATUS(NTAPI * synchronize)(HANDLE, PKSYNCHRONIZE_ROUTINE, PVOID, ULONG, BOOLEAN *) =
        (void *)dxgk->call[CB_SYNCHRONIZE_EXECUTION];
    BOOLEAN ran = FALSE;
    if (synchronize(h, synchronized, &card, 0, &ran) || !ran)
        return 28;
    int timed = step_timed(dxgk);
    if (timed)
        return timed;
    /* the screen the firmware left on, when it is this card's: none under a BIOS start */
    NTSTATUS(NTAPI * screen)(HANDLE, ULONG *) = (void *)dxgk->call[CB_ACQUIRE_POST_DISPLAY];
    ULONG display[8];
    if (screen(h, display))
        return 29;
    /* one that is not there answers so, and names itself in the log */
    NTSTATUS(NTAPI * handle_data)(void *) = (void *)dxgk->call[CB_GET_HANDLE_DATA];
    if (handle_data(NULL) != STATUS_NOT_IMPLEMENTED)
        return 30;
    return 0;
}

static NTSTATUS NTAPI start_device(void *context, void *start_info, dxg_interface *dxgk, ULONG *sources,
                                   ULONG *children)
{
    UNREFERENCED_PARAMETER(start_info);
    if (context != &card)
        return STATUS_UNSUCCESSFUL;
    card.dxgk = *dxgk;
    int step = step_start(&card.dxgk);
    if (step) {
        DbgPrint("synthdxg: step %d failed\n", step);
        return STATUS_UNSUCCESSFUL;
    }
    *sources = 1;
    *children = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI stop_device(void *context)
{
    UNREFERENCED_PARAMETER(context);
    return STATUS_SUCCESS;
}

static VOID NTAPI unload(void)
{
}

/* dxgkrnl: load it (it is there), find its device, ask for the function, register */
static int step_register(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    UNICODE_STRING service, name;
    RtlInitUnicodeString(&service, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\DXGKrnl");
    NTSTATUS st = ZwLoadDriver(&service);
    if (st && st != STATUS_IMAGE_ALREADY_LOADED)
        return 8;
    RtlInitUnicodeString(&name, L"\\Device\\DxgKrnl");
    PFILE_OBJECT file;
    PDEVICE_OBJECT device;
    if (IoGetDeviceObjectPointer(&name, FILE_ALL_ACCESS, &file, &device))
        return 9;
    KEVENT done;
    IO_STATUS_BLOCK iosb;
    dxg_initialize_fn initialize = NULL;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIRP irp = IoBuildDeviceIoControlRequest(IOCTL_DXGK_GET_INITIALIZE, device, NULL, 0, &initialize,
                                             sizeof(initialize), TRUE, &done, &iosb);
    if (!irp)
        return 10;
    st = IofCallDriver(device, irp);
    if (st == STATUS_PENDING)
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(file);
    if (st || !initialize)
        return 11;
    /* DRIVER_INITIALIZATION_DATA: the version, AddDevice, StartDevice, StopDevice, RemoveDevice, ... */
    static ULONG_PTR data[128];
    data[0] = 0x11007;
    data[1] = (ULONG_PTR)add_device;
    data[2] = (ULONG_PTR)start_device;
    data[3] = data[4] = (ULONG_PTR)stop_device; /* the same shape: the context alone */
    data[7] = (ULONG_PTR)dpc;
    data[14] = (ULONG_PTR)unload;
    return initialize(driver, path, data) ? 12 : 0;
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    int step = step_ansi_and_version();
    if (!step)
        step = step_memory();
    if (!step)
        step = step_pci();
    if (!step)
        step = step_register(driver, path);
    if (step) {
        DbgPrint("synthdxg: step %d failed\n", step);
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}
