/* fwpuclnt.dll: the Windows Filtering Platform's management API, as firewalls and VPN clients use it to add
   providers, sublayers and filters. The engine is in the kernel (kernel/net/wfp.c); this file reads the
   programs' structures (the 32-bit or the 64-bit layout) into its fixed ones and writes them back. An engine
   handle is a session: a dynamic one's objects go when it is closed, or when the program exits. */

#include <synth/fmt.h>
#include <synth/string.h>
#include <synth/vfs.h>
#include <synth/wfp.h>

#include "win32.h"

#ifdef __x86_64__
#include "win64.h"
#define X64 (w32->win64)
#else
#define X64 false
#define w64_ptr(v) ((void *)(uintptr_t)(v))
#endif

#define FWP_E_NULL_POINTER 0x8032001cu
#define ERROR_INVALID_HANDLE_ 6u
#define ERROR_FILE_NOT_FOUND_ 2u
#define ENUM_MAGIC 0x57465045u /* "EPFW" */

/* the 32-bit and the 64-bit layouts: pointer size, and the offsets that differ */
#define PS ((size_t)(X64 ? 8 : 4))

/* FWPM_FILTER0 */
#define F_SIZE (X64 ? 200u : 152u)
#define F_NAME 0x10u
#define F_DESC (X64 ? 0x18u : 0x14u)
#define F_FLAGS (X64 ? 0x20u : 0x18u)
#define F_PROVIDER (X64 ? 0x28u : 0x1cu)
#define F_LAYER (X64 ? 0x40u : 0x28u)
#define F_SUBLAYER (X64 ? 0x50u : 0x38u)
#define F_WEIGHT (X64 ? 0x60u : 0x48u)
#define F_NCONDS (X64 ? 0x70u : 0x50u)
#define F_CONDS (X64 ? 0x78u : 0x54u)
#define F_ACTION (X64 ? 0x80u : 0x58u)
#define F_ID (X64 ? 0xb0u : 0x88u)
#define F_EFFECTIVE (X64 ? 0xb8u : 0x90u)
/* FWPM_FILTER_CONDITION0 */
#define C_SIZE (X64 ? 40u : 28u)
#define C_MATCH 0x10u
#define C_VALUE (X64 ? 0x18u : 0x14u)
/* FWP_VALUE0 / FWP_CONDITION_VALUE0: the type, then the value or a pointer to it */
#define V_SIZE (X64 ? 16u : 8u)
#define V_DATA (X64 ? 8u : 4u)
/* FWPM_SUBLAYER0, FWPM_PROVIDER0, FWPM_CALLOUT0, FWPM_SESSION0 (the display data is at 0x10 in each) */
#define O_FLAGS (X64 ? 0x20u : 0x18u)
#define O_PROVIDER (X64 ? 0x28u : 0x1cu)
#define S_SIZE (X64 ? 72u : 44u)
#define S_WEIGHT (X64 ? 0x40u : 0x28u)
#define P_SIZE (X64 ? 64u : 40u)
#define P_SERVICE (X64 ? 0x38u : 0x24u)
#define CO_SIZE (X64 ? 88u : 60u)
#define CO_LAYER (X64 ? 0x40u : 0x28u)
#define CO_ID (X64 ? 0x50u : 0x38u)

static const uint8_t *ptr_at(const void *base, size_t off)
{
    const uint8_t *p = (const uint8_t *)base + off;
    if (!X64)
        return (const uint8_t *)(uintptr_t)*(const uint32_t *)p;
    uint64_t v;
    memcpy(&v, p, 8);
    return w64_ptr(v);
}

static uint32_t u32_at(const void *base, size_t off)
{
    uint32_t v;
    memcpy(&v, (const uint8_t *)base + off, 4);
    return v;
}

/* a WCHAR string as UTF-8, characters past ASCII as '?'; lower-cased if asked */
static void narrow_to(const WCHAR *w, char *out, size_t cap, bool lower)
{
    size_t n = 0;
    while (w && w[n] && n + 1 < cap) {
        WCHAR c = w[n];
        out[n] = c < 0x80 ? (char)(lower && c >= 'A' && c <= 'Z' ? c + 32 : c) : '?';
        n++;
    }
    out[n] = 0;
}

