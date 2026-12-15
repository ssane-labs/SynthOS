/* The Windows Filtering Platform's engine. Programs add providers, sublayers, filters and callouts through
   fwpuclnt.dll; the Windows socket layer asks wfp_blocks before a program connects, listens or accepts.

   Arbitration follows Windows: in each sublayer the matching filter of highest weight that decides (block,
   permit, or a terminating callout) gives that sublayer's answer; sublayers are asked from the heaviest down, a
   block ends it, and so does a permit that clears the action right (a "hard" permit); a soft permit lets lighter
   sublayers still block. Conditions on the same field are alternatives, conditions on different fields must all
   hold. A filter whose condition tests a field the layer does not give does not apply.

   Objects added in a dynamic session go when the session closes; objects added inside a transaction go if it is
   aborted. Nothing is written to disk yet: persistent filters last until the machine restarts. */

#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/wfp.h>

#define MAX_PROVIDERS 32
#define MAX_SUBLAYERS 64
#define MAX_CALLOUTS 64
#define MAX_FILTERS 512
#define MAX_SESSIONS 64

#define G(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7)                                                                 \
    {(uint8_t)(a), (uint8_t)((a) >> 8), (uint8_t)((a) >> 16), (uint8_t)((a) >> 24), (uint8_t)(b),                 \
     (uint8_t)((b) >> 8), (uint8_t)(c), (uint8_t)((c) >> 8), d0, d1, d2, d3, d4, d5, d6, d7}

const uint8_t WFP_LAYER_ALE_AUTH_CONNECT_V4[16] =
    G(0xc38d57d1, 0x05a7, 0x4c33, 0x90, 0x4f, 0x7f, 0xbc, 0xee, 0xe6, 0x0e, 0x82);
const uint8_t WFP_LAYER_ALE_AUTH_RECV_ACCEPT_V4[16] =
    G(0xe1cd9fe7, 0xf4b5, 0x4273, 0x96, 0xc0, 0x59, 0x2e, 0x48, 0x7b, 0x86, 0x50);
const uint8_t WFP_LAYER_ALE_AUTH_LISTEN_V4[16] =
    G(0x88bb5dad, 0x76d7, 0x4227, 0x9c, 0x71, 0xdf, 0x0a, 0x3e, 0xd7, 0xbe, 0x7e);

static const uint8_t SUBLAYER_UNIVERSAL[16] =
    G(0xeebecc03, 0xced4, 0x4380, 0x81, 0x9a, 0x27, 0x34, 0x39, 0x7b, 0x2b, 0x74);

/* the fields a connection at an ALE layer gives */
enum field { F_NONE, F_LOCAL_IP, F_REMOTE_IP, F_LOCAL_PORT, F_REMOTE_PORT, F_PROTOCOL, F_APP, F_FLAGS };

static const struct {
    uint8_t guid[16];
    enum field f;
} fields[] = {
    {G(0xd9ee00de, 0xc1ef, 0x4617, 0xbf, 0xe3, 0xff, 0xd8, 0xf5, 0xa0, 0x89, 0x57), F_LOCAL_IP},
    {G(0xb235ae9a, 0x1d64, 0x49b8, 0xa4, 0x4c, 0x5f, 0xf3, 0xd9, 0x09, 0x50, 0x45), F_REMOTE_IP},
    {G(0x0c1ba1af, 0x5765, 0x453f, 0xaf, 0x22, 0xa8, 0xf7, 0x91, 0xac, 0x77, 0x5b), F_LOCAL_PORT},
    {G(0xc35a604d, 0xd22b, 0x4e1a, 0x91, 0xb4, 0x68, 0xf6, 0x74, 0xee, 0x67, 0x4b), F_REMOTE_PORT},
    {G(0x3971ef2b, 0x623e, 0x4f9a, 0x8c, 0xb1, 0x6e, 0x79, 0xb8, 0x06, 0xb9, 0xa7), F_PROTOCOL},
    {G(0xd78e1e87, 0x8644, 0x4ea5, 0x94, 0x37, 0xd8, 0x09, 0xec, 0xef, 0xc9, 0x71), F_APP},
    {G(0x632ce23b, 0x5167, 0x435c, 0x86, 0xd7, 0xe9, 0x03, 0x68, 0x4a, 0xa8, 0x0c), F_FLAGS},
};

