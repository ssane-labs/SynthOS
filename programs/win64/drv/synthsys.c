/* A test driver for the kernel calls vendor drivers make besides requests: a device whose security descriptor is
   built and set the way wdmsec.lib's IoCreateDeviceSecure does it, lookaside lists and interlocked lists, the
   module list with ntoskrnl.exe's exports, \Device\PhysicalMemory mapped into the calling program, pages for an
   MDL shared with it, generic DPCs, ETW, and the time, GUID and SID helpers. Each check is one value of
   IOCTL_STATE's answer; ksys64.exe prints them. */
#include <ntifs.h>

#define TAG 0x53737973u /* "syS" */
#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x850, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PHYS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x851, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_UNMAP CTL_CODE(FILE_DEVICE_UNKNOWN, 0x852, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x853, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARED CTL_CODE(FILE_DEVICE_UNKNOWN, 0x854, METHOD_BUFFERED, FILE_ANY_ACCESS)

NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(ULONG cls, PVOID out, ULONG len, PULONG ret);
NTKERNELAPI NTSTATUS NTAPI SeCaptureSecurityDescriptor(PSECURITY_DESCRIPTOR in, KPROCESSOR_MODE mode, POOL_TYPE pool,
                                                       BOOLEAN force, PSECURITY_DESCRIPTOR *out);
NTKERNELAPI VOID NTAPI SeReleaseSecurityDescriptor(PSECURITY_DESCRIPTOR sd, KPROCESSOR_MODE mode, BOOLEAN force);
NTKERNELAPI VOID NTAPI KeGenericCallDpc(PKDEFERRED_ROUTINE fn, PVOID ctx);
NTKERNELAPI VOID NTAPI KeSignalCallDpcDone(PVOID arg1);
NTKERNELAPI LOGICAL NTAPI KeSignalCallDpcSynchronize(PVOID arg2);

typedef struct {
    HANDLE Section;
    PVOID MappedBase, ImageBase;
    ULONG ImageSize, Flags;
    USHORT LoadOrderIndex, InitOrderIndex, LoadCount, OffsetToFileName;
    UCHAR FullPathName[256];
} MODULE_INFO;

typedef struct {
    ULONG Count;
    MODULE_INFO Modules[1];
} MODULES;

enum {
    R_SECURE,     /* device made with its security descriptor applied */
    R_SD_SIZE,    /* RtlAbsoluteToSelfRelativeSD asked for the size first */
    R_SD_DACL,    /* the captured descriptor's DACL has its three ACEs */
    R_SID_TEXT,   /* SeAliasAdminsSid is S-1-5-32-544 */
    R_SE_LUID,    /* SeLoadDriverPrivilege */
    R_SE_LEVEL,   /* SeSystemMandatorySid's level */
    R_LOOKASIDE,  /* an entry freed to a lookaside list comes back */
    R_LOOKEX,     /* the same with LOOKASIDE_LIST_EX */
    R_SLIST,      /* depth, then last in first out */
    R_MODULES,    /* modules listed */
    R_NTOS_MZ,    /* ntoskrnl.exe's image starts with MZ */
    R_NTOS_EXPORT,/* a function found by walking its exports gives what the import gives */
    R_BASIC,      /* SystemBasicInformation's page size */
    R_DEBUGGER,   /* SystemKernelDebuggerInformation: no debugger */
    R_DPC,        /* KeGenericCallDpc ran the routine, which synchronized and signalled */
    R_ETW,        /* registered, not enabled */
    R_TIME,       /* 2024-02-29 12:34:56.789 there and back, a Thursday */
    R_GUID,       /* a version 4 GUID through text and back */
    R_WDM,        /* IoIsWdmVersionAvailable(6, 0) */
    R_COUNT
};

static UNICODE_STRING dev_name = RTL_CONSTANT_STRING(L"\\Device\\SynthSys");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthSys");
static PDEVICE_OBJECT device;
static ULONG results[R_COUNT];
static PVOID phys_view;
static PMDL shared_mdl;
static PVOID shared_user;
static PUCHAR shared_kernel;
static volatile LONG dpc_runs, dpc_last;

