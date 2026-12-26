/* Media Foundation for 64-bit programs: the objects that describe media (attribute stores, media types, stream and
   presentation descriptors, samples and buffers, an event queue). In Windows creating them always works, and programs
   do not check: Steam's H.264 decoder (winh264.dll) builds its media type in a constructor. There is nothing yet that
   plays, captures or decodes, so a program that looks for a source or a decoder finds none and goes on without. */

#include <synth/types.h>

#ifdef SYNTH_X32

#include <synth/string.h>

#include "win64.h"

#define S_OK 0u
#define S_FALSE 1u
#define E_NOTIMPL 0x80004001u
#define E_NOINTERFACE 0x80004002u
#define E_POINTER 0x80004003u
#define E_OUTOFMEMORY 0x8007000eu
#define E_INVALIDARG 0x80070057u
#define E_INSUFFICIENT_BUFFER 0x8007007au
#define MF_E_BUFFERTOOSMALL 0xc00d36b1u
#define MF_E_INVALIDSTREAMNUMBER 0xc00d36b3u
#define MF_E_NO_MORE_TYPES 0xc00d36b9u
#define MF_E_INVALIDTYPE 0xc00d36bdu
#define MF_E_NO_SAMPLE_TIMESTAMP 0xc00d36c8u
#define MF_E_INVALIDINDEX 0xc00d36bfu
#define MF_E_NO_SAMPLE_DURATION 0xc00d36d7u
#define MF_E_ATTRIBUTENOTFOUND 0xc00d36e6u
#define MF_E_NO_EVENTS_AVAILABLE 0xc00d3e80u

/* PROPVARIANT types an attribute can have */
enum { VT_R8 = 5, VT_UNKNOWN = 13, VT_UI4 = 19, VT_UI8 = 21, VT_LPWSTR = 31, VT_CLSID = 72, VT_BLOB = 0x1011 };

struct variant {
    uint16_t vt, reserved[3];
    uint64_t value, more; /* a vector: the count is in value, the pointer in more */
};

enum { OBJ_ATTRIBUTES, OBJ_TYPE, OBJ_SAMPLE, OBJ_BUFFER, OBJ_STREAM, OBJ_PRESENTATION, OBJ_HANDLER, OBJ_QUEUE, OBJ_KINDS };

struct attribute {
    uint8_t key[16];
    uint16_t vt;
    uint64_t value; /* a number, or the object a VT_UNKNOWN holds */
    uint8_t *data;  /* a GUID, a string or a blob */
    uint32_t size;
};

#define ITEMS 8 /* buffers of a sample, types of a stream, streams of a presentation */

struct object {
    uint64_t vtbl;
    int kind, refs;
    struct attribute *attrs;
    uint32_t count, room;
    uint64_t item[ITEMS];
    uint32_t items;
    uint32_t number;          /* a stream's identifier, a sample's flags, a buffer's length, selected streams */
    uint64_t current;         /* a type handler's current type */
    int64_t time, duration;   /* a sample's */
    bool has_time, has_duration;
    uint8_t *bytes;           /* a buffer's memory */
    uint32_t capacity;
    struct object *owner;     /* the stream a type handler belongs to */
};

static const uint8_t iid_unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
static const uint8_t iid_attributes[16] = {0x21, 0xd9, 0xd2, 0x2c, 0x47, 0xc4, 0xa7, 0x44,
                                           0xa1, 0x3c, 0x4a, 0xda, 0xbf, 0xc2, 0x47, 0xe3};
static const uint8_t iids[OBJ_KINDS][16] = {
    [OBJ_ATTRIBUTES] = {0x21, 0xd9, 0xd2, 0x2c, 0x47, 0xc4, 0xa7, 0x44, 0xa1, 0x3c, 0x4a, 0xda, 0xbf, 0xc2, 0x47, 0xe3},
    [OBJ_TYPE] = {0xa8, 0x0f, 0xae, 0x44, 0x31, 0xea, 0x09, 0x41, 0x8d, 0x2e, 0x4c, 0xae, 0x49, 0x97, 0xc5, 0x55},
    [OBJ_SAMPLE] = {0xf2, 0x00, 0x0a, 0xc4, 0x3a, 0xb9, 0x80, 0x4d, 0xae, 0x8c, 0x5a, 0x1c, 0x63, 0x4f, 0x58, 0xe4},
    [OBJ_BUFFER] = {0x93, 0xa5, 0x5f, 0x04, 0x99, 0x87, 0xb8, 0x42, 0xbc, 0x8d, 0x89, 0x68, 0xc6, 0x45, 0x35, 0x07},
    [OBJ_STREAM] = {0x9c, 0x3d, 0xc0, 0x56, 0xbb, 0x9d, 0xf5, 0x45, 0xab, 0x4b, 0xd8, 0x0f, 0x47, 0xc0, 0x59, 0x38},
    [OBJ_PRESENTATION] = {0x11, 0x27, 0xcb, 0x03, 0xd7, 0x24, 0xb6, 0x4d, 0xa1, 0x7f, 0xf3, 0xa7, 0xa4, 0x79, 0xa5,
                          0x36},
    [OBJ_HANDLER] = {0x6f, 0xcf, 0x3d, 0xe9, 0x07, 0x4b, 0x1e, 0x4e, 0x81, 0x23, 0xaa, 0x16, 0xed, 0x6e, 0xad, 0xf5},
    [OBJ_QUEUE] = {0xfc, 0x46, 0xf8, 0x36, 0x56, 0x22, 0xb6, 0x48, 0xb5, 0x8e, 0xe2, 0xb6, 0x38, 0x31, 0x65, 0x81},
};
static const uint8_t mt_major[16] = {0x8e, 0xa1, 0xeb, 0x48, 0xc9, 0xf8, 0x87, 0x46,
                                     0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f};