static void display_data(const void *obj, struct wfp_object *o)
{
    narrow_to((const WCHAR *)ptr_at(obj, 0x10), o->name, sizeof(o->name), false);
    narrow_to((const WCHAR *)ptr_at(obj, 0x10 + PS), o->desc, sizeof(o->desc), false);
}

static void provider_key(const void *obj, size_t off, uint8_t *key, uint32_t *has)
{
    const uint8_t *k = ptr_at(obj, off);
    *has = k != NULL;
    if (k)
        memcpy(key, k, 16);
}

/* an application id: "\device\harddiskvolume1\..." in lower case, from a path of the machine */
static void app_id_of(const char *vfs_path, char *out, size_t cap)
{
    char win[PATH_MAX_LEN];
    w32_path_to_win(vfs_path, win, sizeof(win));
    const char *rest = win;
    int volume = 1;
    if (win[0] && win[1] == ':') {
        char d = (char)(win[0] | 0x20);
        volume = d >= 'c' && d <= 'z' ? d - 'c' + 1 : 1;
        rest = win + 2;
    }
    char head[32];
    ksnprintf(head, sizeof(head), "\\device\\harddiskvolume%d", volume);
    size_t n = str_copy(out, head, cap);
    for (; *rest && n + 1 < cap; rest++)
        out[n++] = *rest == '/' ? '\\' : (char)(*rest >= 'A' && *rest <= 'Z' ? *rest + 32 : *rest);
    out[n < cap ? n : cap - 1] = 0;
}

void w32_wfp_app_id(char *out, size_t cap)
{
    out[0] = 0;
    if (w32 && w32->main)
        app_id_of(w32->main->path, out, cap);
}

static uint32_t session_of(HANDLE engine)
{
    struct w32_object *o = engine ? w32_handle_get(engine) : NULL;
    return o && o->type == WH_WFP ? o->value : 0;
}

#define ENGINE(e)                                                                                                  \
    uint32_t sess = session_of(e);                                                                                 \
    if (!sess)                                                                                                     \
        return ERROR_INVALID_HANDLE_;

static DWORD WINAPI FwpmEngineOpen0(const WCHAR *server, uint32_t authn, void *identity, const uint8_t *session,
                                    HANDLE *engine)
{
    UNUSED(server);
    UNUSED(authn);
    UNUSED(identity);
    if (!engine)
        return FWP_E_NULL_POINTER;
    uint32_t s = wfp_session_open(session ? u32_at(session, O_FLAGS) : 0);
    if (!s)
        return WFP_E_OUTOFMEMORY;
    HANDLE h = w32_handle_new(WH_WFP);
    struct w32_object *o = w32_handle_get(h);
    if (!o) {
        wfp_session_close(s);
        return WFP_E_OUTOFMEMORY;
    }
    o->value = s;
    *engine = h;
    return 0;
}

static DWORD WINAPI FwpmEngineClose0(HANDLE engine)
{
    ENGINE(engine);
    w32_handle_close(engine);
    return 0;
}

static DWORD WINAPI FwpmEngineSetOption0(HANDLE engine, uint32_t option, const void *value)
{
    UNUSED(option);
    UNUSED(value);
    ENGINE(engine);
    return 0;
}

static DWORD WINAPI FwpmTransactionBegin0(HANDLE engine, uint32_t flags)
{
    UNUSED(flags);
    ENGINE(engine);
    return wfp_txn_begin(sess);
}

static DWORD WINAPI FwpmTransactionCommit0(HANDLE engine)
{
    ENGINE(engine);
    return wfp_txn_commit(sess);
}

static DWORD WINAPI FwpmTransactionAbort0(HANDLE engine)
{
    ENGINE(engine);
    return wfp_txn_abort(sess);
}

/* the Base Filtering Engine is always running */
static DWORD WINAPI FwpmBfeStateGet0(void)
{
    return 3; /* FWPM_SERVICE_RUNNING */
}