/* what IoCreateDeviceSecure does with SDDL_DEVOBJ_SYS_ALL_ADM_ALL_WORLD_RWX: a DACL for SYSTEM, Administrators and
   Everyone, a self-relative copy, the device, then the descriptor set on it through a handle */
static NTSTATUS create_secure(PDRIVER_OBJECT drv)
{
    SECURITY_DESCRIPTOR sd;
    UCHAR acl_buf[256];
    PACL acl = (PACL)acl_buf;
    NTSTATUS st = RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    if (NT_SUCCESS(st))
        st = RtlCreateAcl(acl, sizeof(acl_buf), ACL_REVISION);
    if (NT_SUCCESS(st))
        st = RtlAddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, SeExports->SeLocalSystemSid);
    if (NT_SUCCESS(st))
        st = RtlAddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, SeExports->SeAliasAdminsSid);
    if (NT_SUCCESS(st))
        st = RtlAddAccessAllowedAce(acl, ACL_REVISION, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE,
                                    SeExports->SeWorldSid);
    if (NT_SUCCESS(st))
        st = RtlSetDaclSecurityDescriptor(&sd, TRUE, acl, FALSE);
    if (!NT_SUCCESS(st))
        return st;
    ULONG len = 0;
    results[R_SD_SIZE] = RtlAbsoluteToSelfRelativeSD(&sd, NULL, &len) == STATUS_BUFFER_TOO_SMALL && len > 20;
    PSECURITY_DESCRIPTOR rel = ExAllocatePoolWithTag(NonPagedPool, len, TAG);
    if (!rel)
        return STATUS_INSUFFICIENT_RESOURCES;
    st = RtlAbsoluteToSelfRelativeSD(&sd, rel, &len);
    PSECURITY_DESCRIPTOR captured = NULL;
    if (NT_SUCCESS(st))
        st = SeCaptureSecurityDescriptor(rel, KernelMode, NonPagedPool, TRUE, &captured);
    BOOLEAN present = FALSE, defaulted = TRUE;
    PACL dacl = NULL;
    if (NT_SUCCESS(st) && NT_SUCCESS(RtlGetDaclSecurityDescriptor(captured, &present, &dacl, &defaulted)))
        results[R_SD_DACL] = present && !defaulted && dacl && dacl->AceCount == 3 &&
                             RtlLengthSecurityDescriptor(captured) == len;
    if (NT_SUCCESS(st))
        st = IoCreateDevice(drv, 0, &dev_name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &device);
    if (NT_SUCCESS(st)) {
        HANDLE h;
        st = ObOpenObjectByPointer(device, OBJ_KERNEL_HANDLE, NULL, WRITE_DAC, NULL, KernelMode, &h);
        if (NT_SUCCESS(st)) {
            st = ZwSetSecurityObject(h, DACL_SECURITY_INFORMATION, captured);
            ZwClose(h);
        }
        if (!NT_SUCCESS(st)) {
            IoDeleteDevice(device);
            device = NULL;
        }
    }
    if (captured)
        SeReleaseSecurityDescriptor(captured, KernelMode, TRUE);
    ExFreePoolWithTag(rel, TAG);
    return st;
}

static void check_sids(void)
{
    UNICODE_STRING text;
    static const WCHAR admins[] = L"S-1-5-32-544";
    if (NT_SUCCESS(RtlConvertSidToUnicodeString(&text, SeExports->SeAliasAdminsSid, TRUE))) {
        results[R_SID_TEXT] = text.Length == sizeof(admins) - 2 && !memcmp(text.Buffer, admins, text.Length) &&
                              RtlEqualSid(SeExports->SeAliasAdminsSid, SeExports->SeAliasAdminsSid) &&
                              !RtlEqualSid(SeExports->SeAliasAdminsSid, SeExports->SeWorldSid);
        RtlFreeUnicodeString(&text);
    }
    results[R_SE_LUID] = SeExports->SeLoadDriverPrivilege.LowPart;
    results[R_SE_LEVEL] = *RtlSubAuthoritySid(SeExports->SeSystemMandatorySid, 0);
}

