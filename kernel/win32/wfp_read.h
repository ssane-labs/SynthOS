/* Reading the Windows Filtering Platform's management structures (FWPM_FILTER0, FWPM_SUBLAYER0, ...) into the
   engine's fixed ones, in the 32-bit or the 64-bit layout: shared by fwpuclnt.dll (kernel/win32/wfp.c), where a
   program's bitness picks the layout, and fwpkclnt.sys in the driver host (kernel/ntk/wfpk.inc), always 64-bit.
   The includer defines X64 (true for the 64-bit layout) and w64_ptr (a 64-bit pointer field as a pointer). */

#ifndef WFP_READ_H
#define WFP_READ_H

#include <synth/string.h>
#include <synth/wfp.h>

#define FWP_E_NULL_POINTER 0x8032001cu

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
#define F_CONTEXT (X64 ? 0x98u : 0x70u) /* rawContext */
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
static void narrow_to(const uint16_t *w, char *out, size_t cap, bool lower)
{
    size_t n = 0;
    while (w && w[n] && n + 1 < cap) {
        uint16_t c = w[n];
        out[n] = c < 0x80 ? (char)(lower && c >= 'A' && c <= 'Z' ? c + 32 : c) : '?';
        n++;
    }
    out[n] = 0;
}

static void display_data(const void *obj, struct wfp_object *o)
{
    narrow_to((const uint16_t *)ptr_at(obj, 0x10), o->name, sizeof(o->name), false);
    narrow_to((const uint16_t *)ptr_at(obj, 0x10 + PS), o->desc, sizeof(o->desc), false);
}

static void provider_key(const void *obj, size_t off, uint8_t *key, uint32_t *has)
{
    const uint8_t *k = ptr_at(obj, off);
    *has = k != NULL;
    if (k)
        memcpy(key, k, 16);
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
        const uint16_t *w = (const uint16_t *)ptr_at(p, PS);
        uint16_t buf[WFP_TEXT];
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

/* an FWPM_PROVIDER0, FWPM_SUBLAYER0, FWPM_CALLOUT0 */
static void read_provider(const uint8_t *p, struct wfp_object *o)
{
    *o = (struct wfp_object){0};
    memcpy(o->key, p, 16);
    display_data(p, o);
    o->flags = u32_at(p, O_FLAGS);
    narrow_to((const uint16_t *)ptr_at(p, P_SERVICE), o->service, sizeof(o->service), false);
}

static void read_sublayer(const uint8_t *s, struct wfp_object *o)
{
    *o = (struct wfp_object){0};
    memcpy(o->key, s, 16);
    display_data(s, o);
    o->flags = u32_at(s, O_FLAGS);
    provider_key(s, O_PROVIDER, o->provider, &o->has_provider);
    uint16_t w;
    memcpy(&w, s + S_WEIGHT, 2);
    o->weight = w;
}

static void read_callout(const uint8_t *c, struct wfp_object *o)
{
    *o = (struct wfp_object){0};
    memcpy(o->key, c, 16);
    display_data(c, o);
    o->flags = u32_at(c, O_FLAGS);
    provider_key(c, O_PROVIDER, o->provider, &o->has_provider);
    memcpy(o->layer, c + CO_LAYER, 16);
}

/* an FWPM_FILTER0 */
static uint32_t read_filter(const uint8_t *filter, struct wfp_filter *f)
{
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
    memcpy(&f->context, filter + F_CONTEXT, 8);
    return st;
}

#endif
