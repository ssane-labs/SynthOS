/* The graphics device (include/synth/gd.h): resources, views, shaders and a context whose draws run the program's
   DXBC shaders on the software rasterizer, with Direct3D's input assembly, depth, stencil and blending. */

#if defined(__x86_64__) || defined(RS_HOST)

#include <synth/raster.h>
#include <synth/tess.h>

#include "gd_internal.h"
#include "gmath.h"

#ifdef RS_HOST
#include <stdlib.h>
#include <string.h>
#define kmalloc malloc
#define kfree free
static void *kzalloc(size_t n)
{
    return calloc(1, n);
}
static void *kmalloc_pages(size_t n)
{
    void *p = aligned_alloc(4096, n);
    if (p)
        memset(p, 0, n);
    return p;
}
#define kfree_pages free
static void hal_parallel(void (*fn)(void *ctx, int from, int to), void *ctx, int count, int grain)
{
    (void)grain;
    fn(ctx, 0, count);
}
static int hal_parallel_cpus(void)
{
    return 1;
}
#else
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/string.h>
#include <synth/vmm.h>
#endif

#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000eu
#define MAX_BYTES ((size_t)1 << 31) /* one resource */

void gd_texture_init(void);

static struct gd_stats stats;

void gd_get_stats(struct gd_stats *out)
{
    gd_host_count(&stats.pixels);
    *out = stats;
}

static void note_fault(const char *what)
{
    if (__atomic_add_fetch(&stats.shader_faults, 1, __ATOMIC_RELAXED) > 1)
        return; /* the first fault says why; the others come from the same shader */
    size_t i = 0;
    for (; what[i] && i < sizeof(stats.last_fault) - 1; i++)
        stats.last_fault[i] = what[i];
    stats.last_fault[i] = 0;
}

/* ---- resources */

static uint32_t mip_size(uint32_t v, uint32_t m)
{
    v >>= m;
    return v ? v : 1;
}

static uint32_t full_chain(uint32_t w, uint32_t h, uint32_t d)
{
    uint32_t big = w > h ? w : h, n = 1;
    big = big > d ? big : d;
    while (big > 1)
        big >>= 1, n++;
    return n;
}

struct gd_resource *gd_resource_create(const struct gd_res_desc *desc, const struct gd_init *init, uint32_t *error)
{
    gd_texture_init();
    *error = E_INVALIDARG;
    struct gd_res_desc d = *desc;
    if (d.dim < GD_BUFFER || d.dim > GD_TEX3D || !d.width)
        return NULL;
    uint32_t block = 1, bytes = 1;
    if (d.dim == GD_BUFFER) {
        d.height = d.depth = d.mips = d.array = 1;
    } else {
        bytes = gd_format_bytes(d.format, &block);
        if (!bytes)
            return NULL;
        d.height = d.dim == GD_TEX1D ? 1 : (d.height ? d.height : 1);
        d.depth = d.dim == GD_TEX3D ? (d.depth ? d.depth : 1) : 1;
        d.array = d.dim == GD_TEX3D ? 1 : (d.array ? d.array : 1);
        uint32_t chain = full_chain(d.width, d.height, d.depth);
        d.mips = d.mips && d.mips <= chain ? d.mips : (d.mips ? 0 : chain);
        if (!d.mips || d.width > 16384 || d.height > 16384 || d.depth > 2048 || d.array > 2048)
            return NULL;
    }
    struct gd_resource *r = kzalloc(sizeof(*r));
    if (!r) {
        *error = E_OUTOFMEMORY;
        return NULL;
    }
    r->refs = 1;
    r->d = d;
    r->subs = d.mips * d.array;
    r->lay = kzalloc(sizeof(*r->lay) * r->subs);
    r->off = kzalloc(sizeof(*r->off) * r->subs);
    if (!r->lay || !r->off)
        goto oom;
    size_t total = 0;
    for (uint32_t s = 0; s < d.array; s++)
        for (uint32_t m = 0; m < d.mips; m++) {
            struct gd_layout *l = &r->lay[m + s * d.mips];
            if (d.dim == GD_BUFFER) {
                *l = (struct gd_layout){d.width, d.width, d.width, d.width, 1, 1};
            } else {
                l->width = mip_size(d.width, m), l->height = mip_size(d.height, m), l->depth = mip_size(d.depth, m);
                uint32_t bw = (l->width + block - 1) / block, bh = (l->height + block - 1) / block;
                l->row_pitch = bw * bytes;
                l->slice_pitch = l->row_pitch * bh;
                l->size = l->slice_pitch * l->depth;
            }
            r->off[m + s * d.mips] = total;
            total += ((size_t)l->size + 15) & ~(size_t)15;
            if (total > MAX_BYTES) {
                *error = E_OUTOFMEMORY;
                goto fail;
            }
        }
    r->size = total;
    r->alloc = total ? (total + 4095) & ~(size_t)4095 : 4096;
    r->data = kmalloc_pages(r->alloc);
    if (!r->data)
        goto oom;
    if (init)
        for (uint32_t i = 0; i < r->subs; i++)
            if (init[i].data) {
                const struct gd_layout *l = &r->lay[i];
                gd_update(r, i, NULL, (const void *)(uintptr_t)init[i].data,
                          init[i].row_pitch ? init[i].row_pitch : l->row_pitch,
                          init[i].slice_pitch ? init[i].slice_pitch : l->slice_pitch);
            }
    *error = 0;
    return r;
oom:
    *error = E_OUTOFMEMORY;
fail:
    kfree(r->lay);
    kfree(r->off);
    kfree(r);
    return NULL;
}

void gd_resource_ref(struct gd_resource *r)
{
    if (r)
        __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED);
}

uint32_t gd_res_samples(const struct gd_resource *r)
{
    uint32_t n = r ? r->d.samples : 1;
    return r && r->d.dim == GD_TEX2D && r->d.mips == 1 && (n == 2 || n == 4 || n == 8) ? n : 1;
}

const uint8_t *gd_ms_read(const struct gd_resource *r, uint32_t sub, uint32_t k)
{
    uint32_t n = gd_res_samples(r);
    if (sub >= r->subs)
        return NULL;
    if (n == 1 || !r->ms || !r->ms_valid[sub] || k >= n)
        return r->data + r->off[sub];
    return r->ms + ((size_t)sub * n + k) * r->ms_plane;
}

uint8_t *gd_ms_plane(struct gd_resource *r, uint32_t sub, uint32_t k)
{
    uint32_t n = gd_res_samples(r);
    return r->ms && sub < r->subs && k < n ? r->ms + ((size_t)sub * n + k) * r->ms_plane : NULL;
}

bool gd_ms_prepare(struct gd_resource *r, uint32_t sub)
{
    uint32_t n = gd_res_samples(r);
    if (n == 1 || sub >= r->subs)
        return false;
    if (!r->ms) {
        size_t plane = ((size_t)r->lay[0].size + 15) & ~(size_t)15, bytes = plane * n * r->subs;
        size_t alloc = (bytes + 4095) & ~(size_t)4095;
        uint8_t *ms = bytes <= MAX_BYTES ? kmalloc_pages(alloc) : NULL, *valid = kzalloc(r->subs);
        if (!ms || !valid) {
            if (ms)
                kfree_pages(ms);
            kfree(valid);
            return false;
        }
        r->ms = ms, r->ms_valid = valid, r->ms_plane = plane, r->ms_alloc = alloc;
    }
    if (!r->ms_valid[sub]) { /* every sample starts as the resolved picture */
        gd_host_cpu(r, false);
        for (uint32_t k = 0; k < n; k++)
            memcpy(gd_ms_plane(r, sub, k), r->data + r->off[sub], r->lay[sub].size);
        r->ms_valid[sub] = 1;
    }
    return true;
}

void gd_ms_forget(struct gd_resource *r)
{
    if (r && r->ms_valid)
        memset(r->ms_valid, 0, r->subs);
}

void gd_resource_unref(struct gd_resource *r)
{
    if (!r || __atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL))
        return;
    gd_host_forget_resource(r);
    if (r->ms)
        kfree_pages(r->ms);
    kfree(r->ms_valid);
    kfree_pages(r->data);
    kfree(r->lay);
    kfree(r->off);
    kfree(r);
}

uint8_t *gd_resource_memory(struct gd_resource *r, uint32_t *bytes)
{
    *bytes = (uint32_t)r->alloc;
    return r->data;
}

void gd_resource_desc(const struct gd_resource *r, struct gd_res_desc *out)
{
    *out = r->d;
}

uint32_t gd_subresources(const struct gd_resource *r)
{
    return r->subs;
}

uint8_t *gd_subresource(struct gd_resource *r, uint32_t sub, struct gd_layout *layout)
{
    if (!r || sub >= r->subs)
        return NULL;
    if (layout)
        *layout = r->lay[sub];
    gd_host_cpu(r, true);
    return r->data + r->off[sub];
}

uint8_t *gd_subresource_mapped(struct gd_resource *r, uint32_t sub, struct gd_layout *layout)
{
    if (!r || sub >= r->subs)
        return NULL;
    if (layout)
        *layout = r->lay[sub];
    gd_host_mapped(r);
    if (r->ms_valid) /* the program may write the resolved picture */
        r->ms_valid[sub] = 0;
    return r->data + r->off[sub];
}

void gd_resource_user_view(struct gd_resource *r, uintptr_t va)
{
    gd_host_user_view(r, va);
}

static uint32_t res_block(const struct gd_resource *r, uint32_t *bytes)
{
    uint32_t block = 1;
    *bytes = r->d.dim == GD_BUFFER ? 1 : gd_format_bytes(r->d.format, &block);
    return block;
}

void gd_update(struct gd_resource *r, uint32_t sub, const struct gd_box *box, const void *src, uint32_t row_pitch,
               uint32_t slice_pitch)
{
    if (!r || sub >= r->subs || !src)
        return;
    bool direct = gd_host_can_update(r);
    if (!direct)
        gd_host_cpu(r, true);
    if (r->ms_valid)
        r->ms_valid[sub] = 0;
    const struct gd_layout *l = &r->lay[sub];
    uint8_t *base = r->data + r->off[sub];
    if (r->d.dim == GD_BUFFER) {
        uint32_t from = box ? box->left : 0, to = box ? box->right : l->width;
        if (to > l->width)
            to = l->width;
        if (from < to) {
            memcpy(base + from, src, to - from);
            if (direct)
                gd_host_update(r, sub, &(struct gd_box){from, 0, 0, to, 1, 1});
        }
        return;
    }
    uint32_t bytes, block = res_block(r, &bytes);
    struct gd_box b = box ? *box : (struct gd_box){0, 0, 0, l->width, l->height, l->depth};
    if (b.right > l->width)
        b.right = l->width;
    if (b.bottom > l->height)
        b.bottom = l->height;
    if (b.back > l->depth)
        b.back = l->depth;
    if (b.left >= b.right || b.top >= b.bottom || b.front >= b.back)
        return;
    uint32_t bx0 = b.left / block, bx1 = (b.right + block - 1) / block;
    uint32_t by0 = b.top / block, by1 = (b.bottom + block - 1) / block;
    size_t row = (size_t)(bx1 - bx0) * bytes;
    for (uint32_t z = b.front; z < b.back; z++)
        for (uint32_t y = by0; y < by1; y++)
            memcpy(base + (size_t)z * l->slice_pitch + (size_t)y * l->row_pitch + (size_t)bx0 * bytes,
                   (const uint8_t *)src + (size_t)(z - b.front) * slice_pitch + (size_t)(y - by0) * row_pitch, row);
    if (direct)
        gd_host_update(r, sub, &b);
}

/* how many bytes gd_update reads from src for this box and these pitches */
size_t gd_update_size(struct gd_resource *r, uint32_t sub, const struct gd_box *box, uint32_t row_pitch,
                      uint32_t slice_pitch)
{
    if (!r || sub >= r->subs)
        return 0;
    const struct gd_layout *l = &r->lay[sub];
    if (r->d.dim == GD_BUFFER) {
        uint32_t from = box ? box->left : 0, to = box ? box->right : l->width;
        return to > l->width ? (from < l->width ? l->width - from : 0) : (from < to ? to - from : 0);
    }
    uint32_t bytes, block = res_block(r, &bytes);
    struct gd_box b = box ? *box : (struct gd_box){0, 0, 0, l->width, l->height, l->depth};
    b.right = MIN(b.right, l->width);
    b.bottom = MIN(b.bottom, l->height);
    b.back = MIN(b.back, l->depth);
    if (b.left >= b.right || b.top >= b.bottom || b.front >= b.back)
        return 0;
    uint32_t bx0 = b.left / block, bx1 = (b.right + block - 1) / block;
    uint32_t by0 = b.top / block, by1 = (b.bottom + block - 1) / block;
    return (size_t)(b.back - b.front - 1) * slice_pitch + (size_t)(by1 - by0 - 1) * row_pitch +
           (size_t)(bx1 - bx0) * bytes;
}

/* a whole subresource copied: its samples go with it (a multisampled resource is only copied whole) */
static void ms_copied(struct gd_resource *dst, uint32_t dsub, const struct gd_resource *src, uint32_t ssub)
{
    uint32_t n = gd_res_samples(dst);
    if (n == 1)
        return;
    if (n == gd_res_samples(src) && src->ms && src->ms_valid[ssub] && gd_ms_prepare(dst, dsub) &&
        src->lay[ssub].size == dst->lay[dsub].size) {
        for (uint32_t k = 0; k < n; k++)
            memcpy(gd_ms_plane(dst, dsub, k), gd_ms_read(src, ssub, k), dst->lay[dsub].size);
    } else if (dst->ms_valid) {
        dst->ms_valid[dsub] = 0;
    }
}

void gd_copy_resource(struct gd_resource *dst, struct gd_resource *src)
{
    if (!dst || !src || dst == src || gd_host_copy(dst, -1, 0, 0, 0, src, -1, NULL))
        return;
    gd_host_cpu(src, false);
    gd_host_cpu(dst, true);
    if (dst->size == src->size && dst->subs == src->subs) {
        memcpy(dst->data, src->data, dst->size);
        for (uint32_t i = 0; i < dst->subs; i++)
            ms_copied(dst, i, src, i);
        return;
    }
    for (uint32_t i = 0; i < dst->subs && i < src->subs; i++)
        gd_copy_region(dst, i, 0, 0, 0, src, i, NULL);
}

void gd_copy_region(struct gd_resource *dst, uint32_t dst_sub, uint32_t x, uint32_t y, uint32_t z,
                    struct gd_resource *src, uint32_t src_sub, const struct gd_box *box)
{
    if (!dst || !src || dst_sub >= dst->subs || src_sub >= src->subs ||
        gd_host_copy(dst, (int)dst_sub, x, y, z, src, (int)src_sub, box))
        return;
    gd_host_cpu(src, false);
    gd_host_cpu(dst, true);
    ms_copied(dst, dst_sub, src, src_sub);
    const struct gd_layout *sl = &src->lay[src_sub], *dl = &dst->lay[dst_sub];
    uint8_t *sb = src->data + src->off[src_sub], *db = dst->data + dst->off[dst_sub];
    if (src->d.dim == GD_BUFFER || dst->d.dim == GD_BUFFER) {
        uint32_t from = box ? box->left : 0, to = box ? box->right : sl->width;
        to = to > sl->width ? sl->width : to;
        if (from < to && x < dl->width) {
            uint32_t n = to - from < dl->width - x ? to - from : dl->width - x;
            memmove(db + x, sb + from, n);
        }
        return;
    }
    uint32_t bytes, block = res_block(src, &bytes), dbytes, dblock = res_block(dst, &dbytes);
    if (bytes != dbytes || block != dblock)
        return;
    struct gd_box b = box ? *box : (struct gd_box){0, 0, 0, sl->width, sl->height, sl->depth};
    b.right = b.right > sl->width ? sl->width : b.right;
    b.bottom = b.bottom > sl->height ? sl->height : b.bottom;
    b.back = b.back > sl->depth ? sl->depth : b.back;
    if (b.left >= b.right || b.top >= b.bottom || b.front >= b.back)
        return;
    uint32_t bw = (b.right - b.left + block - 1) / block, bh = (b.bottom - b.top + block - 1) / block;
    uint32_t dbw = (dl->width - x + block - 1) / block, dbh = (dl->height - y + block - 1) / block;
    if (x >= dl->width || y >= dl->height || z >= dl->depth)
        return;
    bw = bw < dbw ? bw : dbw, bh = bh < dbh ? bh : dbh;
    for (uint32_t k = 0; k < b.back - b.front && z + k < dl->depth; k++)
        for (uint32_t j = 0; j < bh; j++)
            memmove(db + (size_t)(z + k) * dl->slice_pitch + (size_t)(y / block + j) * dl->row_pitch +
                        (size_t)(x / block) * bytes,
                    sb + (size_t)(b.front + k) * sl->slice_pitch + (size_t)(b.top / block + j) * sl->row_pitch +
                        (size_t)(b.left / block) * bytes,
                    (size_t)bw * bytes);
}

/* ---- views */