struct owner {
    uint32_t session; /* the dynamic session that added it, 0 if it outlives its session */
    uint32_t txn;     /* the session whose open transaction added it */
};

/* providers, sublayers and callouts, each allocated when added, so an engine nobody uses costs little (the 32-bit
   kernel must stay small) */
struct obj {
    struct owner o;
    struct wfp_object v;
};

static struct obj universal = {{0, 0},
                               {.key = G(0xeebecc03, 0xced4, 0x4380, 0x81, 0x9a, 0x27, 0x34, 0x39, 0x7b, 0x2b, 0x74),
                                .name = "WFP Built-in Universal Sublayer"}};

static struct obj *provs[MAX_PROVIDERS];
static struct obj *subs[MAX_SUBLAYERS] = {&universal};
static struct obj *calls[MAX_CALLOUTS];

/* filters are large (their conditions hold application paths), so each is allocated when added */
static struct filt {
    bool used;
    struct owner o;
    struct wfp_filter v;
} *filts[MAX_FILTERS];

static struct sess {
    bool used, dynamic, txn;
} sessions[MAX_SESSIONS];

static uint64_t next_filter_id = 0x10000;
static uint32_t next_callout_id = 0x100;

static bool zero_key(const uint8_t *k)
{
    for (int i = 0; i < 16; i++)
        if (k[i])
            return false;
    return true;
}

static bool same(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, 16) == 0;
}

static struct sess *session_of(uint32_t s)
{
    return s && s <= MAX_SESSIONS && sessions[s - 1].used ? &sessions[s - 1] : NULL;
}

static uint32_t owned(uint32_t s, uint32_t flags, struct owner *o)
{
    struct sess *ss = session_of(s);
    if (!ss)
        return WFP_E_INVALID_PARAMETER;
    if (ss->dynamic && (flags & WFP_FILTER_PERSISTENT))
        return WFP_E_DYNAMIC_SESSION_IN_PROGRESS;
    *o = (struct owner){ss->dynamic ? s : 0, ss->txn ? s : 0};
    return WFP_OK;
}

uint32_t wfp_session_open(uint32_t flags)
{
    for (uint32_t i = 0; i < MAX_SESSIONS; i++)
        if (!sessions[i].used) {
            sessions[i] = (struct sess){true, (flags & WFP_SESSION_DYNAMIC) != 0, false};
            return i + 1;
        }
    return 0;
}

static void free_obj(struct obj **at)
{
    if (*at != &universal)
        kfree(*at);
    *at = NULL;
}

/* a new object in the first free slot of arr */
static uint32_t add_obj(struct obj **arr, int n, struct owner o, const struct wfp_object *v)
{
    for (int i = 0; i < n; i++)
        if (!arr[i]) {
            if (!(arr[i] = kzalloc(sizeof(struct obj))))
                return WFP_E_OUTOFMEMORY;
            *arr[i] = (struct obj){o, *v};
            return WFP_OK;
        }
    return WFP_E_OUTOFMEMORY;
}

/* the slot that holds o */
static struct obj **slot_of(struct obj **arr, int n, const struct obj *o)
{
    for (int i = 0; i < n; i++)
        if (arr[i] == o)
            return &arr[i];
    return NULL;
}

/* a kernel driver's callout: the functions it registered for its key */
static struct reg {
    uint8_t key[16];
    uint32_t id;
    wfp_classify_fn classify;
    wfp_notify_fn notify;
    void *ctx;
} *regs[MAX_CALLOUTS];

static struct reg *find_reg(const uint8_t *key, uint32_t id)
{
    for (int i = 0; i < MAX_CALLOUTS; i++)
        if (regs[i] && (key ? same(regs[i]->key, key) : regs[i]->id == id))
            return regs[i];
    return NULL;
}

static bool calls_out(const struct wfp_filter *f)
{
    return (f->action & 0x4000) != 0;
}

/* tells the driver behind a filter's callout that the filter came (0) or went (1) */
static uint32_t notify(const struct wfp_filter *f, int type)
{
    struct reg *r = calls_out(f) ? find_reg(f->callout, 0) : NULL;
    return r && r->notify ? r->notify(r->ctx, type, f) : WFP_OK;
}