static DWORD WINAPI FwpmProviderAdd0(HANDLE engine, const uint8_t *p, void *sd)
{
    UNUSED(sd);
    ENGINE(engine);
    if (!p)
        return FWP_E_NULL_POINTER;
    struct wfp_object o = {0};
    memcpy(o.key, p, 16);
    display_data(p, &o);
    o.flags = u32_at(p, O_FLAGS);
    narrow_to((const WCHAR *)ptr_at(p, P_SERVICE), o.service, sizeof(o.service), false);
    return wfp_provider_add(sess, &o);
}

static DWORD WINAPI FwpmProviderDeleteByKey0(HANDLE engine, const uint8_t *key)
{
    ENGINE(engine);
    return key ? wfp_provider_delete(sess, key) : FWP_E_NULL_POINTER;
}

static DWORD WINAPI FwpmSubLayerAdd0(HANDLE engine, const uint8_t *s, void *sd)
{
    UNUSED(sd);
    ENGINE(engine);
    if (!s)
        return FWP_E_NULL_POINTER;
    struct wfp_object o = {0};
    memcpy(o.key, s, 16);
    display_data(s, &o);
    o.flags = u32_at(s, O_FLAGS);
    provider_key(s, O_PROVIDER, o.provider, &o.has_provider);
    uint16_t w;
    memcpy(&w, s + S_WEIGHT, 2);
    o.weight = w;
    return wfp_sublayer_add(sess, &o);
}

static DWORD WINAPI FwpmSubLayerDeleteByKey0(HANDLE engine, const uint8_t *key)
{
    ENGINE(engine);
    return key ? wfp_sublayer_delete(sess, key) : FWP_E_NULL_POINTER;
}

static DWORD WINAPI FwpmCalloutAdd0(HANDLE engine, const uint8_t *c, void *sd, uint32_t *id)
{
    UNUSED(sd);
    ENGINE(engine);
    if (!c)
        return FWP_E_NULL_POINTER;
    struct wfp_object o = {0};
    memcpy(o.key, c, 16);
    display_data(c, &o);
    o.flags = u32_at(c, O_FLAGS);
    provider_key(c, O_PROVIDER, o.provider, &o.has_provider);
    memcpy(o.layer, c + CO_LAYER, 16);
    uint32_t st = wfp_callout_add(sess, &o);
    if (!st && id)
        *id = o.id;
    return st;
}

static DWORD WINAPI FwpmCalloutDeleteByKey0(HANDLE engine, const uint8_t *key)
{
    ENGINE(engine);
    return key ? wfp_callout_delete(sess, key, 0) : FWP_E_NULL_POINTER;
}

static DWORD WINAPI FwpmCalloutDeleteById0(HANDLE engine, uint32_t id)
{
    ENGINE(engine);
    return wfp_callout_delete(sess, NULL, id);
}

/* a number held by an FWP_VALUE0 or FWP_CONDITION_VALUE0 at off: inline, or behind a pointer for 64 bits */
static bool number_at(const uint8_t *v, uint32_t type, uint64_t *out)
{
    const uint8_t *d = v + V_DATA;
    switch (type) {
    case WFP_UINT8:
        *out = d[0];
        return true;
    case WFP_UINT16: {
        uint16_t x;
        memcpy(&x, d, 2);
        *out = x;
        return true;
    }
    case WFP_UINT32:
        *out = u32_at(d, 0);
        return true;
    case WFP_UINT64: {
        const uint8_t *p = ptr_at(v, V_DATA);
        if (!p)
            return false;
        memcpy(out, p, 8);
        return true;
    }
    default:
        return false;
    }
}

