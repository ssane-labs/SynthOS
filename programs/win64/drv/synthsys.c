/* A test driver for the kernel calls vendor drivers make besides requests: a device whose security descriptor is
   built and set the way wdmsec.lib's IoCreateDeviceSecure does it, lookaside lists and interlocked lists, the
   module list with ntoskrnl.exe's exports, \Device\PhysicalMemory mapped into the calling program, pages for an
   MDL shared with it, generic DPCs, ETW, and the time, GUID and SID helpers; and on request, files, another
   program's memory and memory in the calling program, and structured exceptions (__try / __except / __finally,
   written out in assembly since this compiler has no __try), and the helpers many vendor drivers import: bitmaps,
   AVL and generic tables, string matching, rundown protection, events by handle, objects by name, symbolic links,
   thread lookups, MmCopyMemory, APCs, cancel-safe IRP queues, registry key queries,
   thread handles, kernel queues, LZNT1 compression and memory protection. Each check is one value of an answer; ksys64.exe prints
   them. */
#include <ntifs.h>

#define TAG 0x53737973u /* "syS" */
#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x850, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PHYS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x851, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_UNMAP CTL_CODE(FILE_DEVICE_UNKNOWN, 0x852, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x853, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARED CTL_CODE(FILE_DEVICE_UNKNOWN, 0x854, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_FILES CTL_CODE(FILE_DEVICE_UNKNOWN, 0x855, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PROCESS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x856, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VM CTL_CODE(FILE_DEVICE_UNKNOWN, 0x857, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VM_FREE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x858, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SEH CTL_CODE(FILE_DEVICE_UNKNOWN, 0x859, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_EXTRA CTL_CODE(FILE_DEVICE_UNKNOWN, 0x85a, METHOD_BUFFERED, FILE_ANY_ACCESS)

NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(ULONG cls, PVOID out, ULONG len, PULONG ret);
NTKERNELAPI NTSTATUS NTAPI SeCaptureSecurityDescriptor(PSECURITY_DESCRIPTOR in, KPROCESSOR_MODE mode, POOL_TYPE pool,
                                                       BOOLEAN force, PSECURITY_DESCRIPTOR *out);
NTKERNELAPI VOID NTAPI SeReleaseSecurityDescriptor(PSECURITY_DESCRIPTOR sd, KPROCESSOR_MODE mode, BOOLEAN force);
NTKERNELAPI VOID NTAPI KeGenericCallDpc(PKDEFERRED_ROUTINE fn, PVOID ctx);
NTKERNELAPI VOID NTAPI KeSignalCallDpcDone(PVOID arg1);
NTKERNELAPI LOGICAL NTAPI KeSignalCallDpcSynchronize(PVOID arg2);

NTKERNELAPI PCHAR NTAPI PsGetProcessImageFileName(PEPROCESS p);
NTKERNELAPI NTSTATUS NTAPI MmCopyVirtualMemory(PEPROCESS from_proc, PVOID from, PEPROCESS to_proc, PVOID to,
                                               SIZE_T n, KPROCESSOR_MODE mode, PSIZE_T done);
NTSYSAPI NTSTATUS NTAPI ZwQueryVirtualMemory(HANDLE h, PVOID addr, ULONG cls, PVOID out, SIZE_T len, PSIZE_T ret);

#ifndef PROCESS_QUERY_INFORMATION
#define PROCESS_QUERY_INFORMATION 0x0400
#endif

typedef struct {
    PVOID BaseAddress, AllocationBase;
    ULONG AllocationProtect;
    SIZE_T RegionSize;
    ULONG State, Protect, Type;
} MEMORY_BASIC_INFORMATION;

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


static void init_attrs(OBJECT_ATTRIBUTES *oa, PUNICODE_STRING name, HANDLE root)
{
    InitializeObjectAttributes(oa, name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, root, NULL);
}

/* files from a driver: one written, read back and renamed, a directory with a file opened under its handle,
   a file deleted, and a file left for the program to read. Each answer is one value. */