struct gd_view *gd_view_create(struct gd_resource *r, const struct gd_view_desc *desc, uint32_t *error)
{
    *error = E_INVALIDARG;
    if (!r || !desc || desc->kind < GD_VIEW_SRV || desc->kind > GD_VIEW_UAV)
        return NULL;
    struct gd_view_desc d = *desc;
    uint32_t format = d.format ? d.format : r->d.format;
    if (d.kind == GD_VIEW_SRV || d.kind == GD_VIEW_RTV || d.kind == GD_VIEW_UAV)
        format = gd_format_typed(format);
    else if (!gd_format_depth(format)) /* a depth view of a typeless resource */
        format = format == GD_R32_TYPELESS ? GD_D32_FLOAT : format == GD_R16_TYPELESS ? GD_D16_UNORM
               : format == GD_R24G8_TYPELESS ? GD_D24_UNORM_S8_UINT
               : format == GD_R32G8X24_TYPELESS ? GD_D32_FLOAT_S8X24_UINT : format;
    int vdim;
    if (r->d.dim == GD_BUFFER) {
        vdim = VD_BUFFER;
        uint32_t block, bytes = r->d.misc & GD_MISC_BUFFER_STRUCTURED ? r->d.stride : gd_format_bytes(format, &block);
        if (!bytes)
            bytes = 4;
        if (!d.elements)
            d.elements = (uint32_t)(r->size / bytes) - d.first_element;
    } else {
        uint32_t block;
        if (!gd_format_bytes(format, &block))
            return NULL;
        switch (d.dim) {
        case 2: vdim = VD_1D; break;
        case 3: vdim = VD_1D_ARRAY; break;
        case 4: case 6: vdim = VD_2D; break;
        case 5: case 7: vdim = VD_2D_ARRAY; break;
        case 8: vdim = VD_3D; break;
        case 9: vdim = VD_CUBE; break;
        case 10: vdim = VD_CUBE_ARRAY; break;
        default:
            vdim = r->d.dim == GD_TEX1D ? (r->d.array > 1 ? VD_1D_ARRAY : VD_1D)
                 : r->d.dim == GD_TEX3D ? VD_3D
                 : (r->d.misc & GD_MISC_TEXTURECUBE) ? (r->d.array > 6 ? VD_CUBE_ARRAY : VD_CUBE)
                 : r->d.array > 1 ? VD_2D_ARRAY : VD_2D;
            break;
        }
        if (d.first_mip >= r->d.mips)
            return NULL;
        if (!d.mips || d.first_mip + d.mips > r->d.mips)
            d.mips = r->d.mips - d.first_mip;
        if (d.kind != GD_VIEW_SRV)
            d.mips = 1;
        uint32_t layers = vdim == VD_3D ? mip_size(r->d.depth, d.first_mip) : r->d.array;
        if (d.first_slice >= layers)
            d.first_slice = 0;
        if (!d.slices || d.first_slice + d.slices > layers)
            d.slices = layers - d.first_slice;
        if (vdim == VD_CUBE)
            d.slices = 6;
        if (vdim == VD_1D || vdim == VD_2D)
            d.slices = 1;
    }
    struct gd_view *v = kzalloc(sizeof(*v));
    if (!v) {
        *error = E_OUTOFMEMORY;
        return NULL;
    }
    v->refs = 1;
    v->r = r;
    gd_resource_ref(r);
    v->d = d;
    v->d.format = format;
    v->format = format;
    v->vdim = vdim;
    *error = 0;
    return v;
}

void gd_view_ref(struct gd_view *v)
{
    if (v)
        __atomic_add_fetch(&v->refs, 1, __ATOMIC_RELAXED);
}

void gd_view_unref(struct gd_view *v)
{
    if (!v || __atomic_sub_fetch(&v->refs, 1, __ATOMIC_ACQ_REL))
        return;
    gd_host_forget_view(v);
    gd_resource_unref(v->counter_res);
    gd_resource_unref(v->r);
    kfree(v);
}

struct gd_resource *gd_view_resource(struct gd_view *v)
{
    return v ? v->r : NULL;
}

void gd_view_desc(const struct gd_view *v, struct gd_view_desc *out)
{
    *out = v->d;
}

/* the subresource a render target or depth view writes, for one slice of it */
static uint8_t *target_of(struct gd_view *v, uint32_t slice, struct gd_layout *l)
{
    struct gd_resource *r = v->r;
    if (r->d.dim == GD_BUFFER)
        return NULL;
    if (r->d.dim == GD_TEX3D) {
        uint8_t *p = gd_subresource(r, v->d.first_mip, l);
        if (!p || v->d.first_slice + slice >= l->depth)
            return NULL;
        return p + (size_t)(v->d.first_slice + slice) * l->slice_pitch;
    }
    return gd_subresource(r, v->d.first_mip + (v->d.first_slice + slice) * r->d.mips, l);
}

/* slice s of a multisampled view was cleared whole: each sample is what the resolved picture now holds */
static void ms_cleared(struct gd_view *v, uint32_t s)
{
    struct gd_resource *r = v->r;
    uint32_t sub = v->d.first_mip + (v->d.first_slice + s) * r->d.mips;
    if (r->ms_valid && sub < r->subs)
        r->ms_valid[sub] = 0;
}

void gd_clear_rtv(struct gd_view *v, const float color[4])
{
    if (!v || v->r->d.dim == GD_BUFFER || gd_host_clear_rtv(v, color))
        return;
    uint32_t block, bytes = gd_format_bytes(v->format, &block);
    if (!bytes || block != 1)
        return;
    uint8_t px[16] = {0};
    uint32_t raw[4];
    int cls = gd_format_class(v->format);
    for (int i = 0; i < 4; i++) /* integer targets get the numbers the floats stand for */
        raw[i] = cls == FC_FLOAT ? U(color[i]) : cls == FC_SINT ? (uint32_t)(int32_t)color[i] : (uint32_t)color[i];
    gd_texel_store(v->format, px, raw, 15);
    for (uint32_t s = 0; s < v->d.slices; s++) {
        struct gd_layout l;
        uint8_t *p = target_of(v, s, &l);
        if (!p)
            continue;
        ms_cleared(v, s);
        for (uint32_t y = 0; y < l.height; y++) {
            uint8_t *row = p + (size_t)y * l.row_pitch;
            if (bytes == 4) {
                uint32_t w;
                memcpy(&w, px, 4);
                uint32_t *q = (uint32_t *)row;
                for (uint32_t x = 0; x < l.width; x++)
                    q[x] = w;
            } else {
                for (uint32_t x = 0; x < l.width; x++)
                    memcpy(row + (size_t)x * bytes, px, bytes);
            }
        }
    }
}

void gd_clear_dsv(struct gd_view *v, uint32_t flags, float depth, uint32_t stencil)
{
    if (!v || !gd_format_depth(v->format) || gd_host_clear_dsv(v, flags, depth, stencil))
        return;
    uint32_t f = v->format, block, bytes = gd_format_bytes(f, &block);
    for (uint32_t s = 0; s < v->d.slices; s++) {
        struct gd_layout l;
        uint8_t *p = target_of(v, s, &l);
        if (!p)
            continue;
        if ((flags & 3) == 3)
            ms_cleared(v, s);
        struct gd_resource *r = v->r;
        uint32_t sub = v->d.first_mip + (v->d.first_slice + s) * r->d.mips, n = gd_res_samples(r);
        bool keep = r->ms_valid && sub < r->subs && r->ms_valid[sub]; /* depth or stencil only: each sample too */
        for (uint32_t k = 0; k <= (keep ? n : 0); k++) {
            uint8_t *base = k ? gd_ms_plane(r, sub, k - 1) : p;
            for (uint32_t y = 0; y < l.height; y++)
                for (uint32_t x = 0; x < l.width; x++) {
                    uint8_t *t = base + (size_t)y * l.row_pitch + (size_t)x * bytes;
                    if (flags & 1)
                        gd_depth_write(f, t, depth);
                    if (flags & 2)
                        gd_stencil_write(f, t, stencil);
                }
        }
    }
}

void gd_generate_mips(struct gd_view *v)
{
    if (!v || v->r->d.dim == GD_BUFFER || v->r->d.dim == GD_TEX3D || gd_host_generate_mips(v))
        return;
    struct gd_resource *r = v->r;
    uint32_t f = v->format, block, bytes = gd_format_bytes(f, &block);
    if (!bytes || block != 1 || gd_format_class(f) != FC_FLOAT)
        return;
    for (uint32_t s = v->d.first_slice; s < v->d.first_slice + v->d.slices; s++)
        for (uint32_t m = v->d.first_mip; m + 1 < v->d.first_mip + v->d.mips; m++) {
            struct gd_layout a = {0}, b = {0};
            const uint8_t *src = gd_subresource(r, m + s * r->d.mips, &a);
            uint8_t *dst = gd_subresource(r, m + 1 + s * r->d.mips, &b);
            if (!src || !dst)
                continue;
            for (uint32_t y = 0; y < b.height; y++)
                for (uint32_t x = 0; x < b.width; x++) {
                    float sum[4] = {0, 0, 0, 0};
                    for (int k = 0; k < 4; k++) {
                        uint32_t sx = x * 2 + (uint32_t)(k & 1), sy = y * 2 + (uint32_t)(k >> 1), t[4];
                        sx = sx < a.width ? sx : a.width - 1, sy = sy < a.height ? sy : a.height - 1;
                        gd_texel_load(f, src + (size_t)sy * a.row_pitch + (size_t)sx * bytes, 0, 0, t);
                        for (int c = 0; c < 4; c++)
                            sum[c] += F(t[c]);
                    }
                    uint32_t o[4];
                    for (int c = 0; c < 4; c++)
                        o[c] = U(sum[c] * 0.25f);
                    gd_texel_store(f, dst + (size_t)y * b.row_pitch + (size_t)x * bytes, o, 15);
                }
        }
}

/* ---- shaders */


struct gd_shader *gd_shader_create(const void *blob, uint32_t size, char error[64])
{
    struct gd_shader *s = kzalloc(sizeof(*s));
    if (!s) {
        memcpy(error, "out of memory", 14);
        return NULL;
    }
    if (!dxbc_parse(&s->sh, blob, size)) {
        memcpy(error, s->sh.error, sizeof(s->sh.error));
        kfree(s);
        return NULL;
    }
    s->refs = 1;
    static uint32_t serials;
    s->serial = __atomic_add_fetch(&serials, 1, __ATOMIC_RELAXED);
    error[0] = 0;
    return s;
}

void gd_shader_ref(struct gd_shader *s)
{
    if (s)
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
}

void gd_shader_unref(struct gd_shader *s)
{
    if (!s || __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL))
        return;
    gd_host_forget_shader(s);
    gd_resource_unref(s->icb_buf);
    dxbc_free(&s->sh);
    kfree(s->so);
    kfree(s);
}

int gd_shader_stage(const struct gd_shader *s)
{
    return (int)s->sh.stage;
}

/* ---- the context */


static const struct gd_raster default_raster = {.fill = 3, .cull = 3, .depth_clip = 1};
static const struct gd_depth default_depth = {.depth_enable = 1, .write_mask = 1, .func = 2, .read_mask = 0xff,
                                              .write_mask_stencil = 0xff, .front = {1, 1, 1, 8},
                                              .back = {1, 1, 1, 8}};
static const struct gd_sampler default_sampler = {.filter = 0x15, .address_u = 3, .address_v = 3, .address_w = 3,
                                                  .max_anisotropy = 1, .compare = 1, .border = {1, 1, 1, 1},
                                                  .min_lod = -3.4e38f, .max_lod = 3.4e38f};

static void default_blend(struct gd_blend *b)
{
    memset(b, 0, sizeof(*b));
    for (int i = 0; i < 8; i++)
        b->rt[i] = (struct gd_blend_target){0, 2, 1, 1, 2, 1, 1, 15};
}

struct gd_context *gd_context_create(void)
{
    gd_texture_init();
    struct gd_context *c = kzalloc(sizeof(*c));
    if (c)
        gd_context_clear(c);
    return c;
}

void gd_context_clear(struct gd_context *c)
{
    for (int s = 0; s < GD_STAGES; s++) {
        struct stage *st = &c->stage[s];
        gd_shader_unref(st->shader);
        for (int i = 0; i < GD_SLOTS_CB; i++)
            gd_resource_unref(st->cb[i]);
        for (int i = 0; i < GD_SLOTS_SRV; i++)
            gd_view_unref(st->srv[i]);
        for (int i = 0; i < GD_SLOTS_UAV; i++)
            gd_view_unref(st->uav[i]);
    }
    for (int i = 0; i < GD_SLOTS_VB; i++)
        gd_resource_unref(c->vb[i]);
    gd_resource_unref(c->ib);
    for (int i = 0; i < 8; i++)
        gd_view_unref(c->rtv[i]);
    gd_view_unref(c->dsv);
    for (int i = 0; i < GD_SLOTS_SO; i++)
        gd_resource_unref(c->so[i]);
    memset(c, 0, sizeof(*c));
    c->raster = default_raster;
    c->depth = default_depth;
    default_blend(&c->blend);
    c->blend_factor[0] = c->blend_factor[1] = c->blend_factor[2] = c->blend_factor[3] = 1;
    c->sample_mask = 0xffffffffu;
}

void gd_context_destroy(struct gd_context *c)
{
    if (!c)
        return;
    gd_context_clear(c);
    kfree(c);
}

void gd_set_vertex_buffer(struct gd_context *c, uint32_t slot, struct gd_resource *r, uint32_t stride, uint32_t offset)
{
    if (slot >= GD_SLOTS_VB)
        return;
    gd_resource_ref(r);
    gd_resource_unref(c->vb[slot]);
    c->vb[slot] = r, c->vb_stride[slot] = stride, c->vb_offset[slot] = offset;
}

void gd_set_index_buffer(struct gd_context *c, struct gd_resource *r, uint32_t format, uint32_t offset)
{
    gd_resource_ref(r);
    gd_resource_unref(c->ib);
    c->ib = r, c->ib_format = format, c->ib_offset = offset;
}

void gd_set_topology(struct gd_context *c, uint32_t topology)
{
    c->topology = topology;
}

void gd_set_input_layout(struct gd_context *c, const struct gd_input_layout *layout)
{
    c->has_layout = layout != NULL;
    if (layout)
        c->layout = *layout;
}

void gd_set_shader(struct gd_context *c, uint32_t stage, struct gd_shader *s)
{
    if (stage >= GD_STAGES)
        return;
    gd_shader_ref(s);
    gd_shader_unref(c->stage[stage].shader);
    c->stage[stage].shader = s;
}

void gd_set_constant_buffer(struct gd_context *c, uint32_t stage, uint32_t slot, struct gd_resource *r,
                            uint32_t first, uint32_t count)
{
    if (stage >= GD_STAGES || slot >= GD_SLOTS_CB)
        return;
    struct stage *st = &c->stage[stage];
    gd_resource_ref(r);
    gd_resource_unref(st->cb[slot]);
    st->cb[slot] = r, st->cb_first[slot] = first, st->cb_count[slot] = count;
}

void gd_set_shader_resource(struct gd_context *c, uint32_t stage, uint32_t slot, struct gd_view *v)
{
    if (stage >= GD_STAGES || slot >= GD_SLOTS_SRV)
        return;
    gd_view_ref(v);
    gd_view_unref(c->stage[stage].srv[slot]);
    c->stage[stage].srv[slot] = v;
}

void gd_set_sampler(struct gd_context *c, uint32_t stage, uint32_t slot, const struct gd_sampler *s)
{
    if (stage >= GD_STAGES || slot >= GD_SLOTS_SAMPLER)
        return;
    c->stage[stage].sampler_set[slot] = s != NULL;
    c->stage[stage].sampler[slot] = s ? *s : default_sampler;
}

void gd_set_min_lod(struct gd_resource *r, float lod)
{
    if (r)
        r->min_lod = lod > 0 ? lod : 0;
}

float gd_min_lod(const struct gd_resource *r)
{
    return r ? r->min_lod : 0;
}

void gd_set_viewports(struct gd_context *c, uint32_t count, const struct gd_viewport *v)
{
    c->nviewports = count < GD_VIEWPORTS ? count : GD_VIEWPORTS;
    if (c->nviewports)
        memcpy(c->viewports, v, sizeof(*v) * c->nviewports);
}

void gd_set_scissors(struct gd_context *c, uint32_t count, const struct gd_rect *r)
{
    c->nscissors = count < GD_VIEWPORTS ? count : GD_VIEWPORTS;
    if (c->nscissors)
        memcpy(c->scissors, r, sizeof(*r) * c->nscissors);
}

void gd_set_raster(struct gd_context *c, const struct gd_raster *r)
{
    c->raster = r ? *r : default_raster;
}

void gd_set_blend(struct gd_context *c, const struct gd_blend *b, const float factor[4], uint32_t sample_mask)
{
    if (b)
        c->blend = *b;
    else
        default_blend(&c->blend);
    for (int i = 0; i < 4; i++)
        c->blend_factor[i] = factor ? factor[i] : 1;
    c->sample_mask = sample_mask;
}