static uint32_t read_cond(const uint8_t *c, struct wfp_cond *out)
{
    memcpy(out->field, c, 16);
    out->match = u32_at(c, C_MATCH);
    const uint8_t *v = c + C_VALUE;
    out->type = u32_at(v, 0);
    if (number_at(v, out->type, &out->lo))
        return WFP_OK;
    const uint8_t *p = ptr_at(v, V_DATA);
    switch (out->type) {
    case WFP_V4_ADDR_MASK:
        if (!p)
            return FWP_E_NULL_POINTER;
        out->lo = u32_at(p, 0);
        out->hi = u32_at(p, 4);
        return WFP_OK;
    case WFP_RANGE:
        if (!p)
            return FWP_E_NULL_POINTER;
        out->range_type = u32_at(p, 0);
        if (!number_at(p, out->range_type, &out->lo) || !number_at(p + V_SIZE, u32_at(p + V_SIZE, 0), &out->hi))
            return WFP_E_TYPE_MISMATCH;
        return WFP_OK;
    case WFP_BYTE_BLOB: {
        if (!p)
            return FWP_E_NULL_POINTER;
        out->size = u32_at(p, 0);
        const WCHAR *w = (const WCHAR *)ptr_at(p, PS);
        WCHAR buf[WFP_TEXT];
        size_t n = MIN((size_t)out->size / 2, ARRAY_SIZE(buf) - 1);
        if (w)
            memcpy(buf, w, n * 2);
        buf[n] = 0;
        narrow_to(buf, out->text, sizeof(out->text), true);
        return WFP_OK;
    }
    case WFP_BYTE_ARRAY16:
    case WFP_V6_ADDR_MASK:
        if (!p)
            return FWP_E_NULL_POINTER;
        memcpy(out->text, p, out->type == WFP_V6_ADDR_MASK ? 17 : 16);
        return WFP_OK;
    default: /* a SID, a security descriptor, ...: kept, never matches */
        return WFP_OK;
    }
}

static DWORD WINAPI FwpmFilterAdd0(HANDLE engine, const uint8_t *filter, void *sd, uint64_t *id)
{
    UNUSED(sd);
    ENGINE(engine);
    if (!filter)
        return FWP_E_NULL_POINTER;
    struct wfp_filter *f = w32_zalloc(sizeof(*f));
    if (!f)
        return WFP_E_OUTOFMEMORY;
    struct wfp_object names = {0};
    memcpy(f->key, filter, 16);
    display_data(filter, &names);
    memcpy(f->name, names.name, sizeof(f->name));
    memcpy(f->desc, names.desc, sizeof(f->desc));
    f->flags = u32_at(filter, F_FLAGS);
    provider_key(filter, F_PROVIDER, f->provider, &f->has_provider);
    memcpy(f->layer, filter + F_LAYER, 16);
    memcpy(f->sublayer, filter + F_SUBLAYER, 16);
    f->weight_type = u32_at(filter, F_WEIGHT);
    uint32_t st = WFP_OK;
    if (f->weight_type != WFP_EMPTY && !number_at(filter + F_WEIGHT, f->weight_type, &f->weight_value))
        st = WFP_E_INVALID_WEIGHT;
    f->nconds = u32_at(filter, F_NCONDS);
    const uint8_t *conds = ptr_at(filter, F_CONDS);
    if (!st && f->nconds > WFP_MAX_CONDS)
        st = WFP_E_OUT_OF_BOUNDS;
    if (!st && f->nconds && !conds)
        st = FWP_E_NULL_POINTER;
    for (uint32_t i = 0; !st && i < f->nconds; i++)
        st = read_cond(conds + C_SIZE * i, &f->conds[i]);
    f->action = u32_at(filter, F_ACTION);
    memcpy(f->callout, filter + F_ACTION + 4, 16);
    if (!st)
        st = wfp_filter_add(sess, f);
    if (!st && id)
        memcpy(id, &f->id, 8);
    w32_free(f);
    return st;
}

static DWORD WINAPI FwpmFilterDeleteById0(HANDLE engine, uint64_t id)
{
    ENGINE(engine);
    return wfp_filter_delete(sess, NULL, id);
}

static DWORD WINAPI FwpmFilterDeleteByKey0(HANDLE engine, const uint8_t *key)
{
    ENGINE(engine);
    return key ? wfp_filter_delete(sess, key, 0) : FWP_E_NULL_POINTER;
}