static void check_files(PULONG r)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\??\\C:\\Temp\\ksysdrv.txt");
    UNICODE_STRING renamed = RTL_CONSTANT_STRING(L"\\??\\C:\\Temp\\ksysdrv2.txt");
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE h;
    init_attrs(&oa, &name, NULL);
    NTSTATUS st = ZwCreateFile(&h, GENERIC_READ | GENERIC_WRITE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                               FILE_OVERWRITE_IF, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    r[0] = NT_SUCCESS(st) && io.Information == FILE_CREATED;
    if (!NT_SUCCESS(st))
        return;
    LARGE_INTEGER at = {.QuadPart = 0};
    static const char text[] = "hello driver";
    st = ZwWriteFile(h, NULL, NULL, NULL, &io, (PVOID)text, 12, &at, NULL);
    at.HighPart = -1, at.LowPart = FILE_WRITE_TO_END_OF_FILE;
    if (NT_SUCCESS(st))
        st = ZwWriteFile(h, NULL, NULL, NULL, &io, (PVOID)" more", 5, &at, NULL);
    r[1] = NT_SUCCESS(st) && io.Information == 5;
    FILE_STANDARD_INFORMATION std;
    r[2] = NT_SUCCESS(ZwQueryInformationFile(h, &io, &std, sizeof(std), FileStandardInformation))
               ? (ULONG)std.EndOfFile.QuadPart
               : 0;
    FILE_POSITION_INFORMATION pos = {.CurrentByteOffset.QuadPart = 6};
    char buf[32] = {0};
    if (NT_SUCCESS(ZwSetInformationFile(h, &io, &pos, sizeof(pos), FilePositionInformation)))
        st = ZwReadFile(h, NULL, NULL, NULL, &io, buf, sizeof(buf), NULL, NULL);
    r[3] = NT_SUCCESS(st) && io.Information == 11 && !memcmp(buf, "driver more", 11);
    at.QuadPart = 100;
    r[4] = ZwReadFile(h, NULL, NULL, NULL, &io, buf, sizeof(buf), &at, NULL) == STATUS_END_OF_FILE;
    UCHAR ren[sizeof(FILE_RENAME_INFORMATION) + 64] = {0};
    PFILE_RENAME_INFORMATION ri = (PFILE_RENAME_INFORMATION)ren;
    ri->ReplaceIfExists = TRUE;
    ri->FileNameLength = renamed.Length;
    RtlCopyMemory(ri->FileName, renamed.Buffer, renamed.Length);
    r[5] = NT_SUCCESS(ZwSetInformationFile(h, &io, ri, sizeof(ren), FileRenameInformation));
    ZwClose(h);
    FILE_NETWORK_OPEN_INFORMATION net;
    init_attrs(&oa, &renamed, NULL);
    r[6] = NT_SUCCESS(ZwQueryFullAttributesFile(&oa, &net)) ? (ULONG)net.EndOfFile.QuadPart : 0;
    r[7] = NT_SUCCESS(ZwDeleteFile(&oa));
    r[8] = ZwOpenFile(&h, GENERIC_READ, &oa, &io, FILE_SHARE_READ, FILE_SYNCHRONOUS_IO_NONALERT) ==
           STATUS_OBJECT_NAME_NOT_FOUND;

    /* a directory, and a file made under its handle */
    UNICODE_STRING dir_name = RTL_CONSTANT_STRING(L"\\??\\C:\\Temp\\ksysdir"), leaf = RTL_CONSTANT_STRING(L"a.txt");
    HANDLE dir, f;
    init_attrs(&oa, &dir_name, NULL);
    st = ZwCreateFile(&dir, FILE_LIST_DIRECTORY | DELETE, &oa, &io, NULL, 0, FILE_SHARE_READ, FILE_OPEN_IF,
                      FILE_DIRECTORY_FILE, NULL, 0);
    if (NT_SUCCESS(st)) {
        init_attrs(&oa, &leaf, dir);
        if (NT_SUCCESS(ZwCreateFile(&f, GENERIC_WRITE, &oa, &io, NULL, 0, 0, FILE_CREATE, FILE_NON_DIRECTORY_FILE,
                                    NULL, 0))) {
            r[9] = io.Information == FILE_CREATED;
            ZwClose(f);
        }
        FILE_DISPOSITION_INFORMATION del = {TRUE};
        r[10] = NT_SUCCESS(ZwSetInformationFile(dir, &io, &del, sizeof(del), FileDispositionInformation));
        ZwClose(dir);
    }
    init_attrs(&oa, &dir_name, NULL);
    r[11] = ZwQueryFullAttributesFile(&oa, &net) == STATUS_OBJECT_NAME_NOT_FOUND;

    /* this driver's own file, through \SystemRoot's sibling path, and one left for the program */
    UNICODE_STRING self = RTL_CONSTANT_STRING(L"\\??\\c:\\APPS\\SynthSys.sys"),
                   keep = RTL_CONSTANT_STRING(L"\\DosDevices\\C:\\Temp\\ksyskeep.txt");
    init_attrs(&oa, &self, NULL);
    if (NT_SUCCESS(ZwOpenFile(&h, GENERIC_READ, &oa, &io, FILE_SHARE_READ, FILE_SYNCHRONOUS_IO_NONALERT))) {
        at.QuadPart = 0;
        r[12] = NT_SUCCESS(ZwReadFile(h, NULL, NULL, NULL, &io, buf, 2, &at, NULL)) && buf[0] == 'M' && buf[1] == 'Z';
        ZwClose(h);
    }
    init_attrs(&oa, &keep, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, GENERIC_WRITE, &oa, &io, NULL, 0, 0, FILE_SUPERSEDE, FILE_NON_DIRECTORY_FILE,
                                NULL, 0))) {
        r[13] = NT_SUCCESS(ZwWriteFile(h, NULL, NULL, NULL, &io, "from the driver", 15, NULL, NULL));
        ZwClose(h);
    }
}

/* another program by its id: its name, its memory read by copying and by attaching, and a byte written into it */
static void check_process(const ULONG64 *in, PULONG r)
{
    PEPROCESS p;
    if (!NT_SUCCESS(PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)in[0], &p)))
        return;
    r[0] = 1;
    r[1] = (ULONG64)(ULONG_PTR)PsGetProcessId(p) == in[0];
    r[2] = !strcmp(PsGetProcessImageFileName(p), "ksys64.exe");
    char got[16] = {0};
    SIZE_T done = 0;
    PVOID remote = (PVOID)(ULONG_PTR)in[1];
    r[3] = NT_SUCCESS(MmCopyVirtualMemory(p, remote, PsGetCurrentProcess(), got, 16, KernelMode, &done)) &&
           done == 16 && !memcmp(got, "child memory 123", 16);
    KAPC_STATE apc;
    KeStackAttachProcess((PKPROCESS)p, &apc);
    r[4] = !memcmp(remote, "child memory 123", 16);
    KeUnstackDetachProcess(&apc);
    static const UCHAR mark = 0x5a;
    r[5] = NT_SUCCESS(MmCopyVirtualMemory(PsGetCurrentProcess(), (PVOID)&mark, p, (PUCHAR)remote + 100, 1,
                                          KernelMode, &done));
    r[6] = MmCopyVirtualMemory(p, (PVOID)0x1000, PsGetCurrentProcess(), got, 4, KernelMode, &done) ==
           STATUS_PARTIAL_COPY;
    HANDLE h;
    OBJECT_ATTRIBUTES oa;
    CLIENT_ID cid = {(HANDLE)(ULONG_PTR)in[0], NULL};
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenProcess(&h, PROCESS_QUERY_INFORMATION, &oa, &cid))) {
        PROCESS_BASIC_INFORMATION pbi;
        ULONG len = 0;
        r[7] = NT_SUCCESS(ZwQueryInformationProcess(h, ProcessBasicInformation, &pbi, sizeof(pbi), &len)) &&
               (ULONG64)pbi.UniqueProcessId == in[0] && pbi.PebBaseAddress != NULL;
        UCHAR name[300];
        if (NT_SUCCESS(ZwQueryInformationProcess(h, ProcessImageFileName, name, sizeof(name), &len))) {
            PUNICODE_STRING u = (PUNICODE_STRING)name;
            r[8] = u->Length > 20 && u->Buffer[u->Length / 2 - 1] == L'e';
        }
        ZwClose(h);
    }
    r[9] = !strcmp(PsGetProcessImageFileName(PsGetCurrentProcess()), "ksys64.exe") &&
           PsGetProcessId(PsGetCurrentProcess()) == PsGetCurrentProcessId();
    r[10] = PsInitialSystemProcess && PsGetProcessId(PsInitialSystemProcess) == (HANDLE)4;
    ObDereferenceObject(p);
}

