#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/string.h>

#include "internal.h"
#include "lglass.h"

#define LENS_SCALE 2

static struct glass *glass_list;
uint64_t glass_stat_renders, glass_stat_pixels;

int glass_margin(void)
{
    return 56;
}

void glass_register(struct glass *g)
{
    if (g->registered)
        return;
    g->registered = true;
    g->valid = false;
    g->next = glass_list;
    glass_list = g;
    int m = glass_margin();
    wm_damage_z((struct rect){g->frame.x - m, g->frame.y - m, g->frame.w + 2 * m, g->frame.h + 2 * m}, g->z);
}

void glass_unregister(struct glass *g)
{
    if (!g->registered)
        return;
    for (struct glass **p = &glass_list; *p; p = &(*p)->next)
        if (*p == g) {
            *p = g->next;
            break;
        }
    g->registered = false;
    canvas_free(&g->small);
    canvas_free(&g->sharp);
    kfree(g->geo);
    g->geo = NULL;
    canvas_free(&g->out);
#ifdef __x86_64__
    lg_free(g->lg);
    g->lg = NULL;
#endif
}

void glass_invalidate(struct glass *g)
{
    if (!g->valid)
        return;
    g->valid = false;
    struct rect r = g->frame;
    int m = glass_margin();
    wm_damage_z((struct rect){r.x - m, r.y - m, r.w + 2 * m, r.h + 2 * m}, g->z);
}

void glass_invalidate_all(void)
{
    for (struct glass *g = glass_list; g; g = g->next)
        glass_invalidate(g);
}

void glass_set_frame(struct glass *g, struct rect frame)
{
    if (g->frame.x == frame.x && g->frame.y == frame.y && g->frame.w == frame.w && g->frame.h == frame.h)
        return;
    struct rect old = g->frame;
    g->frame = frame;
    if (g->valid) {
        g->valid = false;
        wm_damage_z(old, g->z);
    }
    int m = glass_margin();
    wm_damage_z((struct rect){frame.x - m, frame.y - m, frame.w + 2 * m, frame.h + 2 * m}, g->z);
}

static bool deferring;

void glass_damage(struct rect r, int z)
{
    int m = glass_margin();
#ifdef __x86_64__
    /* while a window is dragged the glass over it catches up 30 times a second, not at every step */
    static uint64_t caught_up;
    uint64_t now = deferring ? hal_ticks_ms() : 0;
    bool catch_up = deferring && now - caught_up >= 33;
    if (catch_up)
        caught_up = now;
#else
    const bool catch_up = false;
#endif
    for (struct glass *g = glass_list; g; g = g->next) {
        if (!g->valid || g->z <= z)
            continue;
        struct rect zone = {g->frame.x - m, g->frame.y - m, g->frame.w + 2 * m, g->frame.h + 2 * m};
        if (rect_empty(rect_intersect(zone, r)))
            continue;
        if (deferring)
            g->stale = true;
        else
            glass_invalidate(g);
    }
    for (struct glass *g = glass_list; catch_up && g; g = g->next)
        if (g->stale) {
            g->stale = false;
            glass_invalidate(g);
        }
}

/* While a window is dragged the glass above it catches up at times, and fully when the drag ends. */
void glass_defer(bool on)
{
    if (deferring == on)
        return;
    deferring = on;
    if (on)
        return;
    for (struct glass *g = glass_list; g; g = g->next)
        if (g->stale) {
            g->stale = false;
            glass_invalidate(g);
        }
}

static const uint8_t refract_lut[64] = {233, 255, 249, 236, 222, 207, 193, 179, 166, 155, 143, 133, 123, 114, 106, 98,
                                        91,  84,  78,  72,  67,  62,  57,  53,  48,  45,  41,  37,  34,  31,  29,  26,
                                        24,  21,  19,  17,  15,  14,  12,  11,  10,  8,   7,   6,   5,   5,   4,   3,
                                        3,   2,   2,   1,   1,   1,   1,   0,   0,   0,   0,   0,   0,   0,   0,   0};
static const uint8_t rim_lut[64] = {253, 243, 230, 213, 195, 175, 155, 136, 118, 101, 85, 72, 60, 49, 41, 33,
                                    27,  22,  17,  14,  11,  9,   7,   5,   4,   3,   3,  2,  2,  1,  1,  1};

static void box_pass(uint32_t *px, int w, int h, int stride, int step_x, int step_y, int radius, uint32_t *tmp)
{
    UNUSED(step_y);
    int lines = step_x ? h : w, len = step_x ? w : h;
    int window = radius * 2 + 1;
    unsigned inv = 65536u / (unsigned)window;
    for (int l = 0; l < lines; l++) {
        uint32_t *base = step_x ? px + l * stride : px + l;
        int step = step_x ? 1 : stride;
        unsigned r = 0, g = 0, b = 0;
        for (int i = -radius; i <= radius; i++) {
            uint32_t p = base[CLAMP(i, 0, len - 1) * step];
            r += p >> 16 & 0xff;
            g += p >> 8 & 0xff;
            b += p & 0xff;
        }
        for (int i = 0; i < len; i++) {
            tmp[i] = 0xff000000u | (r * inv >> 16) << 16 | (g * inv >> 16) << 8 | (b * inv >> 16);
            uint32_t out = base[CLAMP(i - radius, 0, len - 1) * step];
            uint32_t in = base[CLAMP(i + radius + 1, 0, len - 1) * step];
            r += (in >> 16 & 0xff) - (out >> 16 & 0xff);
            g += (in >> 8 & 0xff) - (out >> 8 & 0xff);
            b += (in & 0xff) - (out & 0xff);
        }
        for (int i = 0; i < len; i++)
            base[i * step] = tmp[i];
    }
}

static bool no_capture;

void glass_freeze(bool on)
{
    no_capture = on;
}

#define LINE_MAX 1024

struct blur_job {
    struct canvas *cv;
    int blur;
    bool rows;
};

static void blur_lines(void *ctx, int from, int to)
{
    const struct blur_job *j = ctx;
    uint32_t tmp[LINE_MAX];
    struct canvas *cv = j->cv;
    if (j->rows)
        box_pass(cv->px + from * cv->w, cv->w, to - from, cv->w, 1, 0, j->blur, tmp);
    else
        box_pass(cv->px + from, to - from, cv->h, cv->w, 0, 1, j->blur, tmp);
}

static void blur_canvas(struct canvas *cv, int blur, int passes)
{
    if (cv->w <= LINE_MAX && cv->h <= LINE_MAX) {
        for (int pass = 0; pass < passes; pass++) {
            struct blur_job r = {cv, blur, true}, c = {cv, blur, false};
            int grain = MAX(1, 8192 / MAX(cv->w, cv->h));
            hal_parallel(blur_lines, &r, cv->h, grain);
            hal_parallel(blur_lines, &c, cv->w, grain);
        }
        return;
    }
    uint32_t *tmp = kmalloc((size_t)MAX(cv->w, cv->h) * 4);
    if (!tmp)
        return;
    for (int pass = 0; pass < passes; pass++) {
        box_pass(cv->px, cv->w, cv->h, cv->w, 1, 0, blur, tmp);
        box_pass(cv->px, cv->w, cv->h, cv->w, 0, 1, blur, tmp);
    }
    kfree(tmp);
}

static bool fit(struct canvas *cv, int w, int h)
{
    if (cv->px && cv->w == w && cv->h == h)
        return true;
    canvas_free(cv);
    return canvas_alloc(cv, w, h);
}

/* Averages scale x scale blocks of `from` (sampling every step-th pixel) into `to`. */
static void shrink(const uint32_t *from, int stride, struct rect area, int scale, int step, struct canvas *to)
{
    for (int y = 0; y < to->h; y++)
        for (int x = 0; x < to->w; x++) {
            unsigned r = 0, gg = 0, b = 0, n = 0;
            int x0 = area.x + x * scale, y0 = area.y + y * scale;
            int x1 = MIN(x0 + scale, area.x + area.w), y1 = MIN(y0 + scale, area.y + area.h);
            for (int yy = y0; yy < y1; yy += step)
                for (int xx = x0; xx < x1; xx += step) {
                    uint32_t p = from[yy * stride + xx];
                    r += p >> 16 & 0xff;
                    gg += p >> 8 & 0xff;
                    b += p & 0xff;
                    n++;
                }
            n = MAX(n, 1u);
            to->px[y * to->w + x] = 0xff000000u | (r / n) << 16 | (gg / n) << 8 | (b / n);
        }
}

