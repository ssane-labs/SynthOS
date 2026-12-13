/* A test minifilter, built the way antivirus scanners and backup tools build theirs: it registers with
   fltmgr.sys, watches every open, write, rename, delete and close on the volume, refuses to open any file
   named blocked.txt, refuses writes to readonly.txt and the delete of keep.txt, counts the writes to each
   file in a stream context (shared by every open of that file), and talks to its program, kflt64.exe, through
   the communication port \SynthFltPort: the program asks for the counters, and before ask.txt is opened the
   filter asks the program, the way a scanner's service is asked "may this run?". The mingw headers have no
   fltKernel.h, so the few types used here are written out. */
#include <ntddk.h>

#define TAG 0x746c4653u /* "SFlt" */

typedef PVOID PFLT_FILTER, PFLT_PORT, PFLT_INSTANCE, PFLT_VOLUME, PFLT_CONTEXT;

typedef struct {
    ULONG IrpFlags;
    UCHAR MajorFunction, MinorFunction, OperationFlags, Reserved;
    PFILE_OBJECT TargetFileObject;
    PFLT_INSTANCE TargetInstance;
    union {
        struct {
            PVOID SecurityContext;
            ULONG Options;
            USHORT FileAttributes, ShareAccess;
        } Create;
        struct {
            ULONG Length, Key;
            LARGE_INTEGER ByteOffset;
            PVOID Buffer;
        } ReadWrite;
        struct {
            ULONG Length;
            ULONG FileInformationClass;
            PFILE_OBJECT ParentOfTarget;
            ULONG_PTR ReplaceIfExists;
            PVOID InfoBuffer;
        } SetFileInformation;
        ULONG_PTR Raw[6];
    } Parameters;
} FLT_IO_PARAMETER_BLOCK, *PFLT_IO_PARAMETER_BLOCK;

typedef struct {
    ULONG Flags;
    PETHREAD Thread;
    PFLT_IO_PARAMETER_BLOCK Iopb;
    IO_STATUS_BLOCK IoStatus;
    PVOID TagData;
    PVOID FilterContext[4];
    KPROCESSOR_MODE RequestorMode;
} FLT_CALLBACK_DATA, *PFLT_CALLBACK_DATA;

typedef struct {
    USHORT Size, TransactionContext;
    PFLT_FILTER Filter;
    PFLT_VOLUME Volume;
    PFLT_INSTANCE Instance;
    PFILE_OBJECT FileObject;
    PVOID Transaction;
} FLT_RELATED_OBJECTS, *PCFLT_RELATED_OBJECTS;

typedef ULONG(NTAPI *pre_fn)(PFLT_CALLBACK_DATA, PCFLT_RELATED_OBJECTS, PVOID *);
typedef ULONG(NTAPI *post_fn)(PFLT_CALLBACK_DATA, PCFLT_RELATED_OBJECTS, PVOID, ULONG);

typedef struct {
    UCHAR MajorFunction;
    ULONG Flags;
    pre_fn PreOperation;
    post_fn PostOperation;
    PVOID Reserved1;
} FLT_OPERATION_REGISTRATION;

typedef struct {
    USHORT ContextType, Flags;
    PVOID ContextCleanupCallback;
    SIZE_T Size;
    ULONG PoolTag;
    PVOID ContextAllocateCallback, ContextFreeCallback, Reserved1;
} FLT_CONTEXT_REGISTRATION;

typedef struct {
    USHORT Size, Version;
    ULONG Flags;
    const FLT_CONTEXT_REGISTRATION *ContextRegistration;
    const FLT_OPERATION_REGISTRATION *OperationRegistration;
    NTSTATUS(NTAPI *FilterUnloadCallback)(ULONG);
    PVOID InstanceSetupCallback, InstanceQueryTeardownCallback, InstanceTeardownStartCallback,
        InstanceTeardownCompleteCallback, GenerateFileNameCallback, NormalizeNameComponentCallback,
        NormalizeContextCleanupCallback, TransactionNotificationCallback, NormalizeNameComponentExCallback,
        SectionNotificationCallback;
} FLT_REGISTRATION;

typedef struct {
    USHORT Size, NamesParsed;
    ULONG Format;
    UNICODE_STRING Name, Volume, Share, Extension, Stream, FinalComponent, ParentDir;
} FLT_FILE_NAME_INFORMATION, *PFLT_FILE_NAME_INFORMATION;

typedef NTSTATUS(NTAPI *connect_fn)(PFLT_PORT, PVOID, PVOID, ULONG, PVOID *);
typedef VOID(NTAPI *disconnect_fn)(PVOID);
typedef NTSTATUS(NTAPI *message_fn)(PVOID, PVOID, ULONG, PVOID, ULONG, PULONG);