static void check_lists(void)
{
    NPAGED_LOOKASIDE_LIST la;
    ExInitializeNPagedLookasideList(&la, NULL, NULL, 0, 48, TAG, 0);
    PVOID a = ExAllocateFromNPagedLookasideList(&la), b = ExAllocateFromNPagedLookasideList(&la);
    ExFreeToNPagedLookasideList(&la, a);
    PVOID c = ExAllocateFromNPagedLookasideList(&la);
    results[R_LOOKASIDE] = a && b && c == a;
    ExFreeToNPagedLookasideList(&la, b);
    ExFreeToNPagedLookasideList(&la, c);
    ExDeleteNPagedLookasideList(&la);

    LOOKASIDE_LIST_EX lx;
    if (NT_SUCCESS(ExInitializeLookasideListEx(&lx, NULL, NULL, NonPagedPool, 0, 64, TAG, 0))) {
        PVOID x = ExAllocateFromLookasideListEx(&lx);
        ExFreeToLookasideListEx(&lx, x);
        PVOID y = ExAllocateFromLookasideListEx(&lx);
        results[R_LOOKEX] = x && y == x;
        ExFreeToLookasideListEx(&lx, y);
        ExDeleteLookasideListEx(&lx);
    }

    static SLIST_HEADER head;
    static SLIST_ENTRY e[3];
    InitializeSListHead(&head);
    for (int i = 0; i < 3; i++)
        InterlockedPushEntrySList(&head, &e[i]);
    USHORT depth = QueryDepthSList(&head);
    PSLIST_ENTRY first = InterlockedPopEntrySList(&head), rest = InterlockedFlushSList(&head);
    results[R_SLIST] = depth == 3 && first == &e[2] && rest == &e[1] && rest->Next == &e[0] &&
                       QueryDepthSList(&head) == 0 && !InterlockedPopEntrySList(&head);
}

/* ntoskrnl.exe from the module list, and KeQueryActiveProcessorCount looked up in its export directory */
static void check_modules(void)
{
    ULONG need = 0;
    ZwQuerySystemInformation(11, NULL, 0, &need);
    MODULES *m = need ? ExAllocatePoolWithTag(NonPagedPool, need, TAG) : NULL;
    if (!m || !NT_SUCCESS(ZwQuerySystemInformation(11, m, need, &need)))
        return;
    results[R_MODULES] = m->Count;
    PUCHAR base = m->Modules[0].ImageBase;
    const char *file = (const char *)m->Modules[0].FullPathName + m->Modules[0].OffsetToFileName;
    if (base && !strcmp(file, "ntoskrnl.exe") && base[0] == 'M' && base[1] == 'Z') {
        results[R_NTOS_MZ] = 1;
        PUCHAR opt = base + *(PULONG)(base + 0x3c) + 24; /* the PE optional header; its first data directory */
        PUCHAR dir = base + *(PULONG)(opt + 112);
        ULONG count = *(PULONG)(dir + 24);
        PULONG names = (PULONG)(base + *(PULONG)(dir + 32)), funcs = (PULONG)(base + *(PULONG)(dir + 28));
        PUSHORT ords = (PUSHORT)(base + *(PULONG)(dir + 36));
        for (ULONG i = 0; i < count; i++)
            if (!strcmp((const char *)base + names[i], "KeQueryActiveProcessorCount")) {
                ULONG(NTAPI * fn)(PKAFFINITY) = (PVOID)(base + funcs[ords[i]]);
                results[R_NTOS_EXPORT] = fn(NULL) == KeQueryActiveProcessorCount(NULL) && fn(NULL) > 0;
            }
    }
    ExFreePoolWithTag(m, TAG);
    UCHAR basic[64], kd[2];
    if (NT_SUCCESS(ZwQuerySystemInformation(0, basic, sizeof(basic), &need)))
        results[R_BASIC] = *(PULONG)(basic + 8);
    if (NT_SUCCESS(ZwQuerySystemInformation(35, kd, sizeof(kd), &need)))
        results[R_DEBUGGER] = !kd[0] && kd[1];
}