/* building what the engine hands back: one block the program frees with FwpmFreeMemory0. The first pass only
   measures (base NULL), the second writes. */
struct out {
    uint8_t *base;
    size_t at;
};

static size_t take(struct out *o, size_t size)
{
    size_t at = (o->at + 7) & ~(size_t)7;
    o->at = at + size;
    return at;
}

static void put_ptr(struct out *o, size_t at, size_t target)
{
    if (!o->base)
        return;
    uint64_t v = (uintptr_t)(o->base + target);
    memcpy(o->base + at, &v, PS);
}

static void put_bytes(struct out *o, size_t at, const void *v, size_t n)
{
    if (o->base)
        memcpy(o->base + at, v, n);
}

static void put_u32(struct out *o, size_t at, uint32_t v)
{
    put_bytes(o, at, &v, 4);
}

static void put_text(struct out *o, size_t at, const char *s)
{
    if (!s[0])
        return;
    size_t n = strlen(s), w = take(o, (n + 1) * 2);
    for (size_t i = 0; o->base && i <= n; i++) {
        WCHAR c = (uint8_t)s[i];
        memcpy(o->base + w + i * 2, &c, 2);
    }
    put_ptr(o, at, w);
}

static void put_display(struct out *o, size_t obj, const char *name, const char *desc)
{
    put_text(o, obj + 0x10, name);
    put_text(o, obj + 0x10 + PS, desc);
}

static void put_number(struct out *o, size_t v, uint32_t type, uint64_t x)
{
    put_u32(o, v, type);
    switch (type) {
    case WFP_UINT8:
    case WFP_UINT16:
    case WFP_UINT32:
        put_bytes(o, v + V_DATA, &x, type == WFP_UINT8 ? 1 : type == WFP_UINT16 ? 2 : 4);
        break;
    case WFP_UINT64: {
        size_t at = take(o, 8);
        put_bytes(o, at, &x, 8);
        put_ptr(o, v + V_DATA, at);
        break;
    }
    }
}

static void put_cond(struct out *o, size_t at, const struct wfp_cond *c)
{
    put_bytes(o, at, c->field, 16);
    put_u32(o, at + C_MATCH, c->match);
    size_t v = at + C_VALUE, d;
    switch (c->type) {
    case WFP_V4_ADDR_MASK:
        put_u32(o, v, c->type);
        d = take(o, 8);
        put_u32(o, d, (uint32_t)c->lo);
        put_u32(o, d + 4, (uint32_t)c->hi);
        put_ptr(o, v + V_DATA, d);
        break;
    case WFP_RANGE:
        put_u32(o, v, c->type);
        d = take(o, V_SIZE * 2);
        put_number(o, d, c->range_type, c->lo);
        put_number(o, d + V_SIZE, c->range_type, c->hi);
        put_ptr(o, v + V_DATA, d);
        break;
    case WFP_BYTE_BLOB: {
        put_u32(o, v, c->type);
        size_t n = strlen(c->text);
        d = take(o, PS * 2);
        size_t data = take(o, (n + 1) * 2);
        for (size_t i = 0; o->base && i <= n; i++) {
            WCHAR ch = (uint8_t)c->text[i];
            memcpy(o->base + data + i * 2, &ch, 2);
        }
        put_u32(o, d, (uint32_t)(n + 1) * 2);
        put_ptr(o, d + PS, data);
        put_ptr(o, v + V_DATA, d);
        break;
    }
    case WFP_BYTE_ARRAY16:
    case WFP_V6_ADDR_MASK:
        put_u32(o, v, c->type);
        d = take(o, 17);
        put_bytes(o, d, c->text, c->type == WFP_V6_ADDR_MASK ? 17 : 16);
        put_ptr(o, v + V_DATA, d);
        break;
    default:
        put_number(o, v, c->type, c->lo);
    }
}