#define FLT_PREOP_SUCCESS_WITH_CALLBACK 0
#define FLT_PREOP_SUCCESS_NO_CALLBACK 1
#define FLT_PREOP_COMPLETE 4
#define FLT_POSTOP_FINISHED_PROCESSING 0
#define FLT_FILE_NAME_NORMALIZED 0x01
#define FLT_FILE_NAME_OPENED 0x02
#define FLT_FILE_NAME_QUERY_DEFAULT 0x0100
#define FLT_STREAM_CONTEXT 0x0008
#define FLT_CONTEXT_END 0xffff
#define IRP_MJ_OPERATION_END 0x80
#define FLT_PORT_ALL_ACCESS 0x001f0001
#define FLTFL_POST_OPERATION_DRAINING 0x1

NTSTATUS NTAPI FltRegisterFilter(PDRIVER_OBJECT, const FLT_REGISTRATION *, PFLT_FILTER *);
NTSTATUS NTAPI FltStartFiltering(PFLT_FILTER);
VOID NTAPI FltUnregisterFilter(PFLT_FILTER);
NTSTATUS NTAPI FltGetFileNameInformation(PFLT_CALLBACK_DATA, ULONG, PFLT_FILE_NAME_INFORMATION *);
NTSTATUS NTAPI FltGetDestinationFileNameInformation(PFLT_INSTANCE, PFILE_OBJECT, HANDLE, PWSTR, ULONG, ULONG,
                                                    PFLT_FILE_NAME_INFORMATION *);
NTSTATUS NTAPI FltParseFileNameInformation(PFLT_FILE_NAME_INFORMATION);
VOID NTAPI FltReleaseFileNameInformation(PFLT_FILE_NAME_INFORMATION);
NTSTATUS NTAPI FltAllocateContext(PFLT_FILTER, USHORT, SIZE_T, POOL_TYPE, PFLT_CONTEXT *);
NTSTATUS NTAPI FltSetStreamContext(PFLT_INSTANCE, PFILE_OBJECT, ULONG, PFLT_CONTEXT, PFLT_CONTEXT *);
NTSTATUS NTAPI FltGetStreamContext(PFLT_INSTANCE, PFILE_OBJECT, PFLT_CONTEXT *);
VOID NTAPI FltReleaseContext(PFLT_CONTEXT);
NTSTATUS NTAPI FltBuildDefaultSecurityDescriptor(PSECURITY_DESCRIPTOR *, ACCESS_MASK);
VOID NTAPI FltFreeSecurityDescriptor(PSECURITY_DESCRIPTOR);
NTSTATUS NTAPI FltCreateCommunicationPort(PFLT_FILTER, PFLT_PORT *, POBJECT_ATTRIBUTES, PVOID, connect_fn,
                                          disconnect_fn, message_fn, LONG);
VOID NTAPI FltCloseCommunicationPort(PFLT_PORT);
VOID NTAPI FltCloseClientPort(PFLT_FILTER, PFLT_PORT *);
NTSTATUS NTAPI FltSendMessage(PFLT_FILTER, PFLT_PORT *, PVOID, ULONG, PVOID, PULONG, PLARGE_INTEGER);
ULONG NTAPI FltGetRequestorProcessId(PFLT_CALLBACK_DATA);

typedef struct {
    LONG writes;
} STREAM_CTX;

enum {
    C_CREATES,
    C_WRITES,
    C_RENAMES,
    C_DELETES,
    C_BLOCKED,
    C_STREAM_WRITES,
    C_RENAMED_TO,
    C_CLEANUPS,
    C_ASKED,
    C_ASK_DENIED,
    C_CONNECTS,
    C_PIDS,
    C_COUNT
};

static PFLT_FILTER filter;
static PFLT_PORT server_port, client_port;
static LONG counters[C_COUNT];
static ULONG client_pid;

static BOOLEAN name_is(PFLT_CALLBACK_DATA data, const WCHAR *want, BOOLEAN destination)
{
    PFLT_FILE_NAME_INFORMATION info = NULL;
    NTSTATUS st;
    if (destination) {
        PFLT_IO_PARAMETER_BLOCK p = data->Iopb;
        const UCHAR *rename = p->Parameters.SetFileInformation.InfoBuffer;
        st = FltGetDestinationFileNameInformation(
            p->TargetInstance, p->TargetFileObject, NULL, (PWSTR)(rename + 0x14),
            *(const ULONG *)(rename + 0x10), FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT, &info);
    } else
        st = FltGetFileNameInformation(data, FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT, &info);
    if (!NT_SUCCESS(st))
        return FALSE;
    BOOLEAN same = FALSE;
    if (NT_SUCCESS(FltParseFileNameInformation(info))) {
        UNICODE_STRING w;
        RtlInitUnicodeString(&w, want);
        same = RtlEqualUnicodeString(&info->FinalComponent, &w, TRUE);
    }
    FltReleaseFileNameInformation(info);
    return same;
}

