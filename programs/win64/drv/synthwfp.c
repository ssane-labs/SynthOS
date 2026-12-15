/* A Windows Filtering Platform callout driver for the driver host, as a firewall's or a parental control's: at
   load it registers a callout, adds it and a sublayer of its own through the kernel's management calls, and adds
   the filters that call it at the ALE connect layer, together with a filter on a second callout that it never
   registers. Its classify function blocks connections to port 47101, permits 47102 so that nothing lighter can
   change it, permits 47103 leaving the rest free to decide, blocks whatever a filter with the context 0xb10c
   sends it (a program's own filter may name this callout), and lets other connections through to the next
   filter. \\.\SynthWfp answers one IOCTL with what it saw. */
#include <ntddk.h>

#include "fwpk.h"

#define IOCTL_STATS CTL_CODE(FILE_DEVICE_NETWORK, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define CONTEXT_MINE 0x5157
#define CONTEXT_BLOCK 0xb10c

/* the callout this driver registers, the one it does not, and its sublayer */
static const GUID callout_key = {0x5a1e7701, 0x1111, 0x4000, {0x80, 0, 0, 0, 0, 0, 0, 1}};
static const GUID absent_key = {0x5a1e7701, 0x2222, 0x4000, {0x80, 0, 0, 0, 0, 0, 0, 2}};
static const GUID sublayer_key = {0x5a1e7701, 0x3333, 0x4000, {0x80, 0, 0, 0, 0, 0, 0, 3}};
static const GUID layer_connect = {0xc38d57d1, 0x05a7, 0x4c33, {0x90, 0x4f, 0x7f, 0xbc, 0xee, 0xe6, 0x0e, 0x82}};
static const GUID field_remote_port = {0xc35a604d, 0xd22b, 0x4e1a, {0x91, 0xb4, 0x68, 0xf6, 0x74, 0xee, 0x67, 0x4b}};

static UNICODE_STRING dev_name = RTL_CONSTANT_STRING(L"\\Device\\SynthWfp");
static UNICODE_STRING link_name = RTL_CONSTANT_STRING(L"\\DosDevices\\SynthWfp");

/* what DriverEntry got back and what the callout saw, for the test program (programs/win64/kwfp64.c) */
static struct {
    LONG bfe, inject, reg, reg_id, open, txn, sublayer, callout, callout_id, absent, filter, absent_filters, commit;
    LONG classified, adds, deletes, layer, count, protocol, remote_ip, remote_port, app, pid, rights, context,
        callout_seen, filter_id;
} st;

static HANDLE engine, injection;
static UINT32 reg_id;

