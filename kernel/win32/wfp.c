/* fwpuclnt.dll: the Windows Filtering Platform's management API, as firewalls and VPN clients use it to add
   providers, sublayers and filters. The engine is in the kernel (kernel/net/wfp.c); this file reads the
   programs' structures (the 32-bit or the 64-bit layout) into its fixed ones and writes them back. An engine
   handle is a session: a dynamic one's objects go when it is closed, or when the program exits. */

#include <synth/fmt.h>
#include <synth/string.h>
#include <synth/vfs.h>
#include <synth/wfp.h>

#include "win32.h"

/* the 32-bit kernel leaves fwpuclnt.dll out: it must stay below 3.5 MiB, and firewall and VPN clients are 64-bit
   programs or run on the 64-bit kernel */
#if defined(SYNTH_X32) || defined(SYNTH_W32SIG)

#ifdef __x86_64__
#include "win64.h"
#define X64 (w32->win64)
#else
#define X64 false
#define w64_ptr(v) ((void *)(uintptr_t)(v))
#endif

#define ERROR_INVALID_HANDLE_ 6u
#define ERROR_FILE_NOT_FOUND_ 2u
#define ENUM_MAGIC 0x57465045u /* "EPFW" */

#include "wfp_read.h"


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
    struct wfp_object o;
    read_provider(p, &o);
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
    struct wfp_object o;
    read_sublayer(s, &o);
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
    struct wfp_object o;
    read_callout(c, &o);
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

static DWORD WINAPI FwpmFilterAdd0(HANDLE engine, const uint8_t *filter, void *sd, uint64_t *id)
{
    UNUSED(sd);
    ENGINE(engine);
    if (!filter)
        return FWP_E_NULL_POINTER;
    struct wfp_filter *f = w32_zalloc(sizeof(*f));
    if (!f)
        return WFP_E_OUTOFMEMORY;
    uint32_t st = read_filter(filter, f);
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
    put_bytes(o, at + F_CONTEXT, &f->context, 8);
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

#endif
