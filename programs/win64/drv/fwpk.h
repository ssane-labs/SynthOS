/* The Windows Filtering Platform types and calls a callout driver uses (the WDK's fwpsk.h, fwpmk.h and
   fwptypes.h, which mingw lacks), for the 64-bit layout, written out for synthwfp.c. Include after ntddk.h. */
#ifndef FWPK_H
#define FWPK_H

typedef struct {
    UINT32 size;
    UINT8 *data;
} FWP_BYTE_BLOB;

typedef struct {
    UINT32 type;
    union {
        UINT8 uint8;
        UINT16 uint16;
        UINT32 uint32;
        UINT64 *uint64;
        FWP_BYTE_BLOB *byteBlob;
        void *any;
    };
} FWP_VALUE0, FWP_CONDITION_VALUE0;

#define FWP_EMPTY 0
#define FWP_UINT8 1
#define FWP_UINT16 2
#define FWP_UINT32 3
#define FWP_UINT64 4
#define FWP_BYTE_BLOB_TYPE 12

#define FWP_ACTION_BLOCK 0x1001
#define FWP_ACTION_PERMIT 0x1002
#define FWP_ACTION_CALLOUT_TERMINATING 0x5003
#define FWP_ACTION_CONTINUE 0x2006
#define FWP_MATCH_EQUAL 0

#define FWPM_SESSION_FLAG_DYNAMIC 0x1
#define FWPM_FILTER_FLAG_PERMIT_IF_CALLOUT_UNREGISTERED 0x10
#define FWPS_RIGHT_ACTION_WRITE 0x1
#define FWPS_METADATA_FIELD_PROCESS_PATH 0x8
#define FWPS_METADATA_FIELD_PROCESS_ID 0x20
#define FWPM_SERVICE_RUNNING 3

typedef struct {
    wchar_t *name, *description;
} FWPM_DISPLAY_DATA0;

typedef struct {
    GUID sessionKey;
    FWPM_DISPLAY_DATA0 displayData;
    UINT32 flags, txnWaitTimeoutInMSec;
    ULONG processId;
    void *sid;
    wchar_t *username;
    BOOLEAN kernelMode;
} FWPM_SESSION0;

typedef struct {
    GUID subLayerKey;
    FWPM_DISPLAY_DATA0 displayData;
    UINT32 flags;
    GUID *providerKey;
    FWP_BYTE_BLOB providerData;
    UINT16 weight;
} FWPM_SUBLAYER0;

typedef struct {
    GUID calloutKey;
    FWPM_DISPLAY_DATA0 displayData;
    UINT32 flags;
    GUID *providerKey;
    FWP_BYTE_BLOB providerData;
    GUID applicableLayer;
    UINT32 calloutId;
} FWPM_CALLOUT0;

typedef struct {
    GUID fieldKey;
    UINT32 matchType;
    FWP_CONDITION_VALUE0 conditionValue;
} FWPM_FILTER_CONDITION0;

typedef struct {
    UINT32 type;
    GUID calloutKey;
} FWPM_ACTION0;

typedef struct {
    GUID filterKey;
    FWPM_DISPLAY_DATA0 displayData;
    UINT32 flags;
    GUID *providerKey;
    FWP_BYTE_BLOB providerData;
    GUID layerKey, subLayerKey;
    FWP_VALUE0 weight;
    UINT32 numFilterConditions;
    FWPM_FILTER_CONDITION0 *filterCondition;
    FWPM_ACTION0 action;
    union {
        UINT64 rawContext;
        GUID providerContextKey;
    };
    GUID *reserved;
    UINT64 filterId;
    FWP_VALUE0 effectiveWeight;
} FWPM_FILTER0;

typedef struct {
    FWP_VALUE0 value;
} FWPS_INCOMING_VALUE0;

typedef struct {
    UINT16 layerId;
    UINT32 valueCount;
    FWPS_INCOMING_VALUE0 *incomingValue;
} FWPS_INCOMING_VALUES0;