void gd_set_depth(struct gd_context *c, const struct gd_depth *d, uint32_t stencil_ref)
{
    c->depth = d ? *d : default_depth;
    c->stencil_ref = stencil_ref;
}

void gd_set_render_target(struct gd_context *c, uint32_t slot, struct gd_view *rtv)
{
    if (slot >= 8)
        return;
    gd_view_ref(rtv);
    gd_view_unref(c->rtv[slot]);
    c->rtv[slot] = rtv;
}

void gd_set_depth_target(struct gd_context *c, struct gd_view *dsv)
{
    gd_view_ref(dsv);
    gd_view_unref(c->dsv);
    c->dsv = dsv;
}

void gd_set_so_target(struct gd_context *c, uint32_t slot, struct gd_resource *r, uint32_t offset)
{
    if (slot >= GD_SLOTS_SO)
        return;
    if (r && r->d.dim != GD_BUFFER)
        r = NULL;
    gd_resource_ref(r);
    gd_resource_unref(c->so[slot]);
    c->so[slot] = r;
    if (r && offset != 0xffffffffu)
        r->so_filled = offset < r->size ? offset : (uint32_t)r->size;
}

uint32_t gd_so_filled(const struct gd_resource *r)
{
    return r ? r->so_filled : 0;
}

void gd_set_uav(struct gd_context *c, uint32_t stage, uint32_t slot, struct gd_view *v, uint32_t count)
{
    if (stage >= GD_STAGES || slot >= GD_SLOTS_UAV)
        return;
    if (v && v->d.kind != GD_VIEW_UAV)
        v = NULL;
    gd_view_ref(v);
    gd_view_unref(c->stage[stage].uav[slot]);
    c->stage[stage].uav[slot] = v;
    if (v && count != 0xffffffffu)
        v->counter = count, v->counter_on_host = false;
}

/* the hidden counter, back from the host when a draw there moved it last */
static void counter_back(struct gd_view *v)
{
    if (!v || !v->counter_on_host)
        return;
    gd_host_cpu(v->counter_res, false);
    uint32_t n;
    memcpy(&n, v->counter_res->data, 4);
    __atomic_store_n(&v->counter, n, __ATOMIC_RELEASE);
    v->counter_on_host = false;
}

/* ---- unordered access views */

/* the element of a typed view at coord: x, then y or the slice, then z or the slice */
static uint8_t *uav_elem(const struct gd_view *v, const uint32_t co[4], uint32_t *bytes_out)
{
    if (!v || !v->r)
        return NULL;
    struct gd_resource *r = v->r;
    uint32_t block, bytes = gd_format_bytes(v->format, &block);
    *bytes_out = bytes;
    if (!bytes || block != 1)
        return NULL;
    if (v->vdim == VD_BUFFER) {
        if (co[0] >= v->d.elements)
            return NULL;
        size_t at = ((size_t)v->d.first_element + co[0]) * bytes;
        return at + bytes <= r->size ? r->data + at : NULL;
    }
    uint32_t x = co[0], y = 0, z = 0, slice = 0;
    switch (v->vdim) {
    case VD_1D_ARRAY: slice = co[1]; break;
    case VD_2D: y = co[1]; break;
    case VD_2D_ARRAY: case VD_CUBE: case VD_CUBE_ARRAY: y = co[1], slice = co[2]; break;
    case VD_3D: y = co[1], z = co[2]; break;
    default: break;
    }
    struct gd_layout l;
    uint8_t *p;
    if (v->vdim == VD_3D) {
        if (z >= (v->d.slices ? v->d.slices : 1))
            return NULL;
        z += v->d.first_slice;
        p = gd_subresource(r, v->d.first_mip, &l);
    } else {
        if (slice >= (v->d.slices ? v->d.slices : 1))
            return NULL;
        p = gd_subresource(r, v->d.first_mip + (v->d.first_slice + slice) * r->d.mips, &l);
    }
    if (!p || x >= l.width || y >= l.height || z >= l.depth)
        return NULL;
    return p + (size_t)z * l.slice_pitch + (size_t)y * l.row_pitch + (size_t)x * bytes;
}

/* a raw or structured buffer view's bytes */
static uint8_t *view_bytes(const struct gd_view *v, uint32_t *size)
{
    *size = 0;
    if (!v || !v->r || v->vdim != VD_BUFFER)
        return NULL;
    const struct gd_resource *r = v->r;
    size_t bytes = (r->d.misc & GD_MISC_BUFFER_STRUCTURED) && r->d.stride ? r->d.stride : 4;
    size_t at = (size_t)v->d.first_element * bytes, n = (size_t)v->d.elements * bytes;
    if (at >= r->size)
        return NULL;
    if (at + n > r->size)
        n = r->size - at;
    *size = (uint32_t)(n > 0xffffffffu ? 0xffffffffu : n);
    gd_host_cpu(v->r, true);
    return r->data + at;
}

void gd_clear_uav(struct gd_view *v, const uint32_t value[4], bool floats)
{
    if (!v || !v->r || v->d.kind != GD_VIEW_UAV)
        return;
    bool raw = v->vdim == VD_BUFFER && ((v->d.flags & 1) || (v->r->d.misc & GD_MISC_BUFFER_STRUCTURED));
    if (raw) {
        uint32_t size;
        uint32_t *p = (uint32_t *)view_bytes(v, &size);
        for (uint32_t i = 0; p && i < size / 4; i++)
            p[i] = value[0];
        return;
    }
    uint32_t vals[4];
    int cls = gd_format_class(v->format);
    bool f32 = v->format == GD_R32_FLOAT || v->format == GD_R32G32_FLOAT || v->format == GD_R32G32B32_FLOAT ||
               v->format == GD_R32G32B32A32_FLOAT;
    for (int i = 0; i < 4; i++) {
        float f = (float)value[i] / 255.0f;
        vals[i] = floats || cls == FC_UINT || cls == FC_SINT || f32 ? value[i] : U(f);
    }
    uint32_t size[4];
    gd_view_size(v, 0, size);
    uint32_t w = size[0] ? size[0] : 1, h = 1, d = 1;
    if (v->vdim == VD_1D_ARRAY)
        h = v->d.slices;
    else if (v->vdim != VD_BUFFER && v->vdim != VD_1D)
        h = size[1] ? size[1] : 1;
    if (v->vdim == VD_2D_ARRAY || v->vdim == VD_CUBE || v->vdim == VD_CUBE_ARRAY || v->vdim == VD_3D)
        d = v->d.slices ? v->d.slices : 1;
    for (uint32_t z = 0; z < d; z++)
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint32_t co[4] = {x, y, z, 0}, bytes;
                uint8_t *p = uav_elem(v, co, &bytes);
                if (p)
                    gd_texel_store(v->format, p, vals, 15);
            }
}

uint32_t gd_uav_counter(struct gd_view *v)
{
    counter_back(v);
    return v ? __atomic_load_n(&v->counter, __ATOMIC_ACQUIRE) : 0;
}

/* ---- drawing */

#define MAX_REGS 32

enum { IN_NONE, IN_ELEMENT, IN_VERTEX_ID, IN_INSTANCE_ID };

struct vs_input {
    int kind;
    uint32_t format, mask;
    const uint8_t *base; /* the element's first byte in the vertex buffer */
    size_t limit;        /* bytes from base that are in the buffer */
    uint32_t stride, step;
    bool per_instance;
};

enum { PSIN_NONE, PSIN_VARY, PSIN_POSITION, PSIN_FRONT, PSIN_ZERO, PSIN_SAMPLE };

struct ps_input {
    int kind, from; /* varying number */
};

struct target {
    uint8_t *base;
    uint8_t *ms;  /* multisampled: sample 0's plane, the others plane bytes apart; or NULL */
    size_t plane;
    uint32_t pitch, format, bytes, w, h;
    int cls;
    struct gd_blend_target blend;
};

struct stage_env {
    const struct stage *st;
};

struct gs_out;

struct draw {
    struct gd_context *c;
    const struct dxbc_shader *vs, *ps;
    const struct dxbc_shader *gs, *last; /* the geometry shader, or NULL; the stage before the rasterizer */
    int out_n, out_pos;                  /* what vs_run gives: registers 0 .. out_n - 1 and the position's */
    struct gs_out *gso;                  /* the geometry shader's vertices */
    const struct so_decl *so;            /* while stream output runs: written, not drawn */
    const struct dxbc_shader *hs, *ds;   /* tessellation, or NULL */
    struct dxbc_env hs_env, ds_env;
    struct dxbc_env gs_env;
    struct vs_input in[MAX_REGS];
    int pos_reg, nvary;
    uint32_t rstream; /* the geometry shader's stream that is drawn: 0 .. 3 */
    uint32_t instance, first_instance;
    struct ps_input psin[MAX_REGS];
    struct dxbc_env vs_env, ps_env;
    struct target rt[8];
    int nrt;
    uint32_t write_any;
    bool dual_source;
    uint32_t samples; /* per pixel: the targets' (1: none) */
    bool per_sample;  /* the pixel shader runs once a sample (SV_SampleIndex, sample interpolation) */
    /* depth and stencil */
    uint8_t *db, *dms; /* dms: sample 0's plane of a multisampled buffer, the others dplane bytes apart */
    size_t dplane;
    uint32_t dpitch, dformat, dbytes;
    bool depth_test, depth_write, stencil;
    float bias, slope_bias, bias_clamp;
    float min_z, max_z;
    bool early;
    size_t vs_scratch, ps_scratch;
};

static void env_sample(void *ctx, int texture, int sampler, const float coord[4], const float ddx[4],
                       const float ddy[4], float lod, float bias, const int offset[3], const float *ref, float out[4])
{
    const struct stage *st = ctx;
    const struct gd_view *v = texture >= 0 && texture < GD_SLOTS_SRV ? st->srv[texture] : NULL;
    const struct gd_sampler *s = sampler >= 0 && sampler < GD_SLOTS_SAMPLER && st->sampler_set[sampler]
                                     ? &st->sampler[sampler]
                                     : &default_sampler;
    if (!v) {
        out[0] = out[1] = out[2] = out[3] = 0;
        return;
    }
    gd_sample(v, s, coord, ddx, ddy, lod, bias, offset, ref, out);
}

static void env_gather(void *ctx, int texture, int sampler, const float coord[4], const int offset[3], int component,
                       const float *ref, float out[4])
{
    const struct stage *st = ctx;
    const struct gd_view *v = texture >= 0 && texture < GD_SLOTS_SRV ? st->srv[texture] : NULL;
    const struct gd_sampler *s = sampler >= 0 && sampler < GD_SLOTS_SAMPLER && st->sampler_set[sampler]
                                     ? &st->sampler[sampler]
                                     : &default_sampler;
    gd_gather(v, s, coord, offset, component, ref, out);
}

static void env_lod(void *ctx, int texture, int sampler, const float coord[4], const float ddx[4], const float ddy[4],
                    float out[2])
{
    const struct stage *st = ctx;
    const struct gd_view *v = texture >= 0 && texture < GD_SLOTS_SRV ? st->srv[texture] : NULL;
    const struct gd_sampler *s = sampler >= 0 && sampler < GD_SLOTS_SAMPLER && st->sampler_set[sampler]
                                     ? &st->sampler[sampler]
                                     : &default_sampler;
    gd_lod(v, s, coord, ddx, ddy, out);
}

static void env_load(void *ctx, int texture, const int32_t coord[4], const int offset[3], int sample, uint32_t out[4])
{
    const struct stage *st = ctx;
    gd_texel_fetch(texture >= 0 && texture < GD_SLOTS_SRV ? st->srv[texture] : NULL, coord, offset, sample, out);
}

static uint32_t env_samples(void *ctx, int texture)
{
    const struct stage *st = ctx;
    const struct gd_view *v = texture >= 0 && texture < GD_SLOTS_SRV ? st->srv[texture] : NULL;
    return v ? gd_res_samples(v->r) : 1;
}

static void env_info(void *ctx, int texture, uint32_t mip, uint32_t out[4])
{
    const struct stage *st = ctx;
    gd_view_size(texture >= 0 && texture < GD_SLOTS_SRV ? st->srv[texture] : NULL, mip, out);
}

static uint8_t *env_buffer(void *ctx, bool uav, int slot, uint32_t *size)
{
    const struct stage *st = ctx;
    const struct gd_view *v = uav ? (slot >= 0 && slot < GD_SLOTS_UAV ? st->uav[slot] : NULL)
                                  : (slot >= 0 && slot < GD_SLOTS_SRV ? st->srv[slot] : NULL);
    return view_bytes(v, size);
}

static const struct gd_view *env_uav(void *ctx, int uav)
{
    const struct stage *st = ctx;
    return uav >= 0 && uav < GD_SLOTS_UAV ? st->uav[uav] : NULL;
}

static void env_uav_load(void *ctx, int uav, const uint32_t coord[4], uint32_t out[4])
{
    const struct gd_view *v = env_uav(ctx, uav);
    uint32_t bytes;
    uint8_t *p = uav_elem(v, coord, &bytes);
    out[0] = out[1] = out[2] = out[3] = 0;
    if (p)
        gd_texel_load(v->format, p, 0, 0, out);
}

static void env_uav_store(void *ctx, int uav, const uint32_t coord[4], const uint32_t val[4], unsigned mask)
{
    const struct gd_view *v = env_uav(ctx, uav);
    uint32_t bytes;
    uint8_t *p = uav_elem(v, coord, &bytes);
    if (p)
        gd_texel_store(v->format, p, val, mask);
}

static uint32_t *env_uav_ptr(void *ctx, int uav, const uint32_t coord[4])
{
    uint32_t bytes;
    uint8_t *p = uav_elem(env_uav(ctx, uav), coord, &bytes);
    return p && bytes == 4 ? (uint32_t *)p : NULL;
}

static void env_uav_info(void *ctx, int uav, uint32_t out[4])
{
    gd_view_size(env_uav(ctx, uav), 0, out);
}

static uint32_t *env_uav_counter(void *ctx, int uav)
{
    struct gd_view *v = (struct gd_view *)env_uav(ctx, uav);
    return v ? &v->counter : NULL;
}

static void make_env(struct dxbc_env *e, const struct stage *st)
{
    memset(e, 0, sizeof(*e));
    e->ctx = (void *)st;
    e->sample = env_sample;
    e->gather = env_gather;
    e->lod = env_lod;
    e->load = env_load;
    e->samples = env_samples;
    e->info = env_info;
    e->buffer = env_buffer;
    e->uav_load = env_uav_load;
    e->uav_store = env_uav_store;
    e->uav_ptr = env_uav_ptr;
    e->uav_info = env_uav_info;
    e->uav_counter = env_uav_counter;
    for (int i = 0; i < GD_SLOTS_CB && i < DXBC_MAX_CB; i++) {
        struct gd_resource *r = st->cb[i];
        if (!r)
            continue;
        uint32_t vec4 = (uint32_t)(r->size / 16), first = st->cb_first[i];
        if (first >= vec4)
            continue;
        e->cb[i] = (const float *)(r->data + (size_t)first * 16);
        e->cb_vec4[i] = st->cb_count[i] && st->cb_count[i] < vec4 - first ? st->cb_count[i] : vec4 - first;
    }
}

static bool same_name(const char *a, const char *b);

bool gd_shader_set_so(struct gd_shader *s, const struct gd_so_entry *e, uint32_t n, const uint32_t *strides,
                      uint32_t nstrides, uint32_t rasterized)
{
    if (!s || n > SO_MAX_ENTRIES || nstrides > GD_SLOTS_SO)
        return false;
    struct so_decl *so = kzalloc(sizeof(*so));
    if (!so)
        return false;
    so->rasterized = rasterized;
    uint32_t packed[GD_SLOTS_SO] = {0};
    for (uint32_t i = 0; i < n; i++) {
        if (e[i].slot >= GD_SLOTS_SO || !e[i].count || e[i].start + e[i].count > 4)
            goto bad;
        if (e[i].stream > 3 || (packed[e[i].slot] && so->buf_stream[e[i].slot] != e[i].stream))
            goto bad; /* a buffer takes one stream */
        packed[e[i].slot] += e[i].count * 4u;
        so->buf_stream[e[i].slot] = (uint8_t)e[i].stream;
        so->streams |= e[i].stream != 0;
        int reg = -1, comp = e[i].start;
        if (e[i].name[0]) {
            for (int k = 0; k < s->sh.nout && reg < 0; k++) {
                const struct dxbc_sig_elem *o = &s->sh.out[k];
                if (same_name(o->name, e[i].name) && o->index == e[i].index && o->stream == e[i].stream &&
                    o->reg < 32) {
                    reg = (int)o->reg;
                    comp += o->mask ? __builtin_ctz(o->mask) : 0;
                }
            }
            if (reg < 0 || comp + e[i].count > 4)
                goto bad;
        }
        so->e[so->n].reg = (int16_t)reg, so->e[so->n].comp = (uint8_t)comp, so->e[so->n].ncomp = e[i].count;
        so->e[so->n].slot = e[i].slot, so->e[so->n].stream = (uint8_t)e[i].stream;
        so->n++;
    }
    for (int b = 0; b < GD_SLOTS_SO; b++) {
        so->stride[b] = (uint32_t)b < nstrides ? strides[b] : packed[b];
        if (so->stride[b] && so->stride[b] < packed[b])
            goto bad;
    }
    kfree(s->so);
    s->so = so;
    gd_host_forget_shader(s); /* the host's copies were made with the old declaration */
    return true;
bad:
    kfree(so);
    return false;
}

