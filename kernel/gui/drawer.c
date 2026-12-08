#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/string.h>

#include "internal.h"

/* Panels that flow out of the menu bar or out of the Dock, as a drop of the same glass: where the panel meets
   the bar its sides curve outward into it, the bar itself frosts over to become one piece with the panel, and
   the screen around is blurred — all of it under a modal panel, near the panel only (strong at its edge,
   fading away smoothly) under a passive one. The screen below is taken once as the panel opens and blurred
   then; a passive panel draws only where it blurs, so the rest of the screen stays live. Only in the 64-bit
   kernel: the 32-bit one has no room. */
#ifdef __x86_64__

#define OPEN_MS 460
#define CLOSE_MS 240
#define FRAME_MS 15
#define HALO 190  /* how far the blur reaches out around a passive panel */
#define FILLET 18 /* the outward curve where the panel meets the bar */
#define CORNER 26 /* the panel's free corners */
#define SHRINK 6  /* the blur: the screen made this much smaller, blurred, then brought back */

struct drawer {
    struct window *win;
    struct drawer_spec spec;
    struct rect layer; /* the window, in screen coordinates */
    int attach;        /* the bar's edge the panel hangs from, in the window's coordinates */
    struct rect dock;  /* the Dock, in the window's coordinates (a panel from the Dock) */
    struct canvas sharp, soft, cache;
    bool cached;
    uint64_t opened, closing, poked, resized;
    int h, h_from; /* the panel's height; it grows from h_from to h after drawer_resize */
};

static uint8_t falloff[256]; /* 255 at the panel's edge down to 0 at HALO, smooth at both ends */

static void make_falloff(void)
{
    if (falloff[0])
        return;
    for (int i = 0; i < 256; i++) {
        int u = 1024 - i * 1024 / 255;                /* 1024 at the edge */
        int s = u * u / 1024 * (3072 - 2 * u) / 1024; /* smoothstep */
        falloff[i] = (uint8_t)CLAMP(s * 255 / 1024, 0, 255);
    }
}

static uint32_t isqrt(uint32_t v)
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

static inline uint32_t mix(uint32_t a, uint32_t b, unsigned t) /* t of 256 */
{
    uint32_t rb = ((a & 0xff00ffu) * (256 - t) + (b & 0xff00ffu) * t) >> 8 & 0xff00ffu;
    uint32_t g = ((a & 0xff00u) * (256 - t) + (b & 0xff00u) * t) >> 8 & 0xff00u;
    return rb | g;
}

/* ---- the blur, once when the panel opens ---- */

static void box(uint32_t *px, int n, int step, int r, uint32_t *tmp)
{
    int sum[3] = {0, 0, 0}, span = 2 * r + 1;
    for (int i = -r; i <= r; i++) {
        uint32_t p = px[CLAMP(i, 0, n - 1) * step];
        sum[0] += p >> 16 & 0xff;
        sum[1] += p >> 8 & 0xff;
        sum[2] += p & 0xff;
    }
    for (int i = 0; i < n; i++) {
        tmp[i] = (uint32_t)(sum[0] / span) << 16 | (uint32_t)(sum[1] / span) << 8 | (uint32_t)(sum[2] / span);
        uint32_t out = px[CLAMP(i - r, 0, n - 1) * step], in = px[CLAMP(i + r + 1, 0, n - 1) * step];
        sum[0] += (int)(in >> 16 & 0xff) - (int)(out >> 16 & 0xff);
        sum[1] += (int)(in >> 8 & 0xff) - (int)(out >> 8 & 0xff);
        sum[2] += (int)(in & 0xff) - (int)(out & 0xff);
    }
    for (int i = 0; i < n; i++)
        px[i * step] = tmp[i];
}