static const uint8_t mt_subtype[16] = {0x9a, 0x4c, 0xe3, 0xf7, 0xe8, 0x42, 0x14, 0x47,
                                       0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5};
/* MF_MT_ALL_SAMPLES_INDEPENDENT: set on uncompressed formats */
static const uint8_t mt_independent[16] = {0x39, 0x73, 0x17, 0xc9, 0x56, 0x5e, 0x1c, 0x46,
                                           0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f};

static W32_STATE uint64_t vtables[OBJ_KINDS];

static void put32(uint64_t where, uint32_t v)
{
    if (where)
        memcpy(w64_ptr(where), &v, 4);
}

static void put64(uint64_t where, uint64_t v)
{
    if (where)
        memcpy(w64_ptr(where), &v, 8);
}

static uint64_t get64(uint64_t where)
{
    uint64_t v = 0;
    memcpy(&v, w64_ptr(where), 8);
    return v;
}

/* AddRef (1) or Release (2) on a program's or our own object */
static void call_method(uint64_t object, int method)
{
    if (object)
        w64_call(get64(get64(object) + 8ull * (unsigned)method), 1, &object);
}

static struct object *ours(uint64_t p)
{
    if (!p)
        return NULL;
    struct object *o = w64_ptr(p);
    for (int k = 0; k < OBJ_KINDS; k++)
        if (vtables[k] && o->vtbl == vtables[k])
            return o;
    return NULL;
}

static void clear_attribute(struct attribute *a)
{
    if (a->vt == VT_UNKNOWN)
        call_method(a->value, 2);
    w32_free(a->data);
    a->data = NULL;
}

static void destroy(struct object *o)
{
    for (uint32_t i = 0; i < o->count; i++)
        clear_attribute(&o->attrs[i]);
    for (uint32_t i = 0; i < o->items; i++)
        call_method(o->item[i], 2);
    w32_free(o->attrs);
    w32_free(o->bytes);
    o->vtbl = 0;
    w32_free(o);
}

static struct object *make(int kind);

static uint64_t hand_out(struct object *o, uint64_t out)
{
    put64(out, (uintptr_t)o);
    return o ? S_OK : E_OUTOFMEMORY;
}

/* IUnknown */
static uint64_t h_query(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    if (!a[2])
        return E_POINTER;
    const uint8_t *iid = w64_ptr(a[1]);
    bool attributes = o->kind != OBJ_BUFFER && o->kind != OBJ_HANDLER && o->kind != OBJ_QUEUE;
    bool has = !memcmp(iid, iid_unknown, 16) || !memcmp(iid, iids[o->kind], 16) ||
               (attributes && !memcmp(iid, iid_attributes, 16));
    put64(a[2], has ? a[0] : 0);
    if (has)
        o->refs++;
    return has ? S_OK : E_NOINTERFACE;
}

static uint64_t h_add_ref(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    return (uint64_t)++o->refs;
}

static uint64_t h_release(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    int refs = --o->refs;
    if (!refs)
        destroy(o);
    return (uint64_t)refs;
}

/* IMFAttributes */
static struct attribute *find(const struct object *o, const uint8_t *key)
{
    for (uint32_t i = 0; i < o->count; i++)
        if (!memcmp(o->attrs[i].key, key, 16))
            return &o->attrs[i];
    return NULL;
}

