/* A stand-in for a Windows display miniport: what dispmprt.lib's DxgkInitialize does (ask \Device\DxgKrnl for
   the registration function and call it), and the other things a real one (nvlddmkm.sys) needs of the kernel
   on its way there. DriverEntry fails, saying which step, if any of them does not work. */
#include <ntddk.h>

#define IOCTL_DXGK_GET_INITIALIZE 0x230047
#define TAG 0x67786453u /* "SdxG" */

typedef NTSTATUS(NTAPI *dxg_initialize_fn)(PDRIVER_OBJECT, PUNICODE_STRING, void *);
NTSYSAPI WCHAR NTAPI RtlAnsiCharToUnicodeChar(PUCHAR *source);
NTSYSAPI NTSTATUS NTAPI ZwLoadDriver(PUNICODE_STRING service);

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
    /* DRIVER_INITIALIZATION_DATA: the version, AddDevice, StartDevice, ... */
    static ULONG_PTR data[128];
    data[0] = 0x11007;
    data[1] = data[2] = (ULONG_PTR)step_memory; /* never called */
    return initialize(driver, path, data) ? 12 : 0;
}

static VOID NTAPI unload(PDRIVER_OBJECT driver)
{
    UNREFERENCED_PARAMETER(driver);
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
    driver->DriverUnload = unload;
    return STATUS_SUCCESS;
}
