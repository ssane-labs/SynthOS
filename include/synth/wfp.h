#ifndef SYNTH_WFP_H
#define SYNTH_WFP_H

#include <synth/types.h>

/* The Windows Filtering Platform's engine (kernel/net/wfp.c): the providers, sublayers, filters and callouts that
   firewalls and VPN clients add through fwpuclnt.dll (kernel/win32/wfp.c), and the classification the Windows
   socket layer asks of it before a program connects, listens or accepts. Every structure here has fixed-size
   fields only, because the Windows layer (x32 code) passes them to the 64-bit kernel as they are. GUIDs are kept
   as their 16 bytes in Windows order; addresses and ports in host order, as WFP gives them. */

#define WFP_MAX_CONDS 8
#define WFP_TEXT 160

/* the errors the engine returns: FWP_E_* codes, so fwpuclnt.dll returns them unchanged */
#define WFP_OK 0u
#define WFP_E_CALLOUT_NOT_FOUND 0x80320001u
#define WFP_E_FILTER_NOT_FOUND 0x80320003u
#define WFP_E_PROVIDER_NOT_FOUND 0x80320005u
#define WFP_E_SUBLAYER_NOT_FOUND 0x80320007u
#define WFP_E_NOT_FOUND 0x80320008u
#define WFP_E_ALREADY_EXISTS 0x80320009u
#define WFP_E_IN_USE 0x8032000au
#define WFP_E_DYNAMIC_SESSION_IN_PROGRESS 0x8032000bu
#define WFP_E_NO_TXN_IN_PROGRESS 0x8032000du
#define WFP_E_TXN_IN_PROGRESS 0x8032000eu
#define WFP_E_TOO_MANY_FILTERS 0x80320014u
#define WFP_E_INVALID_ACTION_TYPE 0x80320024u
#define WFP_E_INVALID_WEIGHT 0x80320025u
#define WFP_E_MATCH_TYPE_MISMATCH 0x80320026u
#define WFP_E_TYPE_MISMATCH 0x80320027u
#define WFP_E_OUT_OF_BOUNDS 0x80320028u
#define WFP_E_INVALID_PARAMETER 0x80320035u
#define WFP_E_OUTOFMEMORY 0x8007000eu

/* FWP_DATA_TYPE values the engine keeps */
enum {
    WFP_EMPTY = 0,
    WFP_UINT8 = 1,
    WFP_UINT16 = 2,
    WFP_UINT32 = 3,
    WFP_UINT64 = 4,
    WFP_BYTE_ARRAY16 = 11,
    WFP_BYTE_BLOB = 12,
    WFP_SID = 13,
    WFP_SECURITY_DESCRIPTOR = 14,
    WFP_V4_ADDR_MASK = 0x100,
    WFP_V6_ADDR_MASK = 0x101,
    WFP_RANGE = 0x102,
};

/* FWP_ACTION_TYPE values */
enum {
    WFP_ACTION_BLOCK = 0x1001,
    WFP_ACTION_PERMIT = 0x1002,
    WFP_ACTION_CALLOUT_TERMINATING = 0x5003,
    WFP_ACTION_CALLOUT_INSPECTION = 0x6004,
    WFP_ACTION_CALLOUT_UNKNOWN = 0x4005,
    WFP_ACTION_CONTINUE = 0x2006,
};

/* FWPM_FILTER_FLAG_* */
enum {
    WFP_FILTER_PERSISTENT = 0x1,
    WFP_FILTER_BOOTTIME = 0x2,
    WFP_FILTER_CLEAR_ACTION_RIGHT = 0x8,
    WFP_FILTER_PERMIT_IF_CALLOUT_UNREGISTERED = 0x10,
    WFP_FILTER_DISABLED = 0x20,
};

#define WFP_SESSION_DYNAMIC 0x1u

/* one filter condition: the field it tests, how, and the value. Numbers are in lo (a range's bounds in lo and
   hi, an address and mask in lo and hi); a byte blob (an application id) is in text as lower-case UTF-8, a
   16-byte array or IPv6 address in its first 16 bytes. range_type is the type of a range's bounds. */
struct wfp_cond {
    uint8_t field[16];
    uint32_t match, type, range_type, size;
    uint64_t lo, hi;
    char text[WFP_TEXT];
};