static bool blur(struct drawer *d)
{
    int W = d->sharp.w, H = d->sharp.h;
    int sw = (W + SHRINK - 1) / SHRINK, sh = (H + SHRINK - 1) / SHRINK;
    uint32_t *small = kmalloc((size_t)sw * (size_t)sh * 4), *tmp = kmalloc((size_t)MAX(sw, sh) * 4);
    if (!small || !tmp || !canvas_alloc(&d->soft, W, H)) {
        kfree(small);
        kfree(tmp);
        return false;
    }
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = y * SHRINK; yy < MIN(y * SHRINK + SHRINK, H); yy += 2)
                for (int xx = x * SHRINK; xx < MIN(x * SHRINK + SHRINK, W); xx += 2) {
                    uint32_t p = d->sharp.px[yy * d->sharp.stride + xx];
                    r += p >> 16 & 0xff;
                    g += p >> 8 & 0xff;
                    b += p & 0xff;
                    n++;
                }
            n = MAX(n, 1u);
            small[y * sw + x] = (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < sh; y++)
            box(small + y * sw, sw, 1, 3, tmp);
        for (int x = 0; x < sw; x++)
            box(small + x, sh, sw, 3, tmp);
    }
    /* back to full size, smoothly; a little more color, as frosted glass shows it */
    for (int y = 0; y < H; y++) {
        int fy = y * 256 / SHRINK - 128, y0 = CLAMP(fy >> 8, 0, sh - 1), y1 = MIN(y0 + 1, sh - 1),
            ty = fy & 255;
        if (fy < 0)
            ty = 0;
        uint32_t *row = d->soft.px + y * d->soft.stride;
        for (int x = 0; x < W; x++) {
            int fx = x * 256 / SHRINK - 128, x0 = CLAMP(fx >> 8, 0, sw - 1), x1 = MIN(x0 + 1, sw - 1),
                tx = fx & 255;
            if (fx < 0)
                tx = 0;
            uint32_t p = mix(mix(small[y0 * sw + x0], small[y0 * sw + x1], (unsigned)tx),
                             mix(small[y1 * sw + x0], small[y1 * sw + x1], (unsigned)tx), (unsigned)ty);
            int r = (int)(p >> 16 & 0xff), g = (int)(p >> 8 & 0xff), b = (int)(p & 0xff);
            int l = (r * 77 + g * 151 + b * 28) >> 8;
            r = CLAMP(l + (r - l) * 3 / 2, 0, 255);
            g = CLAMP(l + (g - l) * 3 / 2, 0, 255);
            b = CLAMP(l + (b - l) * 3 / 2, 0, 255);
            row[x] = (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
    kfree(small);
    kfree(tmp);
    return true;
}

/* ---- the shape ---- */

struct shape {
    int attach, dir; /* the bar's edge; +1 the panel goes down from it, -1 up */
    int cx, hw, ph;  /* center, half width, height; in 1/16 pixel */
    int fillet, corner;
    bool round_attach; /* wider than the Dock: no curve into it, a rounded corner instead */
};

/* the panel's left and right edge on a row (1/16 pixel), false where the row is outside it */
static bool span(const struct shape *s, int y, int *l, int *r)
{
    int v = ((y * 16 + 8) - s->attach * 16) * s->dir;
    if (v < 0 || v > s->ph)
        return false;
    int half = s->hw;
    if (v < s->fillet) {
        int k = s->fillet - v;
        half += s->fillet - (int)isqrt((uint32_t)(s->fillet * s->fillet - k * k));
    }
    if (s->round_attach && v < s->corner) {
        int u = s->corner - v;
        half -= s->corner - (int)isqrt((uint32_t)MAX(s->corner * s->corner - u * u, 0));
    }
    if (v > s->ph - s->corner) {
        int u = v - (s->ph - s->corner);
        half -= s->corner - (int)isqrt((uint32_t)MAX(s->corner * s->corner - u * u, 0));
    }
    if (half <= 0)
        return false;
    *l = s->cx - half;
    *r = s->cx + half;
    return true;
}

/* how far the open or close has come, 0..1024; the panel's own extent springs past and back */
static int progress(const struct drawer *d, int *extent)
{
    if (d->closing) {
        int t = anim_progress(d->closing, CLOSE_MS * 100 / 100);
        int e = 1024 - ease_in_out(t);
        *extent = e;
        return e;
    }
    int t = anim_progress(d->opened, OPEN_MS);
    *extent = ease_spring(t);
    return ease_out(t);
}

static void panel_shape(const struct drawer *d, int extent, int t, struct shape *s, struct rect *full)
{
    int h = d->h;
    if (d->resized) {
        int k = ease_spring(anim_progress(d->resized, OPEN_MS * 3 / 4));
        h = lerp_i(d->h_from, d->h, k);
    }
    int w = d->spec.w;
    s->dir = d->spec.from == DRAWER_DOCK ? -1 : 1;
    s->attach = d->attach;
    s->cx = (d->spec.from == DRAWER_DOCK && d->dock.w ? d->dock.x + d->dock.w / 2 : d->layer.w / 2) * 16;
    int wn = lerp_i(w * 11 / 20, w, t); /* narrow as it starts to flow, full as it settles */
    s->hw = wn * 8;
    s->ph = MAX(0, h * extent / 1024) * 16;
    s->fillet = MIN(FILLET * 16, s->ph / 2);
    s->corner = MIN(CORNER * 16, s->ph / 2);
    s->round_attach = d->spec.from == DRAWER_DOCK && w / 2 + FILLET > d->dock.w / 2 - d->dock.h / 2;
    if (s->round_attach)
        s->fillet = 0;
    int top = s->dir > 0 ? d->attach : d->attach - h;
    *full = (struct rect){s->cx / 16 - w / 2, top, w, h};
}

static uint32_t tint_color(void)
{
    return style.dark ? RGB(30, 30, 35) : RGB(247, 247, 250);
}

/* ---- painting ---- */

struct job {
    struct drawer *d;
    struct canvas *c;
    struct shape s;
    struct rect panel; /* the panel's bounds as it is now */
    int t;             /* the blur, 0..1024 */
    bool modal, translucent;
};

static void paint_rows(void *ctx, int from, int to)
{
    struct job *j = ctx;
    struct drawer *d = j->d;
    int W = d->layer.w;
    uint32_t tint = tint_color();
    int tint_a = style.dark ? 150 : 165;
    int bar_bottom = d->spec.from == DRAWER_MENUBAR ? d->attach : -1;
    for (int y = from; y < to; y++) {
        uint32_t *out = j->c->px + y * j->c->stride;
        const uint32_t *sharp = d->sharp.px + y * d->sharp.stride, *soft = d->soft.px + y * d->soft.stride;
        bool on_dock = d->spec.from == DRAWER_DOCK && y >= d->attach;
        int dy = y < j->panel.y                 ? j->panel.y - y
                 : y >= j->panel.y + j->panel.h ? y - (j->panel.y + j->panel.h - 1)
                                                : 0;
        if (y < bar_bottom)
            dy = 0; /* the bar frosts over along its length near the panel */
        int fy = j->modal ? 255 : dy >= HALO ? 0 : falloff[dy * 255 / HALO];
        int l = 0, r = 0;
        bool inside = span(&j->s, y, &l, &r);
        for (int x = 0; x < W; x++) {
            int a; /* the blur here, of 256 */
            if (on_dock) {
                a = 0;
            } else if (j->modal) {
                a = j->t / 4;
            } else {
                int dx = x < j->panel.x                 ? j->panel.x - x
                         : x >= j->panel.x + j->panel.w ? x - (j->panel.x + j->panel.w - 1)
                                                        : 0;
                int fx = dx >= HALO ? 0 : falloff[dx * 255 / HALO];
                a = fy * fx / 255 * j->t / 1024;
            }
            uint32_t p = a ? mix(sharp[x], soft[x], (unsigned)a) : sharp[x];
            int alpha = j->translucent ? a * 255 / 256 : 255;
            if (j->modal && y >= bar_bottom)
                p = mix(p, style.dark ? 0 : RGB(250, 250, 252),
                        (unsigned)(j->t * (style.dark ? 70 : 60) / 1024));
            if (y < bar_bottom && a) { /* the bar becomes the panel's own glass */
                p = mix(sharp[x], mix(soft[x], tint, (unsigned)tint_a), (unsigned)a);
                alpha = j->translucent ? MAX(alpha, a) : 255;
            }
            if (inside) {
                int xs = x * 16 + 8, cov = 256;
                if (xs < l)
                    cov = MAX(0, 256 - (l - xs) * 16);
                else if (xs > r)
                    cov = MAX(0, 256 - (xs - r) * 16);
                if (cov > 0) {
                    uint32_t glass = mix(soft[x], tint, (unsigned)tint_a);
                    int edge = MIN(xs - l, r - xs); /* the lit rim along the sides */
                    if (edge < 24)
                        glass = mix(glass, 0xffffffu,
                                    (unsigned)(style.dark ? 30 : 60) * (unsigned)(24 - edge) / 24);
                    p = mix(p, glass, (unsigned)cov);
                    alpha = j->translucent ? MAX(alpha, cov * 255 / 256) : 255;
                }
            }
            out[x] = p | (uint32_t)alpha << 24;
        }
    }
}

static struct rect content_rect(const struct drawer *d, const struct rect *full, const struct shape *s)
{
    /* the content moves with the panel's free edge: it slides out of the bar as the panel flows */
    struct rect r = *full;
    int ph = s->ph / 16;
    if (s->dir > 0)
        r.y = d->attach + ph - full->h;
    else
        r.y = d->attach - ph;
    return r;
}

static void drawer_paint(struct window *w, struct canvas *c)
{
    struct drawer *d = w->data;
    int extent, t = progress(d, &extent);
    struct job j = {.d = d, .c = c, .t = t, .modal = d->spec.modal, .translucent = !d->spec.modal};
    struct rect full;
    panel_shape(d, extent, t, &j.s, &full);
    int ph = j.s.ph / 16, hw = j.s.hw / 16 + FILLET;
    j.panel = (struct rect){j.s.cx / 16 - hw, j.s.dir > 0 ? d->attach : d->attach - ph, 2 * hw, MAX(ph, 1)};
    bool settled = !d->closing && t >= 1024 && extent >= 1024 && !d->resized;
    if (settled && d->cached) {
        for (int y = 0; y < c->h; y++)
            memcpy(c->px + y * c->stride, d->cache.px + y * d->cache.stride, (size_t)c->w * 4);
    } else {
        hal_parallel(paint_rows, &j, c->h, 16);
        if (settled && canvas_alloc(&d->cache, c->w, c->h)) {
            for (int y = 0; y < c->h; y++)
                memcpy(d->cache.px + y * d->cache.stride, c->px + y * c->stride, (size_t)c->w * 4);
            d->cached = true;
        }
    }
    if (d->spec.from == DRAWER_DOCK && ph > 2) { /* the line between the panel and the Dock */
        int y = d->attach - 1, x0 = j.s.cx / 16 - j.s.hw / 16 + 16, x1 = j.s.cx / 16 + j.s.hw / 16 - 16;
        for (int x = MAX(x0, 0); x < MIN(x1, c->w); x++)
            c->px[y * c->stride + x] =
                mix(c->px[y * c->stride + x], style.dark ? 0xffffffu : 0, 60) | 0xff000000u;
    }
    if (d->spec.paint && ph > 8) {
        struct rect cr = content_rect(d, &full, &j.s);
        struct canvas clip = *c;
        clip.clip = rect_intersect(c->clip, (struct rect){full.x, j.panel.y, full.w, ph});
        d->spec.paint(d, &clip, cr);
    }
}

static void drawer_event(struct window *w, struct gui_event *e)
{
    struct drawer *d = w->data;
    uint64_t now = hal_ticks_ms();
    if (e->type == EV_TIMER) {
        if (d->closing && now - d->closing >= CLOSE_MS) {
            wm_destroy(w);
            return;
        }
        if (d->resized && now - d->resized >= OPEN_MS) {
            d->resized = 0;
            d->cached = false;
        }
        bool moving = d->closing || now - d->opened < OPEN_MS + FRAME_MS || d->resized;
        if (!moving && d->spec.linger_ms && now - d->poked >= (uint64_t)d->spec.linger_ms)
            drawer_close(d);
        if (d->spec.tick && !d->closing && d->spec.tick(d))
            moving = true;
        if (moving)
            wm_invalidate(w);
        return;
    }
    if (d->closing)
        return;
    if (e->type == EV_KEY && KEY_BASE(e->key) == KEY_ESC) {
        drawer_close(d);
        return;
    }
    if (e->type == EV_MOUSE_DOWN && d->spec.modal) {
        int extent, t = progress(d, &extent);
        struct shape s;
        struct rect full;
        panel_shape(d, extent, t, &s, &full);
        if (!rect_contains(full, e->x, e->y)) {
            drawer_close(d);
            return;
        }
    }
    if (d->spec.event) {
        int extent, t = progress(d, &extent);
        struct shape s;
        struct rect full;
        panel_shape(d, extent, t, &s, &full);
        d->spec.event(d, e, content_rect(d, &full, &s));
    }
}

static void drawer_destroy(struct window *w)
{
    struct drawer *d = w->data;
    if (d->spec.closed)
        d->spec.closed(d);
    canvas_free(&d->sharp);
    canvas_free(&d->soft);
    canvas_free(&d->cache);
    kfree(d);
}

static const struct window_ops drawer_ops = {drawer_paint, drawer_event, NULL, drawer_destroy};

struct drawer *drawer_open(const struct drawer_spec *spec)
{
    make_falloff();
    struct drawer *d = kzalloc(sizeof(*d));
    if (!d)
        return NULL;
    d->spec = *spec;
    d->h = spec->h;
    struct rect s = wm_screen_rect(0);
    int top = status_bottom();
    if (spec->from == DRAWER_DOCK) {
        struct rect dock = dock_bounds();
        if (rect_empty(dock))
            dock = (struct rect){s.x + s.w / 2 - 200, s.y + s.h - 8, 400, 0};
        if (!d->spec.w)
            d->spec.w = MAX(dock.w - dock.h - 2 * FILLET - 8, 400);
        int reach = spec->max_h ? spec->max_h : spec->h;
        int y0 = MAX(top, dock.y - reach - HALO);
        d->layer = spec->modal ? s : (struct rect){s.x, y0, s.w, s.y + s.h - y0};
        d->attach = dock.y - d->layer.y;
        d->dock = (struct rect){dock.x - d->layer.x, dock.y - d->layer.y, dock.w, dock.h};
    } else {
        int reach = spec->max_h ? spec->max_h : spec->h;
        d->layer = spec->modal ? s : (struct rect){s.x, s.y, s.w, MIN(s.h, top - s.y + reach + HALO)};
        d->attach = top - d->layer.y;
    }
    d->win = wm_layer(d->layer, &drawer_ops, d, spec->modal ? 0 : WIN_PASSIVE | WIN_TRANSLUCENT);
    if (!d->win) {
        kfree(d);
        return NULL;
    }
    if (!wm_capture_below(d->win, d->layer, &d->sharp) || !blur(d)) {
        d->spec.closed = NULL;
        wm_destroy(d->win);
        return NULL;
    }
    d->opened = d->poked = hal_ticks_ms();
    wm_set_timer(d->win, FRAME_MS);
    wm_invalidate(d->win);
    return d;
}

void drawer_close(struct drawer *d)
{
    if (!d || d->closing)
        return;
    d->closing = hal_ticks_ms();
    d->cached = false;
    wm_set_timer(d->win, FRAME_MS);
}

void drawer_poke(struct drawer *d)
{
    d->poked = hal_ticks_ms();
    d->cached = false;
    wm_invalidate(d->win);
}

void drawer_resize(struct drawer *d, int h)
{
    if (h == d->h)
        return;
    int extent, t = progress(d, &extent);
    UNUSED(t);
    d->h_from = d->h * extent / 1024;
    d->h = h;
    d->resized = hal_ticks_ms();
    d->cached = false;
}

/* the panel as it is drawn now, in screen coordinates */
struct rect drawer_panel(const struct drawer *d)
{
    int extent, t = progress(d, &extent);
    struct shape s;
    struct rect full;
    panel_shape(d, extent, t, &s, &full);
    int ph = s.ph / 16;
    int y = s.dir > 0 ? d->attach : d->attach - ph;
    return (struct rect){d->layer.x + full.x, d->layer.y + y, full.w, ph};
}

bool drawer_closing(const struct drawer *d)
{
    return d->closing != 0;
}

void *drawer_data(const struct drawer *d)
{
    return d->spec.data;
}

struct window *drawer_window(const struct drawer *d)
{
    return d->win;
}

#endif