/* takes over data */
static uint64_t set(struct object *o, const uint8_t *key, uint16_t vt, uint64_t value, uint8_t *data, uint32_t size)
{
    struct attribute *a = find(o, key);
    if (vt == VT_UNKNOWN)
        call_method(value, 1);
    if (a) {
        clear_attribute(a);
    } else {
        if (o->count == o->room) {
            uint32_t room = o->room ? o->room * 2 : 8;
            struct attribute *more = w32_zalloc(room * sizeof(*more));
            if (!more) {
                w32_free(data);
                return E_OUTOFMEMORY;
            }
            memcpy(more, o->attrs, o->count * sizeof(*more));
            w32_free(o->attrs);
            o->attrs = more;
            o->room = room;
        }
        a = &o->attrs[o->count++];
        memcpy(a->key, key, 16);
    }
    a->vt = vt;
    a->value = value;
    a->data = data;
    a->size = size;
    return S_OK;
}

static uint8_t *copy_of(const void *from, uint32_t size)
{
    uint8_t *p = w32_zalloc(size ? size : 1);
    if (p && size)
        memcpy(p, from, size);
    return p;
}

static uint64_t set_data(struct object *o, const uint8_t *key, uint16_t vt, uint64_t from, uint32_t size)
{
    if (size && !from)
        return E_POINTER;
    uint8_t *p = copy_of(size ? w64_ptr(from) : NULL, size);
    return p ? set(o, key, vt, 0, p, size) : E_OUTOFMEMORY;
}

static uint32_t wide_bytes(uint64_t s)
{
    const WCHAR *w = w64_ptr(s);
    uint32_t n = 0;
    while (w[n])
        n++;
    return (n + 1) * (uint32_t)sizeof(WCHAR);
}

#define THIS struct object *o = w64_ptr(a[0]); const uint8_t *key = w64_ptr(a[1]); UNUSED(f); UNUSED(t)
#define FOUND(type) const struct attribute *v = find(o, key); \
    if (!v)                                                  \
        return MF_E_ATTRIBUTENOTFOUND;                       \
    if (v->vt != (type))                                     \
    return MF_E_INVALIDTYPE

static uint64_t to_variant(const struct attribute *v, uint64_t out)
{
    if (!out)
        return S_OK;
    struct variant var = {v->vt, {0}, v->value, 0};
    if (v->vt == VT_CLSID || v->vt == VT_LPWSTR || v->vt == VT_BLOB) {
        void *(WINAPI * alloc)(SIZE_T) = (void *(WINAPI *)(SIZE_T))w32_builtin_lookup("ole32.dll", "CoTaskMemAlloc");
        uint8_t *p = alloc(v->size ? v->size : 1);
        if (!p)
            return E_OUTOFMEMORY;
        memcpy(p, v->data, v->size);
        var.value = v->vt == VT_BLOB ? v->size : (uintptr_t)p;
        var.more = v->vt == VT_BLOB ? (uintptr_t)p : 0;
    } else if (v->vt == VT_UNKNOWN) {
        call_method(v->value, 1);
    }
    memcpy(w64_ptr(out), &var, sizeof(var));
    return S_OK;
}

static uint64_t from_variant(struct object *o, const uint8_t *key, uint64_t in)
{
    struct variant var;
    memcpy(&var, w64_ptr(in), sizeof(var));
    switch (var.vt) {
    case VT_UI4:
        return set(o, key, var.vt, (uint32_t)var.value, NULL, 0);
    case VT_UI8:
    case VT_R8:
    case VT_UNKNOWN:
        return set(o, key, var.vt, var.value, NULL, 0);
    case VT_CLSID:
        return set_data(o, key, var.vt, var.value, 16);
    case VT_LPWSTR:
        return var.value ? set_data(o, key, var.vt, var.value, wide_bytes(var.value)) : E_INVALIDARG;
    case VT_BLOB:
        return set_data(o, key, var.vt, var.more, (uint32_t)var.value);
    default:
        return MF_E_INVALIDTYPE;
    }
}

static uint64_t h_get_item(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    const struct attribute *v = find(o, key);
    return v ? to_variant(v, a[2]) : MF_E_ATTRIBUTENOTFOUND;
}

static uint64_t h_get_item_type(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    const struct attribute *v = find(o, key);
    if (!v)
        return MF_E_ATTRIBUTENOTFOUND;
    put32(a[2], v->vt);
    return S_OK;
}

static bool same_value(const struct attribute *v, const struct attribute *w)
{
    return w && v->vt == w->vt && v->value == w->value && v->size == w->size && !memcmp(v->data, w->data, v->size);
}

static uint64_t h_compare_item(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    const struct attribute *v = find(o, key);
    struct variant var;
    memcpy(&var, w64_ptr(a[2]), sizeof(var));
    bool same = v && v->vt == var.vt;
    if (same && (v->vt == VT_CLSID || v->vt == VT_LPWSTR))
        same = !memcmp(v->data, w64_ptr(var.value), v->size);
    else if (same && v->vt == VT_BLOB)
        same = v->size == var.value && !memcmp(v->data, w64_ptr(var.more), v->size);
    else if (same)
        same = v->value == (v->vt == VT_UI4 ? (uint32_t)var.value : var.value);
    put32(a[3], same);
    return S_OK;
}