static ULONG NTAPI pre_create(PFLT_CALLBACK_DATA data, PCFLT_RELATED_OBJECTS objs, PVOID *ctx)
{
    (void)objs, (void)ctx;
    InterlockedIncrement(&counters[C_CREATES]);
    if (FltGetRequestorProcessId(data) == client_pid && client_pid)
        InterlockedIncrement(&counters[C_PIDS]);
    if (name_is(data, L"blocked.txt", FALSE)) {
        InterlockedIncrement(&counters[C_BLOCKED]);
        data->IoStatus.Status = STATUS_ACCESS_DENIED;
        data->IoStatus.Information = 0;
        return FLT_PREOP_COMPLETE;
    }
    if (client_port && name_is(data, L"ask.txt", FALSE)) { /* the scanner's service decides */
        ULONG verdict = 0, len = sizeof(verdict);
        LARGE_INTEGER timeout;
        timeout.QuadPart = -10LL * 1000 * 1000 * 10; /* 10 s */
        static const WCHAR question[] = L"ask.txt";
        NTSTATUS st =
            FltSendMessage(filter, &client_port, (PVOID)question, sizeof(question), &verdict, &len, &timeout);
        if (st == STATUS_SUCCESS)
            InterlockedIncrement(&counters[C_ASKED]);
        if (st == STATUS_SUCCESS && verdict == 1) {
            InterlockedIncrement(&counters[C_ASK_DENIED]);
            data->IoStatus.Status = STATUS_ACCESS_DENIED;
            return FLT_PREOP_COMPLETE;
        }
    }
    return FLT_PREOP_SUCCESS_NO_CALLBACK;
}