static void free_filter(int i)
{
    struct filt *f = filts[i];
    filts[i] = NULL; /* gone before the driver hears of it, so a notify that adds or deletes sees it gone */
    notify(&f->v, 1);
    kfree(f);
}

/* drop what a session added: its transaction's objects (txn) or every object of a dynamic session */
static void drop(uint32_t s, bool txn_only)
{
#define DROP(arr, n)                                                                                               \
    for (int i = 0; i < (n); i++)                                                                                  \
        if (arr[i] && (txn_only ? arr[i]->o.txn == s : arr[i]->o.session == s))                                    \
            free_obj(&arr[i]);
    for (int i = 0; i < MAX_FILTERS; i++)
        if (filts[i] && (txn_only ? filts[i]->o.txn == s : filts[i]->o.session == s))
            free_filter(i);
    DROP(calls, MAX_CALLOUTS)
    DROP(subs, MAX_SUBLAYERS)
    DROP(provs, MAX_PROVIDERS)
#undef DROP
}

static void keep(uint32_t s)
{
#define KEEP(arr, n)                                                                                               \
    for (int i = 0; i < (n); i++)                                                                                  \
        if (arr[i] && arr[i]->o.txn == s)                                                                          \
            arr[i]->o.txn = 0;
    for (int i = 0; i < MAX_FILTERS; i++)
        if (filts[i] && filts[i]->o.txn == s)
            filts[i]->o.txn = 0;
    KEEP(calls, MAX_CALLOUTS)
    KEEP(subs, MAX_SUBLAYERS)
    KEEP(provs, MAX_PROVIDERS)
#undef KEEP
}

void wfp_session_close(uint32_t s)
{
    struct sess *ss = session_of(s);
    if (!ss)
        return;
    if (ss->txn)
        drop(s, true);
    if (ss->dynamic)
        drop(s, false);
    *ss = (struct sess){0};
}

uint32_t wfp_txn_begin(uint32_t s)
{
    struct sess *ss = session_of(s);
    if (!ss)
        return WFP_E_INVALID_PARAMETER;
    if (ss->txn)
        return WFP_E_TXN_IN_PROGRESS;
    ss->txn = true;
    return WFP_OK;
}

uint32_t wfp_txn_commit(uint32_t s)
{
    struct sess *ss = session_of(s);
    if (!ss)
        return WFP_E_INVALID_PARAMETER;
    if (!ss->txn)
        return WFP_E_NO_TXN_IN_PROGRESS;
    keep(s);
    ss->txn = false;
    return WFP_OK;
}

uint32_t wfp_txn_abort(uint32_t s)
{
    struct sess *ss = session_of(s);
    if (!ss)
        return WFP_E_INVALID_PARAMETER;
    if (!ss->txn)
        return WFP_E_NO_TXN_IN_PROGRESS;
    drop(s, true);
    ss->txn = false;
    return WFP_OK;
}

static struct obj *find_provider(const uint8_t *key)
{
    for (int i = 0; i < MAX_PROVIDERS; i++)
        if (provs[i] && same(provs[i]->v.key, key))
            return provs[i];
    return NULL;
}

static struct obj *find_sublayer(const uint8_t *key)
{
    for (int i = 0; i < MAX_SUBLAYERS; i++)
        if (subs[i] && same(subs[i]->v.key, key))
            return subs[i];
    return NULL;
}

static struct obj *find_callout(const uint8_t *key, uint32_t id)
{
    for (int i = 0; i < MAX_CALLOUTS; i++)
        if (calls[i] && (key ? same(calls[i]->v.key, key) : calls[i]->v.id == id))
            return calls[i];
    return NULL;
}

static int find_filter(const uint8_t *key, uint64_t id)
{
    for (int i = 0; i < MAX_FILTERS; i++)
        if (filts[i] && (key ? same(filts[i]->v.key, key) : filts[i]->v.id == id))
            return i;
    return -1;
}

/* a key for an object the program gave none: unique among the engine's objects */
static void make_key(uint8_t *key, uint64_t n)
{
    static const uint8_t base[16] = G(0x5a1e0f00, 0x0000, 0x4000, 0x80, 0x00, 0, 0, 0, 0, 0, 0);
    memcpy(key, base, 16);
    for (int i = 0; i < 6; i++)
        key[10 + i] = (uint8_t)(n >> (8 * (5 - i)));
}