static uint64_t h_compare(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]), *other = ours(a[1]);
    if (!other)
        return E_INVALIDARG;
    bool same = o->count == other->count; /* every way of matching holds for equal stores */
    for (uint32_t i = 0; same && i < o->count; i++)
        same = same_value(&o->attrs[i], find(other, o->attrs[i].key));
    put32(a[3], same);
    return S_OK;
}

static uint64_t h_get_uint32(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    FOUND(VT_UI4);
    put32(a[2], (uint32_t)v->value);
    return S_OK;
}

/* GetUINT64 and GetDouble: both eight bytes */
static uint64_t h_get_uint64(uint64_t *a, const uint64_t *f, void *t)
{
    const struct object *o = w64_ptr(a[0]);
    const uint8_t *key = w64_ptr(a[1]);
    UNUSED(f);
    FOUND((uint16_t)(uintptr_t)t);
    put64(a[2], v->value);
    return S_OK;
}

static uint64_t h_get_guid(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    FOUND(VT_CLSID);
    if (!a[2])
        return E_POINTER;
    memcpy(w64_ptr(a[2]), v->data, 16);
    return S_OK;
}

static uint64_t h_get_string_length(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    FOUND(VT_LPWSTR);
    put32(a[2], v->size / 2 - 1);
    return S_OK;
}

static uint64_t h_get_string(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    FOUND(VT_LPWSTR);
    if ((uint32_t)a[3] < v->size / 2)
        return E_INSUFFICIENT_BUFFER;
    memcpy(w64_ptr(a[2]), v->data, v->size);
    put32(a[4], v->size / 2 - 1);
    return S_OK;
}

/* GetAllocatedString and GetAllocatedBlob */
static uint64_t h_get_allocated(uint64_t *a, const uint64_t *f, void *t)
{
    const struct object *o = w64_ptr(a[0]);
    const uint8_t *key = w64_ptr(a[1]);
    UNUSED(f);
    FOUND((uint16_t)(uintptr_t)t);
    void *(WINAPI * alloc)(SIZE_T) = (void *(WINAPI *)(SIZE_T))w32_builtin_lookup("ole32.dll", "CoTaskMemAlloc");
    uint8_t *p = alloc(v->size ? v->size : 1);
    if (!p)
        return E_OUTOFMEMORY;
    memcpy(p, v->data, v->size);
    put64(a[2], (uintptr_t)p);
    put32(a[3], v->vt == VT_BLOB ? v->size : v->size / 2 - 1);
    return S_OK;
}

static uint64_t h_get_blob_size(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    FOUND(VT_BLOB);
    put32(a[2], v->size);
    return S_OK;
}

static uint64_t h_get_blob(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    FOUND(VT_BLOB);
    if ((uint32_t)a[3] < v->size)
        return E_INSUFFICIENT_BUFFER;
    memcpy(w64_ptr(a[2]), v->data, v->size);
    put32(a[4], v->size);
    return S_OK;
}

static uint64_t h_get_unknown(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    put64(a[3], 0);
    FOUND(VT_UNKNOWN);
    if (!v->value)
        return E_NOINTERFACE;
    uint64_t args[3] = {v->value, a[2], a[3]};
    return w64_call(get64(get64(v->value)), 3, args); /* QueryInterface */
}

static uint64_t h_set_item(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    return a[2] ? from_variant(o, key, a[2]) : E_POINTER;
}

static uint64_t h_delete_item(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    struct attribute *v = find(o, key);
    if (v) {
        clear_attribute(v);
        *v = o->attrs[--o->count];
    }
    return S_OK;
}

static void delete_all(struct object *o)
{
    while (o->count)
        clear_attribute(&o->attrs[--o->count]);
}

static uint64_t h_delete_all(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    delete_all(w64_ptr(a[0]));
    return S_OK;
}

static uint64_t h_set_uint32(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    return set(o, key, VT_UI4, (uint32_t)a[2], NULL, 0);
}

static uint64_t h_set_uint64(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    return set(o, key, VT_UI8, a[2], NULL, 0);
}

static uint64_t h_set_double(uint64_t *a, const uint64_t *f, void *t)
{
    struct object *o = w64_ptr(a[0]);
    UNUSED(t);
    return set(o, w64_ptr(a[1]), VT_R8, f[2], NULL, 0); /* the third argument, in xmm2 */
}

static uint64_t h_set_guid(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    return set_data(o, key, VT_CLSID, a[2], 16);
}