static ULONG NTAPI pre_write(PFLT_CALLBACK_DATA data, PCFLT_RELATED_OBJECTS objs, PVOID *ctx)
{
    (void)objs, (void)ctx;
    if (name_is(data, L"readonly.txt", FALSE)) {
        data->IoStatus.Status = STATUS_ACCESS_DENIED;
        return FLT_PREOP_COMPLETE;
    }
    return FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

static ULONG NTAPI post_write(PFLT_CALLBACK_DATA data, PCFLT_RELATED_OBJECTS objs, PVOID ctx, ULONG flags)
{
    (void)ctx;
    if ((flags & FLTFL_POST_OPERATION_DRAINING) || !NT_SUCCESS(data->IoStatus.Status))
        return FLT_POSTOP_FINISHED_PROCESSING;
    InterlockedIncrement(&counters[C_WRITES]);
    STREAM_CTX *sc = NULL;
    if (!NT_SUCCESS(FltGetStreamContext(objs->Instance, objs->FileObject, (PFLT_CONTEXT *)&sc))) {
        if (!NT_SUCCESS(
                FltAllocateContext(filter, FLT_STREAM_CONTEXT, sizeof(*sc), PagedPool, (PFLT_CONTEXT *)&sc)))
            return FLT_POSTOP_FINISHED_PROCESSING;
        sc->writes = 0;
        STREAM_CTX *old = NULL;
        NTSTATUS st = FltSetStreamContext(objs->Instance, objs->FileObject, 0, sc, (PFLT_CONTEXT *)&old);
        if (!NT_SUCCESS(st)) {
            FltReleaseContext(sc);
            if (!old)
                return FLT_POSTOP_FINISHED_PROCESSING;
            sc = old;
        }
    }
    LONG n = InterlockedIncrement(&sc->writes);
    if (n > counters[C_STREAM_WRITES])
        counters[C_STREAM_WRITES] = n;
    FltReleaseContext(sc);
    return FLT_POSTOP_FINISHED_PROCESSING;
}

static ULONG NTAPI pre_setinfo(PFLT_CALLBACK_DATA data, PCFLT_RELATED_OBJECTS objs, PVOID *ctx)
{
    (void)objs, (void)ctx;
    ULONG cls = data->Iopb->Parameters.SetFileInformation.FileInformationClass;
    const UCHAR *buf = data->Iopb->Parameters.SetFileInformation.InfoBuffer;
    if ((cls == 13 || cls == 64) && buf && (buf[0] & 1) && name_is(data, L"keep.txt", FALSE)) {
        data->IoStatus.Status = STATUS_ACCESS_DENIED;
        return FLT_PREOP_COMPLETE;
    }
    if (cls == 10 && buf && name_is(data, L"renamed.txt", TRUE))
        InterlockedIncrement(&counters[C_RENAMED_TO]);
    return FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

static ULONG NTAPI post_setinfo(PFLT_CALLBACK_DATA data, PCFLT_RELATED_OBJECTS objs, PVOID ctx, ULONG flags)
{
    (void)objs, (void)ctx, (void)flags;
    if (!NT_SUCCESS(data->IoStatus.Status))
        return FLT_POSTOP_FINISHED_PROCESSING;
    ULONG cls = data->Iopb->Parameters.SetFileInformation.FileInformationClass;
    if (cls == 10)
        InterlockedIncrement(&counters[C_RENAMES]);
    else if (cls == 13 || cls == 64)
        InterlockedIncrement(&counters[C_DELETES]);
    return FLT_POSTOP_FINISHED_PROCESSING;
}

static ULONG NTAPI pre_cleanup(PFLT_CALLBACK_DATA data, PCFLT_RELATED_OBJECTS objs, PVOID *ctx)
{
    (void)data, (void)objs, (void)ctx;
    InterlockedIncrement(&counters[C_CLEANUPS]);
    return FLT_PREOP_SUCCESS_NO_CALLBACK;
}

static NTSTATUS NTAPI port_connect(PFLT_PORT client, PVOID server_cookie, PVOID context, ULONG size,
                                   PVOID *cookie)
{
    (void)server_cookie;
    client_port = client;
    client_pid = (ULONG)(ULONG_PTR)PsGetCurrentProcessId();
    *cookie = NULL;
    InterlockedIncrement(&counters[C_CONNECTS]);
    return size == 4 && *(const ULONG *)context == 0x5eedf17u ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;
}

static VOID NTAPI port_disconnect(PVOID cookie)
{
    (void)cookie;
    FltCloseClientPort(filter, &client_port);
    client_pid = 0;
}

static NTSTATUS NTAPI port_message(PVOID cookie, PVOID in, ULONG in_len, PVOID out, ULONG out_len, PULONG ret)
{
    (void)cookie, (void)in, (void)in_len;
    *ret = 0;
    if (!out || out_len < sizeof(counters))
        return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(out, counters, sizeof(counters));
    *ret = sizeof(counters);
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI unload(ULONG flags)
{
    (void)flags;
    FltCloseCommunicationPort(server_port);
    FltUnregisterFilter(filter);
    return STATUS_SUCCESS;
}

static const FLT_CONTEXT_REGISTRATION contexts[] = {
    {FLT_STREAM_CONTEXT, 0, NULL, sizeof(STREAM_CTX), TAG, NULL, NULL, NULL},
    {FLT_CONTEXT_END, 0, NULL, 0, 0, NULL, NULL, NULL},
};

static const FLT_OPERATION_REGISTRATION ops[] = {
    {IRP_MJ_CREATE, 0, pre_create, NULL, NULL},
    {IRP_MJ_WRITE, 0, pre_write, post_write, NULL},
    {IRP_MJ_SET_INFORMATION, 0, pre_setinfo, post_setinfo, NULL},
    {IRP_MJ_CLEANUP, 0, pre_cleanup, NULL, NULL},
    {IRP_MJ_OPERATION_END, 0, NULL, NULL, NULL},
};

static const FLT_REGISTRATION registration = {
    sizeof(FLT_REGISTRATION),
    0x0203,
    0,
    contexts,
    ops,
    unload,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    (void)path;
    NTSTATUS st = FltRegisterFilter(driver, &registration, &filter);
    if (!NT_SUCCESS(st))
        return st;
    PSECURITY_DESCRIPTOR sd = NULL;
    st = FltBuildDefaultSecurityDescriptor(&sd, FLT_PORT_ALL_ACCESS);
    if (NT_SUCCESS(st)) {
        UNICODE_STRING name;
        OBJECT_ATTRIBUTES oa;
        RtlInitUnicodeString(&name, L"\\SynthFltPort");
        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, sd);
        st = FltCreateCommunicationPort(filter, &server_port, &oa, NULL, port_connect, port_disconnect,
                                        port_message, 1);
        FltFreeSecurityDescriptor(sd);
    }
    if (NT_SUCCESS(st))
        st = FltStartFiltering(filter);
    if (!NT_SUCCESS(st)) {
        if (server_port)
            FltCloseCommunicationPort(server_port);
        FltUnregisterFilter(filter);
    }
    return st;
}