static bool same_name(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a, y = *b >= 'a' && *b <= 'z' ? (char)(*b - 32) : *b;
        if (x != y)
            return false;
    }
    return *a == *b;
}

/* the vertex shader's inputs: from the input layout's elements, or vertex and instance numbers */
static void link_inputs(struct draw *d)
{
    struct gd_context *c = d->c;
    for (int i = 0; i < d->vs->nin; i++) {
        const struct dxbc_sig_elem *s = &d->vs->in[i];
        if (s->reg >= MAX_REGS)
            continue;
        struct vs_input *in = &d->in[s->reg];
        if (s->system_value == 6) {
            in->kind = IN_VERTEX_ID;
            in->mask = s->mask;
            continue;
        }
        if (s->system_value == 8) {
            in->kind = IN_INSTANCE_ID;
            in->mask = s->mask;
            continue;
        }
        if (!c->has_layout)
            continue;
        uint32_t offset = 0, last_slot = 0xffffffffu;
        for (uint32_t k = 0; k < c->layout.count; k++) {
            const struct gd_element *e = &c->layout.e[k];
            if (e->slot != last_slot)
                offset = 0, last_slot = e->slot;
            uint32_t at = e->offset == 0xffffffffu ? offset : e->offset, block;
            offset = at + gd_format_bytes(e->format, &block);
            if (!same_name(e->name, s->name) || e->index != s->index)
                continue;
            if (e->slot >= GD_SLOTS_VB || !c->vb[e->slot])
                break;
            struct gd_resource *r = c->vb[e->slot];
            size_t start = (size_t)c->vb_offset[e->slot] + at;
            if (start >= r->size)
                break;
            in->kind = IN_ELEMENT;
            in->format = e->format;
            in->mask = s->mask;
            in->base = r->data + start;
            in->limit = r->size - start;
            in->stride = c->vb_stride[e->slot];
            in->per_instance = e->per_instance != 0;
            in->step = e->step;
            break;
        }
    }
}

static void vs_run(const void *ctx, uint32_t first, int n, float *out, void *scratch)
{
    const struct draw *d = ctx;
    uint8_t *mem = scratch;
    uint32_t (*v)[4][4] = (uint32_t(*)[4][4])mem, (*o)[4][4] = (uint32_t(*)[4][4])(mem + sizeof(uint32_t[MAX_REGS][4][4]));
    memset(v, 0, sizeof(uint32_t[MAX_REGS][4][4]) * 2);
    for (int r = 0; r <= d->vs->max_in_reg && r < MAX_REGS; r++) {
        const struct vs_input *in = &d->in[r];
        for (int l = 0; l < n; l++) {
            uint32_t vertex = first + (uint32_t)l;
            switch (in->kind) {
            case IN_ELEMENT: {
                uint32_t index = in->per_instance ? d->first_instance + (in->step ? d->instance / in->step : 0) : vertex;
                size_t at = (size_t)index * in->stride;
                uint32_t block, bytes = gd_format_bytes(in->format, &block);
                if (at + bytes <= in->limit)
                    gd_texel_load(in->format, in->base + at, 0, 0, v[r][l]);
                break;
            }
            case IN_VERTEX_ID: v[r][l][0] = v[r][l][1] = v[r][l][2] = v[r][l][3] = vertex; break;
            case IN_INSTANCE_ID:
                v[r][l][0] = v[r][l][1] = v[r][l][2] = v[r][l][3] = d->first_instance + d->instance;
                break;
            default: break;
            }
        }
    }
    struct dxbc_lanes lanes = {.v = v, .o = o, .live = (1u << n) - 1, .scratch = mem + sizeof(uint32_t[MAX_REGS][4][4]) * 2};
    int floats = 4 + d->out_n * 4;
    if (!dxbc_run(d->vs, &d->vs_env, &lanes)) {
        note_fault(lanes.error);
        for (int l = 0; l < n; l++)
            memset(out + l * floats, 0, sizeof(float) * (size_t)floats);
        return;
    }
    for (int l = 0; l < n; l++) {
        float *dst = out + l * floats;
        if (d->out_pos >= 0)
            memcpy(dst, o[d->out_pos][l], 16);
        else
            memset(dst, 0, 16);
        for (int k = 0; k < d->out_n; k++)
            memcpy(dst + 4 + k * 4, o[k][l], 16);
    }
}

/* the pixel shader's inputs: each from the vertex shader output with the same semantic */
static bool link_varyings(struct draw *d, uint32_t *flat, uint32_t *noperspective)
{
    *flat = *noperspective = 0;
    if (!d->ps)
        return true;
    for (int i = 0; i < d->ps->nin; i++) {
        const struct dxbc_sig_elem *s = &d->ps->in[i];
        if (s->reg >= MAX_REGS)
            continue;
        struct ps_input *p = &d->psin[s->reg];
        if (s->system_value == 1) {
            p->kind = PSIN_POSITION;
            continue;
        }
        if (s->system_value == 9) {
            p->kind = PSIN_FRONT;
            continue;
        }
        if (s->system_value == 10) { /* SV_SampleIndex: the shader runs once a sample */
            p->kind = PSIN_SAMPLE;
            d->per_sample = true;
            continue;
        }
        if (s->system_value == 7) {
            p->kind = PSIN_ZERO;
            continue;
        }
        for (int k = 0; k < d->last->nout; k++) {
            const struct dxbc_sig_elem *o = &d->last->out[k];
            if (o->reg < MAX_REGS && (int)o->reg < d->nvary && o->stream == d->rstream &&
                same_name(o->name, s->name) && o->index == s->index) { /* from the stream that is drawn */
                p->kind = PSIN_VARY;
                p->from = (int)o->reg;
                int mode = d->ps->interp[s->reg]; /* 4, 5, 7: without perspective; 6, 7: at each sample */
                if (mode == 1)
                    *flat |= 1u << o->reg;
                else if (mode == 4 || mode == 5 || mode == 7)
                    *noperspective |= 1u << o->reg;
                d->per_sample |= mode == 6 || mode == 7;
                break;
            }
        }
    }
    return true;
}

static float blend_factor(uint32_t f, const float *src, const float *src1, const float *dst, const float *k, int c)
{
    switch (f) {
    case 1: return 0;
    case 2: return 1;
    case 3: return src[c];
    case 4: return 1 - src[c];
    case 5: return src[3];
    case 6: return 1 - src[3];
    case 7: return dst[3];
    case 8: return 1 - dst[3];
    case 9: return dst[c];
    case 10: return 1 - dst[c];
    case 11: return c == 3 ? 1 : (src[3] < 1 - dst[3] ? src[3] : 1 - dst[3]);
    case 14: return k[c];
    case 15: return 1 - k[c];
    case 16: return src1[c];
    case 17: return 1 - src1[c];
    case 18: return src1[3];
    case 19: return 1 - src1[3];
    default: return 1;
    }
}

static float blend_op(uint32_t op, float s, float d)
{
    switch (op) {
    case 2: return s - d;
    case 3: return d - s;
    case 4: return s < d ? s : d;
    case 5: return s > d ? s : d;
    default: return s + d;
    }
}

static void write_color(const struct draw *d, const struct target *t, int x, int y, const uint32_t *src_raw,
                        const uint32_t *src1_raw)
{
    uint8_t *p = t->base + (size_t)y * t->pitch + (size_t)x * t->bytes;
    unsigned mask = t->blend.write_mask & 15;
    if (!mask)
        return;
    if (!t->blend.enable || t->cls != FC_FLOAT) {
        gd_texel_store(t->format, p, src_raw, mask);
        return;
    }
    float s[4], s1[4], dst[4];
    uint32_t draw_raw[4];
    gd_texel_load(t->format, p, 0, 0, draw_raw);
    bool unorm = t->format != GD_R16G16B16A16_FLOAT && t->format != GD_R32G32B32A32_FLOAT &&
                 t->format != GD_R11G11B10_FLOAT && t->format != GD_R16G16_FLOAT && t->format != GD_R32_FLOAT &&
                 t->format != GD_R16_FLOAT && t->format != GD_R32G32_FLOAT && t->format != GD_R32G32B32_FLOAT;
    for (int c = 0; c < 4; c++) {
        s[c] = F(src_raw[c]), s1[c] = src1_raw ? F(src1_raw[c]) : 0, dst[c] = F(draw_raw[c]);
        if (unorm)
            s[c] = fclamp(s[c], 0, 1), s1[c] = fclamp(s1[c], 0, 1);
    }
    uint32_t out[4];
    const struct gd_blend_target *b = &t->blend;
    for (int c = 0; c < 4; c++) {
        bool alpha = c == 3;
        float fs = blend_factor(alpha ? b->src_alpha : b->src, s, s1, dst, d->c->blend_factor, c);
        float fd = blend_factor(alpha ? b->dst_alpha : b->dst, s, s1, dst, d->c->blend_factor, c);
        uint32_t op = alpha ? b->op_alpha : b->op;
        float v = op == 4 || op == 5 ? blend_op(op, s[c], dst[c]) : blend_op(op, s[c] * fs, dst[c] * fd);
        out[c] = U(v);
    }
    gd_texel_store(t->format, p, out, mask);
}

static bool depth_compare(uint32_t func, float z, float have)
{
    switch (func) {
    case 1: return false;
    case 2: return z < have;
    case 3: return z == have;
    case 4: return z <= have;
    case 5: return z > have;
    case 6: return z != have;
    case 7: return z >= have;
    default: return true;
    }
}

static uint32_t stencil_apply(uint32_t op, uint32_t v, uint32_t ref)
{
    switch (op) {
    case 2: return 0;
    case 3: return ref;
    case 4: return v < 255 ? v + 1 : 255;
    case 5: return v > 0 ? v - 1 : 0;
    case 6: return ~v & 255;
    case 7: return (v + 1) & 255;
    case 8: return (v - 1) & 255;
    default: return v;
    }
}

/* a depth as the depth buffer keeps it: hardware compares in the buffer's format, so a pixel drawn again at the
   same depth fails LESS on a 16- or 24-bit buffer too */
static float stored_depth(uint32_t f, float z)
{
    z = z < 0 ? 0 : z > 1 ? 1 : z;
    if (f == GD_D24_UNORM_S8_UINT)
        return (float)(uint32_t)((double)z * 16777215.0 + 0.5) / 16777215.0f;
    if (f == GD_D16_UNORM)
        return (float)(uint32_t)(z * 65535.0f + 0.5f) / 65535.0f;
    return z;
}

/* the depth and stencil tests of one pixel; writes what passing or failing them changes */
static bool depth_stencil_at(const struct draw *d, uint8_t *base, int x, int y, float z, bool front)
{
    z = stored_depth(d->dformat, z);
    uint8_t *p = base + (size_t)y * d->dpitch + (size_t)x * d->dbytes;
    const struct gd_depth *ds = &d->c->depth;
    bool pass = true;
    if (d->stencil) {
        const struct gd_stencil_op *op = front ? &ds->front : &ds->back;
        uint32_t have = gd_stencil_read(d->dformat, p), ref = d->c->stencil_ref & 255, rm = ds->read_mask;
        bool spass = depth_compare(op->func, (float)(ref & rm), (float)(have & rm));
        bool zpass = !d->depth_test || depth_compare(ds->func, z, gd_depth_read(d->dformat, p));
        uint32_t which = !spass ? op->fail : !zpass ? op->depth_fail : op->pass;
        uint32_t nv = stencil_apply(which, have, ref), wm = ds->write_mask_stencil & 255;
        if (nv != have)
            gd_stencil_write(d->dformat, p, (have & ~wm) | (nv & wm));
        pass = spass && zpass;
    } else if (d->depth_test) {
        pass = depth_compare(ds->func, z, gd_depth_read(d->dformat, p));
    }
    if (pass && d->depth_write)
        gd_depth_write(d->dformat, p, z);
    return pass;
}

static bool depth_stencil(const struct draw *d, int x, int y, float z, bool front)
{
    return depth_stencil_at(d, d->db, x, y, z, front);
}

static float biased(const struct draw *d, const struct rs_quad *q, int p)
{
    float z = q->depth[p];
    if (d->bias != 0 || d->slope_bias != 0) {
        float dzx = q->depth[1] - q->depth[0], dzy = q->depth[2] - q->depth[0];
        dzx = dzx < 0 ? -dzx : dzx, dzy = dzy < 0 ? -dzy : dzy;
        float b = d->bias + d->slope_bias * (dzx > dzy ? dzx : dzy);
        if (d->bias_clamp > 0 && b > d->bias_clamp)
            b = d->bias_clamp;
        else if (d->bias_clamp < 0 && b < d->bias_clamp)
            b = d->bias_clamp;
        z += b;
    }
    return fclamp(z, d->min_z, d->max_z);
}

/* the pixel shader over a quad: its inputs from q, its outputs in lanes->o; false: it faulted */
/* an input of pixel p moved (ox, oy) pixels from the centre, by how it changes across the quad */
static void at_offset(const struct rs_quad *q, int p, int from, float ox, float oy, uint32_t out[4])
{
    int row = p & 2, col = p & 1;
    for (int c = 0; c < 4; c++) {
        int f = from * 4 + c;
        float v = q->in[p][f], dx = q->in[row | 1][f] - q->in[row][f], dy = q->in[2 | col][f] - q->in[col][f];
        out[c] = U(v + dx * ox + dy * oy);
    }
}

/* where an input of pixel p is taken, in pixels from the centre: sample k for sample interpolation in a run for
   that sample, the covered samples' middle for centroid interpolation of a pixel partly covered, else the centre */
static void input_offset(const struct draw *d, int mode, int sample, uint32_t cover, float *ox, float *oy)
{
    *ox = *oy = 0;
    if (d->samples <= 1)
        return;
    if (sample >= 0 && (mode == 6 || mode == 7)) {
        int x, y;
        dxbc_sample_pos(d->samples, (uint32_t)sample, &x, &y);
        *ox = (float)x / 16, *oy = (float)y / 16;
        return;
    }
    uint32_t full = (1u << d->samples) - 1, n = 0;
    if ((mode != 3 && mode != 5) || !cover || (cover & full) == full)
        return;
    for (uint32_t k = 0; k < d->samples; k++)
        if (cover >> k & 1) {
            int x, y;
            dxbc_sample_pos(d->samples, k, &x, &y);
            *ox += (float)x / 16, *oy += (float)y / 16, n++;
        }
    *ox /= (float)n, *oy /= (float)n;
}

/* sample: the run is for that sample alone (-1: for the pixel); cover: the samples of each pixel it is for */
static bool ps_shade(const struct draw *d, const struct rs_quad *q, unsigned mask, void *scratch,
                     struct dxbc_lanes *lanes, int sample, const uint8_t *cover)
{
    uint8_t *mem = scratch;
    uint32_t(*v)[4][4] = (uint32_t(*)[4][4])mem;
    uint32_t(*o)[4][4] = (uint32_t(*)[4][4])(mem + sizeof(uint32_t[MAX_REGS][4][4]));
    memset(o, 0, sizeof(uint32_t[MAX_REGS][4][4]));
    for (int r = 0; r <= d->ps->max_in_reg && r < MAX_REGS; r++) {
        const struct ps_input *in = &d->psin[r];
        for (int l = 0; l < 4; l++) {
            uint32_t *dst = v[r][l];
            float ox, oy;
            switch (in->kind) {
            case PSIN_VARY:
                input_offset(d, d->ps->interp[r], sample, cover ? cover[l] : 0, &ox, &oy);
                if (ox == 0 && oy == 0)
                    memcpy(dst, &q->in[l][in->from * 4], 16);
                else
                    at_offset(q, l, in->from, ox, oy, dst);
                break;
            case PSIN_POSITION: { /* a run for one sample: where the sample is */
                int sx = 0, sy = 0;
                if (sample >= 0)
                    dxbc_sample_pos(d->samples, (uint32_t)sample, &sx, &sy);
                float dzx = q->depth[1] - q->depth[0], dzy = q->depth[2] - q->depth[0];
                float fx = (float)sx / 16, fy = (float)sy / 16;
                dst[0] = U((float)(q->x + (l & 1)) + 0.5f + fx), dst[1] = U((float)(q->y + (l >> 1)) + 0.5f + fy);
                dst[2] = U(q->depth[l] + dzx * fx + dzy * fy), dst[3] = U(q->w[l] != 0 ? 1.0f / q->w[l] : 1.0f);
                break;
            }
            case PSIN_SAMPLE: dst[0] = dst[1] = dst[2] = dst[3] = sample >= 0 ? (uint32_t)sample : 0; break;
            case PSIN_FRONT: dst[0] = dst[1] = dst[2] = dst[3] = q->front ? 0xffffffffu : 0; break;
            default: dst[0] = dst[1] = dst[2] = dst[3] = 0; break;
            }
        }
    }
    *lanes = (struct dxbc_lanes){.v = v, .o = o, .live = 15, .helper = 15 & ~mask,
                                 .scratch = mem + sizeof(uint32_t[MAX_REGS][4][4]) * 2,
                                 .raster_samples = d->samples > 1 ? d->samples : 0};
    for (int l = 0; l < 4; l++)
        lanes->coverage[l] = d->samples > 1 && cover ? cover[l] : 0, lanes->omask[l] = 0xffffffffu;
    if (!dxbc_run(d->ps, &d->ps_env, lanes)) {
        note_fault(lanes->error);
        return false;
    }
    return true;
}