/* 64 KiB in the calling program, filled here; freed by IOCTL_VM_FREE */
static PVOID vm_base;

static void check_vm(PULONG64 out)
{
    SIZE_T size = 65536;
    PVOID base = NULL;
    NTSTATUS st = ZwAllocateVirtualMemory(NtCurrentProcess(), &base, 0, &size, MEM_COMMIT | MEM_RESERVE,
                                          PAGE_READWRITE);
    out[0] = NT_SUCCESS(st) && size == 65536 ? (ULONG64)(ULONG_PTR)base : 0;
    if (!out[0])
        return;
    vm_base = base;
    for (int i = 0; i < 65536; i += 4096)
        ((PULONG)base)[i / 4] = 0xab000000u + i;
    MEMORY_BASIC_INFORMATION m;
    SIZE_T len = 0;
    out[1] = NT_SUCCESS(ZwQueryVirtualMemory(NtCurrentProcess(), (PUCHAR)base + 5000, 0, &m, sizeof(m), &len)) &&
             m.BaseAddress == (PUCHAR)base + 4096 && m.AllocationBase == base && m.State == MEM_COMMIT &&
             m.Protect == PAGE_READWRITE && len == sizeof(m);
}

static ULONG vm_free(void)
{
    SIZE_T size = 0;
    PVOID base = vm_base;
    NTSTATUS st = base ? ZwFreeVirtualMemory(NtCurrentProcess(), &base, &size, MEM_RELEASE) : STATUS_INVALID_PARAMETER;
    MEMORY_BASIC_INFORMATION m;
    SIZE_T len;
    ULONG gone = NT_SUCCESS(st) && NT_SUCCESS(ZwQueryVirtualMemory(NtCurrentProcess(), vm_base, 0, &m, sizeof(m), &len)) &&
                 m.State == MEM_FREE;
    vm_base = NULL;
    return gone;
}


/* Structured exceptions. gcc has no __try, so the functions that use it are written the way MSVC lays them out:
   a scope table for __C_specific_handler in each function's unwind data, entries {begin, end, filter, target}.
   A filter of 1 is EXCEPTION_EXECUTE_HANDLER; a target of 0 makes the entry a __finally. Each returns the value
   read or, from its __except block, the exception code the unwind left in rax. */
ULONG64 seh_read(const void *p);
ULONG64 seh_filtered(const void *p);
ULONG64 seh_continue(const void *p);
ULONG64 seh_outer(const void *p);
ULONG64 seh_middle(const void *p);
ULONG64 seh_raise(NTSTATUS s);
ULONG64 seh_probe(const void *p, SIZE_T n, ULONG align);
ULONG64 seh_copy(void *d, const void *s);
LONG filter_av(PEXCEPTION_POINTERS ep, ULONG64 frame);
LONG filter_fix(PEXCEPTION_POINTERS ep, ULONG64 frame);
void finally_block(UCHAR abnormal, ULONG64 frame);
ULONG touch(const void *p);

static ULONG seen_code, finally_runs, finally_abnormal;
static ULONG64 seen_address, seen_frame;

__attribute__((used)) LONG filter_av(PEXCEPTION_POINTERS ep, ULONG64 frame)
{
    seen_code = (ULONG)ep->ExceptionRecord->ExceptionCode;
    seen_address = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    seen_frame = frame;
    return seen_code == (ULONG)STATUS_ACCESS_VIOLATION ? 1 : 0;
}

/* EXCEPTION_CONTINUE_EXECUTION: skip the faulting 2-byte load and give it a value */
__attribute__((used)) LONG filter_fix(PEXCEPTION_POINTERS ep, ULONG64 frame)
{
    UNREFERENCED_PARAMETER(frame);
    ep->ContextRecord->Rip += 2;
    ep->ContextRecord->Rax = 0x77;
    return -1;
}

__attribute__((used)) void finally_block(UCHAR abnormal, ULONG64 frame)
{
    UNREFERENCED_PARAMETER(frame);
    finally_runs++;
    finally_abnormal = abnormal;
}

/* a plain C frame between the fault and the __try, unwound with the compiler's own unwind data */
__attribute__((used, noinline)) ULONG touch(const void *p)
{
    return *(volatile const ULONG *)p + 1;
}

#define SEH_FN(name, body, table)                                                                                   \
    __asm__(".text\n.globl " #name "\n.def " #name "; .scl 2; .type 32; .endef\n.seh_proc " #name "\n" #name ":\n" \
            "    subq $40, %rsp\n    .seh_stackalloc 40\n    .seh_endprologue\n" body                               \
            "    .seh_handler __C_specific_handler, @except, @unwind\n    .seh_handlerdata\n" table                \
            "    .text\n    .seh_endproc\n")

SEH_FN(seh_read,
       "1:  movl (%rcx), %eax\n    nop\n2:  addq $40, %rsp\n    ret\n3:  addq $40, %rsp\n    ret\n",
       "    .long 1\n    .rva 1b, 2b\n    .long 1\n    .rva 3b\n");
SEH_FN(seh_filtered,
       "1:  movl (%rcx), %eax\n    nop\n2:  addq $40, %rsp\n    ret\n3:  addq $40, %rsp\n    ret\n",
       "    .long 1\n    .rva 1b, 2b, filter_av, 3b\n");
SEH_FN(seh_continue,
       "    xorl %eax, %eax\n1:  movl (%rcx), %eax\n    nop\n2:  addq $40, %rsp\n    ret\n3:  movl $0xdead, %eax\n"
       "    addq $40, %rsp\n    ret\n",
       "    .long 1\n    .rva 1b, 2b, filter_fix, 3b\n");
SEH_FN(seh_outer,
       "1:  call seh_middle\n    nop\n2:  addq $40, %rsp\n    ret\n3:  addq $40, %rsp\n    ret\n",
       "    .long 1\n    .rva 1b, 2b\n    .long 1\n    .rva 3b\n");