static uint64_t h_set_string(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    return a[2] ? set_data(o, key, VT_LPWSTR, a[2], wide_bytes(a[2])) : E_INVALIDARG;
}

static uint64_t h_set_blob(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    return set_data(o, key, VT_BLOB, a[2], (uint32_t)a[3]);
}

static uint64_t h_set_unknown(uint64_t *a, const uint64_t *f, void *t)
{
    THIS;
    return set(o, key, VT_UNKNOWN, a[2], NULL, 0);
}

static uint64_t h_ok(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(a);
    UNUSED(f);
    UNUSED(t);
    return S_OK;
}

static uint64_t h_get_count(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    put32(a[1], o->count);
    return S_OK;
}

static uint64_t h_get_item_by_index(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    if ((uint32_t)a[1] >= o->count)
        return E_INVALIDARG;
    const struct attribute *v = &o->attrs[(uint32_t)a[1]];
    if (a[2])
        memcpy(w64_ptr(a[2]), v->key, 16);
    return to_variant(v, a[3]);
}

static uint64_t h_copy_all(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    struct object *to = ours(a[1]);
    if (!to)
        return E_INVALIDARG;
    if (to == o)
        return S_OK;
    delete_all(to);
    for (uint32_t i = 0; i < o->count; i++) {
        const struct attribute *v = &o->attrs[i];
        uint8_t *data = v->data ? copy_of(v->data, v->size) : NULL;
        if (v->data && !data)
            return E_OUTOFMEMORY;
        set(to, v->key, v->vt, v->value, data, v->size);
    }
    return S_OK;
}

/* IMFMediaType */
static uint64_t h_major_type(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct attribute *v = find(w64_ptr(a[0]), mt_major);
    if (!v || v->vt != VT_CLSID)
        return MF_E_ATTRIBUTENOTFOUND;
    memcpy(w64_ptr(a[1]), v->data, 16);
    return S_OK;
}

static uint64_t h_is_compressed(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct attribute *v = find(w64_ptr(a[0]), mt_independent);
    put32(a[1], !(v && v->value));
    return S_OK;
}

static uint64_t h_is_equal(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]), *other = ours(a[1]);
    if (!other)
        return E_INVALIDARG;
    const struct attribute *major = find(o, mt_major), *sub = find(o, mt_subtype);
    bool same = major && same_value(major, find(other, mt_major)) &&
                (!sub || same_value(sub, find(other, mt_subtype)));
    put32(a[2], same ? 0xf : 0); /* MF_MEDIATYPE_EQUAL_*: all or nothing */
    return same ? S_OK : S_FALSE;
}

static uint64_t h_representation(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    UNUSED(a);
    return E_NOTIMPL;
}

/* IMFSample and the lists the other objects hold */
static uint64_t h_get_number(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    put32(a[1], o->number);
    return S_OK;
}

static uint64_t h_set_number(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    o->number = (uint32_t)a[1];
    return S_OK;
}

static uint64_t h_sample_time(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    const struct object *o = w64_ptr(a[0]);
    bool duration = t != NULL;
    if (!(duration ? o->has_duration : o->has_time))
        return duration ? MF_E_NO_SAMPLE_DURATION : MF_E_NO_SAMPLE_TIMESTAMP;
    put64(a[1], (uint64_t)(duration ? o->duration : o->time));
    return S_OK;
}

static uint64_t h_set_sample_time(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    struct object *o = w64_ptr(a[0]);
    if (t) {
        o->duration = (int64_t)a[1];
        o->has_duration = true;
    } else {
        o->time = (int64_t)a[1];
        o->has_time = true;
    }
    return S_OK;
}

static uint64_t h_item_count(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    put32(a[1], o->items);
    return S_OK;
}

static uint64_t item_out(const struct object *o, uint32_t index, uint64_t out)
{
    if (index >= o->items)
        return MF_E_INVALIDINDEX;
    call_method(o->item[index], 1);
    put64(out, o->item[index]);
    return S_OK;
}

static uint64_t add_item(struct object *o, uint64_t item)
{
    if (!item)
        return E_POINTER;
    if (o->items == ITEMS)
        return E_OUTOFMEMORY;
    call_method(item, 1);
    o->item[o->items++] = item;
    return S_OK;
}

static uint64_t h_get_buffer(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return item_out(w64_ptr(a[0]), (uint32_t)a[1], a[2]);
}

static uint64_t h_add_buffer(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return add_item(w64_ptr(a[0]), a[1]);
}

static uint64_t h_remove_buffer(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    uint32_t i = (uint32_t)a[1];
    if (i >= o->items)
        return E_INVALIDARG;
    uint64_t gone = o->item[i];
    for (o->items--; i < o->items; i++)
        o->item[i] = o->item[i + 1];
    call_method(gone, 2);
    return S_OK;
}