struct wfp_filter {
    uint8_t key[16], layer[16], sublayer[16], provider[16], callout[16];
    uint64_t id, weight;     /* the engine's id and the effective weight it gave the filter */
    uint64_t weight_value;   /* the weight as the program gave it, of type weight_type */
    uint64_t context;        /* the filter's rawContext, which the engine hands to callouts */
    uint32_t weight_type, flags, action, nconds, has_provider, reserved;
    char name[64], desc[64];
    struct wfp_cond conds[WFP_MAX_CONDS];
};

/* a provider, sublayer or callout */
struct wfp_object {
    uint8_t key[16], provider[16], layer[16];
    uint32_t flags, weight, id, has_provider;
    char name[64], desc[64], service[64];
};

/* what a connection looks like at an ALE layer */
struct wfp_values {
    uint8_t layer[16];
    uint32_t local_ip, remote_ip, local_port, remote_port, protocol, flags;
    uint32_t pid;       /* the program's process id */
    char app[WFP_TEXT]; /* the program's application id, lower case, "" when unknown */
};

/* the layers and fields the Windows layer asks about */
extern const uint8_t WFP_LAYER_ALE_AUTH_CONNECT_V4[16], WFP_LAYER_ALE_AUTH_RECV_ACCEPT_V4[16],
    WFP_LAYER_ALE_AUTH_LISTEN_V4[16];

uint32_t wfp_session_open(uint32_t flags);
void wfp_session_close(uint32_t session);
uint32_t wfp_txn_begin(uint32_t session);
uint32_t wfp_txn_commit(uint32_t session);
uint32_t wfp_txn_abort(uint32_t session);

uint32_t wfp_provider_add(uint32_t session, const struct wfp_object *p);
uint32_t wfp_provider_delete(uint32_t session, const uint8_t *key);
uint32_t wfp_provider_get(const uint8_t *key, struct wfp_object *out);
uint32_t wfp_sublayer_add(uint32_t session, const struct wfp_object *s);
uint32_t wfp_sublayer_delete(uint32_t session, const uint8_t *key);
uint32_t wfp_sublayer_get(const uint8_t *key, struct wfp_object *out);
uint32_t wfp_callout_add(uint32_t session, struct wfp_object *c); /* sets c->id */
uint32_t wfp_callout_delete(uint32_t session, const uint8_t *key, uint32_t id);
uint32_t wfp_callout_get(const uint8_t *key, uint32_t id, struct wfp_object *out);

uint32_t wfp_filter_add(uint32_t session, struct wfp_filter *f); /* sets f->id, f->weight and a missing key */
uint32_t wfp_filter_delete(uint32_t session, const uint8_t *key, uint64_t id); /* by key, or by id if key is NULL */
uint32_t wfp_filter_get(const uint8_t *key, uint64_t id, struct wfp_filter *out);
int wfp_filter_next(int at, struct wfp_filter *out); /* the filter after slot at (start at -1); -1 at the end */

/* kernel callouts (fwpkclnt.sys in the driver host, 64-bit kernel only): a driver's classify function answers for
   each filter whose action names its callout, and its notify function hears of each such filter added (0) or
   deleted (1); a nonzero answer to an add refuses the filter with that status. The callout's id is shared with
   the management object of the same key, whichever comes first. */
struct wfp_classify {
    uint32_t action; /* in WFP_ACTION_CONTINUE; out BLOCK, PERMIT or CONTINUE */
    bool hard;       /* out: the callout took away the right of lower-weight filters to change it */
};
typedef void (*wfp_classify_fn)(void *ctx, const struct wfp_values *v, const struct wfp_filter *f,
                                struct wfp_classify *out);
typedef uint32_t (*wfp_notify_fn)(void *ctx, int type, const struct wfp_filter *f);
uint32_t wfp_callout_register(const uint8_t *key, wfp_classify_fn classify, wfp_notify_fn notify, void *ctx,
                              uint32_t *id);
uint32_t wfp_callout_unregister(const uint8_t *key, uint32_t id); /* by key, or by id if key is NULL */

/* the decision at an ALE layer: true to block; *by is the filter that decided (0 when none did) */
bool wfp_blocks(const struct wfp_values *v, uint64_t *by);

#endif