/* The frosted copy is `scale` times smaller and blurred; liquid glass also keeps a sharp half-size copy that the
   edge refracts, so the lens shows the background crisp at the rim and frosted inside. */
/* what lies under the glass, within bounds and m pixels around it, shrunk by scale and frosted */
static bool capture_in(struct canvas *c, struct glass *g, int blur, int scale, bool lens, struct rect bounds, int m)
{
    if (no_capture)
        return false;
    struct rect src = rect_intersect((struct rect){g->frame.x - m, g->frame.y - m, g->frame.w + 2 * m, g->frame.h + 2 * m},
                                     bounds);
    if (rect_empty(src) || !rect_inside(src, c->clip))
        return false;
    int sw = (src.w + scale - 1) / scale, sh = (src.h + scale - 1) / scale;
    if (!fit(&g->small, sw, sh))
        return false;
    if (lens && scale % LENS_SCALE == 0 && fit(&g->sharp, (src.w + LENS_SCALE - 1) / LENS_SCALE,
                                              (src.h + LENS_SCALE - 1) / LENS_SCALE)) {
        shrink(c->px, c->stride, src, LENS_SCALE, 1, &g->sharp);
        shrink(g->sharp.px, g->sharp.w, (struct rect){0, 0, g->sharp.w, g->sharp.h}, scale / LENS_SCALE, 1, &g->small);
        blur_canvas(&g->sharp, 1, 1);
    } else {
        canvas_free(&g->sharp);
        shrink(c->px, c->stride, src, scale, scale >= 4 ? 2 : 1, &g->small);
    }
    if (blur > 0)
        blur_canvas(&g->small, blur, 2);
    g->src = src;
    g->scale = scale;
    g->valid = true;
    unsigned sum = 0, count = 0;
    for (int i = 0; i < g->small.w * g->small.h; i += 3, count++) {
        uint32_t p = g->small.px[i];
        sum += ((p >> 16 & 0xff) * 77 + (p >> 8 & 0xff) * 151 + (p & 0xff) * 28) >> 8;
    }
    g->luma = count ? (int)(sum / count) : 128;
    g->stamp++;
    return true;
}

static bool capture(struct canvas *c, struct glass *g, int blur, int scale, bool lens)
{
    return capture_in(c, g, blur, scale, lens, wm_compose_screen(), glass_margin());
}

/* The picture behind a glass can only be taken while the area being drawn covers all of it. When it does not, the
   whole zone is asked for again, so the next frame can: without this a menu that opened during a smaller repaint
   stayed plain for good. */
static void ask_again(struct glass *g)
{
    if (no_capture || g->retries >= 6)
        return;
    g->retries++;
    int m = glass_margin();
    wm_damage_z((struct rect){g->frame.x - m, g->frame.y - m, g->frame.w + 2 * m, g->frame.h + 2 * m}, g->z);
}

void glass_prepare(struct canvas *c, struct glass *g, const struct glass_look *look)
{
    int scale = look->scale ? look->scale : 4;
    if (!look->solid && (!g->valid || g->scale != scale))
        capture(c, g, look->blur, scale, look->liquid);
}

/* true once the glass has its picture (or never will: solid looks, or it gave up asking) */
bool glass_ready(struct canvas *c, struct glass *g, const struct glass_look *look)
{
    glass_prepare(c, g, look);
    if (look->solid || g->valid || g->retries >= 6)
        return true;
    ask_again(g);
    return false;
}

static uint32_t sample_from(const struct canvas *cv, struct rect src, int scale, int fx, int fy)
{
    fx = (fx - src.x * 256) / scale - 128;
    fy = (fy - src.y * 256) / scale - 128;
    int w = cv->w, h = cv->h;
    fx = CLAMP(fx, 0, (w - 1) * 256);
    fy = CLAMP(fy, 0, (h - 1) * 256);
    int x0 = fx >> 8, y0 = fy >> 8, tx = fx & 255, ty = fy & 255;
    int x1 = MIN(x0 + 1, w - 1), y1 = MIN(y0 + 1, h - 1);
    const uint32_t *px = cv->px;
    uint32_t a = px[y0 * w + x0], b = px[y0 * w + x1], c = px[y1 * w + x0], d = px[y1 * w + x1];
    uint32_t wa = (uint32_t)((256 - tx) * (256 - ty)), wb = (uint32_t)(tx * (256 - ty)), wc = (uint32_t)((256 - tx) * ty),
             wd = (uint32_t)(tx * ty);
    uint32_t rb = ((a & 0xff00ffu) * (wa >> 8) + (b & 0xff00ffu) * (wb >> 8) + (c & 0xff00ffu) * (wc >> 8) +
                   (d & 0xff00ffu) * (wd >> 8)) >> 8;
    uint32_t gch = ((a & 0xff00u) * (wa >> 8) + (b & 0xff00u) * (wb >> 8) + (c & 0xff00u) * (wc >> 8) +
                    (d & 0xff00u) * (wd >> 8)) >> 8;
    return 0xff000000u | (rb & 0xff00ffu) | (gch & 0xff00u);
}

/* What the lens shows at (fx, fy): the sharp copy when there is one, else the frosted one. */
static uint32_t sample(const struct glass *g, int fx, int fy)
{
    if (g->sharp.px)
        return sample_from(&g->sharp, g->src, LENS_SCALE, fx, fy);
    return sample_from(&g->small, g->src, g->scale, fx, fy);
}

struct tap {
    uint16_t i0, i1;
    uint16_t t;
};

static void taps(struct tap *out, int from, int n, int origin, int scale, int size)
{
    for (int i = 0; i < n; i++) {
        int f = ((from + i) * 256 + 128 - origin * 256) / scale - 128;
        f = CLAMP(f, 0, (size - 1) * 256);
        out[i] = (struct tap){(uint16_t)(f >> 8), (uint16_t)MIN((f >> 8) + 1, size - 1), (uint16_t)(f & 255)};
    }
}

static inline uint32_t bilerp(const uint32_t *r0, const uint32_t *r1, const struct tap *tx, int ty)
{
    uint32_t a = r0[tx->i0], b = r0[tx->i1], c = r1[tx->i0], d = r1[tx->i1];
    int t = tx->t;
    uint32_t wa = (uint32_t)((256 - t) * (256 - ty)), wb = (uint32_t)(t * (256 - ty)), wc = (uint32_t)((256 - t) * ty),
             wd = (uint32_t)(t * ty);
    uint32_t rb = ((a & 0xff00ffu) * (wa >> 8) + (b & 0xff00ffu) * (wb >> 8) + (c & 0xff00ffu) * (wc >> 8) +
                   (d & 0xff00ffu) * (wd >> 8)) >> 8;
    uint32_t gch = ((a & 0xff00u) * (wa >> 8) + (b & 0xff00u) * (wb >> 8) + (c & 0xff00u) * (wc >> 8) +
                    (d & 0xff00u) * (wd >> 8)) >> 8;
    return 0xff000000u | (rb & 0xff00ffu) | (gch & 0xff00u);
}