static uint64_t h_remove_buffers(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    while (o->items)
        call_method(o->item[--o->items], 2);
    return S_OK;
}

/* a sample's buffers are ours or the program's: only our own can be measured and copied */
static uint32_t total_length(const struct object *o)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < o->items; i++) {
        const struct object *b = ours(o->item[i]);
        n += b && b->kind == OBJ_BUFFER ? b->number : 0;
    }
    return n;
}

static uint64_t h_total_length(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    put32(a[1], total_length(w64_ptr(a[0])));
    return S_OK;
}

static uint64_t copy_sample(const struct object *o, struct object *to)
{
    if (to->capacity < total_length(o))
        return MF_E_BUFFERTOOSMALL;
    to->number = 0;
    for (uint32_t i = 0; i < o->items; i++) {
        const struct object *b = ours(o->item[i]);
        if (b && b->kind == OBJ_BUFFER) {
            memcpy(to->bytes + to->number, b->bytes, b->number);
            to->number += b->number;
        }
    }
    return S_OK;
}

static uint64_t h_copy_to_buffer(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *to = ours(a[1]);
    return to && to->kind == OBJ_BUFFER ? copy_sample(w64_ptr(a[0]), to) : E_INVALIDARG;
}

static struct object *make_buffer(uint32_t size)
{
    struct object *b = make(OBJ_BUFFER);
    if (b && !(b->bytes = w32_zalloc(size ? size : 1))) {
        destroy(b);
        return NULL;
    }
    if (b)
        b->capacity = size;
    return b;
}

static uint64_t h_contiguous(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    if (!o->items)
        return MF_E_INVALIDINDEX;
    if (o->items > 1) {
        struct object *one = make_buffer(total_length(o));
        if (!one)
            return E_OUTOFMEMORY;
        copy_sample(o, one);
        while (o->items)
            call_method(o->item[--o->items], 2);
        o->item[o->items++] = (uintptr_t)one; /* its first reference */
    }
    return item_out(o, 0, a[1]);
}

/* IMFMediaBuffer */
static uint64_t h_lock(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    if (!a[1])
        return E_POINTER;
    put64(a[1], (uintptr_t)o->bytes);
    put32(a[2], o->capacity);
    put32(a[3], o->number);
    return S_OK;
}

static uint64_t h_set_length(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *o = w64_ptr(a[0]);
    if ((uint32_t)a[1] > o->capacity)
        return E_INVALIDARG;
    o->number = (uint32_t)a[1];
    return S_OK;
}

static uint64_t h_max_length(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    put32(a[1], o->capacity);
    return S_OK;
}

/* IMFStreamDescriptor and its IMFMediaTypeHandler */
static uint64_t h_type_handler(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *stream = w64_ptr(a[0]), *handler = make(OBJ_HANDLER);
    if (handler) {
        handler->owner = stream;
        add_item(handler, a[0]); /* keeps the stream alive */
    }
    return hand_out(handler, a[1]);
}

static uint64_t h_supported(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *stream = ((struct object *)w64_ptr(a[0]))->owner, *type = ours(a[1]);
    put64(a[2], 0);
    const struct attribute *sub = type ? find(type, mt_subtype) : NULL;
    for (uint32_t i = 0; sub && i < stream->items; i++) {
        const struct object *have = ours(stream->item[i]);
        if (have && same_value(sub, find(have, mt_subtype)))
            return S_OK;
    }
    return MF_E_INVALIDTYPE;
}

static uint64_t h_type_count(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    put32(a[1], o->owner->items);
    return S_OK;
}

static uint64_t h_type_by_index(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    return (uint32_t)a[1] < o->owner->items ? item_out(o->owner, (uint32_t)a[1], a[2]) : MF_E_NO_MORE_TYPES;
}

static uint64_t h_set_current(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    struct object *stream = ((struct object *)w64_ptr(a[0]))->owner;
    stream->current = a[1]; /* one of the stream's types, or one the program keeps */
    return a[1] ? S_OK : E_POINTER;
}

static uint64_t h_get_current(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *stream = ((struct object *)w64_ptr(a[0]))->owner;
    uint64_t type = stream->current ? stream->current : stream->items ? stream->item[0] : 0;
    call_method(type, 1);
    put64(a[1], type);
    return type ? S_OK : MF_E_INVALIDTYPE;
}

static uint64_t h_handler_major(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *stream = ((struct object *)w64_ptr(a[0]))->owner;
    const struct object *type = stream->items ? ours(stream->item[0]) : NULL;
    const struct attribute *v = type ? find(type, mt_major) : NULL;
    if (!v || v->vt != VT_CLSID)
        return MF_E_ATTRIBUTENOTFOUND;
    memcpy(w64_ptr(a[1]), v->data, 16);
    return S_OK;
}