static uint32_t check_provider(const struct wfp_object *o)
{
    return o->has_provider && !find_provider(o->provider) ? WFP_E_PROVIDER_NOT_FOUND : WFP_OK;
}

uint32_t wfp_provider_add(uint32_t s, const struct wfp_object *p)
{
    struct owner o;
    uint32_t st = owned(s, p->flags, &o);
    if (st)
        return st;
    if (zero_key(p->key))
        return WFP_E_INVALID_PARAMETER;
    if (find_provider(p->key))
        return WFP_E_ALREADY_EXISTS;
    return add_obj(provs, MAX_PROVIDERS, o, p);
}

uint32_t wfp_provider_delete(uint32_t s, const uint8_t *key)
{
    if (!session_of(s))
        return WFP_E_INVALID_PARAMETER;
    struct obj *p = find_provider(key);
    if (!p)
        return WFP_E_PROVIDER_NOT_FOUND;
    for (int i = 0; i < MAX_SUBLAYERS; i++)
        if (subs[i] && subs[i]->v.has_provider && same(subs[i]->v.provider, key))
            return WFP_E_IN_USE;
    for (int i = 0; i < MAX_FILTERS; i++)
        if (filts[i] && filts[i]->v.has_provider && same(filts[i]->v.provider, key))
            return WFP_E_IN_USE;
    free_obj(slot_of(provs, MAX_PROVIDERS, p));
    return WFP_OK;
}

uint32_t wfp_provider_get(const uint8_t *key, struct wfp_object *out)
{
    struct obj *p = find_provider(key);
    if (!p)
        return WFP_E_PROVIDER_NOT_FOUND;
    *out = p->v;
    return WFP_OK;
}

uint32_t wfp_sublayer_add(uint32_t s, const struct wfp_object *sl)
{
    struct owner o;
    uint32_t st = owned(s, sl->flags, &o);
    if (st || (st = check_provider(sl)))
        return st;
    if (zero_key(sl->key))
        return WFP_E_INVALID_PARAMETER;
    if (find_sublayer(sl->key))
        return WFP_E_ALREADY_EXISTS;
    return add_obj(subs, MAX_SUBLAYERS, o, sl);
}

uint32_t wfp_sublayer_delete(uint32_t s, const uint8_t *key)
{
    if (!session_of(s))
        return WFP_E_INVALID_PARAMETER;
    struct obj *sl = find_sublayer(key);
    if (!sl || same(key, SUBLAYER_UNIVERSAL))
        return sl ? WFP_E_IN_USE : WFP_E_SUBLAYER_NOT_FOUND;
    for (int i = 0; i < MAX_FILTERS; i++)
        if (filts[i] && same(filts[i]->v.sublayer, key))
            return WFP_E_IN_USE;
    free_obj(slot_of(subs, MAX_SUBLAYERS, sl));
    return WFP_OK;
}

uint32_t wfp_sublayer_get(const uint8_t *key, struct wfp_object *out)
{
    struct obj *sl = find_sublayer(key);
    if (!sl)
        return WFP_E_SUBLAYER_NOT_FOUND;
    *out = sl->v;
    return WFP_OK;
}

uint32_t wfp_callout_add(uint32_t s, struct wfp_object *c)
{
    struct owner o;
    uint32_t st = owned(s, c->flags, &o);
    if (st || (st = check_provider(c)))
        return st;
    if (zero_key(c->key))
        return WFP_E_INVALID_PARAMETER;
    if (find_callout(c->key, 0))
        return WFP_E_ALREADY_EXISTS;
    struct reg *r = find_reg(c->key, 0);
    c->id = r ? r->id : next_callout_id;
    if ((st = add_obj(calls, MAX_CALLOUTS, o, c)))
        return st;
    if (!r)
        next_callout_id++;
    return WFP_OK;
}