/* where the depth of sample k of pixel p lies: the plane through the quad's depths, at the sample's position */
static float sample_depth(const struct draw *d, const struct rs_quad *q, int p, uint32_t k)
{
    int sx, sy;
    dxbc_sample_pos(d->samples, k, &sx, &sy);
    float dzx = q->depth[1] - q->depth[0], dzy = q->depth[2] - q->depth[0];
    return fclamp(biased(d, q, p) + (dzx * (float)sx + dzy * (float)sy) / 16, d->min_z, d->max_z);
}

/* a multisampled target's resolved picture at (x, y): the samples' average; integers: sample 0 */
static void resolve_pixel(const struct draw *d, const struct target *t, int x, int y)
{
    size_t at = (size_t)y * t->pitch + (size_t)x * t->bytes;
    if (t->cls != FC_FLOAT) {
        memcpy(t->base + at, t->ms + at, t->bytes);
        return;
    }
    float sum[4] = {0, 0, 0, 0};
    for (uint32_t k = 0; k < d->samples; k++) {
        uint32_t raw[4];
        gd_texel_load(t->format, t->ms + k * t->plane + at, 0, 0, raw);
        for (int c = 0; c < 4; c++)
            sum[c] += F(raw[c]);
    }
    uint32_t out[4];
    for (int c = 0; c < 4; c++)
        out[c] = U(sum[c] / (float)d->samples);
    gd_texel_store(t->format, t->base + at, out, 15);
}

/* the depth and stencil tests of the samples in *cover of pixel p; clears the ones that fail */
static void ms_depth(const struct draw *d, const struct rs_quad *q, int p, const float *z, uint8_t *cover)
{
    int x = q->x + (p & 1), y = q->y + (p >> 1);
    for (uint32_t k = 0; k < d->samples; k++)
        if ((*cover >> k & 1) &&
            !depth_stencil_at(d, d->dms ? d->dms + k * d->dplane : d->db, x, y,
                              z ? *z : sample_depth(d, q, p, k), q->front))
            *cover &= (uint8_t)~(1u << k);
    if (d->dms) /* the resolved depth is sample 0's */
        memcpy(d->db + (size_t)y * d->dpitch + (size_t)x * d->dbytes, d->dms + (size_t)y * d->dpitch +
               (size_t)x * d->dbytes, d->dbytes);
}

static uint64_t ms_pass(const struct draw *d, const struct rs_quad *q, unsigned mask, void *scratch,
                        const uint8_t *covered, int sample);

static void ps_quad_ms(const struct draw *d, const struct rs_quad *q, unsigned mask, void *scratch)
{
    bool ds = d->db && (d->depth_test || d->stencil || d->depth_write);
    uint8_t cover[4];
    uint32_t all = (1u << d->samples) - 1;
    for (int p = 0; p < 4; p++) {
        cover[p] = (uint8_t)(q->cover[p] & d->c->sample_mask & all);
        if (!cover[p])
            mask &= ~(1u << p);
    }
    if (d->early && ds)
        for (int p = 0; p < 4; p++)
            if (mask & (1u << p)) {
                ms_depth(d, q, p, NULL, &cover[p]);
                if (!cover[p])
                    mask &= ~(1u << p);
            }
    uint64_t passed = 0; /* what occlusion queries count: samples */
    bool each = d->ps && d->per_sample; /* once a sample, or once a pixel for all of its samples */
    for (uint32_t pass = 0; pass < (each ? d->samples : 1); pass++)
        passed += ms_pass(d, q, mask, scratch, cover, each ? (int)pass : -1);
    if (passed)
        __atomic_add_fetch(&stats.pixels, passed, __ATOMIC_RELAXED);
}

/* one run of the pixel shader over the quad's covered samples (sample >= 0: that sample of each pixel only) and
   what it writes; how many samples passed */
static uint64_t ms_pass(const struct draw *d, const struct rs_quad *q, unsigned mask, void *scratch,
                        const uint8_t *covered, int sample)
{
    bool ds = d->db && (d->depth_test || d->stencil || d->depth_write);
    uint8_t cover[4];
    for (int p = 0; p < 4; p++) {
        cover[p] = sample >= 0 ? (uint8_t)(covered[p] & (1u << sample)) : covered[p];
        if (!cover[p])
            mask &= ~(1u << p);
    }
    uint64_t passed = 0;
    struct dxbc_lanes lanes;
    if (d->ps) {
        if (!mask || !ps_shade(d, q, mask, scratch, &lanes, sample, cover))
            return 0;
        mask &= lanes.live;
    }
    for (int p = 0; p < 4; p++) {
        if (!(mask & (1u << p)))
            continue;
        if (d->ps) {
            cover[p] &= (uint8_t)lanes.omask[p];
            if (d->c->blend.alpha_to_coverage) { /* as many samples as the alpha says */
                float a = fclamp(F(lanes.o[0][p][3]), 0, 1);
                uint32_t keep = (uint32_t)(a * (float)d->samples + 0.5f);
                cover[p] &= (uint8_t)((1u << keep) - 1);
            }
        }
        if (!d->early && ds) {
            float z = d->ps && d->ps->depth_out ? fclamp(lanes.depth[p], d->min_z, d->max_z) : 0;
            ms_depth(d, q, p, d->ps && d->ps->depth_out ? &z : NULL, &cover[p]);
        }
        if (!cover[p])
            continue;
        int x = q->x + (p & 1), y = q->y + (p >> 1);
        for (uint32_t k = 0; k < d->samples; k++)
            passed += cover[p] >> k & 1;
        for (int t = 0; d->ps && t < d->nrt; t++) {
            const struct target *rt = &d->rt[t];
            if (!rt->base || x >= (int)rt->w || y >= (int)rt->h)
                continue;
            const uint32_t *src1 = d->dual_source && t == 0 ? lanes.o[1][p] : NULL;
            if (!rt->ms) {
                write_color(d, rt, x, y, lanes.o[t][p], src1);
                continue;
            }
            struct target one = *rt;
            for (uint32_t k = 0; k < d->samples; k++)
                if (cover[p] >> k & 1) {
                    one.base = rt->ms + k * rt->plane;
                    write_color(d, &one, x, y, lanes.o[t][p], src1);
                }
            resolve_pixel(d, rt, x, y);
        }
    }
    return passed;
}

static void ps_quad(const void *ctx, const struct rs_quad *q, unsigned mask, void *scratch)
{
    const struct draw *d = ctx;
    if (d->samples > 1) {
        ps_quad_ms(d, q, mask, scratch);
        return;
    }
    bool ds = d->db && (d->depth_test || d->stencil || d->depth_write);
    if (d->early && ds) {
        for (int p = 0; p < 4; p++)
            if ((mask & (1u << p)) && !depth_stencil(d, q->x + (p & 1), q->y + (p >> 1), biased(d, q, p), q->front))
                mask &= ~(1u << p);
        if (!mask)
            return;
    }
    if (!d->ps) { /* depth only */
        uint64_t passed = 0;
        for (int p = 0; p < 4; p++)
            if ((mask & (1u << p)) &&
                (d->early || !ds || depth_stencil(d, q->x + (p & 1), q->y + (p >> 1), biased(d, q, p), q->front)))
                passed++;
        if (passed)
            __atomic_add_fetch(&stats.pixels, passed, __ATOMIC_RELAXED);
        return;
    }
    struct dxbc_lanes lanes;
    if (!ps_shade(d, q, mask, scratch, &lanes, -1, NULL))
        return;
    uint32_t (*o)[4][4] = lanes.o;
    mask &= lanes.live;
    if (d->c->blend.alpha_to_coverage) /* one sample: coverage is all or nothing */
        for (int p = 0; p < 4; p++)
            if (F(o[0][p][3]) < 0.5f)
                mask &= ~(1u << p);
    uint64_t passed = 0; /* what occlusion queries count */
    for (int p = 0; p < 4; p++) {
        if (!(mask & (1u << p)))
            continue;
        int x = q->x + (p & 1), y = q->y + (p >> 1);
        if (!d->early && ds) {
            float z = d->ps->depth_out ? fclamp(lanes.depth[p], d->min_z, d->max_z) : biased(d, q, p);
            if (!depth_stencil(d, x, y, z, q->front))
                continue;
        }
        passed++;
        for (int t = 0; t < d->nrt; t++)
            if (d->rt[t].base && x < (int)d->rt[t].w && y < (int)d->rt[t].h)
                write_color(d, &d->rt[t], x, y, o[t][p], d->dual_source && t == 0 ? o[1][p] : NULL);
    }
    if (passed)
        __atomic_add_fetch(&stats.pixels, passed, __ATOMIC_RELAXED);
}

/* a multisampled target view's sample 0 plane (the others plane bytes apart), ready to draw into; NULL: one sample,
   or no memory for the samples */
static uint8_t *target_samples(struct gd_view *v, size_t *plane, uint32_t slice)
{
    struct gd_resource *r = v->r;
    if (gd_res_samples(r) == 1)
        return NULL;
    uint32_t sub = v->d.first_mip + (v->d.first_slice + slice) * r->d.mips;
    if (!gd_ms_prepare(r, sub))
        return NULL;
    *plane = r->ms_plane;
    return gd_ms_plane(r, sub, 0);
}

static bool layout_target(struct gd_view *v, struct target *t, uint32_t slice)
{
    struct gd_layout l;
    uint8_t *p = target_of(v, slice, &l);
    if (!p)
        return false;
    uint32_t block;
    t->base = p, t->pitch = l.row_pitch, t->format = v->format, t->bytes = gd_format_bytes(v->format, &block);
    t->w = l.width, t->h = l.height, t->cls = gd_format_class(v->format);
    t->ms = target_samples(v, &t->plane, slice);
    return t->bytes && block == 1;
}

static bool dual_source(const struct gd_blend_target *b)
{
    uint32_t f[4] = {b->src, b->dst, b->src_alpha, b->dst_alpha};
    for (int i = 0; i < 4; i++)
        if (f[i] >= 16 && f[i] <= 19)
            return true;
    return false;
}

/* ---- geometry shaders: vertices shaded first, then each primitive through the geometry shader, whose vertices
   are drawn as lists */

struct gs_out {
    struct draw *d;
    float *verts;     /* the emitted vertices: position, then the varyings */
    uint32_t nv, cap, *ind, ni, icap, strip;
    int floats;
    bool full;
    struct gs_out *stream[3]; /* where streams 1 .. 3 go (stream output only), or NULL: dropped */
};

static void gs_emit(void *user, struct dxbc_lanes *l, int lane, bool emit, bool cut)
{
    struct gs_out *g = user;
    if (l->stream && !(g = g->stream[l->stream - 1]))
        return; /* neither drawn nor written */
    struct draw *d = g->d;
    if (emit && !g->full) {
        if (g->nv == g->cap || g->ni + 3 > g->icap) {
            uint32_t cap = g->cap ? g->cap * 2 : 256, icap = cap * 3;
            float *v = kmalloc(sizeof(float) * (size_t)g->floats * cap);
            uint32_t *ind = kmalloc(sizeof(uint32_t) * icap);
            if (!v || !ind || cap > (1u << 22)) {
                kfree(v), kfree(ind);
                g->full = true;
                return;
            }
            if (g->verts)
                memcpy(v, g->verts, sizeof(float) * (size_t)g->floats * g->nv), memcpy(ind, g->ind, sizeof(uint32_t) * g->ni);
            kfree(g->verts), kfree(g->ind);
            g->verts = v, g->ind = ind, g->cap = cap, g->icap = icap;
        }
        float *dst = g->verts + (size_t)g->nv * (size_t)g->floats;
        if (d->pos_reg >= 0)
            memcpy(dst, l->o[d->pos_reg][lane], 16);
        else
            memset(dst, 0, 16);
        for (int k = 0; k < d->nvary; k++)
            memcpy(dst + 4 + k * 4, l->o[k][lane], 16);
        uint32_t v = g->nv++, in_strip = g->nv - g->strip;
        switch (d->gs->gs_out) {
        case 1: g->ind[g->ni++] = v; break;
        case 3:
            if (in_strip >= 2)
                g->ind[g->ni++] = v - 1, g->ind[g->ni++] = v;
            break;
        default:
            if (in_strip >= 3) { /* every other triangle of a strip turns the other way round */
                bool odd = (in_strip - 3) & 1;
                g->ind[g->ni++] = v - 2, g->ind[g->ni++] = odd ? v : v - 1, g->ind[g->ni++] = odd ? v - 1 : v;
            }
            break;
        }
    }
    if (cut)
        g->strip = g->nv;
}

static void gs_fetch(const void *ctx, uint32_t first, int n, float *out, void *scratch)
{
    (void)scratch;
    const struct draw *d = ctx;
    const struct gs_out *g = d->gso;
    memcpy(out, g->verts + (size_t)first * (size_t)g->floats, sizeof(float) * (size_t)g->floats * (size_t)n);
}

/* stream output: primitives (per vertices each, ind into verts: the position, then the output registers) written to
   the buffers while each one fits in all of them */
static void so_write(struct draw *d, const float *verts, int floats, const uint32_t *ind, uint32_t ni, uint32_t per,
                     uint32_t stream)
{
    struct gd_context *c = d->c;
    const struct so_decl *so = d->so;
    int regs = (floats - 4) / 4;
    bool mine[GD_SLOTS_SO]; /* the buffers of this stream */
    for (int b = 0; b < GD_SLOTS_SO; b++)
        mine[b] = c->so[b] && so->stride[b] && so->buf_stream[b] == stream;
    for (uint32_t p = 0; p + per <= ni; p += per) {
        for (int b = 0; b < GD_SLOTS_SO; b++)
            if (mine[b] && (size_t)c->so[b]->so_filled + (size_t)per * so->stride[b] > c->so[b]->size)
                return; /* full: nothing more is written to this stream */
        for (uint32_t v = 0; v < per; v++) {
            const float *src = verts + (size_t)ind[p + v] * (size_t)floats;
            uint32_t at[GD_SLOTS_SO] = {0};
            for (uint32_t k = 0; k < so->n; k++) {
                int b = so->e[k].slot, bytes = so->e[k].ncomp * 4;
                struct gd_resource *r = c->so[b];
                if (r && mine[b]) {
                    uint8_t *dst = r->data + r->so_filled + (size_t)v * so->stride[b] + at[b];
                    if (so->e[k].reg >= 0 && so->e[k].reg < regs)
                        memcpy(dst, src + 4 + so->e[k].reg * 4 + so->e[k].comp, (size_t)bytes);
                }
                at[b] += (uint32_t)bytes;
            }
        }
        for (int b = 0; b < GD_SLOTS_SO; b++)
            if (mine[b])
                c->so[b]->so_filled += per * so->stride[b];
    }
}

/* the stream output of a geometry shader: stream 0 from g, streams 1 .. 3 from the lists hung on it */
static void gs_so_write(struct draw *d, const struct gs_out *g)
{
    static const uint8_t per[6] = {3, 1, 2, 2, 3, 3};
    uint32_t n = per[d->gs->gs_out < 6 ? d->gs->gs_out : 5];
    so_write(d, g->verts, g->floats, g->ind, g->ni, n, 0);
    for (uint32_t k = 0; k < 3; k++)
        if (g->stream[k])
            so_write(d, g->stream[k]->verts, g->stream[k]->floats, g->stream[k]->ind, g->stream[k]->ni, n, k + 1);
}

/* lists for streams 1 .. 3 on g (in more): for stream output to them, or for the one that is drawn */
static void gs_streams(struct draw *d, struct gs_out *g, struct gs_out more[3])
{
    for (uint32_t k = 0; k < 3; k++) {
        more[k] = (struct gs_out){.d = d, .floats = g->floats};
        g->stream[k] = (d->so && d->so->streams) || (!d->so && d->rstream == k + 1) ? &more[k] : NULL;
    }
}

/* the geometry shader's vertices that are drawn */
static struct gs_out *gs_drawn(struct draw *d, struct gs_out *g)
{
    return d->rstream && d->rstream <= 3 ? g->stream[d->rstream - 1] : g;
}

static void gs_streams_free(struct gs_out more[3])
{
    for (int k = 0; k < 3; k++)
        kfree(more[k].verts), kfree(more[k].ind);
}