static size_t put_filter(struct out *o, const struct wfp_filter *f)
{
    size_t at = take(o, F_SIZE);
    put_bytes(o, at, f->key, 16);
    put_display(o, at, f->name, f->desc);
    put_u32(o, at + F_FLAGS, f->flags);
    if (f->has_provider) {
        size_t k = take(o, 16);
        put_bytes(o, k, f->provider, 16);
        put_ptr(o, at + F_PROVIDER, k);
    }
    put_bytes(o, at + F_LAYER, f->layer, 16);
    put_bytes(o, at + F_SUBLAYER, f->sublayer, 16);
    put_number(o, at + F_WEIGHT, f->weight_type, f->weight_value);
    put_u32(o, at + F_NCONDS, f->nconds);
    if (f->nconds) {
        size_t c = take(o, C_SIZE * f->nconds);
        for (uint32_t i = 0; i < f->nconds; i++)
            put_cond(o, c + C_SIZE * i, &f->conds[i]);
        put_ptr(o, at + F_CONDS, c);
    }
    put_u32(o, at + F_ACTION, f->action);
    if (f->action & 0x4000)
        put_bytes(o, at + F_ACTION + 4, f->callout, 16);
    put_bytes(o, at + F_ID, &f->id, 8);
    put_number(o, at + F_EFFECTIVE, WFP_UINT64, f->weight);
    return at;
}

static uint8_t *build_filter(const struct wfp_filter *f)
{
    struct out o = {NULL, 0};
    put_filter(&o, f);
    if (!(o.base = w32_zalloc(o.at)))
        return NULL;
    o.at = 0;
    put_filter(&o, f);
    return o.base;
}

static void put_object(struct out *o, const struct wfp_object *v, unsigned kind)
{
    size_t at = take(o, kind == 0 ? S_SIZE : kind == 1 ? P_SIZE : CO_SIZE);
    put_bytes(o, at, v->key, 16);
    put_display(o, at, v->name, v->desc);
    put_u32(o, at + O_FLAGS, v->flags);
    if (kind == 1) {
        put_text(o, at + P_SERVICE, v->service);
        return;
    }
    if (v->has_provider) {
        size_t k = take(o, 16);
        put_bytes(o, k, v->provider, 16);
        put_ptr(o, at + O_PROVIDER, k);
    }
    if (kind == 0) {
        uint16_t w = (uint16_t)v->weight;
        put_bytes(o, at + S_WEIGHT, &w, 2);
    } else {
        put_bytes(o, at + CO_LAYER, v->layer, 16);
        put_u32(o, at + CO_ID, v->id);
    }
}

/* kind: 0 a sublayer, 1 a provider, 2 a callout */
static DWORD give_object(uint32_t st, const struct wfp_object *v, unsigned kind, void **out)
{
    if (st)
        return st;
    struct out o = {NULL, 0};
    put_object(&o, v, kind);
    if (!(o.base = w32_zalloc(o.at)))
        return WFP_E_OUTOFMEMORY;
    o.at = 0;
    put_object(&o, v, kind);
    *out = o.base;
    return 0;
}

static DWORD WINAPI FwpmSubLayerGetByKey0(HANDLE engine, const uint8_t *key, void **out)
{
    ENGINE(engine);
    if (!key || !out)
        return FWP_E_NULL_POINTER;
    struct wfp_object v;
    return give_object(wfp_sublayer_get(key, &v), &v, 0, out);
}

static DWORD WINAPI FwpmProviderGetByKey0(HANDLE engine, const uint8_t *key, void **out)
{
    ENGINE(engine);
    if (!key || !out)
        return FWP_E_NULL_POINTER;
    struct wfp_object v;
    return give_object(wfp_provider_get(key, &v), &v, 1, out);
}

static DWORD WINAPI FwpmCalloutGetByKey0(HANDLE engine, const uint8_t *key, void **out)
{
    ENGINE(engine);
    if (!key || !out)
        return FWP_E_NULL_POINTER;
    struct wfp_object v;
    return give_object(wfp_callout_get(key, 0, &v), &v, 2, out);
}