uint32_t wfp_callout_delete(uint32_t s, const uint8_t *key, uint32_t id)
{
    if (!session_of(s))
        return WFP_E_INVALID_PARAMETER;
    struct obj *c = find_callout(key, id);
    if (!c)
        return WFP_E_CALLOUT_NOT_FOUND;
    for (int i = 0; i < MAX_FILTERS; i++)
        if (filts[i] && (filts[i]->v.action & 0x4000) && same(filts[i]->v.callout, c->v.key))
            return WFP_E_IN_USE;
    free_obj(slot_of(calls, MAX_CALLOUTS, c));
    return WFP_OK;
}

uint32_t wfp_callout_get(const uint8_t *key, uint32_t id, struct wfp_object *out)
{
    struct obj *c = find_callout(key, id);
    if (!c)
        return WFP_E_CALLOUT_NOT_FOUND;
    *out = c->v;
    return WFP_OK;
}

/* the weight a filter takes among the others of its sublayer: an exact 64-bit weight, a range 0-15 (the top four
   bits), or none, which the engine fills from the number of conditions as Windows does */
static uint32_t effective_weight(struct wfp_filter *f)
{
    switch (f->weight_type) {
    case WFP_EMPTY:
        f->weight = f->nconds;
        return WFP_OK;
    case WFP_UINT8:
        if (f->weight_value > 15)
            return WFP_E_INVALID_WEIGHT;
        f->weight = f->weight_value << 60 | f->nconds;
        return WFP_OK;
    case WFP_UINT64:
        f->weight = f->weight_value;
        return WFP_OK;
    default:
        return WFP_E_INVALID_WEIGHT;
    }
}

uint32_t wfp_filter_add(uint32_t s, struct wfp_filter *f)
{
    struct owner o;
    uint32_t st = owned(s, f->flags, &o);
    if (st)
        return st;
    if (f->has_provider && !find_provider(f->provider))
        return WFP_E_PROVIDER_NOT_FOUND;
    if (zero_key(f->sublayer))
        memcpy(f->sublayer, SUBLAYER_UNIVERSAL, 16);
    if (!find_sublayer(f->sublayer))
        return WFP_E_SUBLAYER_NOT_FOUND;
    if (f->nconds > WFP_MAX_CONDS)
        return WFP_E_TOO_MANY_FILTERS;
    switch (f->action) {
    case WFP_ACTION_BLOCK:
    case WFP_ACTION_PERMIT:
        break;
    case WFP_ACTION_CALLOUT_TERMINATING:
    case WFP_ACTION_CALLOUT_INSPECTION:
    case WFP_ACTION_CALLOUT_UNKNOWN:
        if (!find_callout(f->callout, 0))
            return WFP_E_CALLOUT_NOT_FOUND;
        break;
    default:
        return WFP_E_INVALID_ACTION_TYPE;
    }
    if ((st = effective_weight(f)))
        return st;
    if (!zero_key(f->key) && find_filter(f->key, 0) >= 0)
        return WFP_E_ALREADY_EXISTS;
    for (int i = 0; i < MAX_FILTERS; i++)
        if (!filts[i]) {
            if (!(filts[i] = kzalloc(sizeof(*filts[i]))))
                return WFP_E_OUTOFMEMORY;
            f->id = next_filter_id++;
            if (zero_key(f->key))
                make_key(f->key, f->id);
            filts[i]->used = true;
            filts[i]->o = o;
            filts[i]->v = *f;
            if ((st = notify(f, 0))) { /* the callout's driver refused it */
                kfree(filts[i]);
                filts[i] = NULL;
            }
            return st;
        }
    return WFP_E_OUTOFMEMORY;
}

uint32_t wfp_filter_delete(uint32_t s, const uint8_t *key, uint64_t id)
{
    if (!session_of(s))
        return WFP_E_INVALID_PARAMETER;
    int i = find_filter(key, id);
    if (i < 0)
        return WFP_E_FILTER_NOT_FOUND;
    free_filter(i);
    return WFP_OK;
}

uint32_t wfp_filter_get(const uint8_t *key, uint64_t id, struct wfp_filter *out)
{
    int i = find_filter(key, id);
    if (i < 0)
        return WFP_E_FILTER_NOT_FOUND;
    *out = filts[i]->v;
    return WFP_OK;
}

int wfp_filter_next(int at, struct wfp_filter *out)
{
    for (int i = at < 0 ? 0 : at + 1; i < MAX_FILTERS; i++)
        if (filts[i]) {
            *out = filts[i]->v;
            return i;
        }
    return -1;
}