/* stream output of the vertex shader: its vertices in the draw's order, strips cut into lists */
static void so_vertex(struct draw *d, enum rs_topology topo, uint32_t count, uint32_t start, const uint32_t *idx,
                      int32_t base_vertex)
{
    uint32_t lo = 0xffffffffu, hi = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = idx ? idx[i] : start + i;
        if (idx && v == 0xffffffffu)
            continue;
        v = idx ? v + (uint32_t)base_vertex : v;
        lo = v < lo ? v : lo, hi = v > hi ? v : hi;
    }
    if (lo > hi || hi - lo >= (1u << 20))
        return;
    uint32_t nverts = hi - lo + 1;
    int floats = 4 + d->out_n * 4;
    size_t regs = sizeof(uint32_t[MAX_REGS][4][4]) * 2;
    float *verts = kmalloc(sizeof(float) * (size_t)floats * nverts);
    uint8_t *scratch = kmalloc(regs + dxbc_scratch(d->vs));
    uint32_t *ind = kmalloc(sizeof(uint32_t) * 3 * (size_t)(count + 1));
    if (!verts || !scratch || !ind)
        goto done;
    for (uint32_t v = 0; v < nverts; v += 4)
        vs_run(d, lo + v, nverts - v < 4 ? (int)(nverts - v) : 4, verts + (size_t)v * (size_t)floats, scratch);
    bool strip = topo == RS_LINE_STRIP || topo == RS_STRIP || topo == RS_LINE_STRIP_ADJ;
    uint32_t per = topo == RS_POINTS ? 1 : topo == RS_LINES || topo == RS_LINE_STRIP || topo == RS_LINES_ADJ ||
                                                   topo == RS_LINE_STRIP_ADJ
                                               ? 2
                                               : 3;
    uint32_t ni = 0, from = 0;
#define AT(k) ((idx ? idx[k] + (uint32_t)base_vertex : start + (k)) - lo)
    for (uint32_t i = 0; i <= count; i++) {
        if (i < count && !(strip && idx && idx[i] == 0xffffffffu))
            continue;
        uint32_t n = i - from;
        switch (topo) {
        case RS_POINTS:
            for (uint32_t k = 0; k < n; k++)
                ind[ni++] = AT(from + k);
            break;
        case RS_LINES:
            for (uint32_t k = 0; k + 1 < n; k += 2)
                ind[ni++] = AT(from + k), ind[ni++] = AT(from + k + 1);
            break;
        case RS_LINE_STRIP:
            for (uint32_t k = 0; k + 1 < n; k++)
                ind[ni++] = AT(from + k), ind[ni++] = AT(from + k + 1);
            break;
        case RS_TRIANGLES:
            for (uint32_t k = 0; k + 2 < n; k += 3)
                ind[ni++] = AT(from + k), ind[ni++] = AT(from + k + 1), ind[ni++] = AT(from + k + 2);
            break;
        case RS_STRIP: /* odd triangles keep the turn of the others */
            for (uint32_t k = 0; k + 2 < n; k++)
                ind[ni++] = AT(from + k + (k & 1)), ind[ni++] = AT(from + k + 1 - (k & 1)), ind[ni++] = AT(from + k + 2);
            break;
        case RS_LINES_ADJ: /* adjacency without a geometry shader: the primitive itself */
            for (uint32_t k = 0; k + 3 < n; k += 4)
                ind[ni++] = AT(from + k + 1), ind[ni++] = AT(from + k + 2);
            break;
        case RS_LINE_STRIP_ADJ:
            for (uint32_t k = 1; k + 2 < n; k++)
                ind[ni++] = AT(from + k), ind[ni++] = AT(from + k + 1);
            break;
        case RS_TRIANGLES_ADJ:
            for (uint32_t k = 0; k + 5 < n; k += 6)
                ind[ni++] = AT(from + k), ind[ni++] = AT(from + k + 2), ind[ni++] = AT(from + k + 4);
            break;
        }
        from = i + 1;
    }
#undef AT
    so_write(d, verts, floats, ind, ni, per, 0);
done:
    kfree(verts);
    kfree(scratch);
    kfree(ind);
}

/* one primitive through the geometry shader (every instance of it): its nin vertices' output registers (regs of
   them at each of vin) in gsv, scratch as the vertex shader's; false when the shader failed */
static bool gs_prim(struct draw *d, struct gs_out *g, const float *const *vin, int nin, int regs_in, uint32_t prim,
                    uint8_t *scratch, uint32_t *gsv)
{
    const struct dxbc_shader *gs = d->gs;
    size_t regs = sizeof(uint32_t[MAX_REGS][4][4]) * 2;
    for (int c = 0; c < nin; c++)
        memcpy(gsv + (size_t)c * MAX_REGS * 4, vin[c], sizeof(float) * 4 * (size_t)regs_in);
    uint32_t instances = gs->gs_instances ? gs->gs_instances : 1;
    for (uint32_t inst = 0; inst < instances; inst++) {
        struct dxbc_lanes lanes = {.v = (uint32_t(*)[4][4])scratch,
                                   .o = (uint32_t(*)[4][4])(scratch + sizeof(uint32_t[MAX_REGS][4][4])), .live = 1,
                                   .scratch = scratch + regs, .gsv = gsv, .gsv_regs = MAX_REGS, .prim_id = prim,
                                   .gs_instance = inst, .emit = gs_emit, .user = g};
        g->strip = g->nv;
        for (int k = 0; k < 3; k++)
            if (g->stream[k])
                g->stream[k]->strip = g->stream[k]->nv;
        if (!dxbc_run(gs, &d->gs_env, &lanes)) {
            note_fault(lanes.error);
            return false;
        }
    }
    return true;
}

static void gs_draw(struct draw *d, struct rs_target *t, struct rs_state *s, enum rs_topology topo, uint32_t count,
                    uint32_t start, const uint32_t *idx, int32_t base_vertex)
{
    const struct dxbc_shader *gs = d->gs;
    static const int8_t per_prim[8] = {0, 1, 2, 3, 0, 0, 4, 6};
    int nin = gs->gs_in < 8 ? per_prim[gs->gs_in] : 0;
    if (!nin)
        return;
    /* the vertices the draw uses, through the vertex shader */
    uint32_t lo = 0xffffffffu, hi = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = idx ? idx[i] : start + i;
        if (idx && v == 0xffffffffu)
            continue;
        v = idx ? v + (uint32_t)base_vertex : v;
        lo = v < lo ? v : lo, hi = v > hi ? v : hi;
    }
    if (lo > hi || hi - lo >= (1u << 20))
        return;
    uint32_t nverts = hi - lo + 1;
    int vfloats = 4 + d->out_n * 4;
    size_t regs = sizeof(uint32_t[MAX_REGS][4][4]) * 2;
    size_t vsz = dxbc_scratch(d->vs), gsz = dxbc_scratch(gs);
    float *verts = kmalloc(sizeof(float) * (size_t)vfloats * nverts);
    uint8_t *scratch = kmalloc(regs + (vsz > gsz ? vsz : gsz));
    uint32_t *gsv = kmalloc(sizeof(uint32_t) * 4 * MAX_REGS * 6);
    struct gs_out g = {.d = d, .floats = 4 + d->nvary * 4}, more[3];
    gs_streams(d, &g, more);
    if (!verts || !scratch || !gsv)
        goto done;
    for (uint32_t v = 0; v < nverts; v += 4)
        vs_run(d, lo + v, nverts - v < 4 ? (int)(nverts - v) : 4, verts + (size_t)v * (size_t)vfloats, scratch);
    /* the primitives, each through the geometry shader */
    uint32_t prim = 0;
    uint32_t from = 0;
    for (uint32_t i = 0; i <= count; i++) {
        bool cut = i == count || (idx && idx[i] == 0xffffffffu);
        if (!cut)
            continue;
        uint32_t n = i - from, np = 0, step = 1, span = (uint32_t)nin;
        switch (topo) {
        case RS_POINTS: np = n, span = 1; break;
        case RS_LINES: np = n / 2, step = 2, span = 2; break;
        case RS_LINE_STRIP: np = n >= 2 ? n - 1 : 0, span = 2; break;
        case RS_TRIANGLES: np = n / 3, step = 3, span = 3; break;
        case RS_STRIP: np = n >= 3 ? n - 2 : 0, span = 3; break;
        case RS_LINES_ADJ: np = n / 4, step = 4, span = 4; break;
        case RS_LINE_STRIP_ADJ: np = n >= 4 ? n - 3 : 0, span = 4; break;
        case RS_TRIANGLES_ADJ: np = n / 6, step = 6, span = 6; break;
        }
        if (span != (uint32_t)nin)
            np = 0;
        for (uint32_t p = 0; p < np && !g.full; p++, prim++) {
            uint32_t k[6];
            for (int c = 0; c < nin; c++)
                k[c] = from + p * step + (uint32_t)c;
            if (topo == RS_STRIP && (p & 1)) { /* odd triangles of a strip: the same turn as the others */
                uint32_t x = k[1];
                k[1] = k[2], k[2] = x;
            }
            const float *vin[6];
            for (int c = 0; c < nin; c++) {
                uint32_t v = idx ? idx[k[c]] + (uint32_t)base_vertex : start + k[c];
                vin[c] = verts + (size_t)(v - lo) * (size_t)vfloats + 4;
            }
            if (!gs_prim(d, &g, vin, nin, d->out_n, prim, scratch, gsv))
                goto draw;
        }
        from = i + 1;
    }
draw:
    struct gs_out *r = gs_drawn(d, &g);
    if (d->so) {
        gs_so_write(d, &g);
    } else if (r && r->ni) {
        static const enum rs_topology out_topo[6] = {RS_TRIANGLES, RS_POINTS, RS_LINES, RS_LINES, RS_TRIANGLES,
                                                     RS_TRIANGLES};
        struct rs_state gs_state = *s;
        gs_state.vs = gs_fetch;
        d->gso = r;
        int n = rs_draw(t, &gs_state, out_topo[gs->gs_out < 6 ? gs->gs_out : 5], r->ni, r->ind, 0);
        stats.triangles += n > 0 ? (uint64_t)n : 0;
        d->gso = NULL;
    }
done:
    kfree(verts);
    kfree(scratch);
    kfree(gsv);
    kfree(g.verts);
    kfree(g.ind);
    gs_streams_free(more);
}

/* a vertex of the tessellated mesh, from the domain shader's outputs, onto the end of g */
static bool tess_vertex(struct gs_out *g, int pos_reg, int nregs, uint32_t (*o)[4][4], int lane)
{
    if (g->nv == g->cap) {
        uint32_t cap = g->cap ? g->cap * 2 : 256;
        float *v = cap <= (1u << 22) ? kmalloc(sizeof(float) * (size_t)g->floats * cap) : NULL;
        if (!v)
            return false;
        if (g->verts)
            memcpy(v, g->verts, sizeof(float) * (size_t)g->floats * g->nv);
        kfree(g->verts);
        g->verts = v, g->cap = cap;
    }
    float *dst = g->verts + (size_t)g->nv++ * (size_t)g->floats;
    if (pos_reg >= 0)
        memcpy(dst, o[pos_reg][lane], 16);
    else
        memset(dst, 0, 16);
    for (int k = 0; k < nregs; k++)
        memcpy(dst + 4 + k * 4, o[k][lane], 16);
    return true;
}

static bool tess_index(struct gs_out *g, uint32_t v)
{
    if (g->ni == g->icap) {
        uint32_t cap = g->icap ? g->icap * 2 : 768;
        uint32_t *ind = cap <= (1u << 24) ? kmalloc(sizeof(uint32_t) * cap) : NULL;
        if (!ind)
            return false;
        if (g->ind)
            memcpy(ind, g->ind, sizeof(uint32_t) * g->ni);
        kfree(g->ind);
        g->ind = ind, g->icap = cap;
    }
    g->ind[g->ni++] = v;
    return true;
}

/* the tessellation factors from the patch constants, by their system values in the hull shader's signature */
static void tess_factors(const struct dxbc_shader *hs, const uint32_t (*pc)[4], float edge[4], float inside[2])
{
    for (int i = 0; i < 4; i++)
        edge[i] = 0;
    inside[0] = inside[1] = 0;
    for (int i = 0; i < hs->npc; i++) {
        const struct dxbc_sig_elem *e = &hs->pc[i];
        if (e->reg >= 32 || !e->mask)
            continue;
        float f;
        memcpy(&f, &pc[e->reg][__builtin_ctz(e->mask)], 4);
        uint32_t k = e->index;
        switch (e->system_value) {
        case 11: case 13: if (k < 4) edge[k] = f; break;   /* quad and triangle edges */
        case 12: case 14: if (k < 2) inside[k] = f; break; /* quad and triangle insides */
        case 15: edge[0] = f; break;                       /* isoline detail: how many lines */
        case 16: edge[1] = f; break;                       /* isoline density: segments in each */
        }
    }
}

/* a draw of patches: the vertex shader on every vertex, then each patch through the hull shader's phases, the
   tessellator and the domain shader; what comes out is rasterized like a geometry shader's output */