static DWORD WINAPI FwpmCalloutGetById0(HANDLE engine, uint32_t id, void **out)
{
    ENGINE(engine);
    if (!out)
        return FWP_E_NULL_POINTER;
    struct wfp_object v;
    return give_object(wfp_callout_get(NULL, id, &v), &v, 2, out);
}

static DWORD get_filter(const uint8_t *key, uint64_t id, void **out)
{
    struct wfp_filter *f = w32_zalloc(sizeof(*f));
    if (!f)
        return WFP_E_OUTOFMEMORY;
    uint32_t st = wfp_filter_get(key, id, f);
    if (!st && !(*out = build_filter(f)))
        st = WFP_E_OUTOFMEMORY;
    w32_free(f);
    return st;
}

static DWORD WINAPI FwpmFilterGetById0(HANDLE engine, uint64_t id, void **out)
{
    ENGINE(engine);
    return out ? get_filter(NULL, id, out) : FWP_E_NULL_POINTER;
}

static DWORD WINAPI FwpmFilterGetByKey0(HANDLE engine, const uint8_t *key, void **out)
{
    ENGINE(engine);
    return key && out ? get_filter(key, 0, out) : FWP_E_NULL_POINTER;
}

/* an enumeration: where it is, and the template's provider, layer and action mask */
struct wfp_enum {
    uint32_t magic;
    int at;
    bool has_provider, has_layer;
    uint8_t provider[16], layer[16];
    uint32_t action_mask;
};

static DWORD WINAPI FwpmFilterCreateEnumHandle0(HANDLE engine, const uint8_t *t, HANDLE *out)
{
    ENGINE(engine);
    if (!out)
        return FWP_E_NULL_POINTER;
    struct wfp_enum *e = w32_zalloc(sizeof(*e));
    if (!e)
        return WFP_E_OUTOFMEMORY;
    *e = (struct wfp_enum){ENUM_MAGIC, -1, false, false, {0}, {0}, 0xffffffffu};
    if (t) {
        const uint8_t *p = ptr_at(t, 0);
        if ((e->has_provider = p != NULL))
            memcpy(e->provider, p, 16);
        memcpy(e->layer, t + PS, 16);
        static const uint8_t none[16];
        e->has_layer = memcmp(e->layer, none, 16) != 0;
        e->action_mask = u32_at(t, X64 ? 0x38 : 0x28);
    }
    *out = (HANDLE)(uintptr_t)e;
    return 0;
}

static struct wfp_enum *enum_of(HANDLE h)
{
    struct wfp_enum *e = (struct wfp_enum *)(uintptr_t)h;
    return e && e->magic == ENUM_MAGIC ? e : NULL;
}

static bool wanted(const struct wfp_enum *e, const struct wfp_filter *f)
{
    if (e->has_provider && (!f->has_provider || memcmp(f->provider, e->provider, 16)))
        return false;
    if (e->has_layer && memcmp(f->layer, e->layer, 16))
        return false;
    return e->action_mask == 0xffffffffu || (f->action & e->action_mask);
}

/* up to requested filters after the enumeration's place, in one block: an array of pointers, then each filter.
   Counted, measured and written in three passes over the engine, so any number can be asked for at once. */
static DWORD WINAPI FwpmFilterEnum0(HANDLE engine, HANDLE h, uint32_t requested, void **entries, uint32_t *returned)
{
    ENGINE(engine);
    struct wfp_enum *e = enum_of(h);
    if (!e)
        return ERROR_INVALID_HANDLE_;
    if (!entries || !returned)
        return FWP_E_NULL_POINTER;
    *entries = NULL;
    *returned = 0;
    struct wfp_filter *f = w32_zalloc(sizeof(*f));
    if (!f)
        return WFP_E_OUTOFMEMORY;
    uint32_t n = 0;
    int last = e->at;
    for (int at = e->at; n < requested && (at = wfp_filter_next(at, f)) >= 0;)
        if (wanted(e, f)) {
            n++;
            last = at;
        }
    DWORD st = 0;
    struct out o = {NULL, 0};
    for (int pass = 0; n && pass < 2 && !st; pass++) {
        o.at = 0;
        size_t arr = take(&o, PS * n);
        uint32_t i = 0;
        for (int at = e->at; i < n && (at = wfp_filter_next(at, f)) >= 0;)
            if (wanted(e, f)) {
                put_ptr(&o, arr + PS * i, put_filter(&o, f));
                i++;
            }
        if (pass == 0 && !(o.base = w32_zalloc(o.at)))
            st = WFP_E_OUTOFMEMORY;
    }
    if (n && !st) {
        e->at = last;
        *entries = o.base;
        *returned = n;
    }
    w32_free(f);
    return st;
}