/* the first fields only: a driver reads those its currentMetadataValues names */
typedef struct {
    UINT32 currentMetadataValues, flags;
    UINT64 reserved;
    UINT32 discardModule, discardReason;
    UINT64 discardFilterId;
    UINT64 flowHandle;
    UINT32 ipHeaderSize, transportHeaderSize;
    FWP_BYTE_BLOB *processPath;
    UINT64 token;
    UINT64 processId;
} FWPS_INCOMING_METADATA_VALUES0;

typedef struct {
    UINT64 filterId;
    FWP_VALUE0 weight;
    UINT16 subLayerWeight, flags;
    UINT32 numFilterConditions;
    void *filterCondition;
    struct {
        UINT32 type, calloutId;
    } action;
    UINT64 context;
    void *providerContext;
} FWPS_FILTER1;

typedef struct {
    UINT32 actionType;
    UINT64 outContext, filterId;
    UINT32 rights, flags, reserved;
} FWPS_CLASSIFY_OUT0;

typedef void(NTAPI *FWPS_CALLOUT_CLASSIFY_FN1)(const FWPS_INCOMING_VALUES0 *in,
                                                const FWPS_INCOMING_METADATA_VALUES0 *meta, void *layer_data,
                                                const void *classify_context, const FWPS_FILTER1 *filter,
                                                UINT64 flow_context, FWPS_CLASSIFY_OUT0 *out);
typedef NTSTATUS(NTAPI *FWPS_CALLOUT_NOTIFY_FN1)(UINT32 type, const GUID *filter_key, FWPS_FILTER1 *filter);
typedef void(NTAPI *FWPS_CALLOUT_FLOW_DELETE_NOTIFY_FN0)(UINT16 layer, UINT32 callout_id, UINT64 flow_context);

typedef struct {
    GUID calloutKey;
    UINT32 flags;
    FWPS_CALLOUT_CLASSIFY_FN1 classifyFn;
    FWPS_CALLOUT_NOTIFY_FN1 notifyFn;
    FWPS_CALLOUT_FLOW_DELETE_NOTIFY_FN0 flowDeleteFn;
} FWPS_CALLOUT1;

#define FWPS_CALLOUT_NOTIFY_ADD_FILTER 0
#define FWPS_CALLOUT_NOTIFY_DELETE_FILTER 1
#define FWPS_LAYER_ALE_AUTH_CONNECT_V4 48
#define FWPS_FIELD_ALE_AUTH_CONNECT_V4_ALE_APP_ID 0
#define FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_PROTOCOL 5
#define FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_REMOTE_ADDRESS 6
#define FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_REMOTE_PORT 7
#define FWPS_FIELD_ALE_AUTH_CONNECT_V4_MAX 41

NTSTATUS NTAPI FwpsCalloutRegister1(void *device, const FWPS_CALLOUT1 *callout, UINT32 *id);
NTSTATUS NTAPI FwpsCalloutUnregisterById0(UINT32 id);
NTSTATUS NTAPI FwpsInjectionHandleCreate0(USHORT family, UINT32 flags, HANDLE *handle);
NTSTATUS NTAPI FwpsInjectionHandleDestroy0(HANDLE handle);
NTSTATUS NTAPI FwpmEngineOpen0(const wchar_t *server, UINT32 authn, void *identity, const FWPM_SESSION0 *session,
                               HANDLE *engine);
NTSTATUS NTAPI FwpmEngineClose0(HANDLE engine);
NTSTATUS NTAPI FwpmTransactionBegin0(HANDLE engine, UINT32 flags);
NTSTATUS NTAPI FwpmTransactionCommit0(HANDLE engine);
NTSTATUS NTAPI FwpmSubLayerAdd0(HANDLE engine, const FWPM_SUBLAYER0 *sublayer, void *sd);
NTSTATUS NTAPI FwpmCalloutAdd0(HANDLE engine, const FWPM_CALLOUT0 *callout, void *sd, UINT32 *id);
NTSTATUS NTAPI FwpmFilterAdd0(HANDLE engine, const FWPM_FILTER0 *filter, void *sd, UINT64 *id);
ULONG NTAPI FwpmBfeStateGet0(void);

#endif