static void tess_draw(struct draw *d, struct rs_target *t, struct rs_state *s, uint32_t count, uint32_t start,
                      const uint32_t *idx, int32_t base_vertex, uint32_t cps)
{
    const struct dxbc_shader *hs = d->hs, *ds = d->ds, *gs = d->gs;
    uint32_t patches = count / cps, lo = 0xffffffffu, hi = 0;
    for (uint32_t i = 0; i < patches * cps; i++) {
        uint32_t v = idx ? idx[i] + (uint32_t)base_vertex : start + i;
        lo = v < lo ? v : lo, hi = v > hi ? v : hi;
    }
    if (!patches || lo > hi || hi - lo >= (1u << 20))
        return;
    uint32_t nverts = hi - lo + 1, cp_out = hs->cp_out ? hs->cp_out : cps;
    if (cp_out > DXBC_MAX_CP)
        return;
    int vfloats = 4 + d->out_n * 4;
    size_t regs = sizeof(uint32_t[MAX_REGS][4][4]) * 2, most = dxbc_scratch(d->vs);
    most = dxbc_scratch(hs) > most ? dxbc_scratch(hs) : most;
    most = dxbc_scratch(ds) > most ? dxbc_scratch(ds) : most;
    most = gs && dxbc_scratch(gs) > most ? dxbc_scratch(gs) : most;
    size_t cp_bytes = sizeof(uint32_t) * 4 * MAX_REGS * DXBC_MAX_CP;
    float *verts = kmalloc(sizeof(float) * (size_t)vfloats * nverts);
    uint8_t *scratch = kmalloc(regs + most);
    uint32_t *icp = kzalloc(cp_bytes), *ocp = kzalloc(cp_bytes);
    uint32_t(*pcv)[4][4] = kmalloc(sizeof(uint32_t[32][4][4])), (*pc)[4] = kmalloc(sizeof(uint32_t[32][4]));
    struct gs_out g = {.d = d, .floats = 4 + d->nvary * 4};
    /* with a geometry shader, a patch's points keep all the domain shader's output registers, for it to read */
    int ds_regs = ds->max_out_reg + 1;
    for (int i = 0; i < ds->nout; i++)
        if ((int)ds->out[i].reg + 1 > ds_regs)
            ds_regs = (int)ds->out[i].reg + 1;
    ds_regs = ds_regs < 0 ? 0 : ds_regs > MAX_REGS ? MAX_REGS : ds_regs;
    struct gs_out dsv = {.d = d, .floats = 4 + ds_regs * 4}, more[3];
    gs_streams(d, &g, more);
    struct gs_out *pts = gs ? &dsv : &g;
    uint32_t *gsv = gs ? kmalloc(sizeof(uint32_t) * 4 * MAX_REGS * 6) : NULL;
    struct tess_mesh mesh = {0};
    if (!verts || !scratch || !icp || !ocp || !pcv || !pc || (gs && !gsv))
        goto done;
    for (uint32_t v = 0; v < nverts; v += 4)
        vs_run(d, lo + v, nverts - v < 4 ? (int)(nverts - v) : 4, verts + (size_t)v * (size_t)vfloats, scratch);
    uint32_t(*in)[4][4] = (uint32_t(*)[4][4])scratch, (*o)[4][4] = (uint32_t(*)[4][4])(scratch + regs / 2);
    int cp_phase = -1;
    for (int i = 0; i < hs->nphase; i++)
        if (hs->phase[i].kind == 0)
            cp_phase = i;
    for (uint32_t p = 0; p < patches; p++) {
        /* the patch's control points, as the vertex shader left them */
        for (uint32_t k = 0; k < cps; k++) {
            uint32_t v = idx ? idx[p * cps + k] + (uint32_t)base_vertex : start + p * cps + k;
            memcpy(icp + (size_t)k * MAX_REGS * 4, verts + (size_t)(v - lo) * (size_t)vfloats + 4,
                   sizeof(float) * 4 * (size_t)d->out_n);
        }
        /* the hull shader: its control points (or the patch's, passed through), then the patch constants */
        if (cp_phase < 0) {
            memcpy(ocp, icp, cp_bytes);
        } else {
            for (uint32_t k = 0; k < cp_out; k += 4) {
                int n = cp_out - k < 4 ? (int)(cp_out - k) : 4;
                memset(scratch, 0, regs);
                struct dxbc_lanes l = {.v = in, .o = o, .live = (1u << n) - 1, .scratch = scratch + regs, .gsv = icp,
                                       .gsv_regs = MAX_REGS, .prim_id = p, .entry = hs->phase[cp_phase].start};
                for (int q = 0; q < 4; q++)
                    l.cp_id[q] = k + (uint32_t)q;
                if (!dxbc_run(hs, &d->hs_env, &l)) {
                    note_fault(l.error);
                    goto draw;
                }
                for (int q = 0; q < n; q++)
                    for (int r = 0; r < MAX_REGS; r++)
                        memcpy(ocp + ((size_t)(k + (uint32_t)q) * MAX_REGS + (size_t)r) * 4, o[r][q], 16);
            }
        }
        memset(pcv, 0, sizeof(uint32_t[32][4][4]));
        memset(pc, 0, sizeof(uint32_t[32][4]));
        for (int ph = 0; ph < hs->nphase; ph++) {
            if (hs->phase[ph].kind == 0)
                continue;
            for (uint32_t inst = 0; inst < hs->phase[ph].instances && inst < 256; inst++) {
                memset(in, 0, regs / 2);
                struct dxbc_lanes l = {.v = in, .o = pcv, .live = 1, .scratch = scratch + regs, .gsv = icp,
                                       .gsv_regs = MAX_REGS, .ocp = ocp, .ocp_regs = MAX_REGS, .pc = pc[0],
                                       .prim_id = p, .entry = hs->phase[ph].start};
                l.phase_id[0] = inst;
                if (!dxbc_run(hs, &d->hs_env, &l)) {
                    note_fault(l.error);
                    goto draw;
                }
                for (int r = 0; r < 32; r++) /* what the join phases read as vpc */
                    memcpy(pc[r], pcv[r][0], 16);
            }
        }
        float edge[4], inside[2];
        tess_factors(hs, (const uint32_t(*)[4])pc, edge, inside);
        uint32_t domain = hs->domain ? hs->domain : ds->domain;
        if (!tess_patch(&mesh, domain, hs->partitioning, hs->out_prim ? hs->out_prim : 3, edge, inside, hs->max_tess))
            continue; /* culled */
        /* the domain shader on every point of the patch */
        if (gs)
            dsv.nv = dsv.ni = 0;
        uint32_t base = pts->nv;
        for (uint32_t k = 0; k < mesh.npt; k += 4) {
            int n = mesh.npt - k < 4 ? (int)(mesh.npt - k) : 4;
            memset(scratch, 0, regs);
            struct dxbc_lanes l = {.v = in, .o = o, .live = (1u << n) - 1, .scratch = scratch + regs, .gsv = ocp,
                                   .gsv_regs = MAX_REGS, .pc = pc[0], .prim_id = p};
            for (int q = 0; q < n; q++)
                l.domain[q][0] = mesh.pt[k + (uint32_t)q][0], l.domain[q][1] = mesh.pt[k + (uint32_t)q][1],
                l.domain[q][2] = mesh.pt[k + (uint32_t)q][2];
            if (!dxbc_run(ds, &d->ds_env, &l)) {
                note_fault(l.error);
                goto draw;
            }
            for (int q = 0; q < n; q++)
                if (gs ? !tess_vertex(&dsv, -1, ds_regs, o, q) : !tess_vertex(&g, d->pos_reg, d->nvary, o, q))
                    goto draw;
        }
        if (gs) { /* each primitive of the patch through the geometry shader; its primitive ID is the patch's */
            uint32_t per = mesh.per > 0 ? (uint32_t)mesh.per : 0;
            if (!per || per != (uint32_t)(gs->gs_in >= 1 && gs->gs_in <= 3 ? gs->gs_in : 0))
                continue; /* the geometry shader takes another kind of primitive: D3D11 draws nothing */
            for (uint32_t k = 0; k + per <= (uint32_t)mesh.nind && !g.full; k += per) {
                const float *vin[3];
                for (uint32_t c = 0; c < per; c++)
                    vin[c] = dsv.verts + (size_t)mesh.ind[k + c] * (size_t)dsv.floats + 4;
                if (!gs_prim(d, &g, vin, (int)per, ds_regs, p, scratch, gsv))
                    goto draw;
            }
            continue;
        }
        for (uint32_t k = 0; k < mesh.nind; k++)
            if (!tess_index(&g, base + mesh.ind[k]))
                goto draw;
    }
draw:
    if (d->so && gs) /* stream output: whole primitives, the geometry shader's or the tessellator's */
        gs_so_write(d, &g);
    else if (d->so)
        so_write(d, g.verts, g.floats, g.ind, g.ni, mesh.per > 0 ? (uint32_t)mesh.per : 3, 0);
    struct gs_out *r = gs ? gs_drawn(d, &g) : &g;
    if (r && r->ni && t) {
        static const enum rs_topology out_topo[6] = {RS_TRIANGLES, RS_POINTS, RS_LINES, RS_LINES, RS_TRIANGLES,
                                                     RS_TRIANGLES};
        struct rs_state ts = *s;
        ts.vs = gs_fetch;
        d->gso = r;
        enum rs_topology topo = gs                ? out_topo[gs->gs_out < 6 ? gs->gs_out : 5]
                                : mesh.per == 1 ? RS_POINTS
                                : mesh.per == 2 ? RS_LINES
                                                : RS_TRIANGLES;
        int n = rs_draw(t, &ts, topo, r->ni, r->ind, 0);
        stats.triangles += n > 0 ? (uint64_t)n : 0;
        d->gso = NULL;
    }
done:
    tess_free(&mesh);
    kfree(verts);
    kfree(scratch);
    kfree(icp);
    kfree(ocp);
    kfree(pcv);
    kfree(pc);
    kfree(gsv);
    kfree(g.verts);
    kfree(g.ind);
    kfree(dsv.verts);
    kfree(dsv.ind);
    gs_streams_free(more);
}

/* the indices from start on, as 32-bit numbers (the 16-bit restart index as 0xffffffff); count: as many as there are */
static uint32_t *read_indices(struct gd_context *c, uint32_t start, uint32_t *count)
{
    if (!c->ib) {
        stats.skipped++;
        return NULL;
    }
    bool wide = c->ib_format == GD_R32_UINT;
    size_t isize = wide ? 4 : 2, at = (size_t)c->ib_offset + (size_t)start * isize;
    if (at >= c->ib->size)
        return NULL;
    size_t avail = (c->ib->size - at) / isize;
    if (*count > avail)
        *count = (uint32_t)avail;
    uint32_t *idx = kmalloc(sizeof(uint32_t) * (*count ? *count : 1));
    if (!idx)
        return NULL;
    const uint8_t *src = c->ib->data + at;
    for (uint32_t i = 0; i < *count; i++) {
        uint32_t v;
        if (wide)
            memcpy(&v, src + i * 4, 4);
        else
            v = (uint32_t)src[i * 2] | (uint32_t)src[i * 2 + 1] << 8, v = v == 0xffff ? 0xffffffffu : v;
        idx[i] = v;
    }
    return idx;
}

/* stream output of a draw, when the shader in the geometry slot (a geometry shader, or a vertex shader made for
   stream output) declares it; false: the draw is not rasterized as well */
static bool stream_out(struct draw *d, enum rs_topology topo, bool indexed, uint32_t count, uint32_t start,
                       int32_t base_vertex, uint32_t instances)
{
    struct gd_context *c = d->c;
    struct gd_shader *so = c->stage[DXBC_GS].shader;
    if (!so || !so->so || (so->sh.stage != DXBC_GS && so->sh.stage != DXBC_VS))
        return true;
    bool any = false;
    for (int b = 0; b < GD_SLOTS_SO; b++)
        any |= c->so[b] != NULL;
    uint32_t *idx = NULL;
    if (any && (!indexed || (idx = read_indices(c, start, &count)))) {
        d->so = so->so;
        for (uint32_t inst = 0; inst < instances; inst++) {
            d->instance = inst;
            if (d->gs)
                gs_draw(d, NULL, NULL, topo, count, start, idx, base_vertex);
            else
                so_vertex(d, topo, count, start, idx, base_vertex);
        }
        d->so = NULL;
        kfree(idx);
    }
    return so->so->rasterized == 0 || (d->gs && so->so->rasterized <= 3); /* a stream is drawn as well */
}

/* stream output of a tessellated draw, from the geometry shader or the domain shader made for stream output in the
   geometry slot; false: the draw is not rasterized as well */
static bool tess_stream_out(struct draw *d, bool indexed, uint32_t count, uint32_t start, int32_t base_vertex,
                            uint32_t instances, uint32_t cps)
{
    struct gd_context *c = d->c;
    struct gd_shader *so = c->stage[DXBC_GS].shader;
    if (!so || !so->so || (so->sh.stage != DXBC_GS && so->sh.stage != DXBC_DS))
        return true;
    bool any = false;
    for (int b = 0; b < GD_SLOTS_SO; b++)
        any |= c->so[b] != NULL;
    uint32_t *idx = NULL;
    if (any && (!indexed || (idx = read_indices(c, start, &count)))) {
        d->so = so->so;
        for (uint32_t inst = 0; inst < instances; inst++) {
            d->instance = inst;
            tess_draw(d, NULL, NULL, count, start, idx, base_vertex, cps);
        }
        d->so = NULL;
        kfree(idx);
    }
    return so->so->rasterized == 0 || (d->gs && so->so->rasterized <= 3);
}

/* the software pipeline is about to draw or dispatch: what it may read or write comes back from the host's graphics
   card, and the host's copies become old */
/* the viewport and scissor rectangle i (the scissor goes with its viewport): false when nothing is drawn there */
static bool set_view(struct draw *d, struct rs_state *s, uint32_t i, int w, int h)
{
    const struct gd_context *c = d->c;
    s->vx = s->vy = s->min_z = 0;
    if (c->nviewports) {
        const struct gd_viewport *v = &c->viewports[i < c->nviewports ? i : 0];
        s->vx = v->x, s->vy = v->y, s->vw = v->w, s->vh = v->h;
        s->min_z = v->min_z, s->max_z = v->max_z;
        if (s->min_z == 0 && s->max_z == 0)
            s->max_z = 1e-30f; /* a viewport that squashes depth to 0 (the rasterizer reads 0..0 as unset) */
    } else {
        s->vw = (float)w, s->vh = (float)h, s->max_z = 1;
    }
    if (s->vw <= 0 || s->vh <= 0)
        return false;
    d->min_z = s->min_z < s->max_z ? s->min_z : s->max_z;
    d->max_z = s->min_z < s->max_z ? s->max_z : s->min_z;
    s->scissor = false;
    if (c->raster.scissor) {
        if (i >= c->nscissors)
            return false;
        const struct gd_rect *r = &c->scissors[i];
        s->scissor = true;
        s->sx = r->left, s->sy = r->top, s->sw = r->right - r->left, s->sh = r->bottom - r->top;
    }
    return true;
}

/* the targets moved to array slice (or depth slice) layer of their views */
static bool layer_targets(struct draw *d, uint32_t layer)
{
    struct gd_context *c = d->c;
    for (int i = 0; i < d->nrt; i++) {
        if (!d->rt[i].base)
            continue;
        struct gd_blend_target blend = d->rt[i].blend;
        if (!layout_target(c->rtv[i], &d->rt[i], layer))
            return false;
        d->rt[i].blend = blend;
    }
    if (d->db) {
        struct gd_layout l;
        uint8_t *p = target_of(c->dsv, layer, &l);
        if (!p)
            return false;
        d->db = p;
        if (d->dms)
            d->dms = target_samples(c->dsv, &d->dplane, layer);
    }
    return true;
}

/* one pass: every instance through the rasterizer */
static void draw_pass(struct draw *d, struct rs_target *t, struct rs_state *s, enum rs_topology topo, uint32_t count,
                      uint32_t start, uint32_t *idx, int32_t base_vertex, uint32_t instances, bool tess, uint32_t cps)
{
    if (tess) {
        for (uint32_t inst = 0; inst < instances; inst++) {
            d->instance = inst;
            tess_draw(d, t, s, count, start, idx, base_vertex, cps);
        }
        return;
    }
    if (d->gs) {
        for (uint32_t inst = 0; inst < instances; inst++) {
            d->instance = inst;
            gs_draw(d, t, s, topo, count, start, idx, base_vertex);
        }
        return;
    }
    for (uint32_t inst = 0; inst < instances; inst++) {
        d->instance = inst;
        if (!idx) {
            int n = rs_draw(t, s, topo, count, NULL, (int32_t)start);
            stats.triangles += n > 0 ? (uint64_t)n : 0;
            continue;
        }
        uint32_t from = 0;
        for (uint32_t i = 0; i <= count; i++) {
            bool cut = i == count || idx[i] == 0xffffffffu;
            if (!cut)
                continue;
            bool list = topo == RS_TRIANGLES || topo == RS_POINTS || topo == RS_LINES || topo == RS_LINES_ADJ ||
                        topo == RS_TRIANGLES_ADJ;
            if (list && i < count) /* a list has no restart: the index stands for itself */
                continue;
            if (i > from) {
                int n = rs_draw(t, s, topo, i - from, idx + from, base_vertex);
                stats.triangles += n > 0 ? (uint64_t)n : 0;
            }
            from = i + 1;
        }
    }
}

static void software(struct gd_context *c)
{
    for (int s = 0; s < GD_STAGES; s++) {
        struct stage *st = &c->stage[s];
        for (int i = 0; i < GD_SLOTS_CB; i++)
            if (st->cb[i])
                gd_host_cpu(st->cb[i], true);
        for (int i = 0; i < GD_SLOTS_SRV; i++)
            if (st->srv[i])
                gd_host_cpu(st->srv[i]->r, true);
        for (int i = 0; i < GD_SLOTS_UAV; i++)
            if (st->uav[i])
                gd_host_cpu(st->uav[i]->r, true), counter_back(st->uav[i]);
    }
    for (int i = 0; i < GD_SLOTS_VB; i++)
        if (c->vb[i])
            gd_host_cpu(c->vb[i], true);
    if (c->ib)
        gd_host_cpu(c->ib, true);
    for (int i = 0; i < 8; i++)
        if (c->rtv[i])
            gd_host_cpu(c->rtv[i]->r, true);
    if (c->dsv)
        gd_host_cpu(c->dsv->r, true);
    for (int i = 0; i < GD_SLOTS_SO; i++)
        if (c->so[i])
            gd_host_cpu(c->so[i], true);
}

void gd_draw_auto(struct gd_context *c)
{
    struct gd_resource *r = c->vb[0];
    uint32_t stride = c->vb_stride[0], off = c->vb_offset[0];
    if (r && stride && r->so_filled > off)
        gd_draw(c, false, (r->so_filled - off) / stride, 0, 0, 1, 0);
}