SEH_FN(seh_middle,
       "1:  call touch\n    nop\n2:  addq $40, %rsp\n    ret\n",
       "    .long 1\n    .rva 1b, 2b, finally_block\n    .long 0\n");
SEH_FN(seh_raise,
       "1:  call ExRaiseStatus\n    nop\n2:  addq $40, %rsp\n    ret\n3:  addq $40, %rsp\n    ret\n",
       "    .long 1\n    .rva 1b, 2b\n    .long 1\n    .rva 3b\n");
SEH_FN(seh_probe,
       "1:  call ProbeForRead\n    nop\n2:  xorl %eax, %eax\n    addq $40, %rsp\n    ret\n3:  addq $40, %rsp\n    ret\n",
       "    .long 1\n    .rva 1b, 2b\n    .long 1\n    .rva 3b\n");

/* memcpy faulting halfway: rsi and rdi, which the caller keeps, must come back as they were */
__asm__(".text\n.globl seh_copy\n.def seh_copy; .scl 2; .type 32; .endef\n.seh_proc seh_copy\nseh_copy:\n"
        "    pushq %rsi\n    .seh_pushreg %rsi\n    pushq %rdi\n    .seh_pushreg %rdi\n"
        "    subq $40, %rsp\n    .seh_stackalloc 40\n    .seh_endprologue\n"
        "    movabsq $0x5151515151515151, %rsi\n    movabsq $0xd1d1d1d1d1d1d1d1, %rdi\n    movl $16, %r8d\n"
        "1:  call memcpy\n    nop\n2:  xorl %eax, %eax\n    jmp 4f\n"
        "3:  movabsq $0x5151515151515151, %rcx\n    cmpq %rcx, %rsi\n    jne 5f\n"
        "    movabsq $0xd1d1d1d1d1d1d1d1, %rcx\n    cmpq %rcx, %rdi\n    je 4f\n"
        "5:  movl $0xbad, %eax\n"
        "4:  addq $40, %rsp\n    popq %rdi\n    popq %rsi\n    ret\n"
        "    .seh_handler __C_specific_handler, @except, @unwind\n    .seh_handlerdata\n"
        "    .long 1\n    .rva 1b, 2b\n    .long 1\n    .rva 3b\n    .text\n    .seh_endproc\n");

extern char __ImageBase[];
NTSYSAPI PVOID NTAPI RtlLookupFunctionEntry(ULONG64 pc, PULONG64 base, PVOID history);
NTSYSAPI PVOID NTAPI RtlVirtualUnwind(ULONG type, ULONG64 base, ULONG64 pc, PVOID entry, PCONTEXT ctx, PVOID *data,
                                      PULONG64 frame, PVOID pointers);

/* RtlCaptureContext, RtlLookupFunctionEntry and RtlVirtualUnwind find this function's caller */
__attribute__((noinline)) static ULONG unwind_me(void)
{
    CONTEXT c;
    RtlCaptureContext(&c);
    ULONG64 base = 0, frame = 0;
    PVOID data = NULL;
    PVOID f = RtlLookupFunctionEntry(c.Rip, &base, NULL);
    if (!f || base != (ULONG64)__ImageBase)
        return 0;
    RtlVirtualUnwind(0, base, c.Rip, f, &c, &data, &frame, NULL);
    return c.Rip == (ULONG64)__builtin_return_address(0);
}

static void check_seh(PULONG r)
{
    static ULONG magic = 0x5e4;
    const void *wild = (const void *)0x8000000000000000ull, *absent = (const void *)0x7ff0deadb000ull;
    UCHAR local[16];
    r[0] = seh_read(&magic) == 0x5e4;
    r[1] = seh_read(wild) == (ULONG)STATUS_ACCESS_VIOLATION;
    r[2] = seh_filtered(absent) == (ULONG)STATUS_ACCESS_VIOLATION && seen_code == (ULONG)STATUS_ACCESS_VIOLATION &&
           seen_address == (ULONG64)absent && seen_frame;
    r[3] = seh_continue(wild) == 0x77;
    r[4] = seh_outer(wild) == (ULONG)STATUS_ACCESS_VIOLATION && finally_runs == 1 && finally_abnormal;
    r[5] = seh_raise((NTSTATUS)0xc0000123) == 0xc0000123;
    r[6] = seh_probe((const void *)0xc0001000ull, 4, 1) == (ULONG)STATUS_ACCESS_VIOLATION;
    r[7] = seh_probe((const void *)0x10000000ull, 4, 4) == 0;
    r[8] = seh_probe((const void *)0x10000001ull, 4, 4) == (ULONG)STATUS_DATATYPE_MISALIGNMENT;
    r[9] = seh_copy(local, wild) == (ULONG)STATUS_ACCESS_VIOLATION;
    r[10] = seh_copy(local, &magic) == 0 && local[0] == 0xe4;
    r[11] = unwind_me();
}

/* ---- kernel helpers vendor drivers import */

#define EXTRA_COUNT 17
static PDRIVER_OBJECT self_driver;

typedef NTSTATUS(NTAPI *copy_fn)(PVOID to, ULONG64 from, SIZE_T n, ULONG flags, PSIZE_T done);
NTKERNELAPI VOID NTAPI KeInitializeApc(PVOID apc, PKTHREAD thread, int env, PVOID kernel, PVOID rundown, PVOID normal,
                                       KPROCESSOR_MODE mode, PVOID ctx);
NTKERNELAPI BOOLEAN NTAPI KeInsertQueueApc(PVOID apc, PVOID arg1, PVOID arg2, KPRIORITY boost);

static RTL_GENERIC_COMPARE_RESULTS NTAPI cmp_ulong(PRTL_AVL_TABLE t, PVOID a, PVOID b)
{
    UNREFERENCED_PARAMETER(t);
    ULONG x = *(PULONG)a, y = *(PULONG)b;
    return x < y ? GenericLessThan : x > y ? GenericGreaterThan : GenericEqual;
}

static PVOID NTAPI avl_alloc(PRTL_AVL_TABLE t, CLONG n)
{
    UNREFERENCED_PARAMETER(t);
    return ExAllocatePoolWithTag(NonPagedPool, n, TAG);
}