static enum field field_of(const uint8_t *guid)
{
    for (size_t i = 0; i < ARRAY_SIZE(fields); i++)
        if (same(fields[i].guid, guid))
            return fields[i].f;
    return F_NONE;
}

static bool number_matches(const struct wfp_cond *c, uint64_t v)
{
    if (c->type == WFP_RANGE) {
        bool in = v >= c->lo && v <= c->hi;
        return c->match == 10 ? !in : in; /* NOT_EQUAL: outside the range */
    }
    if (c->type == WFP_V4_ADDR_MASK) {
        bool in = (v & c->hi) == (c->lo & c->hi);
        return c->match == 10 ? !in : in;
    }
    switch (c->match) {
    case 0: /* EQUAL */
    case 5: /* RANGE with a single value */
        return v == c->lo;
    case 1:
        return v > c->lo;
    case 2:
        return v < c->lo;
    case 3:
        return v >= c->lo;
    case 4:
        return v <= c->lo;
    case 6: /* FLAGS_ALL_SET */
        return (v & c->lo) == c->lo;
    case 7:
        return (v & c->lo) != 0;
    case 8:
        return (v & c->lo) == 0;
    case 10:
        return v != c->lo;
    default:
        return false;
    }
}

/* whether one condition holds for the connection; false when the layer does not give its field */
static bool cond_matches(const struct wfp_cond *c, const struct wfp_values *v)
{
    switch (field_of(c->field)) {
    case F_LOCAL_IP:
        return number_matches(c, v->local_ip);
    case F_REMOTE_IP:
        return number_matches(c, v->remote_ip);
    case F_LOCAL_PORT:
        return number_matches(c, v->local_port);
    case F_REMOTE_PORT:
        return number_matches(c, v->remote_port);
    case F_PROTOCOL:
        return number_matches(c, v->protocol);
    case F_FLAGS:
        return number_matches(c, v->flags);
    case F_APP: {
        if (c->type != WFP_BYTE_BLOB || !v->app[0])
            return false;
        bool eq = strcmp(c->text, v->app) == 0;
        return c->match == 10 ? !eq : eq;
    }
    default:
        return false;
    }
}

/* conditions on one field are alternatives; every field named must have one that holds */
static bool filter_matches(const struct wfp_filter *f, const struct wfp_values *v)
{
    for (uint32_t i = 0; i < f->nconds; i++) {
        bool seen = false, any = false;
        for (uint32_t j = 0; j < i; j++)
            if (same(f->conds[j].field, f->conds[i].field))
                seen = true;
        if (seen)
            continue;
        for (uint32_t j = i; j < f->nconds && !any; j++)
            if (same(f->conds[j].field, f->conds[i].field))
                any = cond_matches(&f->conds[j], v);
        if (!any)
            return false;
    }
    return true;
}

/* callouts come from kernel drivers, which only the 64-bit kernel loads */
#ifdef __x86_64__
uint32_t wfp_callout_register(const uint8_t *key, wfp_classify_fn classify, wfp_notify_fn notify_fn, void *ctx,
                              uint32_t *id)
{
    if (!key || !classify)
        return WFP_E_INVALID_PARAMETER;
    if (find_reg(key, 0))
        return WFP_E_ALREADY_EXISTS;
    for (int i = 0; i < MAX_CALLOUTS; i++)
        if (!regs[i]) {
            struct obj *c = find_callout(key, 0);
            if (!(regs[i] = kzalloc(sizeof(struct reg))))
                return WFP_E_OUTOFMEMORY;
            memcpy(regs[i]->key, key, 16);
            regs[i]->id = c ? c->v.id : next_callout_id++;
            regs[i]->classify = classify;
            regs[i]->notify = notify_fn;
            regs[i]->ctx = ctx;
            if (id)
                *id = regs[i]->id;
            /* the filters that already name it, as Windows tells a callout that registers late */
            for (int j = 0; j < MAX_FILTERS; j++)
                if (filts[j] && calls_out(&filts[j]->v) && same(filts[j]->v.callout, key))
                    notify(&filts[j]->v, 0);
            return WFP_OK;
        }
    return WFP_E_OUTOFMEMORY;
}