void gd_draw(struct gd_context *c, bool indexed, uint32_t count, uint32_t start, int32_t base_vertex,
             uint32_t instances, uint32_t start_instance)
{
    stats.draws++;
    if (gd_host_draw(c, indexed, count, start, base_vertex, instances, start_instance))
        return;
    software(c);
    struct gd_shader *vs = c->stage[DXBC_VS].shader, *ps = c->stage[DXBC_PS].shader;
    static const int8_t topologies[14] = {-1, RS_POINTS, RS_LINES, RS_LINE_STRIP, RS_TRIANGLES, RS_STRIP, -1, -1, -1,
                                          -1, RS_LINES_ADJ, RS_LINE_STRIP_ADJ, RS_TRIANGLES_ADJ, -1};
    /* patches of 1 to 32 control points: through the hull shader, the tessellator and the domain shader */
    struct gd_shader *hs = c->stage[DXBC_HS].shader, *ds = c->stage[DXBC_DS].shader;
    uint32_t cps = c->topology >= 33 && c->topology <= 64 ? c->topology - 32 : 0;
    bool tess = cps && hs && ds && hs->sh.stage == DXBC_HS && ds->sh.stage == DXBC_DS &&
                (!hs->sh.cp_in || hs->sh.cp_in == cps);
    if (!tess && (c->topology >= 14 || topologies[c->topology] < 0)) {
        stats.skipped++; /* triangle strips with adjacency, and patches without both tessellation shaders */
        return;
    }
    enum rs_topology topo = tess ? RS_TRIANGLES : (enum rs_topology)topologies[c->topology];
    if (!vs || vs->sh.stage != DXBC_VS || !count || !instances || (hs && !tess)) {
        stats.skipped++;
        return;
    }
    struct draw *d = kzalloc(sizeof(*d));
    if (!d)
        return;
    d->c = c;
    d->vs = &vs->sh;
    d->ps = ps && ps->sh.stage == DXBC_PS ? &ps->sh : NULL;
    struct gd_shader *gs = c->stage[DXBC_GS].shader;
    d->gs = gs && gs->sh.stage == DXBC_GS ? &gs->sh : NULL;
    if (tess) {
        d->hs = &hs->sh, d->ds = &ds->sh;
        make_env(&d->hs_env, &c->stage[DXBC_HS]);
        make_env(&d->ds_env, &c->stage[DXBC_DS]);
    }
    d->last = d->gs ? d->gs : d->ds ? d->ds : d->vs;
    if (d->gs && gs->so && gs->so->rasterized <= 3)
        d->rstream = gs->so->rasterized;
    d->pos_reg = -1;
    for (int i = 0; i < d->last->nout; i++)
        if (d->last->out[i].system_value == 1 && d->last->out[i].reg < MAX_REGS &&
            d->last->out[i].stream == d->rstream)
            d->pos_reg = (int)d->last->out[i].reg;
    d->nvary = d->last->max_out_reg + 1;
    for (int i = 0; i < d->last->nout; i++)
        if ((int)d->last->out[i].reg + 1 > d->nvary)
            d->nvary = (int)d->last->out[i].reg + 1;
    if (d->nvary > RS_MAX_VARY)
        d->nvary = RS_MAX_VARY;
    if (d->nvary < 0)
        d->nvary = 0;
    d->out_n = d->nvary, d->out_pos = d->pos_reg;
    if (d->gs || d->ds) { /* the vertex shader's every output register goes to the next shader */
        d->out_n = d->vs->max_out_reg + 1, d->out_pos = -1;
        for (int i = 0; i < d->vs->nout; i++)
            if ((int)d->vs->out[i].reg + 1 > d->out_n && d->vs->out[i].reg < MAX_REGS)
                d->out_n = (int)d->vs->out[i].reg + 1;
        if (d->out_n > MAX_REGS)
            d->out_n = MAX_REGS;
        if (d->out_n < 0)
            d->out_n = 0;
        if (d->gs)
            make_env(&d->gs_env, &c->stage[DXBC_GS]);
    }
    link_inputs(d);
    uint32_t flat, nopersp;
    link_varyings(d, &flat, &nopersp);
    make_env(&d->vs_env, &c->stage[DXBC_VS]);
    make_env(&d->ps_env, &c->stage[DXBC_PS]);
    d->first_instance = start_instance;
    if (!tess && !stream_out(d, topo, indexed, count, start, base_vertex, instances)) {
        kfree(d);
        return;
    }
    if (tess && !tess_stream_out(d, indexed, count, start, base_vertex, instances, cps)) {
        kfree(d);
        return;
    }
    /* the targets: they decide the size of the drawing */
    int w = 0, h = 0;
    for (int i = 0; i < 8; i++) {
        if (!c->rtv[i] || !layout_target(c->rtv[i], &d->rt[i], 0))
            continue;
        d->rt[i].blend = c->blend.rt[c->blend.independent ? i : 0];
        d->nrt = i + 1;
        if (!w || (int)d->rt[i].w < w)
            w = (int)d->rt[i].w;
        if (!h || (int)d->rt[i].h < h)
            h = (int)d->rt[i].h;
        if (d->rt[i].ms)
            d->samples = gd_res_samples(c->rtv[i]->r);
    }
    d->dual_source = d->nrt > 0 && d->rt[0].blend.enable && dual_source(&d->rt[0].blend);
    if (c->dsv && gd_format_depth(c->dsv->format)) {
        struct gd_layout l;
        uint8_t *p = target_of(c->dsv, 0, &l);
        if (p) {
            uint32_t block;
            d->db = p, d->dpitch = l.row_pitch, d->dformat = c->dsv->format;
            d->dbytes = gd_format_bytes(d->dformat, &block);
            if ((d->dms = target_samples(c->dsv, &d->dplane, 0)))
                d->samples = gd_res_samples(c->dsv->r);
            if (!w || (int)l.width < w)
                w = (int)l.width;
            if (!h || (int)l.height < h)
                h = (int)l.height;
            const struct gd_depth *ds = &c->depth;
            d->depth_test = ds->depth_enable != 0;
            d->depth_write = ds->depth_enable && ds->write_mask && !(c->dsv->d.flags & 1);
            d->stencil = ds->stencil_enable && (d->dformat == GD_D24_UNORM_S8_UINT || d->dformat == GD_D32_FLOAT_S8X24_UINT);
            float unit = d->dformat == GD_D16_UNORM ? 1.0f / 65535.0f : d->dformat == GD_D24_UNORM_S8_UINT ? 1.0f / 16777215.0f
                                                                                                        : 1.0f / 8388608.0f;
            d->bias = (float)c->raster.depth_bias * unit;
            d->slope_bias = c->raster.slope_scaled_depth_bias;
            d->bias_clamp = c->raster.depth_bias_clamp;
        }
    }
    if (!d->nrt && !d->db && c->nviewports && c->viewports[0].w >= 1 && c->viewports[0].h >= 1) {
        /* no targets (a pixel shader writing only to unordered access views): the viewport is the area */
        float vr = c->viewports[0].x + c->viewports[0].w, vb = c->viewports[0].y + c->viewports[0].h;
        w = vr > 16384 ? 16384 : vr < 1 ? 0 : (int)vr;
        h = vb > 16384 ? 16384 : vb < 1 ? 0 : (int)vb;
    }
    if (!w || !h) {
        stats.skipped++;
        kfree(d);
        return;
    }
    d->early = !d->ps || (!d->ps->discards && !d->ps->depth_out && !c->blend.alpha_to_coverage);
    struct rs_state s = {0};
    s.vs = vs_run;
    s.quad = ps_quad;
    s.ctx = d;
    s.nvary = d->nvary;
    s.flat = flat;
    s.noperspective = nopersp;
    for (int i = 0; i < d->last->nout; i++) { /* SV_ClipDistance, SV_CullDistance */
        const struct dxbc_sig_elem *o = &d->last->out[i];
        if ((o->system_value != 2 && o->system_value != 3) || (int)o->reg >= d->nvary ||
            o->stream != d->rstream)
            continue;
        for (int c = 0; c < 4; c++)
            if (o->mask >> c & 1) {
                if (o->system_value == 2 && s.nclip < 8)
                    s.clip_at[s.nclip++] = (uint8_t)(o->reg * 4 + (uint32_t)c);
                else if (o->system_value == 3 && s.ncull < 8)
                    s.cull_at[s.ncull++] = (uint8_t)(o->reg * 4 + (uint32_t)c);
            }
    }
    size_t regs = sizeof(uint32_t[MAX_REGS][4][4]) * 2;
    size_t a = dxbc_scratch(d->vs), b = d->ps ? dxbc_scratch(d->ps) : 0;
    s.scratch = regs + (a > b ? a : b);
    s.cull = c->raster.cull == 2 ? RS_CULL_FRONT : c->raster.cull == 3 ? RS_CULL_BACK : RS_CULL_NONE;
    s.wireframe = c->raster.fill == 2;
    s.front_ccw = c->raster.front_ccw != 0;
    uint8_t layer_at = 0, vp_at = 0; /* SV_RenderTargetArrayIndex, SV_ViewportArrayIndex: drawn a pass each */
    for (int i = 0; i < d->last->nout; i++) {
        const struct dxbc_sig_elem *o = &d->last->out[i];
        if ((o->system_value != 4 && o->system_value != 5) || (int)o->reg >= d->nvary || o->stream != d->rstream ||
            !(o->mask & 15))
            continue;
        int comp = 0;
        while (!(o->mask >> comp & 1))
            comp++;
        *(o->system_value == 4 ? &layer_at : &vp_at) = (uint8_t)(o->reg * 4 + (uint32_t)comp + 1);
    }
    uint32_t layers = 1, vps = vp_at && c->nviewports ? c->nviewports : 1;
    if (layer_at) {
        layers = 0;
        for (int i = 0; i < 9; i++) {
            const struct gd_view *v = i < 8 ? c->rtv[i] : d->db ? c->dsv : NULL;
            if (v && (i == 8 || d->rt[i].base))
                layers = !layers || v->d.slices < layers ? v->d.slices : layers;
        }
        layers = layers ? layers : 1;
        s.layer_at = layer_at, s.layers = layers;
    }
    s.vp_at = vp_at, s.vps = vps;
    struct rs_target t = {NULL, 0, NULL, 0, w, h, (int)d->samples, {{0}}};
    for (uint32_t k = 0; k < d->samples && k < 8; k++) {
        int sx, sy;
        dxbc_sample_pos(d->samples, k, &sx, &sy);
        t.spos[k][0] = (int8_t)sx, t.spos[k][1] = (int8_t)sy;
    }
    /* the indices, as 32-bit numbers; strips are cut at the restart index */
    uint32_t *idx = NULL;
    if (indexed && !(idx = read_indices(c, start, &count))) {
        kfree(d);
        return;
    }
    d->first_instance = start_instance;
    for (uint32_t layer = 0; layer < layers; layer++) {
        if (layer && !layer_targets(d, layer))
            break;
        for (uint32_t vp = 0; vp < vps; vp++) {
            s.layer = layer, s.vp = vp;
            if (!set_view(d, &s, vp, w, h)) {
                stats.skipped += !layer_at && !vp_at;
                continue;
            }
            draw_pass(d, &t, &s, topo, count, start, idx, base_vertex, instances, tess, cps);
        }
    }
    kfree(idx);
    kfree(d);
}

/* ---- compute: groups of threads, four lanes at a time; a group's batches take turns between syncs */

struct cs_job {
    const struct dxbc_shader *sh;
    struct dxbc_env env;
    uint32_t gx, gy, threads, batches;
    size_t per_batch, slot_bytes;
    uint8_t *scratch;
    uint64_t slots_free;
};

static void cs_groups(void *ctx, int from, int to)
{
    struct cs_job *j = ctx;
    int slot = -1;
    for (;;) {
        uint64_t f = __atomic_load_n(&j->slots_free, __ATOMIC_ACQUIRE);
        if (!f) {
#ifndef RS_HOST
            __asm__ volatile("pause");
#endif
            continue;
        }
        int i = __builtin_ctzll(f);
        if (__atomic_compare_exchange_n(&j->slots_free, &f, f & ~(1ull << i), false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            slot = i;
            break;
        }
    }
    const struct dxbc_shader *sh = j->sh;
    uint8_t *mem = j->scratch + (size_t)slot * j->slot_bytes;
    size_t tgsm = (sh->tgsm_bytes + 63) & ~(size_t)63;
    uint32_t(*regs)[4][4] = (uint32_t(*)[4][4])(mem + tgsm);
    uint8_t *batch_mem = mem + tgsm + sizeof(uint32_t[MAX_REGS][4][4]);
    struct dxbc_env env = j->env;
    env.tgsm = sh->tgsm_bytes ? mem : NULL;
    uint32_t X = sh->group[0] ? sh->group[0] : 1, Y = sh->group[1] ? sh->group[1] : 1;
    uint8_t done[256];
    for (int g = from; g < to; g++) {
        uint32_t gid[3] = {(uint32_t)g % j->gx, ((uint32_t)g / j->gx) % j->gy, (uint32_t)g / (j->gx * j->gy)};
        if (sh->tgsm_bytes)
            memset(mem, 0, sh->tgsm_bytes);
        memset(done, 0, j->batches);
        uint32_t left = j->batches;
        for (int round = 0; left && round < 1 << 16; round++)
            for (uint32_t b = 0; b < j->batches; b++) {
                if (done[b])
                    continue;
                struct dxbc_lanes lanes = {.v = regs, .o = regs, .scratch = batch_mem + b * j->per_batch,
                                           .resume = round > 0};
                lanes.gid[0] = gid[0], lanes.gid[1] = gid[1], lanes.gid[2] = gid[2];
                for (int k = 0; k < 4; k++) {
                    uint32_t t = b * 4 + (uint32_t)k;
                    if (t >= j->threads)
                        continue;
                    lanes.live |= 1u << k;
                    uint32_t gt[3] = {t % X, (t / X) % Y, t / (X * Y)};
                    for (int c = 0; c < 3; c++) {
                        lanes.gtid[k][c] = gt[c];
                        lanes.tid[k][c] = gid[c] * (sh->group[c] ? sh->group[c] : 1) + gt[c];
                    }
                    lanes.flat[k] = t;
                }
                bool ok = dxbc_run(sh, &env, &lanes);
                if (!ok)
                    note_fault(lanes.error);
                if (!ok || !lanes.paused)
                    done[b] = 1, left--;
            }
    }
    __atomic_or_fetch(&j->slots_free, 1ull << slot, __ATOMIC_RELEASE);
}

void gd_dispatch(struct gd_context *c, uint32_t x, uint32_t y, uint32_t z)
{
    struct stage *st = &c->stage[DXBC_CS];
    if (!st->shader || st->shader->sh.stage != DXBC_CS || !x || !y || !z)
        return;
    const struct dxbc_shader *sh = &st->shader->sh;
    uint64_t groups = (uint64_t)x * y * z;
    uint32_t threads = (sh->group[0] ? sh->group[0] : 1) * (sh->group[1] ? sh->group[1] : 1) *
                       (sh->group[2] ? sh->group[2] : 1);
    if (groups > 0x7fffffff || threads > 1024) {
        __atomic_add_fetch(&stats.skipped, 1, __ATOMIC_RELAXED);
        return;
    }
    if (gd_host_dispatch(c, x, y, z)) {
        __atomic_add_fetch(&stats.dispatches, 1, __ATOMIC_RELAXED);
        return;
    }
    gd_texture_init();
    software(c);
    struct cs_job j = {.sh = sh, .gx = x, .gy = y, .threads = threads, .batches = (threads + 3) / 4};
    make_env(&j.env, st);
    j.per_batch = (dxbc_scratch(sh) + 63) & ~(size_t)63;
    j.slot_bytes = ((sh->tgsm_bytes + 63) & ~(size_t)63) + sizeof(uint32_t[MAX_REGS][4][4]) +
                   j.per_batch * j.batches;
    int cpus = hal_parallel_cpus(), slots = cpus < 64 ? cpus : 64;
    if (slots < 1)
        slots = 1;
    j.scratch = kzalloc(j.slot_bytes * (size_t)slots);
    if (!j.scratch) {
        note_fault("out of memory for a dispatch");
        return;
    }
    j.slots_free = slots == 64 ? ~0ull : (1ull << slots) - 1;
    __atomic_add_fetch(&stats.dispatches, 1, __ATOMIC_RELAXED);
    hal_parallel(cs_groups, &j, (int)groups, 1);
    kfree(j.scratch);
}

/* ---- presenting: a swap chain's buffer into a window */

struct present {
    const uint8_t *src;
    struct gd_layout l;
    uint32_t format;
    uint32_t *dst;
    int stride, dx, dy, dw, dh, x0, x1;
    int y0;
};

static uint32_t to8(float v)
{
    v = v != v ? 0.0f : v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
    return (uint32_t)(v * 255.0f + 0.5f);
}

static void present_rows(void *ctx, int from, int to)
{
    const struct present *p = ctx;
    for (int y = p->y0 + from; y < p->y0 + to; y++) {
        uint32_t sy = (uint32_t)(((int64_t)(y - p->dy) * p->l.height) / p->dh);
        const uint8_t *row = p->src + (size_t)sy * p->l.row_pitch;
        uint32_t *out = p->dst + (size_t)y * (size_t)p->stride;
        for (int x = p->x0; x < p->x1; x++) {
            uint32_t sx = (uint32_t)(((int64_t)(x - p->dx) * p->l.width) / p->dw);
            uint32_t c;
            if (p->format == GD_B8G8R8A8_UNORM || p->format == GD_B8G8R8X8_UNORM ||
                p->format == GD_B8G8R8A8_UNORM_SRGB || p->format == GD_B8G8R8X8_UNORM_SRGB) {
                memcpy(&c, row + sx * 4, 4);
            } else if (p->format == GD_R8G8B8A8_UNORM || p->format == GD_R8G8B8A8_UNORM_SRGB) {
                const uint8_t *t = row + sx * 4;
                c = (uint32_t)t[0] << 16 | (uint32_t)t[1] << 8 | t[2];
            } else {
                uint32_t v[4];
                gd_texel_load(p->format, row + sx * gd_format_bytes(p->format, &(uint32_t){0}), 0, 0, v);
                float f[3];
                memcpy(f, v, sizeof(f));
                c = to8(f[0]) << 16 | to8(f[1]) << 8 | to8(f[2]);
            }
            out[x] = 0xff000000u | (c & 0xffffffu);
        }
    }
}

void gd_present(struct gd_resource *r, uint32_t sub, uint32_t *dst, int stride, int dx, int dy, int dw, int dh,
                int cx, int cy, int cw, int ch)
{
    struct present p = {.dst = dst, .stride = stride, .dx = dx, .dy = dy, .dw = dw, .dh = dh};
    if (!r || r->d.dim != GD_TEX2D || dw <= 0 || dh <= 0 || sub >= r->subs)
        return;
    gd_host_cpu(r, false); /* read only: the host's copy stays good */
    p.src = r->data + r->off[sub], p.l = r->lay[sub];
    p.format = gd_format_typed(r->d.format);
    if (gd_format_class(p.format) != FC_FLOAT || gd_format_depth(p.format))
        return;
    int y1 = MIN(dy + dh, cy + ch);
    p.x0 = MAX(dx, cx), p.x1 = MIN(dx + dw, cx + cw), p.y0 = MAX(dy, cy);
    if (p.x0 >= p.x1 || p.y0 >= y1)
        return;
    hal_parallel(present_rows, &p, y1 - p.y0, 16);
}

#endif