static VOID NTAPI avl_free(PRTL_AVL_TABLE t, PVOID p)
{
    UNREFERENCED_PARAMETER(t);
    ExFreePoolWithTag(p, TAG);
}

static RTL_GENERIC_COMPARE_RESULTS NTAPI gcmp_ulong(PRTL_GENERIC_TABLE t, PVOID a, PVOID b)
{
    return cmp_ulong((PRTL_AVL_TABLE)t, a, b);
}

static PVOID NTAPI g_alloc(PRTL_GENERIC_TABLE t, CLONG n)
{
    return avl_alloc((PRTL_AVL_TABLE)t, n);
}

static VOID NTAPI g_free(PRTL_GENERIC_TABLE t, PVOID p)
{
    avl_free((PRTL_AVL_TABLE)t, p);
}

static ULONG check_bitmap(void)
{
    static ULONG bits[2];
    RTL_BITMAP b;
    RtlInitializeBitMap(&b, bits, 64);
    RtlClearAllBits(&b);
    ULONG ok = RtlFindClearBitsAndSet(&b, 8, 0) == 0 && RtlFindClearBitsAndSet(&b, 8, 0) == 8 &&
               RtlAreBitsSet(&b, 0, 16) && RtlNumberOfSetBits(&b) == 16 && bits[0] == 0xffff;
    RtlClearBits(&b, 4, 2);
    return ok && RtlFindClearBits(&b, 2, 0) == 4 && RtlAreBitsClear(&b, 16, 48) && !RtlTestBit(&b, 5) &&
           RtlTestBit(&b, 6) && RtlFindClearBits(&b, 64, 0) == 0xffffffff;
}

static ULONG check_avl(void)
{
    RTL_AVL_TABLE t;
    BOOLEAN fresh;
    RtlInitializeGenericTableAvl(&t, cmp_ulong, avl_alloc, avl_free, NULL);
    for (ULONG i = 0; i < 100; i++) {
        ULONG k = (i * 37) % 101 + 1; /* 1..101 but for one, in a scrambled order */
        if (!RtlInsertElementGenericTableAvl(&t, &k, sizeof(k), &fresh) || !fresh)
            return 0;
    }
    ULONG dup = 38;
    PULONG again = RtlInsertElementGenericTableAvl(&t, &dup, sizeof(dup), &fresh);
    ULONG ok = again && *again == 38 && !fresh && RtlNumberGenericTableElementsAvl(&t) == 100;
    ULONG key = 50;
    ok = ok && RtlLookupElementGenericTableAvl(&t, &key) && RtlDeleteElementGenericTableAvl(&t, &key) &&
         !RtlLookupElementGenericTableAvl(&t, &key) && !RtlDeleteElementGenericTableAvl(&t, &key);
    ULONG last = 0, seen = 0;
    for (PULONG p = RtlEnumerateGenericTableAvl(&t, TRUE); p; p = RtlEnumerateGenericTableAvl(&t, FALSE)) {
        ok = ok && *p > last;
        last = *p, seen++;
    }
    PVOID restart = NULL;
    ULONG second = 0;
    for (PULONG p = RtlEnumerateGenericTableWithoutSplayingAvl(&t, &restart); p;
         p = RtlEnumerateGenericTableWithoutSplayingAvl(&t, &restart))
        second++;
    PULONG third = RtlGetElementGenericTableAvl(&t, 2);
    ok = ok && seen == 99 && second == 99 && third && *third == 3;
    while (!RtlIsGenericTableEmptyAvl(&t)) {
        PULONG p = RtlGetElementGenericTableAvl(&t, 0);
        ULONG k = *p;
        RtlDeleteElementGenericTableAvl(&t, &k);
    }
    return ok && RtlNumberGenericTableElementsAvl(&t) == 0;
}

static ULONG check_generic(void)
{
    RTL_GENERIC_TABLE t;
    BOOLEAN fresh;
    RtlInitializeGenericTable(&t, gcmp_ulong, g_alloc, g_free, NULL);
    for (ULONG k = 10; k > 0; k--)
        RtlInsertElementGenericTable(&t, &k, sizeof(k), &fresh);
    ULONG key = 7, sum = 0;
    ULONG ok = RtlNumberGenericTableElements(&t) == 10 && RtlLookupElementGenericTable(&t, &key) &&
               RtlDeleteElementGenericTable(&t, &key);
    for (PULONG p = RtlEnumerateGenericTable(&t, TRUE); p; p = RtlEnumerateGenericTable(&t, FALSE))
        sum += *p;
    while (!RtlIsGenericTableEmpty(&t)) {
        ULONG k = *(PULONG)RtlGetElementGenericTable(&t, 0);
        RtlDeleteElementGenericTable(&t, &k);
    }
    return ok && sum == 55 - 7;
}

static ULONG check_strings(void)
{
    UNICODE_STRING abc = RTL_CONSTANT_STRING(L"abC"), up = {0}, dev = RTL_CONSTANT_STRING(L"\\Device"),
                   path = RTL_CONSTANT_STRING(L"\\device\\x");
    ULONG hash = 0, ok = NT_SUCCESS(RtlUpcaseUnicodeString(&up, &abc, TRUE)) && up.Length == 6 && up.Buffer[0] == 'A' &&
                         up.Buffer[2] == 'C';
    RtlFreeUnicodeString(&up);
    ok = ok && RtlPrefixUnicodeString(&dev, &path, TRUE) && !RtlPrefixUnicodeString(&dev, &path, FALSE);
    ok = ok && NT_SUCCESS(RtlHashUnicodeString(&abc, TRUE, HASH_STRING_ALGORITHM_X65599, &hash)) &&
         hash == ('A' * 65599u + 'B') * 65599u + 'C';
    UNICODE_STRING expr = RTL_CONSTANT_STRING(L"*.SYS"), name = RTL_CONSTANT_STRING(L"synthsys.sys"),
                   one = RTL_CONSTANT_STRING(L"A?C"), txt = RTL_CONSTANT_STRING(L"*.TXT"),
                   dos = RTL_CONSTANT_STRING(L"<.SYS");
    return ok && FsRtlIsNameInExpression(&expr, &name, TRUE, NULL) && FsRtlIsNameInExpression(&one, &abc, TRUE, NULL) &&
           !FsRtlIsNameInExpression(&one, &abc, FALSE, NULL) && !FsRtlIsNameInExpression(&txt, &name, TRUE, NULL) &&
           FsRtlIsNameInExpression(&dos, &name, TRUE, NULL);
}