/* IMFPresentationDescriptor: bit i of number says stream i is selected */
static uint64_t h_stream_by_index(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    uint32_t i = (uint32_t)a[1];
    if (i >= o->items)
        return MF_E_INVALIDSTREAMNUMBER;
    put32(a[2], o->number >> i & 1);
    return item_out(o, i, a[3]);
}

static uint64_t h_select(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    struct object *o = w64_ptr(a[0]);
    uint32_t i = (uint32_t)a[1];
    if (i >= o->items)
        return MF_E_INVALIDSTREAMNUMBER;
    o->number = t ? o->number | 1u << i : o->number & ~(1u << i);
    return S_OK;
}

static uint64_t h_clone(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const struct object *o = w64_ptr(a[0]);
    struct object *copy = make(OBJ_PRESENTATION);
    if (copy) {
        for (uint32_t i = 0; i < o->items; i++)
            add_item(copy, o->item[i]);
        copy->number = o->number;
    }
    return hand_out(copy, a[1]);
}

/* IMFMediaEventQueue: nothing raises events yet */
static uint64_t h_no_events(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    put64(a[2], 0); /* GetEvent(flags, out); EndGetEvent(result, out) */
    return MF_E_NO_EVENTS_AVAILABLE;
}

struct method {
    w64_handler fn;
    uintptr_t arg;
};

#define UNKNOWN_METHODS {h_query, 0}, {h_add_ref, 0}, {h_release, 0}
#define ATTRIBUTE_METHODS                                                                                              \
    UNKNOWN_METHODS, {h_get_item, 0}, {h_get_item_type, 0}, {h_compare_item, 0}, {h_compare, 0}, {h_get_uint32, 0},    \
        {h_get_uint64, VT_UI8}, {h_get_uint64, VT_R8}, {h_get_guid, 0}, {h_get_string_length, 0}, {h_get_string, 0},   \
        {h_get_allocated, VT_LPWSTR}, {h_get_blob_size, 0}, {h_get_blob, 0}, {h_get_allocated, VT_BLOB},               \
        {h_get_unknown, 0}, {h_set_item, 0}, {h_delete_item, 0}, {h_delete_all, 0}, {h_set_uint32, 0},                 \
        {h_set_uint64, 0}, {h_set_double, 0}, {h_set_guid, 0}, {h_set_string, 0}, {h_set_blob, 0}, {h_set_unknown, 0}, \
        {h_ok, 0}, {h_ok, 0}, {h_get_count, 0}, {h_get_item_by_index, 0}, {h_copy_all, 0}

static const struct method attributes_methods[] = {ATTRIBUTE_METHODS};
static const struct method type_methods[] = {
    ATTRIBUTE_METHODS, {h_major_type, 0}, {h_is_compressed, 0}, {h_is_equal, 0}, {h_representation, 0}, {h_ok, 0}};
static const struct method sample_methods[] = {
    ATTRIBUTE_METHODS,     {h_get_number, 0},     {h_set_number, 0},     {h_sample_time, 0},  {h_set_sample_time, 0},
    {h_sample_time, 1},    {h_set_sample_time, 1}, {h_item_count, 0},    {h_get_buffer, 0},   {h_contiguous, 0},
    {h_add_buffer, 0},     {h_remove_buffer, 0},  {h_remove_buffers, 0}, {h_total_length, 0}, {h_copy_to_buffer, 0}};
/* Lock, Unlock, GetCurrentLength, SetCurrentLength, GetMaxLength */
static const struct method buffer_methods[] = {UNKNOWN_METHODS,   {h_lock, 0},        {h_ok, 0},
                                               {h_get_number, 0}, {h_set_length, 0},  {h_max_length, 0}};
static const struct method stream_methods[] = {ATTRIBUTE_METHODS, {h_get_number, 0}, {h_type_handler, 0}};
static const struct method presentation_methods[] = {
    ATTRIBUTE_METHODS, {h_item_count, 0}, {h_stream_by_index, 0}, {h_select, 1}, {h_select, 0}, {h_clone, 0}};
static const struct method handler_methods[] = {
    UNKNOWN_METHODS,      {h_supported, 0},   {h_type_count, 0},  {h_type_by_index, 0},
    {h_set_current, 0},   {h_get_current, 0}, {h_handler_major, 0}};
/* GetEvent, BeginGetEvent, EndGetEvent, QueueEvent, QueueEventParamVar, QueueEventParamUnk, Shutdown */
static const struct method queue_methods[] = {UNKNOWN_METHODS, {h_no_events, 0}, {h_ok, 0}, {h_no_events, 0},
                                              {h_ok, 0},       {h_ok, 0},        {h_ok, 0}, {h_ok, 0}};