uint32_t wfp_callout_unregister(const uint8_t *key, uint32_t id)
{
    struct reg *r = find_reg(key, id);
    if (!r)
        return WFP_E_CALLOUT_NOT_FOUND;
    for (int j = 0; j < MAX_FILTERS; j++)
        if (filts[j] && calls_out(&filts[j]->v) && same(filts[j]->v.callout, r->key))
            notify(&filts[j]->v, 1);
    for (int i = 0; i < MAX_CALLOUTS; i++)
        if (regs[i] == r)
            regs[i] = NULL;
    kfree(r);
    return WFP_OK;
}
#endif

enum verdict { V_NONE, V_PERMIT, V_HARD_PERMIT, V_BLOCK };

/* one sublayer's answer. Its matching filters are asked from the heaviest down: a block or permit decides; a
   callout's driver decides or lets the next filter speak (an inspecting callout is only told); a terminating
   callout that no driver has registered blocks, unless the filter says to permit then. */
static enum verdict sublayer_verdict(const uint8_t *sub, const struct wfp_values *v, uint64_t *by)
{
    uint64_t below = ~0ull, below_id = 0; /* the weight and id of the last filter asked */
    for (;;) {
        struct filt *best = NULL;
        for (int i = 0; i < MAX_FILTERS; i++) {
            struct filt *f = filts[i];
            if (!f || (f->v.flags & WFP_FILTER_DISABLED) || !same(f->v.layer, v->layer) ||
                !same(f->v.sublayer, sub) || !(f->v.action & 0x1000 || calls_out(&f->v)))
                continue;
            /* below the last one asked: lighter, or as heavy and added later */
            if (f->v.weight > below || (f->v.weight == below && f->v.id <= below_id))
                continue;
            if (best && (best->v.weight > f->v.weight || (best->v.weight == f->v.weight && best->v.id < f->v.id)))
                continue;
            if (filter_matches(&f->v, v))
                best = f;
        }
        if (!best)
            return V_NONE;
        below = best->v.weight;
        below_id = best->v.id;
        uint32_t action = best->v.action, flags = best->v.flags;
        uint64_t id = best->v.id;
        bool hard = flags & WFP_FILTER_CLEAR_ACTION_RIGHT;
        if (calls_out(&best->v)) {
            struct reg *r = find_reg(best->v.callout, 0);
            if (!r) {
                if (action == WFP_ACTION_CALLOUT_INSPECTION)
                    continue;
                action = flags & WFP_FILTER_PERMIT_IF_CALLOUT_UNREGISTERED ? WFP_ACTION_PERMIT : WFP_ACTION_BLOCK;
            } else {
                struct wfp_classify c = {WFP_ACTION_CONTINUE, false};
                r->classify(r->ctx, v, &best->v, &c); /* best may be gone after this: only copies are used */
                if (action == WFP_ACTION_CALLOUT_INSPECTION ||
                    (c.action != WFP_ACTION_BLOCK && c.action != WFP_ACTION_PERMIT))
                    continue;
                action = c.action;
                hard = hard || c.hard;
            }
        }
        *by = id;
        if (action == WFP_ACTION_BLOCK)
            return V_BLOCK;
        return hard ? V_HARD_PERMIT : V_PERMIT;
    }
}

bool wfp_blocks(const struct wfp_values *v, uint64_t *by)
{
    bool asked[MAX_SUBLAYERS] = {0};
    uint64_t permit_by = 0;
    if (by)
        *by = 0;
    for (;;) {
        int next = -1;
        for (int i = 0; i < MAX_SUBLAYERS; i++)
            if (subs[i] && !asked[i] && (next < 0 || subs[i]->v.weight > subs[next]->v.weight))
                next = i;
        if (next < 0)
            break;
        asked[next] = true;
        uint64_t id = 0;
        enum verdict d = sublayer_verdict(subs[next]->v.key, v, &id);
        if (d == V_BLOCK || d == V_HARD_PERMIT) {
            if (by)
                *by = id;
            return d == V_BLOCK;
        }
        if (d == V_PERMIT && !permit_by)
            permit_by = id;
    }
    if (by)
        *by = permit_by;
    return false;
}