static uint32_t isqrt32(uint32_t v)
{
    uint32_t r = 0, bit = 1u << 30;
    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

/* distance from the edge in 1/16 px (negative outside) and the outward normal in 1/256 */
static int edge(struct rect f, int radius, int x, int y, int *nx, int *ny)
{
    int px = x * 16 + 8, py = y * 16 + 8;
    int l = f.x * 16, t = f.y * 16, r = (f.x + f.w) * 16, b = (f.y + f.h) * 16, rad = radius * 16;
    int cx = px < l + rad ? l + rad : px > r - rad ? r - rad : px;
    int cy = py < t + rad ? t + rad : py > b - rad ? b - rad : py;
    if (cx != px && cy != py) {
        int vx = px - cx, vy = py - cy;
        int len = (int)isqrt32((uint32_t)(vx * vx + vy * vy));
        if (!len) {
            *nx = *ny = 0;
            return rad;
        }
        *nx = vx * 256 / len;
        *ny = vy * 256 / len;
        return rad - len;
    }
    int dl = px - l, dr = r - px, dt = py - t, db = b - py;
    int d = MIN(MIN(dl, dr), MIN(dt, db));
    *nx = d == dl ? -256 : d == dr ? 256 : 0;
    *ny = *nx ? 0 : d == dt ? -256 : 256;
    return d;
}

struct geo {
    int16_t d;
    int8_t nx, ny;
};

static const struct geo *geometry(struct glass *g, struct rect f, int radius)
{
    if (g->geo && g->geo_w == f.w && g->geo_h == f.h && g->geo_r == radius)
        return g->geo;
    kfree(g->geo);
    g->geo = kmalloc((size_t)f.w * (size_t)f.h * sizeof(struct geo));
    if (!g->geo)
        return NULL;
    g->geo_w = f.w;
    g->geo_h = f.h;
    g->geo_r = radius;
    struct geo *out = g->geo;
    struct rect local = {0, 0, f.w, f.h};
    for (int y = 0; y < f.h; y++)
        for (int x = 0; x < f.w; x++) {
            int nx, ny;
            int d = edge(local, radius, x, y, &nx, &ny);
            *out++ = (struct geo){(int16_t)CLAMP(d, -32768, 32767), (int8_t)(nx / 2 > 127 ? 127 : nx / 2 < -127 ? -127 : nx / 2),
                                  (int8_t)(ny / 2 > 127 ? 127 : ny / 2 < -127 ? -127 : ny / 2)};
        }
    return g->geo;
}

static inline int clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

struct render_job {
    struct glass *g;
    const struct glass_look *look;
    struct rect f;
    uint32_t *dst;
    int stride, radius, band, band16, refract, inner, lift, cw;
    unsigned tint_a, sat;
    bool sdf;
    const struct geo *geo;
    const struct tap *cols, *rows;
    const uint16_t *cover;
};

static void render_rows(void *ctx, int from, int to)
{
    const struct render_job *j = ctx;
    struct glass *g = j->g;
    const struct glass_look *look = j->look;
    struct rect f = j->f;
    uint32_t *dst = j->dst;
    int stride = j->stride, radius = j->radius, band = j->band, band16 = j->band16, refract = j->refract, inner = j->inner, lift = j->lift;
    int cw = j->cw;
    unsigned tint_a = j->tint_a, sat = j->sat;
    bool sdf = j->sdf;
    const struct geo *geo = j->geo;
    const struct tap *cols = j->cols, *rows = j->rows;
    const uint16_t *cover = j->cover;
    const void *shape_ctx = look->shape_ctx;
    for (int y = f.y + from; y < f.y + to; y++) {
        uint32_t *row = dst + (y - f.y) * stride - f.x;
        int plain_x = INT32_MIN;
        const struct tap *ry = &rows[y - f.y];
        const uint32_t *r0 = g->small.px + ry->i0 * g->small.w, *r1 = g->small.px + ry->i1 * g->small.w;
        bool edge_row = y < f.y + inner || y >= f.y + f.h - inner;
        for (int x = f.x; x < f.x + f.w; x++) {
            int cov = 256, d = band16, nx = 0, ny = 0;
            int shape_rim = 0;
            if (sdf) {
                d = look->shape_sdf(x, y, shape_ctx, &nx, &ny);
                if (d <= -8) {
                    row[x] = 0;
                    continue;
                }
                if (d < 8)
                    cov = (d + 8) * 16;
            } else if (cover) {
                const uint16_t *cp = cover + (y - f.y + 2) * cw + (x - f.x + 2);
                cov = *cp;
                if (cov <= 0) {
                    row[x] = 0;
                    continue;
                }
                int inner = MIN(MIN(cp[-2], cp[2]), MIN(cp[-2 * cw], cp[2 * cw]));
                shape_rim = look->soft || !look->rim ? 0 : (256 - inner) * (y < f.y + f.h / 2 ? 50 : 28) >> 8;
            } else if (look->shape) {
                row[x] = 0;
                continue;
            } else if (edge_row || x < f.x + inner || x >= f.x + f.w - inner) {
                if (geo) {
                    const struct geo *e = &geo[(y - f.y) * f.w + (x - f.x)];
                    d = e->d;
                    nx = e->nx * 2;
                    ny = e->ny * 2;
                } else {
                    d = edge(f, radius, x, y, &nx, &ny);
                }
                if (d <= -8) {
                    row[x] = 0;
                    continue;
                }
                if (d < 8)
                    cov = (d + 8) * 16;
            }
            bool plain = cov >= 256 && !shape_rim && !(band && d < band16);
            if (plain && plain_x == x - 1 && (x & 1)) {
                row[x] = row[x - 1];
                continue;
            }
            if (plain)
                plain_x = x;
            uint32_t p;
            int spec = 0, ta = (int)tint_a;
            if (band && d < band16) {
                int i = MAX(d, 0) * 64 / band16;
                int k = refract * refract_lut[i] / 255;
                int dx = nx * k >> 8, dy = ny * k >> 8;
                int sx = x * 256 + 128, sy = y * 256 + 128;
                if (look->dispersion) {
                    uint32_t pr = sample(g, sx + dx * 9 / 8, sy + dy * 9 / 8);
                    uint32_t pg = sample(g, sx + dx, sy + dy);
                    uint32_t pb = sample(g, sx + dx * 7 / 8, sy + dy * 7 / 8);
                    p = (pr & 0xffff0000u) | (pg & 0xff00u) | (pb & 0xffu);
                } else {
                    p = sample(g, sx + dx, sy + dy);
                }
                if (g->sharp.px)
                    p = color_mix(bilerp(r0, r1, &cols[x - f.x], ry->t), p, 255 - i * 4);
                int light = (-nx * 181 - ny * 181) >> 8;
                int dir = light > 0 ? light * light >> 8 : (light * light >> 8) * 5 / 8;
                spec = rim_lut[i] * (look->rim * (64 + dir * 3 / 4) >> 8) >> 8;
                if (look->edge_line && d > -8 && d < 34) {
                    int line = 21 - (d > 13 ? d - 13 : 13 - d);
                    if (line > 0)
                        spec += line * (46 + dir / 3) / 21;
                }
                if (look->pointer_light) {
                    int mx = mouse_x - x, my = mouse_y - y;
                    int dist = mx * mx + my * my, reach = look->pointer_light * look->pointer_light;
                    if (dist < reach)
                        spec += rim_lut[i] * (reach - dist) / reach * 3 / 4;
                }
            } else {
                p = bilerp(r0, r1, &cols[x - f.x], ry->t);
            }
            int r = (int)(p >> 16 & 0xff), gg = (int)(p >> 8 & 0xff), b = (int)(p & 0xff);
            int luma = (r * 77 + gg * 151 + b * 28) >> 8;
            r = clamp8(luma + ((r - luma) * (int)sat >> 8) + lift);
            gg = clamp8(luma + ((gg - luma) * (int)sat >> 8) + lift);
            b = clamp8(luma + ((b - luma) * (int)sat >> 8) + lift);
            uint32_t out = (uint32_t)r << 16 | (uint32_t)gg << 8 | (uint32_t)b;
            if (ta)
                out = color_mix(out | 0xff000000u, look->tint | 0xff000000u, ta) & 0xffffffu;
            spec += shape_rim;
            if (spec > 0) {
                spec = MIN(spec, 255);
                r = (int)(out >> 16 & 0xff);
                gg = (int)(out >> 8 & 0xff);
                b = (int)(out & 0xff);
                r += (255 - r) * spec >> 8;
                gg += (255 - gg) * spec >> 8;
                b += (255 - b) * spec >> 8;
                out = (uint32_t)r << 16 | (uint32_t)gg << 8 | (uint32_t)b;
            }
            row[x] = out | (uint32_t)(cov >= 256 ? 255 : cov * 255 / 256) << 24;
        }
    }
}

#ifdef __x86_64__
/* ---- Liquid Glass (lglass.h): the kit's shader, pixel by pixel from the tables lg_build made ---- */

static inline int lg_mix(int a, int b, int t) /* t: LG_ONE */
{
    return a + ((b - a) * t >> 12);
}

static inline int lg_sat(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

struct lg_job {
    struct glass *g;
    const struct glass_look *look;
    const struct lg_params *p;
    struct rect f;
    uint32_t *dst;
    int stride, radius, cx16, cy16;
    const struct geo *geo;
    bool sharp;
};

static void lg_rows(void *ctx, int from, int to)
{
    const struct lg_job *j = ctx;
    const struct lg_params *p = j->p;
    const struct glass_look *look = j->look;
    struct glass *g = j->g;
    struct rect f = j->f;
    int n = p->n, mode = p->in.mode;
    int cr = (int)(p->in.color >> 16 & 0xff), cg = (int)(p->in.color >> 8 & 0xff),
        cb = (int)(p->in.color & 0xff);
    int sr = (int)(p->in.surface >> 16 & 0xff), sg = (int)(p->in.surface >> 8 & 0xff),
        sb = (int)(p->in.surface & 0xff);
    int lr = (int)(p->line_color >> 16 & 0xff), lgc = (int)(p->line_color >> 8 & 0xff),
        lb = (int)(p->line_color & 0xff);
    int glow_r2 = MAX(look->lg_glow_r, 1) * MAX(look->lg_glow_r, 1);
    int light_size = CLAMP(f.h * 9 / 10, 36, 180);
    for (int y = f.y + from; y < f.y + to; y++) {
        uint32_t *row = j->dst + (y - f.y) * j->stride - f.x;
        int top_row = p->top[y - f.y], fall = p->fall[y - f.y];
        for (int x = f.x; x < f.x + f.w; x++) {
            const struct geo *e = &j->geo[(y - f.y) * f.w + (x - f.x)];
            int d = e->d, nx = e->nx * 2, ny = e->ny * 2;
            if (d <= -16) {
                row[x] = 0;
                continue;
            }
            int cov = d >= 16 ? 256 : (d + 16) * 8;
            int i = CLAMP(d, 0, n - 1);
            int r, gg, b;
            if (mode == LG_TINTED) {
                int t = LG_ONE - (p->edge[i] / 5);
                r = lg_mix(sr, cr, t);
                gg = lg_mix(sg, cg, t);
                b = lg_mix(sb, cb, t);
            } else {
                int bend = p->bend[i], dx, dy;
                if (p->radial_reach) { /* the card: towards the middle */
                    int vx = j->cx16 - (x * 16 + 8), vy = j->cy16 - (y * 16 + 8);
                    int len = (int)isqrt32((uint32_t)(vx * vx + vy * vy));
                    dx = len ? (int)((int64_t)vx * bend / len) : 0;
                    dy = len ? (int)((int64_t)vy * bend / len) : 0;
                } else {
                    dx = -nx * bend >> 8;
                    dy = -ny * bend >> 8;
                }
                int sx = x * 256 + 128, sy = y * 256 + 128;
                uint32_t pix;
                if (p->split && bend) {
                    int ex = dx * p->split >> 12, ey = dy * p->split >> 12;
                    uint32_t pr = sample(g, sx + dx + ex, sy + dy + ey), pg = sample(g, sx + dx, sy + dy),
                             pb = sample(g, sx + dx - ex, sy + dy - ey);
                    pix = (pr & 0xff0000u) | (pg & 0xff00u) | (pb & 0xffu);
                } else {
                    pix = j->sharp ? sample(g, sx + dx, sy + dy) : 0;
                }
                if (p->frost_mix) {
                    uint32_t fr = sample_from(&g->small, g->src, g->scale, sx + dx, sy + dy);
                    pix = j->sharp && p->frost_mix < LG_ONE
                              ? color_mix(pix | 0xff000000u, fr, p->frost_mix * 255 / LG_ONE)
                              : fr;
                }
                r = (int)(pix >> 16 & 0xff);
                gg = (int)(pix >> 8 & 0xff);
                b = (int)(pix & 0xff);
                if (p->sat != LG_ONE) { /* vibrancy: what shows through, more saturated */
                    int l = (r * 871 + gg * 2929 + b * 296) >> 12;
                    r = lg_sat(l + ((r - l) * p->sat >> 12));
                    gg = lg_sat(l + ((gg - l) * p->sat >> 12));
                    b = lg_sat(l + ((b - l) * p->sat >> 12));
                }
            }
            /* top reflection */
            int top = (top_row * p->topx[x - f.x] >> 12) + p->top_base;
            if (top) {
                int k = lg_dim[CLAMP(LG_ONE - top, 0, LG_ONE)],
                    kb = lg_dim[CLAMP(LG_ONE - (top * 72 / 100), 0, LG_ONE)];
                r = r * k >> 12;
                gg = gg * k >> 12;
                b = b * kb >> 12;
            }
            /* the frosted resting state: the tint colour over what shows through */
            if (mode != LG_TINTED && p->frost) {
                r = lg_mix(r, cr, p->frost);
                gg = lg_mix(gg, cg, p->frost);
                b = lg_mix(b, cb, p->frost);
            }
            int up = MAX(-ny, 0) * 16, down = MAX(ny, 0) * 16, left = MAX(-nx, 0) * 16,
                right = MAX(nx, 0) * 16;
            if (d < n - 1) {
                /* inner shading: a band just inside the rim, a deeper one on the left, a ring */
                int m =
                    LG_ONE - (p->ib[i] * ((up + left * 6 / 10 + right * 3 / 10 + down * 15 / 100) >> 6) >> 6);
                int k = lg_dim[CLAMP(m, 0, LG_ONE)];
                m = LG_ONE - (p->db[i] * left >> 12);
                k = k * lg_dim[CLAMP(m, 0, LG_ONE)] >> 12;
                m = LG_ONE -
                    (p->ring[i] * ((right * 9 / 10 + up / 2 + left * 4 / 10 + down * 3 / 10) >> 6) >> 6);
                k = k * lg_dim[CLAMP(m, 0, LG_ONE)] >> 12;
                r = r * k >> 12;
                gg = gg * k >> 12;
                b = b * k >> 12;
                /* rim light and fresnel, white where it lands */
                int studio = ((right * right >> 12) * fall >> 12) * 9 / 10 + (down * down >> 12) / 5 +
                             (left * left >> 12) * 55 / 100;
                int add = (p->rim[i] * studio >> 12) + (p->fres[i] * right >> 12);
                if (add > 0) {
                    r = lg_sat(r + (add * 255 >> 12));
                    gg = lg_sat(gg + (add * 255 >> 12));
                    b = lg_sat(b + (add * 255 >> 12));
                }
            }
            /* the light of a press: brightens the glass near it evenly (GLOW), then white under it (LIGHT) */
            if (look->lg_glow) {
                int ox = x - f.x - look->lg_glow_x, oy = y - f.y - look->lg_glow_y;
                int r2 = (ox * ox + oy * oy) * 256 / glow_r2;
                if (r2 < 1024) {
                    int gv = look->lg_glow * lg_glow_tab[r2] / LG_ONE; /* ×1000 */
                    int idx = MIN(gv / 250, 15);
                    if (idx > 0) {
                        int l = MAX((r * 54 + gg * 183 + b * 19) >> 8, 1);
                        int lift = lg_lift[idx][l];
                        r = lg_sat(r * lift / l);
                        gg = lg_sat(gg * lift / l);
                        b = lg_sat(b * lift / l);
                    }
                }
            }
            if (look->lg_light) {
                int ox = x - f.x - look->lg_glow_x, oy = y - f.y - look->lg_glow_y;
                int dist = (int)isqrt32((uint32_t)(ox * ox + oy * oy));
                int wv = look->lg_light * MAX(light_size - dist, 0) / light_size * LG_ONE / 1000;
                if (wv > 0) {
                    r = lg_mix(r, 255, MIN(wv, LG_ONE));
                    gg = lg_mix(gg, 255, MIN(wv, LG_ONE));
                    b = lg_mix(b, 255, MIN(wv, LG_ONE));
                }
            }
            if (d < n - 1) {
                /* caustic: warm light gathering inside the bottom edge */
                int c = p->caus[i] * down >> 12;
                if (c > 0) {
                    r = lg_sat(r + (c * 255 >> 12));
                    gg = lg_sat(gg + (c * 235 >> 12));
                    b = lg_sat(b + (c * 219 >> 12));
                }
                if (p->line_alpha) {
                    int t = p->line[i] * p->line_alpha >> 12;
                    r = lg_mix(r, lr, t);
                    gg = lg_mix(gg, lgc, t);
                    b = lg_mix(b, lb, t);
                }
            }
            row[x] = (uint32_t)(cov >= 256 ? 255 : cov * 255 / 256) << 24 | (uint32_t)r << 16 |
                     (uint32_t)gg << 8 | (uint32_t)b;
        }
    }
}

static uint32_t average(const struct canvas *cv)
{
    unsigned r = 0, gg = 0, b = 0, n = 0;
    for (int i = 0; i < cv->w * cv->h; i += 7, n++) {
        uint32_t p = cv->px[i];
        r += p >> 16 & 0xff;
        gg += p >> 8 & 0xff;
        b += p & 0xff;
    }
    n = MAX(n, 1u);
    return (r / n) << 16 | (gg / n) << 8 | (b / n);
}

/* what the look and the settings make of the kit's glass */
static void lg_input(const struct glass *g, const struct glass_look *look, struct rect f, int radius,
                     struct lg_in *in)
{
    memset(in, 0, sizeof(*in));
    in->mode = look->lg;
    in->dark = style.dark;
    in->w = (int16_t)f.w;
    in->h = (int16_t)f.h;
    in->radius = (int16_t)radius;
    in->press = look->lg_press;
    int k = glass_preview ? glass_preview->strength : gui_glass_strength(); /* 70: the kit's own */
    int e = glass_preview ? glass_preview->edge : gui_glass_edge();         /* 50: the kit's own */
    int fr = glass_preview ? glass_preview->frost : gui_glass_frost();      /* 50: the kit's own */
    in->refraction = (int16_t)(k * 1000 / 70);
    in->light = (int16_t)(1000 * e / 50);
    in->dispersion = 1000;
    in->saturation = 1000;
    in->viewport = (int16_t)wm_compose_screen().w;
    bool dark = style.dark;
    int frost = look->lg == LG_CARD ? (dark ? 620 : 850) : 600;
    uint32_t color = look->lg == LG_CARD && dark ? RGB(40, 40, 40) : dark ? 0 : 0xffffff;
    switch (glass_preview ? glass_preview->effect : gui_glass_effect()) {
    case GLASS_FX_CLEAR:
        frost = frost * 45 / 100;
        break;
    case GLASS_FX_TINTED:
        color = color_mix(color | 0xff000000u, style.accent | 0xff000000u, dark ? 80 : 64) & 0xffffff;
        break;
    case GLASS_FX_SMOKY:
        color = dark ? RGB(8, 8, 10) : RGB(150, 150, 158);
        frost = MIN(1000, frost + 100);
        break;
    case GLASS_FX_PRISM:
        in->dispersion = 3000;
        in->refraction = (int16_t)(in->refraction * 3 / 2);
        break;
    default:
        break;
    }
    in->frost = (int16_t)CLAMP(frost * (fr + 50) / 100, 0, 1000);
    in->color = look->lg_color ? look->lg_color & 0xffffff : color;
    in->surface = g->small.px ? average(&g->small) : (dark ? RGB(30, 30, 30) : RGB(240, 240, 240));
    if (look->lg == LG_TINTED)
        in->color = look->lg_color & 0xffffff;
}

static bool lg_render(struct glass *g, const struct glass_look *look, struct rect f, uint32_t *dst,
                      int stride)
{
    int radius = MIN(look->radius, MIN(f.w, f.h) / 2);
    const struct geo *geo = geometry(g, f, radius);
    if (!geo)
        return false;
    struct lg_in in;
    lg_input(g, look, f, radius, &in);
    g->lg = lg_build(&in, g->lg);
    if (!g->lg || memcmp(&g->lg->in, &in, sizeof(in)))
        return false;
    struct lg_job j = {g,
                       look,
                       g->lg,
                       f,
                       dst,
                       stride,
                       radius,
                       (f.x * 2 + f.w) * 8,
                       (f.y * 2 + f.h) * 8,
                       geo,
                       g->sharp.px != NULL};
    hal_parallel(lg_rows, &j, f.h, MAX(2, 8192 / MAX(f.w, 1)));
    return true;
}

/* a rounded box's distance in 1/16 px (negative inside), about its middle */
static int lg_box(int px, int py, int hx, int hy, int r)
{
    int qx = ABS(px) - hx + r, qy = ABS(py) - hy + r;
    int ox = MAX(qx, 0), oy = MAX(qy, 0);
    return (int)isqrt32((uint32_t)(ox * ox + oy * oy)) + MIN(MAX(qx, qy), 0) - r;
}

static int lg_smooth(int a, int b, int v) /* → LG_ONE */
{
    if (v <= a)
        return 0;
    if (v >= b)
        return LG_ONE;
    int t = (v - a) * LG_ONE / (b - a);
    return t * t / LG_ONE * (3 * LG_ONE - 2 * t) / LG_ONE;
}

/* The drop shadow of a button (the shader's, outside the glass): tight and ambient, kept near the glass,
   below its middle. At rest 0.12 × 0.55 strong, 34 × 0.6 design units soft and 22 × 0.5 down; pressed, all of
   it. */
static void lg_shadow(struct canvas *c, struct rect f, int radius, int press)
{
    int pc = CLAMP(press, 0, 1000);
    int unit16 = f.h * 16 / 120;                             /* 1/16 px per design unit */
    int amount = 120 * (550 + 450 * pc / 1000) / 1000;       /* ×1000 */
    int soft = 34 * unit16 * (600 + 400 * pc / 1000) / 1000; /* 1/16 px */
    int off = 22 * unit16 * (500 + 500 * pc / 1000) / 1000;  /* 1/16 px */
    int m = (soft * 3 / 2 + off * 16 / 10) / 16 + 2;
    struct rect area = rect_intersect((struct rect){f.x - m, f.y - m, f.w + 2 * m, f.h + 2 * m}, c->clip);
    int hx = f.w * 8, hy = f.h * 8, r = MIN(radius, MIN(f.w, f.h) / 2) * 16;
    int cx = f.x * 16 + hx, cy = f.y * 16 + hy;
    for (int y = area.y; y < area.y + area.h; y++) {
        uint32_t *row = c->px + y * c->stride;
        int py = y * 16 + 8 - cy;
        int fade = lg_smooth(-hy / 10, hy * 9 / 10, py) * 92 / 100 + LG_ONE * 8 / 100;
        for (int x = area.x; x < area.x + area.w; x++) {
            int px = x * 16 + 8 - cx;
            int dist = lg_box(px, py, hx, hy, r);
            if (dist <= 0)
                continue;
            int outside = lg_smooth(-4 * unit16, 14 * unit16, dist);
            if (!outside)
                continue;
            int near = LG_ONE - lg_smooth(-6 * unit16, soft, lg_box(px, py - off, hx, hy, r));
            int far =
                LG_ONE - lg_smooth(-10 * unit16, soft * 3 / 2, lg_box(px, py - off * 16 / 10, hx, hy, r));
            int sh = (int)((int64_t)(near + far) * amount / 1000 * fade / LG_ONE * outside / LG_ONE);
            sh = MIN(sh, LG_ONE * 85 / 100);
            if (sh <= 0)
                continue;
            int a = LG_ONE - lg_dim[LG_ONE - sh];
            row[x] = color_mix(row[x], 0xff000000u, a * 255 / LG_ONE);
        }
    }
}
#endif

static void render(struct glass *g, const struct glass_look *look, struct rect f, uint32_t *dst, int stride)
{
#ifdef __x86_64__
    if (look->lg && !look->shape && lg_render(g, look, f, dst, stride))
        return;
#endif
    int radius = MIN(look->radius, MIN(f.w, f.h) / 2);
    unsigned tint_a = look->tint >> 24, sat = (unsigned)look->saturation;
    bool sdf = look->shape && look->shape_sdf && look->liquid;
    int band = look->liquid && (!look->shape || sdf) ? MIN(look->band, MIN(f.w, f.h) / 2) : 0;
    int band16 = MAX(band, 1) * 16;
    int refract = look->refract * 256;
    int inner = band + radius;
    int lift = look->brightness;
    if (look->tint && !style.dark && g->luma < 150)
        lift += (150 - g->luma) * 3 / 4;
    else if (look->tint && style.dark && g->luma > 120)
        lift -= (g->luma - 120) * 2 / 3;
    const struct geo *geo = band && !look->shape ? geometry(g, f, radius) : NULL;
    struct tap *cols = kmalloc(sizeof(struct tap) * (size_t)(f.w + f.h));
    if (!cols)
        return;
    struct tap *rows = cols + f.w;
    taps(cols, f.x, f.w, g->src.x, g->scale, g->small.w);
    taps(rows, f.y, f.h, g->src.y, g->scale, g->small.h);
    int cw = f.w + 4;
    uint16_t *cover = look->shape && !sdf ? kmalloc(sizeof(uint16_t) * (size_t)cw * (size_t)(f.h + 4)) : NULL;
    if (cover)
        for (int y = 0; y < f.h + 4; y++) {
            int x0 = 0, x1 = 0;
            if (look->shape_span && look->shape_span(f.y + y - 2, look->shape_ctx, &x0, &x1)) {
                x0 = CLAMP(x0 - f.x + 2, 0, cw);
                x1 = CLAMP(x1 - f.x + 2, x0, cw);
            }
            for (int x = 0; x < cw; x++) {
                if (x == x0 && x1 > x0) {
                    for (; x < x1; x++)
                        cover[y * cw + x] = 256;
                    if (x == cw)
                        break;
                }
                cover[y * cw + x] = (uint16_t)CLAMP(look->shape(f.x + x - 2, f.y + y - 2, look->shape_ctx), 0, 256);
            }
        }
    struct render_job j = {g, look, f, dst, stride, radius, band, band16, refract, inner, lift, cw, tint_a, sat, sdf, geo, cols, rows,
                           cover};
    hal_parallel(render_rows, &j, f.h, MAX(2, 8192 / MAX(f.w, 1)));
    kfree(cover);
    kfree(cols);
}

static bool pointer_near(const struct glass_look *look, struct rect f)
{
    if (!look->pointer_light)
        return false;
    int m = look->pointer_light;
    return rect_contains((struct rect){f.x - m, f.y - m, f.w + 2 * m, f.h + 2 * m}, mouse_x, mouse_y);
}

/* The halo effect: a hairline of the SynthOS colors along the top edge of the glass, faded toward the corners. */
void glass_halo_edge(struct canvas *c, struct rect f, int radius, int alpha)
{
    for (int row = 0; row < 2; row++) {
        int y = f.y + row;
        if (y < c->clip.y || y >= c->clip.y + c->clip.h)
            continue;
        uint32_t *line = c->px + y * c->stride;
        int x0 = MAX(f.x + radius * 2 / 3, c->clip.x), x1 = MIN(f.x + f.w - radius * 2 / 3, c->clip.x + c->clip.w);
        for (int x = x0; x < x1; x++) {
            int u = (x - f.x) * 1024 / MAX(f.w, 1);
            int a = MIN(MIN(u, 1024 - u) * 5, 1024) * (row ? 40 : 120) / 1024;
            a = MIN(a, 255) * gfx_corner_coverage(f, radius, x, y) / 256 * alpha / 255;
            if (a > 0)
                line[x] = color_mix(line[x] | 0xff000000u, color_mix(gfx_halo_tone(u), 0xffffffffu, 70), a);
        }
    }
}

void glass_draw(struct canvas *c, struct glass *g, const struct glass_look *look)
{
    glass_draw_alpha(c, g, look, 255);
}

void glass_draw_alpha(struct canvas *c, struct glass *g, const struct glass_look *look, int alpha)
{
    if (alpha <= 0)
        return;
    struct rect f = g->frame;
    struct rect area = rect_intersect(f, c->clip);
    if (rect_empty(area))
        return;
    int scale = look->scale ? look->scale : 4;
    if (g->valid && g->scale != scale)
        g->valid = false;
    if (look->solid || (!g->valid && !capture(c, g, look->blur, scale, look->liquid))) {
        uint32_t fallback = look->solid ? look->solid_color : ALPHA(look->tint, 255);
        fallback = ALPHA(fallback, (int)(fallback >> 24) * alpha / 255);
        if (look->shape)
            gfx_shape(c, f, look->shape, look->shape_ctx, fallback);
        else
            gfx_round(c, f, look->radius, fallback);
        if (!look->solid)
            ask_again(g);
        return;
    }
    g->retries = 0;
    bool near = pointer_near(look, f);
    bool fresh = g->out.px && g->out.w == f.w && g->out.h == f.h && g->out_stamp == g->stamp &&
                 g->out_x == f.x && g->out_y == f.y && !memcmp(&g->out_look, look, sizeof(*look)) &&
                 (!near ? !g->out_near : g->out_mx == mouse_x && g->out_my == mouse_y);
    if (!fresh) {
        if (!g->out.px || g->out.w != f.w || g->out.h != f.h) {
            canvas_free(&g->out);
            if (!canvas_alloc(&g->out, f.w, f.h))
                return;
        }
        render(g, look, f, g->out.px, g->out.stride);
        glass_stat_renders++;
        glass_stat_pixels += (uint64_t)f.w * (uint64_t)f.h;
        g->out_stamp = g->stamp;
        g->out_x = f.x;
        g->out_y = f.y;
        g->out_look = *look;
        g->out_near = near;
        g->out_mx = mouse_x;
        g->out_my = mouse_y;
    }
    for (int y = area.y; y < area.y + area.h; y++) {
        const uint32_t *src = g->out.px + (y - f.y) * g->out.stride - f.x;
        uint32_t *row = c->px + y * c->stride;
        for (int x = area.x, end = area.x + area.w; x < end;) {
            int run = x;
            if (alpha < 255) {
                unsigned pa = (src[x] >> 24) * (unsigned)alpha / 255;
                if (pa)
                    row[x] = color_mix(row[x], src[x] | 0xff000000u, (int)pa);
                x++;
                continue;
            }
            while (run < end && src[run] >> 24 == 255)
                run++;
            if (run > x) {
                memcpy(row + x, src + x, sizeof(uint32_t) * (size_t)(run - x));
                x = run;
                continue;
            }
            uint32_t p = src[x];
            unsigned a = p >> 24;
            if (a)
                row[x] = color_mix(row[x], p | 0xff000000u, (int)a);
            x++;
        }
    }
    int radius = MIN(look->radius, MIN(f.w, f.h) / 2);
    if (look->shape)
        return;
    if (look->halo)
        glass_halo_edge(c, f, radius, alpha);
    if (alpha < 255)
        return;
    if (!look->liquid && look->rim)
        gfx_round_frame_gradient(c, f, radius, ALPHA(0xffffffffu, look->rim), ALPHA(0xffffffffu, look->rim / 3));
    if (look->outline)
        gfx_round_frame(c, (struct rect){f.x - 1, f.y - 1, f.w + 2, f.h + 2}, radius + 1, look->outline);
#ifdef __x86_64__
    if (gui_glass_frame() && !look->soft && !look->solid && f.w >= 12 && f.h >= 12) { /* the clear frame */
        gfx_round_frame(c, (struct rect){f.x - 1, f.y - 1, f.w + 2, f.h + 2}, radius + 1,
                        ALPHA(0, style.dark ? 110 : 46));
        gfx_round_frame(c, f, radius, ALPHA(0xffffffffu, style.dark ? 70 : 165));
    }
#endif
}

/* a Settings preview drawing the glass of a choice that is not the one in use */
const struct glass_preview *glass_preview;

static void apply_strength(struct glass_look *look)
{
    int k = glass_preview ? glass_preview->strength : gui_glass_strength();
    if (!look->liquid || k == 70)
        return;
    if (!k) {
        look->liquid = false;
        look->dispersion = false;
        look->rim = 40;
        return;
    }
    look->refract = look->refract * k / 70;
    look->band = MAX(4, look->band * (k + 70) / 140);
    look->rim = MIN(255, look->rim * k / 70);
    look->pointer_light = MIN(255, look->pointer_light * k / 70);
    look->dispersion = look->dispersion && k >= 40;
    unsigned a = look->tint >> 24;
    a = k < 70 ? a + (255 - a) * (unsigned)(70 - k) / 110 : a * (unsigned)(170 - k) / 100;
    look->tint = (look->tint & 0xffffffu) | MIN(a, 255u) << 24;
}

static uint32_t with_alpha(uint32_t c, int a)
{
    return (c & 0xffffffu) | (uint32_t)CLAMP(a, 0, 255) << 24;
}

/* The look's effect, edge brightness and frost from the glasseffect, glassedge and glassfrost settings. */
static void apply_effect(struct glass_look *look, enum glass_kind kind)
{
    int a = (int)(look->tint >> 24);
    bool dark = style.dark;
    switch (glass_preview ? glass_preview->effect : gui_glass_effect()) {
    case GLASS_FX_CLEAR:
        look->tint = with_alpha(look->tint, a * 45 / 100);
        look->blur = MAX(1, look->blur - 1);
        look->saturation = look->saturation * 85 / 100;
        look->refract = look->refract * 5 / 4;
        break;
    case GLASS_FX_TINTED:
        look->tint = with_alpha(color_mix(look->tint | 0xff000000u, style.accent | 0xff000000u, dark ? 80 : 64),
                                MIN(255, a + 40));
        break;
    case GLASS_FX_SMOKY:
        look->tint = with_alpha(color_mix(look->tint | 0xff000000u, dark ? RGB(8, 8, 10) : RGB(150, 150, 158), dark ? 150 : 100),
                                MIN(255, a + 30));
        look->brightness -= dark ? 6 : 12;
        break;
    case GLASS_FX_PRISM:
        if (look->liquid) {
            look->dispersion = true;
            look->refract = look->refract * 3 / 2;
            look->band = MIN(40, look->band + 6);
        }
        look->rim = MIN(255, look->rim + 50);
        break;
    case GLASS_FX_HALO:
        look->halo = kind != GLASS_MENUBAR;
        look->tint = with_alpha(color_mix(look->tint | 0xff000000u, style.accent | 0xff000000u, dark ? 26 : 16), a);
        if (look->liquid)
            look->pointer_light = MAX(look->pointer_light, 70);
        break;
    default:
        break;
    }
    int e = glass_preview ? glass_preview->edge : gui_glass_edge();
    if (e != 50) {
        if (!look->rim && e > 50 && kind != GLASS_MENUBAR)
            look->rim = (e - 50) * 2;
        look->rim = MIN(255, look->rim * e / 50);
        look->pointer_light = MIN(255, look->pointer_light * (e + 50) / 100);
        if (look->outline)
            look->outline = with_alpha(look->outline, (int)(look->outline >> 24) * e / 50);
        if (e >= 85 && kind != GLASS_MENUBAR)
            look->edge_line = true;
    }
    int f = glass_preview ? glass_preview->frost : gui_glass_frost();
    if (f != 50)
        look->blur = CLAMP(look->blur * f / 50, f ? 1 : 0, 9);
}

void glass_look_for(struct glass_look *look, enum glass_kind kind, int radius)
{
    memset(look, 0, sizeof(*look));
    look->radius = radius;
    bool dark = style.dark;
    look->solid = style.glass == GLASS_SOLID;
    look->liquid = style.glass == GLASS_LIQUID;
    look->scale = 8;
    look->blur = 3;
    look->saturation = look->liquid ? 330 : 420;
    look->band = 16;
    look->refract = 14;
    look->rim = look->liquid ? 140 : 40;
    look->brightness = dark ? -6 : 10;
    look->outline = dark ? ALPHA(0, 110) : ALPHA(0, 26);
    look->edge_line = kind == GLASS_MENU;
    switch (kind) {
    case GLASS_MENUBAR:
        look->tint = ALPHA(color_mix(dark ? RGB(30, 30, 34) : RGB(250, 250, 252), style.tint | 0xff000000u, dark ? 40 : 30), dark ? 90 : 110);
        look->solid_color = dark ? RGB(44, 44, 48) : RGB(236, 236, 238);
        look->rim = 0;
        look->outline = 0;
        look->liquid = false;
        break;
    case GLASS_DOCK:
        look->tint = ALPHA(color_mix(dark ? RGB(30, 30, 36) : RGB(255, 255, 255), style.tint | 0xff000000u, dark ? 60 : 40),
                           look->liquid ? (dark ? 90 : 70) : (dark ? 150 : 130));
        look->solid_color = dark ? RGB(52, 52, 56) : RGB(232, 232, 236);
        if (look->liquid) {
            look->scale = 4;
            look->blur = 3;
            look->band = 30;
            look->refract = 34;
            look->rim = 30;
            look->saturation = 300;
            look->dispersion = true;
            look->pointer_light = 80;
            look->outline = 0;
        }
        break;
    case GLASS_MENU:
        look->tint = ALPHA(color_mix(dark ? RGB(34, 34, 38) : RGB(250, 250, 252), style.tint | 0xff000000u, dark ? 50 : 26),
                           look->liquid ? 160 : 180);
        look->solid_color = dark ? RGB(44, 44, 48) : RGB(246, 246, 248);
        look->band = 8;
        look->refract = 8;
        look->scale = 6;
        look->blur = 4;
        look->rim =
            look->liquid ? 48 : 24; /* a strong rim frosts the edge over: the menu looked less clear there */
        if (look->liquid)
            look->outline = dark ? ALPHA(0, 90) : ALPHA(0, 14);
        break;
    case GLASS_PANEL:
        look->tint = ALPHA(color_mix(dark ? RGB(58, 54, 68) : RGB(250, 250, 252), style.tint | 0xff000000u, dark ? 40 : 34),
                           look->liquid ? (dark ? 96 : 78) : (dark ? 130 : 120));
        look->brightness = dark ? 8 : 16;
        look->solid_color = dark ? RGB(44, 44, 48) : RGB(244, 244, 246);
        look->blur = 3;
        look->band = 30;
        look->refract = 32;
        look->dispersion = look->liquid;
        if (look->liquid) {
            look->rim = 30;
            look->outline = 0;
        }
        break;
    case GLASS_WINDOW:
        look->tint = 0;
        look->solid_color = style.sidebar | 0xff000000u;
        look->liquid = false;
        look->rim = 0;
        look->outline = 0;
        look->blur = 3;
        look->saturation = 400;
        look->brightness = 0;
        break;
    case GLASS_CONTROL: /* small glass inside a window: a finer lens, less frost, a brighter edge */
        look->tint = ALPHA(color_mix(dark ? RGB(74, 72, 82) : RGB(255, 255, 255), style.tint | 0xff000000u, dark ? 30 : 18),
                           look->liquid ? (dark ? 84 : 120) : (dark ? 140 : 190));
        look->solid_color = dark ? RGB(62, 62, 68) : RGB(252, 252, 253);
        look->brightness = dark ? 12 : 10;
        look->scale = 2;
        look->blur = 1;
        look->band = 10;
        look->refract = 9;
        look->rim = look->liquid ? 170 : 70;
        look->dispersion = look->liquid;
        look->outline = dark ? ALPHA(0, 80) : ALPHA(0, 34);
#ifdef __x86_64__
        if (look->liquid) { /* the Dock's glass made small: a deep clear lens, a faint rim, the colours kept
                             */
            look->tint = with_alpha(look->tint, dark ? 96 : 92);
            look->band = 12;
            look->refract = 15;
            look->rim = 46;
            look->saturation = 260;
        }
#endif
        break;
    case GLASS_OVERLAY:
        look->tint = dark ? RGBA(0, 0, 0, 90) : RGBA(0, 0, 0, 40);
        look->solid_color = dark ? RGB(20, 20, 24) : RGB(90, 90, 100);
        look->liquid = false;
        look->rim = 0;
        look->outline = 0;
        look->blur = 7;
        look->saturation = 300;
        look->brightness = 0;
        break;
    }
    apply_strength(look);
    if (kind != GLASS_WINDOW && kind != GLASS_OVERLAY && !look->solid)
        apply_effect(look, kind);
#ifdef __x86_64__
    /* Liquid Glass: the kit's own glass for each (lglass.h); the settings act on it in lg_input */
    if (look->liquid && !look->solid) {
        look->lg = kind == GLASS_MENU                            ? LG_SURFACE
                   : kind == GLASS_PANEL                         ? LG_CARD
                   : kind == GLASS_DOCK || kind == GLASS_CONTROL ? LG_CLEAR
                                                                 : LG_OFF;
        if (look->lg == LG_SURFACE) { /* a 10.25 px frost */
            look->scale = 4;
            look->blur = 3;
        } else if (look->lg == LG_CARD) { /* a 3 px frost */
            look->scale = 2;
            look->blur = 2;
        }
        if (look->lg) {
            look->outline = 0;
            look->rim = 0;
            look->edge_line = false;
            look->pointer_light = 0;
        }
    }
#endif
}

/* ---- the same glass on controls: buttons, switches, sliders, lists ---- */

/* The lit edge of liquid glass without the lens: a band along the edge brightened where the light falls (top left),
   as render() does, for a piece of glass whose picture behind is the compositor's (a see-through window) */
static void rim_only(struct canvas *c, struct rect f, const struct glass_look *look)
{
    int radius = MIN(look->radius, MIN(f.w, f.h) / 2);
    int band = look->liquid ? MIN(MAX(look->band / 2, 4), MIN(f.w, f.h) / 2) : 0;
    if (band <= 0 || !look->rim) {
        if (look->rim)
            gfx_round_frame_gradient(c, f, radius, ALPHA(0xffffffffu, look->rim), ALPHA(0xffffffffu, look->rim / 3));
        return;
    }
    struct rect area = rect_intersect(f, c->clip);
    int band16 = band * 16;
    for (int y = area.y; y < area.y + area.h; y++) {
        uint32_t *row = c->px + y * c->stride;
        bool edge_row = y < f.y + band + radius || y >= f.y + f.h - band - radius;
        for (int x = area.x; x < area.x + area.w; x++) {
            if (!edge_row && x >= f.x + band + radius && x < f.x + f.w - band - radius) {
                x = f.x + f.w - band - radius - 1;
                continue;
            }
            int nx, ny, d = edge(f, radius, x, y, &nx, &ny);
            if (d < 0 || d >= band16)
                continue;
            int i = d * 64 / band16;
            int light = (-nx * 181 - ny * 181) >> 8;
            int dir = light > 0 ? light * light >> 8 : (light * light >> 8) * 5 / 8;
            int spec = MIN(255, rim_lut[i] * (look->rim * (64 + dir * 3 / 4) >> 8) >> 8);
            if (spec <= 0)
                continue;
            uint32_t p = row[x];
            unsigned a = p >> 24;
            int r = (int)(p >> 16 & 0xff), g = (int)(p >> 8 & 0xff), b = (int)(p & 0xff);
            r += (255 - r) * spec >> 8;
            g += (255 - g) * spec >> 8;
            b += (255 - b) * spec >> 8;
            a += (255 - a) * (unsigned)spec >> 9;
            row[x] = a << 24 | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
}

/* the lit edge alone, in the look of a kind of glass: for panels whose fill is already there */
void glass_lit_edge(struct canvas *c, struct rect r, int radius, enum glass_kind kind)
{
    struct glass_look look;
    glass_look_for(&look, kind, radius);
    if (look.solid)
        return;
    if (!look.rim)
        look.rim = 60;
    rim_only(c, r, &look);
    if (look.halo)
        glass_halo_edge(c, r, MIN(radius, MIN(r.w, r.h) / 2), 255);
}

#define CONTROL_GLASSES 16
static struct glass *control_glass; /* from the heap: the 32-bit kernel image has no room to spare */
static int control_turn;

/* one glass per size, so the shape of the lens is worked out once */
static struct glass *control_for(struct rect r, int radius)
{
    if (!control_glass && !(control_glass = kzalloc(sizeof(struct glass) * CONTROL_GLASSES)))
        return NULL;
    for (int i = 0; i < CONTROL_GLASSES; i++)
        if (control_glass[i].geo && control_glass[i].geo_w == r.w && control_glass[i].geo_h == r.h &&
            control_glass[i].geo_r == MIN(radius, MIN(r.w, r.h) / 2))
            return &control_glass[i];
    return &control_glass[control_turn++ % CONTROL_GLASSES];
}

#ifdef __x86_64__
/* Any look of glass, its lens bending what a window drew under it on its own canvas: the lock screen, which
   must not show the desktop behind it */
void glass_canvas(struct canvas *c, struct rect r, const struct glass_look *look)
{
    if (r.w < 4 || r.h < 4 || rect_empty(rect_intersect(r, c->clip)))
        return;
    struct glass *g = control_for(r, look->radius);
    if (!g)
        return;
    g->frame = r;
    g->valid = false;
    int scale = look->scale ? look->scale : 4;
    /* the lens bends what lies around the glass too: without that margin its rim smeared the edge pixels */
    struct rect all = {0, 0, c->w, c->h};
    if (!look->solid && !capture_in(c, g, look->blur, scale, look->liquid, all, glass_margin()) &&
        !capture_in(c, g, look->blur, scale, look->liquid, c->clip, 0)) {
        gfx_round(c, r, look->radius, ALPHA(look->tint, 255));
        return;
    }
    glass_draw_alpha(c, g, look, 255);
}
#endif

/* A control made of the system's glass: the look of the widgets and panels for the chosen glass level and effect
   (and its frost and edge settings), its lens bending what the window drew under it. tint, when not 0, colours the
   glass (the accent of a primary button or a switch that is on); lift brightens (hovered) or darkens (pressed). */
#ifdef __x86_64__
void glass_control(struct canvas *c, struct rect r, int radius, enum glass_kind kind, uint32_t tint, int lift)
{
    struct lg_press st = {lift < 0 ? 1000 : 0, 0, 0, 0, 0};
    glass_control_lg(c, r, radius, kind, tint, lift, &st);
}

void glass_control_lg(struct canvas *c, struct rect r, int radius, enum glass_kind kind, uint32_t tint,
                      int lift, const struct lg_press *st)
#else
void glass_control(struct canvas *c, struct rect r, int radius, enum glass_kind kind, uint32_t tint, int lift)
#endif
{
    if (r.w < 4 || r.h < 4 || rect_empty(rect_intersect(r, c->clip)))
        return;
    struct glass_look look;
    glass_look_for(&look, kind, radius);
#ifdef __x86_64__
    if (look.lg) {
        if (tint) {
            look.lg = LG_TINTED;
            look.lg_color = tint | 0xff000000u;
        }
        look.lg_press = (int16_t)st->press;
        look.lg_glow = (int16_t)st->glow;
        look.lg_glow_x = (int16_t)st->gx;
        look.lg_glow_y = (int16_t)st->gy;
        look.lg_glow_r = (int16_t)MAX(r.h * 165 / 200, 4); /* GLOW.reach: 1.65 × the half height */
        look.lg_light = (int16_t)st->light;
        lift = 0;
        tint = 0;
    }
#endif
    look.pointer_light = 0; /* the pointer is in screen places; the window's canvas is not */
    look.brightness += lift;
    if (tint) {
        tint |= 0xff000000u;
        look.tint = ALPHA(color_mix(look.tint | 0xff000000u, tint, 210), MAX((int)(look.tint >> 24), 200));
        look.solid_color = tint;
    }
    if (lift && look.solid)
        look.solid_color = color_shade(look.solid_color, lift);
    struct rect in = rect_intersect(r, c->clip);
    uint32_t mid = c->px[(in.y + in.h / 2) * c->stride + in.x + in.w / 2];
    if (!look.solid && mid >> 24 < 200) { /* a see-through window: the compositor frosts what is behind */
        gfx_round(c, r, radius, look.tint);
        rim_only(c, r, &look);
        if (look.halo)
            glass_halo_edge(c, r, MIN(radius, MIN(r.w, r.h) / 2), 255);
        return;
    }
    struct glass *g = control_for(r, radius);
    if (!g) {
        gfx_round(c, r, radius, look.solid ? look.solid_color : ALPHA(look.tint, 255));
        return;
    }
    g->frame = r;
    g->valid = false;
    if (!look.solid && !capture_in(c, g, look.blur, look.scale ? look.scale : 4, look.liquid, c->clip, 6)) {
        gfx_round(c, r, radius, ALPHA(look.tint, 255));
        rim_only(c, r, &look);
        return;
    }
#ifdef __x86_64__
    if (look.lg)
        lg_shadow(c, r, radius, look.lg_press);
#endif
    glass_draw_alpha(c, g, &look, 255);
}