static VOID call_dpc(PKDPC dpc, PVOID ctx, PVOID arg1, PVOID arg2)
{
    UNREFERENCED_PARAMETER(dpc);
    InterlockedIncrement(&dpc_runs);
    if (KeSignalCallDpcSynchronize(arg2))
        dpc_last = (LONG)(ULONG_PTR)ctx;
    KeSignalCallDpcDone(arg1);
}

static void check_misc(void)
{
    KeGenericCallDpc(call_dpc, (PVOID)(ULONG_PTR)55);
    results[R_DPC] = dpc_runs >= 1 && dpc_last == 55;

    static const GUID provider = {0x8e3c9a41, 0x2b7d, 0x4f10, {0x9a, 0x51, 0x3d, 0x77, 0x02, 0xbe, 0x6c, 0x19}};
    REGHANDLE reg = 0;
    if (NT_SUCCESS(EtwRegister(&provider, NULL, NULL, &reg))) {
        results[R_ETW] = reg != 0 && !EtwProviderEnabled(reg, 0, 0);
        EtwUnregister(reg);
    }

    TIME_FIELDS f = {2024, 2, 29, 12, 34, 56, 789, 0}, back;
    LARGE_INTEGER t;
    if (RtlTimeFieldsToTime(&f, &t)) {
        RtlTimeToTimeFields(&t, &back);
        results[R_TIME] = back.Year == 2024 && back.Month == 2 && back.Day == 29 && back.Hour == 12 &&
                          back.Minute == 34 && back.Second == 56 && back.Milliseconds == 789 && back.Weekday == 4 &&
                          t.QuadPart == 133536836967890000ll;
    }

    GUID g, g2;
    UNICODE_STRING text;
    if (NT_SUCCESS(ExUuidCreate(&g)) && NT_SUCCESS(RtlStringFromGUID(&g, &text))) {
        results[R_GUID] = (g.Data3 >> 12) == 4 && text.Length == 76 && NT_SUCCESS(RtlGUIDFromString(&text, &g2)) &&
                          !memcmp(&g, &g2, sizeof(g));
        RtlFreeUnicodeString(&text);
    }
    results[R_WDM] = IoIsWdmVersionAvailable(6, 0);
}

/* the BIOS's last 16 bytes (physical 0xffff0) mapped into the caller: the view's address, and the bytes as
   MmMapIoSpace shows them to the kernel for the caller to compare */
static NTSTATUS map_phys(PULONG64 out)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\PhysicalMemory");
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    HANDLE h;
    NTSTATUS st = ZwOpenSection(&h, SECTION_ALL_ACCESS, &oa);
    if (!NT_SUCCESS(st))
        return st;
    PVOID obj = NULL;
    st = ObReferenceObjectByHandle(h, SECTION_ALL_ACCESS, NULL, KernelMode, &obj, NULL);
    if (NT_SUCCESS(st)) {
        LARGE_INTEGER offset;
        offset.QuadPart = 0xffff0;
        SIZE_T size = 16;
        PVOID base = NULL;
        st = ZwMapViewOfSection(h, NtCurrentProcess(), &base, 0, 0, &offset, &size, ViewShare, 0,
                                PAGE_READWRITE | PAGE_NOCACHE);
        if (NT_SUCCESS(st)) {
            phys_view = base;
            out[0] = (ULONG64)(ULONG_PTR)base + (0xffff0 - (ULONG64)offset.QuadPart);
            out[1] = size;
            PHYSICAL_ADDRESS pa;
            pa.QuadPart = 0xffff0;
            PUCHAR k = MmMapIoSpace(pa, 16, MmNonCached);
            if (k) {
                RtlCopyMemory(&out[2], k, 16);
                MmUnmapIoSpace(k, 16);
            }
        }
        ObDereferenceObject(obj);
    }
    ZwClose(h);
    return st;
}