static DWORD WINAPI FwpmFilterDestroyEnumHandle0(HANDLE engine, HANDLE h)
{
    ENGINE(engine);
    struct wfp_enum *e = enum_of(h);
    if (!e)
        return ERROR_INVALID_HANDLE_;
    e->magic = 0;
    w32_free(e);
    return 0;
}

/* frees what the engine handed back and clears the program's pointer to it */
static void WINAPI FwpmFreeMemory0(void **p)
{
    if (!p)
        return;
    void *v = (void *)ptr_at(p, 0);
    if (v)
        w32_free(v);
    memset(p, 0, PS);
}

static DWORD WINAPI FwpmGetAppIdFromFileName0(const WCHAR *name, void **out)
{
    if (!name || !out)
        return FWP_E_NULL_POINTER;
    char *win = w32_narrow(name), path[PATH_MAX_LEN];
    bool ok = win && w32_path(win, path, sizeof(path)) == 0 && vfs_exists(path);
    w32_free(win);
    if (!ok)
        return ERROR_FILE_NOT_FOUND_;
    char id[WFP_TEXT];
    app_id_of(path, id, sizeof(id));
    size_t n = strlen(id), size = (n + 1) * 2;
    uint8_t *blob = w32_zalloc(PS * 2 + size);
    if (!blob)
        return WFP_E_OUTOFMEMORY;
    uint32_t sz = (uint32_t)size;
    memcpy(blob, &sz, 4);
    uint64_t data = (uintptr_t)(blob + PS * 2);
    memcpy(blob + PS, &data, PS);
    for (size_t i = 0; i <= n; i++) {
        WCHAR c = (uint8_t)id[i];
        memcpy(blob + PS * 2 + i * 2, &c, 2);
    }
    *out = blob;
    return 0;
}

static const struct w32_export fwpuclnt_exports[] = {
    W32_FN(FwpmEngineOpen0),
    W32_FN(FwpmEngineClose0),
    W32_FN(FwpmEngineSetOption0),
    W32_FN(FwpmTransactionBegin0),
    W32_FN(FwpmTransactionCommit0),
    W32_FN(FwpmTransactionAbort0),
    W32_FN(FwpmBfeStateGet0),
    W32_FN(FwpmProviderAdd0),
    W32_FN(FwpmProviderDeleteByKey0),
    W32_FN(FwpmProviderGetByKey0),
    W32_FN(FwpmSubLayerAdd0),
    W32_FN(FwpmSubLayerDeleteByKey0),
    W32_FN(FwpmSubLayerGetByKey0),
    W32_FN(FwpmCalloutAdd0),
    W32_FN(FwpmCalloutDeleteByKey0),
    W32_FN(FwpmCalloutDeleteById0),
    W32_FN(FwpmCalloutGetByKey0),
    W32_FN(FwpmCalloutGetById0),
    W32_FN(FwpmFilterAdd0),
    W32_FN(FwpmFilterDeleteById0),
    W32_FN(FwpmFilterDeleteByKey0),
    W32_FN(FwpmFilterGetById0),
    W32_FN(FwpmFilterGetByKey0),
    W32_FN(FwpmFilterCreateEnumHandle0),
    W32_FN(FwpmFilterEnum0),
    W32_FN(FwpmFilterDestroyEnumHandle0),
    W32_FN(FwpmFreeMemory0),
    W32_FN(FwpmGetAppIdFromFileName0),
};

W32_EXPORTS(fwpuclnt_module, "fwpuclnt.dll", fwpuclnt_exports);