static WCHAR lower(WCHAR c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static BOOLEAN same(const WCHAR *a, const WCHAR *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (lower(a[i]) != lower(b[i]))
            return FALSE;
    return TRUE;
}

static size_t wlen(const WCHAR *w)
{
    size_t n = 0;
    while (w[n])
        n++;
    return n;
}

/* a blob holding a terminated UTF-16 string */
static BOOLEAN ends_with(const FWP_BYTE_BLOB *b, const WCHAR *tail)
{
    size_t tl = wlen(tail);
    if (!b || !b->data || b->size < (tl + 1) * 2)
        return FALSE;
    const WCHAR *w = (const WCHAR *)b->data;
    size_t n = b->size / 2 - 1;
    return !w[n] && same(w + n - tl, tail, tl);
}

static BOOLEAN starts_with(const FWP_BYTE_BLOB *b, const WCHAR *head)
{
    size_t hl = wlen(head);
    return b && b->data && b->size >= (hl + 1) * 2 && same((const WCHAR *)b->data, head, hl);
}

static void NTAPI classify(const FWPS_INCOMING_VALUES0 *in, const FWPS_INCOMING_METADATA_VALUES0 *meta,
                           void *layer_data, const void *classify_context, const FWPS_FILTER1 *filter,
                           UINT64 flow_context, FWPS_CLASSIFY_OUT0 *out)
{
    UNREFERENCED_PARAMETER(layer_data);
    UNREFERENCED_PARAMETER(classify_context);
    UNREFERENCED_PARAMETER(flow_context);
    st.classified++;
    st.layer = in->layerId;
    st.count = in->valueCount;
    UINT16 port = in->incomingValue[FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_REMOTE_PORT].value.uint16;
    st.remote_port = port;
    st.protocol = in->incomingValue[FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_PROTOCOL].value.uint8;
    st.remote_ip = (LONG)in->incomingValue[FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_REMOTE_ADDRESS].value.uint32;
    /* the application id: "\\device\\harddiskvolumeN\\...\\kwfp64.exe", in UTF-16 with its terminator, and the
       process path in the metadata */
    const FWP_VALUE0 *app = &in->incomingValue[FWPS_FIELD_ALE_AUTH_CONNECT_V4_ALE_APP_ID].value;
    st.app = app->type == FWP_BYTE_BLOB_TYPE && ends_with(app->byteBlob, L"\\kwfp64.exe") &&
             starts_with(app->byteBlob, L"\\device\\harddiskvolume") &&
             (meta->currentMetadataValues & FWPS_METADATA_FIELD_PROCESS_PATH) &&
             ends_with(meta->processPath, L"\\kwfp64.exe");
    st.pid = (meta->currentMetadataValues & FWPS_METADATA_FIELD_PROCESS_ID) ? (LONG)meta->processId : -1;
    st.rights = out->rights;
    st.context = (LONG)filter->context;
    st.callout_seen = filter->action.calloutId == reg_id && filter->action.type == FWP_ACTION_CALLOUT_TERMINATING;
    st.filter_id = out->filterId == filter->filterId && filter->filterId != 0;
    if (!(out->rights & FWPS_RIGHT_ACTION_WRITE))
        return;
    if (filter->context == CONTEXT_BLOCK || port == 47101) {
        out->actionType = FWP_ACTION_BLOCK;
        out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
    } else if (port == 47102) {
        out->actionType = FWP_ACTION_PERMIT;
        out->rights &= ~FWPS_RIGHT_ACTION_WRITE;
    } else if (port == 47103) {
        out->actionType = FWP_ACTION_PERMIT;
    } else {
        out->actionType = FWP_ACTION_CONTINUE;
    }
}

static NTSTATUS NTAPI notify(UINT32 type, const GUID *key, FWPS_FILTER1 *filter)
{
    UNREFERENCED_PARAMETER(key);
    UNREFERENCED_PARAMETER(filter);
    if (type == FWPS_CALLOUT_NOTIFY_ADD_FILTER)
        st.adds++;
    else if (type == FWPS_CALLOUT_NOTIFY_DELETE_FILTER)
        st.deletes++;
    return STATUS_SUCCESS;
}

static NTSTATUS add_filter(const GUID *callout, UINT16 port, UINT32 flags, UINT64 context)
{
    FWPM_FILTER_CONDITION0 c = {0};
    c.fieldKey = field_remote_port;
    c.matchType = FWP_MATCH_EQUAL;
    c.conditionValue.type = FWP_UINT16;
    c.conditionValue.uint16 = port;
    FWPM_FILTER0 f = {0};
    f.displayData.name = L"Synth callout filter";
    f.flags = flags;
    f.layerKey = layer_connect;
    f.subLayerKey = sublayer_key;
    f.weight.type = FWP_EMPTY;
    f.numFilterConditions = port ? 1 : 0;
    f.filterCondition = port ? &c : NULL;
    f.action.type = FWP_ACTION_CALLOUT_TERMINATING;
    f.action.calloutKey = *callout;
    f.rawContext = context;
    UINT64 id = 0;
    return FwpmFilterAdd0(engine, &f, NULL, &id);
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
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    if (s->Parameters.DeviceIoControl.IoControlCode != IOCTL_STATS)
        return finish(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    if (s->Parameters.DeviceIoControl.OutputBufferLength < sizeof(st))
        return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
    RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, &st, sizeof(st));
    return finish(irp, STATUS_SUCCESS, sizeof(st));
}

/* as a callout driver must: its filters go with its dynamic session, then the callout */
static void on_unload(PDRIVER_OBJECT drv)
{
    if (engine)
        FwpmEngineClose0(engine);
    if (reg_id)
        FwpsCalloutUnregisterById0(reg_id);
    if (injection)
        FwpsInjectionHandleDestroy0(injection);
    IoDeleteSymbolicLink(&link_name);
    IoDeleteDevice(drv->DeviceObject);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING registry)
{
    UNREFERENCED_PARAMETER(registry);
    PDEVICE_OBJECT dev;
    NTSTATUS s = IoCreateDevice(drv, 0, &dev_name, FILE_DEVICE_NETWORK, 0, FALSE, &dev);
    if (!NT_SUCCESS(s))
        return s;
    s = IoCreateSymbolicLink(&link_name, &dev_name);
    if (!NT_SUCCESS(s)) {
        IoDeleteDevice(dev);
        return s;
    }
    drv->MajorFunction[IRP_MJ_CREATE] = on_create_close;
    drv->MajorFunction[IRP_MJ_CLOSE] = on_create_close;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = on_ioctl;
    drv->DriverUnload = on_unload;

    st.bfe = (LONG)FwpmBfeStateGet0();
    st.inject = FwpsInjectionHandleCreate0(2 /* AF_INET */, 0, &injection);
    /* registered before the management callout is added, as drivers usually do: both get the same id */
    FWPS_CALLOUT1 c = {0};
    c.calloutKey = callout_key;
    c.classifyFn = classify;
    c.notifyFn = notify;
    st.reg = FwpsCalloutRegister1(dev, &c, &reg_id);
    st.reg_id = (LONG)reg_id;

    FWPM_SESSION0 session = {0};
    session.flags = FWPM_SESSION_FLAG_DYNAMIC;
    st.open = FwpmEngineOpen0(NULL, 10 /* RPC_C_AUTHN_WINNT */, NULL, &session, &engine);
    st.txn = FwpmTransactionBegin0(engine, 0);
    FWPM_SUBLAYER0 sub = {0};
    sub.subLayerKey = sublayer_key;
    sub.displayData.name = L"Synth callout sublayer";
    sub.weight = 0x100;
    st.sublayer = FwpmSubLayerAdd0(engine, &sub, NULL);
    FWPM_CALLOUT0 mc = {0};
    mc.calloutKey = callout_key;
    mc.displayData.name = L"Synth callout";
    mc.applicableLayer = layer_connect;
    UINT32 id = 0;
    st.callout = FwpmCalloutAdd0(engine, &mc, NULL, &id);
    st.callout_id = id == reg_id;
    mc.calloutKey = absent_key;
    mc.displayData.name = L"Synth callout never registered";
    st.absent = FwpmCalloutAdd0(engine, &mc, NULL, NULL);
    /* every connection asks the callout; 47105 and 47106 ask the absent one first (a condition weighs) */
    st.filter = add_filter(&callout_key, 0, 0, CONTEXT_MINE);
    st.absent_filters = add_filter(&absent_key, 47105, 0, 0) |
                        add_filter(&absent_key, 47106, FWPM_FILTER_FLAG_PERMIT_IF_CALLOUT_UNREGISTERED, 0);
    st.commit = FwpmTransactionCommit0(engine);
    return STATUS_SUCCESS;
}