static ULONG check_rundown(void)
{
    EX_RUNDOWN_REF r;
    ExInitializeRundownProtection(&r);
    ULONG ok = ExAcquireRundownProtection(&r) && ExAcquireRundownProtection(&r);
    ExReleaseRundownProtection(&r);
    ExReleaseRundownProtection(&r);
    ExWaitForRundownProtectionRelease(&r);
    return ok && !ExAcquireRundownProtection(&r);
}

static ULONG check_event(void)
{
    HANDLE h;
    LARGE_INTEGER now = {0};
    if (!NT_SUCCESS(ZwCreateEvent(&h, EVENT_ALL_ACCESS, NULL, NotificationEvent, FALSE)))
        return 0;
    ULONG ok = ZwWaitForSingleObject(h, FALSE, &now) == STATUS_TIMEOUT;
    ok = ok && NT_SUCCESS(ZwSetEvent(h, NULL)) && ZwWaitForSingleObject(h, FALSE, &now) == STATUS_SUCCESS;
    PKEVENT e;
    ok = ok && NT_SUCCESS(ObReferenceObjectByHandle(h, 0, NULL, KernelMode, (PVOID *)&e, NULL)) &&
         KeReadStateEvent(e) == 1;
    if (ok)
        ObDereferenceObject(e);
    return ok && NT_SUCCESS(ZwClose(h));
}

static ULONG check_names(void)
{
    UNICODE_STRING n = RTL_CONSTANT_STRING(L"\\Driver\\SynthSys");
    PVOID o = NULL;
    ULONG ok = NT_SUCCESS(ObReferenceObjectByName(&n, OBJ_CASE_INSENSITIVE, NULL, 0, NULL, KernelMode, NULL, &o)) &&
               o == self_driver;
    if (o)
        ObDereferenceObject(o);
    UNICODE_STRING c = RTL_CONSTANT_STRING(L"\\??\\C:");
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &c, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    HANDLE h;
    WCHAR buf[64];
    UNICODE_STRING target = {0, sizeof(buf), buf};
    UNICODE_STRING device = RTL_CONSTANT_STRING(L"\\Device\\");
    ok = ok && NT_SUCCESS(ZwOpenSymbolicLinkObject(&h, GENERIC_READ, &oa)) &&
         NT_SUCCESS(ZwQuerySymbolicLinkObject(h, &target, NULL)) && RtlPrefixUnicodeString(&device, &target, TRUE);
    return ok && NT_SUCCESS(ZwClose(h));
}

static ULONG check_threads(void)
{
    KGUARDED_MUTEX m;
    KeInitializeGuardedMutex(&m);
    KeAcquireGuardedMutex(&m);
    KeReleaseGuardedMutex(&m);
    ULONG ok = KeTryToAcquireGuardedMutex(&m);
    if (ok)
        KeReleaseGuardedMutex(&m);
    PETHREAD t = NULL;
    ok = ok && PsGetThreadProcessId(PsGetCurrentThread()) == PsGetCurrentProcessId() &&
         NT_SUCCESS(PsLookupThreadByThreadId(PsGetCurrentThreadId(), &t)) && t == PsGetCurrentThread();
    if (t)
        ObDereferenceObject(t);
    return ok;
}

static ULONG check_copy(void)
{
    static ULONG magic = 0xc0de;
    ULONG to = 0, phys = 0;
    SIZE_T done = 0, pdone = 0;
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"MmCopyMemory"); /* Windows 8.1 and later: looked up, as drivers do */
    copy_fn MmCopyMemory = (copy_fn)MmGetSystemRoutineAddress(&name);
    ULONG ok = MmCopyMemory && NT_SUCCESS(MmCopyMemory(&to, (ULONG64)&magic, 4, 2, &done)) && done == 4 && to == magic;
    ok = ok && NT_SUCCESS(MmCopyMemory(&phys, MmGetPhysicalAddress(&magic).QuadPart, 4, 1, &pdone)) && pdone == 4 &&
         phys == magic;
    return ok && !NT_SUCCESS(MmCopyMemory(&to, 0x7ff0deadb000ull, 4, 2, &done));
}

static ULONG check_cpus(void)
{
    ULONG len = 0;
    return KeQueryLogicalProcessorRelationship(NULL, RelationProcessorCore, NULL, &len) ==
               STATUS_INFO_LENGTH_MISMATCH &&
           len >= 0x30;
}

static ULONG apc_runs;

static VOID NTAPI apc_kernel(PVOID apc, PVOID *normal, PVOID *ctx, PVOID *a1, PVOID *a2)
{
    UNREFERENCED_PARAMETER(apc);
    UNREFERENCED_PARAMETER(normal);
    UNREFERENCED_PARAMETER(a2);
    apc_runs += *(PULONG)*ctx == 7 && (ULONG_PTR)*a1 == 9;
}

static VOID NTAPI apc_normal(PVOID ctx, PVOID a1, PVOID a2)
{
    UNREFERENCED_PARAMETER(a2);
    apc_runs += *(PULONG)ctx == 7 && (ULONG_PTR)a1 == 9;
}

static ULONG check_apc(void)
{
    static UCHAR apc[0x58];
    static ULONG ctx = 7;
    KeInitializeApc(apc, KeGetCurrentThread(), 0, apc_kernel, NULL, apc_normal, KernelMode, &ctx);
    return KeInsertQueueApc(apc, (PVOID)9, NULL, 0) && apc_runs == 2;
}

static LIST_ENTRY csq_list;
static ULONG csq_cancelled;

static VOID NTAPI q_insert(PIO_CSQ q, PIRP irp)
{
    UNREFERENCED_PARAMETER(q);
    InsertTailList(&csq_list, &irp->Tail.Overlay.ListEntry);
}

static VOID NTAPI q_remove(PIO_CSQ q, PIRP irp)
{
    UNREFERENCED_PARAMETER(q);
    RemoveEntryList(&irp->Tail.Overlay.ListEntry);
}