/* two pages for an MDL, filled by the kernel and mapped into the caller, which writes back into them */
static NTSTATUS share(PULONG64 out)
{
    PHYSICAL_ADDRESS low, high, skip;
    low.QuadPart = 0, high.QuadPart = -1, skip.QuadPart = 0;
    shared_mdl = MmAllocatePagesForMdlEx(low, high, skip, 8192, MmCached, 0);
    if (!shared_mdl || MmGetMdlByteCount(shared_mdl) != 8192)
        return STATUS_INSUFFICIENT_RESOURCES;
    shared_kernel = MmGetSystemAddressForMdlSafe(shared_mdl, NormalPagePriority);
    if (!shared_kernel)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (int i = 0; i < 8192; i++)
        shared_kernel[i] = (UCHAR)(i * 7);
    shared_user = MmMapLockedPagesSpecifyCache(shared_mdl, UserMode, MmCached, NULL, FALSE, NormalPagePriority);
    if (!shared_user)
        return STATUS_INSUFFICIENT_RESOURCES;
    out[0] = (ULONG64)(ULONG_PTR)shared_user;
    return STATUS_SUCCESS;
}

static ULONG shared_seen(void)
{
    ULONG v = shared_kernel ? *(PULONG)(shared_kernel + 4096) : 0;
    if (shared_user)
        MmUnmapLockedPages(shared_user, shared_mdl);
    if (shared_mdl) {
        MmFreePagesFromMdl(shared_mdl);
        ExFreePool(shared_mdl);
    }
    shared_user = NULL, shared_mdl = NULL, shared_kernel = NULL;
    return v;
}

static NTSTATUS dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;
    PULONG64 buf = irp->AssociatedIrp.SystemBuffer;
    ULONG out = s->Parameters.DeviceIoControl.OutputBufferLength;
    if (s->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
        switch (s->Parameters.DeviceIoControl.IoControlCode) {
        case IOCTL_STATE:
            if (out < sizeof(results)) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            RtlCopyMemory(buf, results, sizeof(results));
            info = sizeof(results);
            break;
        case IOCTL_PHYS:
            st = out >= 32 ? map_phys(buf) : STATUS_BUFFER_TOO_SMALL;
            info = NT_SUCCESS(st) ? 32 : 0;
            break;
        case IOCTL_UNMAP:
            st = phys_view ? ZwUnmapViewOfSection(NtCurrentProcess(), phys_view) : STATUS_INVALID_PARAMETER;
            phys_view = NULL;
            break;
        case IOCTL_SHARE:
            st = out >= 8 ? share(buf) : STATUS_BUFFER_TOO_SMALL;
            info = NT_SUCCESS(st) ? 8 : 0;
            break;
        case IOCTL_SHARED:
            if (out < 4) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            *(PULONG)buf = shared_seen();
            info = 4;
            break;
        default:
            st = STATUS_INVALID_DEVICE_REQUEST;
        }
    }
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static VOID unload(PDRIVER_OBJECT drv)
{
    UNREFERENCED_PARAMETER(drv);
    shared_seen();
    IoDeleteSymbolicLink(&link_name);
    if (device)
        IoDeleteDevice(device);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    UNREFERENCED_PARAMETER(reg);
    NTSTATUS st = create_secure(drv);
    results[R_SECURE] = NT_SUCCESS(st);
    if (!NT_SUCCESS(st))
        return st;
    check_sids();
    check_lists();
    check_modules();
    check_misc();
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        drv->MajorFunction[i] = dispatch;
    drv->DriverUnload = unload;
    st = IoCreateSymbolicLink(&link_name, &dev_name);
    if (!NT_SUCCESS(st))
        IoDeleteDevice(device);
    return st;
}