#define KIND(m) {m, ARRAY_SIZE(m)}
static const struct {
    const struct method *methods;
    size_t count;
} kinds[OBJ_KINDS] = {
    [OBJ_ATTRIBUTES] = KIND(attributes_methods), [OBJ_TYPE] = KIND(type_methods),
    [OBJ_SAMPLE] = KIND(sample_methods),         [OBJ_BUFFER] = KIND(buffer_methods),
    [OBJ_STREAM] = KIND(stream_methods),         [OBJ_PRESENTATION] = KIND(presentation_methods),
    [OBJ_HANDLER] = KIND(handler_methods),       [OBJ_QUEUE] = KIND(queue_methods),
};

static uint64_t vtable(int kind)
{
    if (!vtables[kind]) {
        uint64_t *v = w32_zalloc(kinds[kind].count * sizeof(uint64_t));
        for (size_t i = 0; v && i < kinds[kind].count; i++) {
            const struct method *m = &kinds[kind].methods[i];
            void *stub = m->arg ? w64_target_stub(m->fn, (void *)m->arg) : w64_kernel_stub(m->fn, "mfplat method");
            if (!stub)
                return 0;
            v[i] = (uintptr_t)stub;
        }
        vtables[kind] = (uintptr_t)v;
    }
    return vtables[kind];
}

static struct object *make(int kind)
{
    uint64_t v = vtable(kind);
    struct object *o = v ? w32_zalloc(sizeof(*o)) : NULL;
    if (o) {
        o->vtbl = v;
        o->kind = kind;
        o->refs = 1;
    }
    return o;
}

/* MFCreateAttributes(out, size), MFCreateMediaType(out), MFCreateSample(out), MFCreateEventQueue(out) */
static uint64_t create(int kind, uint64_t out)
{
    return out ? hand_out(make(kind), out) : E_POINTER;
}

#define CREATE(name, kind)                                               \
    static uint64_t name(uint64_t *a, const uint64_t *f, void *t)        \
    {                                                                    \
        UNUSED(f);                                                       \
        UNUSED(t);                                                       \
        return create(kind, a[0]);                                       \
    }
CREATE(h_create_attributes, OBJ_ATTRIBUTES)
CREATE(h_create_type, OBJ_TYPE)
CREATE(h_create_sample, OBJ_SAMPLE)
CREATE(h_create_queue, OBJ_QUEUE)

/* MFCreateMemoryBuffer(size, out) */
static uint64_t h_create_buffer(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return a[1] ? hand_out(make_buffer((uint32_t)a[0]), a[1]) : E_POINTER;
}

/* MFCreateAlignedMemoryBuffer(size, alignment, out): the heap's alignment is enough */
static uint64_t h_create_aligned(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return a[2] ? hand_out(make_buffer((uint32_t)a[0]), a[2]) : E_POINTER;
}

/* MFCreateStreamDescriptor(id, count, types, out) and MFCreatePresentationDescriptor(count, streams, out) */
static uint64_t create_list(int kind, uint32_t count, uint64_t items, uint64_t out)
{
    if (!out || !items || !count || count > ITEMS)
        return E_INVALIDARG;
    struct object *o = make(kind);
    for (uint32_t i = 0; o && i < count; i++)
        add_item(o, get64(items + 8ull * i));
    return hand_out(o, out);
}

static uint64_t h_create_stream(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    uint64_t r = create_list(OBJ_STREAM, (uint32_t)a[1], a[2], a[3]);
    if (r == S_OK)
        ((struct object *)w64_ptr(get64(a[3])))->number = (uint32_t)a[0];
    return r;
}

static uint64_t h_create_presentation(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return create_list(OBJ_PRESENTATION, (uint32_t)a[0], a[1], a[2]);
}

static const struct w64_export mfplat_exports[] = {
    W64_FN("MFStartup", h_ok),
    W64_FN("MFShutdown", h_ok),
    W64_FN("MFLockPlatform", h_ok),
    W64_FN("MFUnlockPlatform", h_ok),
    W64_FN("MFCreateAttributes", h_create_attributes),
    W64_FN("MFCreateMediaType", h_create_type),
    W64_FN("MFCreateSample", h_create_sample),
    W64_FN("MFCreateMemoryBuffer", h_create_buffer),
    W64_FN("MFCreateAlignedMemoryBuffer", h_create_aligned),
    W64_FN("MFCreateEventQueue", h_create_queue),
    W64_FN("MFCreateStreamDescriptor", h_create_stream),
    W64_FN("MFCreatePresentationDescriptor", h_create_presentation),
};

W64_EXPORTS(mfplat_module, "mfplat.dll", mfplat_exports);

#endif