static PIRP NTAPI q_peek(PIO_CSQ q, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(q);
    UNREFERENCED_PARAMETER(ctx);
    PLIST_ENTRY next = irp ? irp->Tail.Overlay.ListEntry.Flink : csq_list.Flink;
    return next == &csq_list ? NULL : CONTAINING_RECORD(next, IRP, Tail.Overlay.ListEntry);
}

static VOID NTAPI q_acquire(PIO_CSQ q, PKIRQL irql)
{
    UNREFERENCED_PARAMETER(q);
    *irql = 0;
}

static VOID NTAPI q_release(PIO_CSQ q, KIRQL irql)
{
    UNREFERENCED_PARAMETER(q);
    UNREFERENCED_PARAMETER(irql);
}

static VOID NTAPI q_complete(PIO_CSQ q, PIRP irp)
{
    UNREFERENCED_PARAMETER(q);
    UNREFERENCED_PARAMETER(irp);
    csq_cancelled++;
}

static ULONG check_csq(void)
{
    IO_CSQ q;
    IO_CSQ_IRP_CONTEXT ctx;
    InitializeListHead(&csq_list);
    PIRP a = IoAllocateIrp(1, FALSE), b = IoAllocateIrp(1, FALSE);
    if (!a || !b)
        return 0;
    IoSetNextIrpStackLocation(a);
    IoSetNextIrpStackLocation(b);
    ULONG ok = NT_SUCCESS(IoCsqInitialize(&q, q_insert, q_remove, q_peek, q_acquire, q_release, q_complete));
    IoCsqInsertIrp(&q, a, NULL);
    IoCsqInsertIrp(&q, b, &ctx);
    ok = ok && IoCsqRemoveNextIrp(&q, NULL) == a && a->CancelRoutine == NULL;
    ok = ok && IoCsqRemoveIrp(&q, &ctx) == b && IoCsqRemoveIrp(&q, &ctx) == NULL && IsListEmpty(&csq_list);
    IoCsqInsertIrp(&q, a, NULL);
    ok = ok && IoCancelIrp(a) && csq_cancelled == 1 && IsListEmpty(&csq_list) && !IoCsqRemoveNextIrp(&q, NULL);
    IoFreeIrp(a);
    IoFreeIrp(b);
    return ok;
}

typedef NTSTATUS(NTAPI *protect_fn)(HANDLE p, PVOID *base, PSIZE_T size, ULONG protect, PULONG old);
NTSYSAPI NTSTATUS NTAPI ZwQueryInformationThread(HANDLE t, THREADINFOCLASS cls, PVOID out, ULONG len, PULONG ret);

typedef struct { /* not in these headers */
    ULONG NameLength;
    WCHAR Name[1];
} KEY_NAME_INFO;

typedef struct {
    NTSTATUS ExitStatus;
    PVOID TebBaseAddress;
    CLIENT_ID ClientId;
    KAFFINITY AffinityMask;
    KPRIORITY Priority, BasePriority;
} THREAD_BASIC_INFO;

static ULONG check_registry(void)
{
    UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\Registry\\Machine\\Software\\SynthSysTest"),
                   value = RTL_CONSTANT_STRING(L"Answer");
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    HANDLE k;
    ULONG disp = 0, got = 0, answer = 42;
    UCHAR info[256];
    if (!NT_SUCCESS(ZwCreateKey(&k, KEY_ALL_ACCESS, &oa, 0, NULL, 0, &disp)))
        return 0;
    PKEY_BASIC_INFORMATION basic = (PKEY_BASIC_INFORMATION)info;
    ULONG ok = NT_SUCCESS(ZwQueryKey(k, KeyBasicInformation, info, sizeof(info), &got)) &&
               basic->NameLength == 24 && basic->Name[0] == 'S' && basic->Name[11] == 't';
    ok = ok && NT_SUCCESS(ZwSetValueKey(k, &value, 0, REG_DWORD, &answer, 4));
    PKEY_FULL_INFORMATION full = (PKEY_FULL_INFORMATION)info;
    ok = ok && NT_SUCCESS(ZwQueryKey(k, KeyFullInformation, info, sizeof(info), &got)) && full->SubKeys == 0 &&
         full->Values == 1;
    KEY_NAME_INFO *name = (KEY_NAME_INFO *)info;
    UNICODE_STRING named, machine = RTL_CONSTANT_STRING(L"\\REGISTRY\\MACHINE\\");
    ok = ok && NT_SUCCESS(ZwQueryKey(k, KeyNameInformation, info, sizeof(info), &got));
    named.Buffer = name->Name, named.Length = named.MaximumLength = (USHORT)name->NameLength;
    ok = ok && RtlPrefixUnicodeString(&machine, &named, TRUE) && NT_SUCCESS(ZwDeleteKey(k));
    ZwClose(k);
    return ok && !NT_SUCCESS(ZwOpenKey(&k, KEY_READ, &oa));
}

static ULONG check_thread_handles(void)
{
    THREAD_BASIC_INFO tbi;
    ULONG got = 0;
    ULONG ok = NT_SUCCESS(ZwQueryInformationThread(NtCurrentThread(), ThreadBasicInformation, &tbi, sizeof(tbi), &got)) &&
               tbi.ClientId.UniqueThread == PsGetCurrentThreadId() && tbi.ClientId.UniqueProcess == PsGetCurrentProcessId();
    CLIENT_ID cid = {NULL, PsGetCurrentThreadId()};
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    HANDLE t = NULL, copy = NULL;
    ok = ok && NT_SUCCESS(ZwOpenThread(&t, THREAD_ALL_ACCESS, &oa, &cid)) &&
         NT_SUCCESS(ZwDuplicateObject(NtCurrentProcess(), t, NtCurrentProcess(), &copy, 0, 0, DUPLICATE_SAME_ACCESS)) &&
         NT_SUCCESS(ZwQueryInformationThread(copy, ThreadBasicInformation, &tbi, sizeof(tbi), &got)) &&
         tbi.ClientId.UniqueThread == PsGetCurrentThreadId();
    if (copy)
        ZwClose(copy);
    if (t)
        ZwClose(t);
    return ok;
}

static ULONG check_queue(void)
{
    static KQUEUE q;
    static LIST_ENTRY a, b;
    LARGE_INTEGER now = {0};
    KeInitializeQueue(&q, 0);
    KeInsertQueue(&q, &a);
    KeInsertQueue(&q, &b);
    ULONG ok = KeReadStateQueue(&q) == 2 && KeRemoveQueue(&q, KernelMode, NULL) == &a &&
               KeRemoveQueue(&q, KernelMode, &now) == &b;
    return ok && KeRemoveQueue(&q, KernelMode, &now) == (PLIST_ENTRY)(ULONG_PTR)STATUS_TIMEOUT && !KeRundownQueue(&q);
}

static ULONG check_compression(void)
{
    static UCHAR text[10000], packed[12000], back[10000], noise[3000];
    static const char words[] = "Windows drivers on SynthOS, ";
    ULONG ws = 0, frag = 0, packed_size = 0, back_size = 0, seed = 12345;
    for (ULONG i = 0; i < sizeof(text); i++)
        text[i] = (UCHAR)words[i % (sizeof(words) - 1)];
    for (ULONG i = 0; i < sizeof(noise); i++) {
        seed = seed * 1103515245 + 12345;
        noise[i] = (UCHAR)(seed >> 16);
    }
    PVOID work = NULL;
    ULONG ok = NT_SUCCESS(RtlGetCompressionWorkSpaceSize(COMPRESSION_FORMAT_LZNT1, &ws, &frag)) &&
               (work = ExAllocatePoolWithTag(NonPagedPool, ws, TAG)) != NULL;
    ok = ok && NT_SUCCESS(RtlCompressBuffer(COMPRESSION_FORMAT_LZNT1, text, sizeof(text), packed, sizeof(packed), 4096,
                                            &packed_size, work)) &&
         packed_size < sizeof(text) / 4 &&
         NT_SUCCESS(RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, back, sizeof(back), packed, packed_size, &back_size)) &&
         back_size == sizeof(text) && RtlCompareMemory(back, text, sizeof(text)) == sizeof(text);
    ok = ok && NT_SUCCESS(RtlCompressBuffer(COMPRESSION_FORMAT_LZNT1, noise, sizeof(noise), packed, sizeof(packed),
                                            4096, &packed_size, work)) &&
         NT_SUCCESS(RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, back, sizeof(back), packed, packed_size, &back_size)) &&
         back_size == sizeof(noise) && RtlCompareMemory(back, noise, sizeof(noise)) == sizeof(noise);
    if (work)
        ExFreePoolWithTag(work, TAG);
    return ok && RtlCompressBuffer(3 /* COMPRESSION_FORMAT_XPRESS */, text, 16, packed, 64, 4096, &packed_size, NULL) ==
                     STATUS_UNSUPPORTED_COMPRESSION;
}

static ULONG check_protect(void)
{
    PVOID base = NULL;
    SIZE_T size = 4096;
    ULONG old = 0;
    if (!NT_SUCCESS(ZwAllocateVirtualMemory(NtCurrentProcess(), &base, 0, &size, MEM_COMMIT | MEM_RESERVE,
                                            PAGE_READWRITE)))
        return 0;
    PVOID at = base;
    SIZE_T n = 16;
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"ZwProtectVirtualMemory"); /* not in the import library */
    protect_fn ZwProtectVirtualMemory = (protect_fn)MmGetSystemRoutineAddress(&name);
    ULONG ok = ZwProtectVirtualMemory && NT_SUCCESS(ZwProtectVirtualMemory(NtCurrentProcess(), &at, &n, PAGE_READONLY, &old)) &&
               old == PAGE_READWRITE && at == base && n == 4096;
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T got = 0;
    ok = ok && NT_SUCCESS(ZwQueryVirtualMemory(NtCurrentProcess(), base, 0 /* MemoryBasicInformation */, &mbi, sizeof(mbi), &got)) &&
         mbi.Protect == PAGE_READONLY;
    size = 0;
    ZwFreeVirtualMemory(NtCurrentProcess(), &base, &size, MEM_RELEASE);
    return ok;
}

static void check_extra(PULONG r)
{
    r[0] = check_bitmap();
    r[1] = check_avl();
    r[2] = check_generic();
    r[3] = check_strings();
    r[4] = check_rundown();
    r[5] = check_event();
    r[6] = check_names();
    r[7] = check_threads();
    r[8] = check_copy();
    r[9] = check_cpus();
    r[10] = check_apc();
    r[11] = check_csq();
    r[12] = check_registry();
    r[13] = check_thread_handles();
    r[14] = check_queue();
    r[15] = check_compression();
    r[16] = check_protect();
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
        case IOCTL_FILES:
            if (out < 14 * sizeof(ULONG)) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            RtlZeroMemory(buf, 14 * sizeof(ULONG));
            check_files((PULONG)buf);
            info = 14 * sizeof(ULONG);
            break;
        case IOCTL_PROCESS: {
            ULONG64 in[2];
            if (s->Parameters.DeviceIoControl.InputBufferLength < sizeof(in) || out < 11 * sizeof(ULONG)) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            RtlCopyMemory(in, buf, sizeof(in));
            RtlZeroMemory(buf, 11 * sizeof(ULONG));
            check_process(in, (PULONG)buf);
            info = 11 * sizeof(ULONG);
            break;
        }
        case IOCTL_VM:
            if (out < 16) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            RtlZeroMemory(buf, 16);
            check_vm(buf);
            info = 16;
            break;
        case IOCTL_SEH:
            if (out < 12 * sizeof(ULONG)) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            RtlZeroMemory(buf, 12 * sizeof(ULONG));
            check_seh((PULONG)buf);
            info = 12 * sizeof(ULONG);
            break;
        case IOCTL_EXTRA:
            if (out < EXTRA_COUNT * sizeof(ULONG)) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            RtlZeroMemory(buf, EXTRA_COUNT * sizeof(ULONG));
            check_extra((PULONG)buf);
            info = EXTRA_COUNT * sizeof(ULONG);
            break;
        case IOCTL_VM_FREE:
            if (out < 4) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            *(PULONG)buf = vm_free();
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
    self_driver = drv;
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
