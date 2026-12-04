#include <synth/codepage.h>
#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/module.h>
#include <synth/picture.h>
#include <synth/shell.h>
#include <synth/string.h>

#include "../internal.h"

/* Text in pictures (OCR) for what the system itself drew: screenshots, windows, the screen. Each letter of the
   system's fonts is drawn once and kept as a small picture; the picture to read is turned into "ink" (how far each
   pixel is from the background near it, so light text on dark works as dark text on light), the ink is cut into
   blobs and the blobs into lines, and each line is read left to right by trying every letter of a font at every
   place and keeping the cheapest way to explain all its ink (dynamic programming), so letters that touch are still
   told apart. Spaces come from the letters' own advances. Letters that look the same in Latin and Cyrillic are
   given the alphabet of the rest of their word. Text in photos or in fonts the system does not have is not read. */

#define NFONTS 6
#define MAX_COMPS 40000
#define MAX_LINES 4000
#define RADIUS 10      /* how far around a pixel its background is looked for */
#define MIN_CONTRAST 56
#define STROKE 2       /* how near the strongest ink of a stroke is looked for */
#define INK 110        /* how much ink makes a pixel part of a blob */
#define SKIP_COST 24   /* leaving one column unexplained, on top of its ink */

static const struct ui_font *const fonts[NFONTS] = {&font_sans, &font_bold, &font_small,
                                                    &font_mono, &font_title, &font_large};

struct tmpl {
    uint32_t code;
    int8_t lb, top; /* the left of the ink from the pen; its top from the baseline */
    uint8_t w, h, adv;
    uint32_t mass; /* all its ink */
    uint8_t *a;
    uint16_t *col; /* ink in each column */
};

static struct tmpl *tmpls[NFONTS];
static int ntmpl[NFONTS], space_adv[NFONTS], cap_h[NFONTS];
static bool built, build_ok;
static struct shell *debug; /* ocr --debug: how each line is read */

static bool wanted(uint32_t c)
{
    return (c >= 0x21 && c <= 0x7e) || (c >= 0x410 && c <= 0x44f) || c == 0x401 || c == 0x451;
}

static bool build(void)
{
    if (built)
        return build_ok;
    built = true;
    struct canvas c;
    if (!canvas_alloc(&c, 112, 112))
        return false;
    for (int f = 0; f < NFONTS; f++) {
        tmpls[f] = kzalloc(sizeof(struct tmpl) * 200);
        if (!tmpls[f])
            goto fail;
        space_adv[f] = gfx_glyph(NULL, 0, 0, fonts[f], ' ', 0);
        for (uint32_t code = 0x21; code <= 0x451 && ntmpl[f] < 200; code++) {
            if (!wanted(code))
                continue;
            gfx_clear(&c, (struct rect){0, 0, c.w, c.h}, RGB(255, 255, 255));
            int adv = gfx_glyph(&c, 16, 16, fonts[f], code, RGB(0, 0, 0));
            if (adv <= 0)
                continue;
            int x0 = c.w, y0 = c.h, x1 = -1, y1 = -1;
            for (int y = 0; y < c.h; y++)
                for (int x = 0; x < c.w; x++)
                    if ((c.px[y * c.stride + x] & 0xff) < 255) {
                        x0 = MIN(x0, x);
                        y0 = MIN(y0, y);
                        x1 = MAX(x1, x);
                        y1 = MAX(y1, y);
                    }
            if (x1 < 0 || x1 - x0 >= 96 || y1 - y0 >= 96)
                continue;
            struct tmpl *t = &tmpls[f][ntmpl[f]];
            t->code = code;
            t->w = (uint8_t)(x1 - x0 + 1);
            t->h = (uint8_t)(y1 - y0 + 1);
            t->lb = (int8_t)(x0 - 16);
            t->top = (int8_t)(y0 - 16 - fonts[f]->ascent);
            t->adv = (uint8_t)MIN(adv, 255);
            t->a = kmalloc((size_t)t->w * t->h);
            t->col = kzalloc(sizeof(uint16_t) * t->w);
            if (!t->a || !t->col)
                goto fail;
            for (int y = 0; y < t->h; y++)
                for (int x = 0; x < t->w; x++) {
                    uint8_t v = (uint8_t)(255 - (c.px[(y0 + y) * c.stride + x0 + x] & 0xff));
                    t->a[y * t->w + x] = v;
                    t->col[x] = (uint16_t)(t->col[x] + v);
                    t->mass += v;
                }
            if (code == 'H')
                cap_h[f] = t->h;
            ntmpl[f]++;
        }
    }
    canvas_free(&c);
    build_ok = true;
    return true;
fail:
    canvas_free(&c);
    return false;
}

/* ---- ink */

/* 0..255: how much of each pixel is the text in front of its background */
static uint8_t *ink_map(const uint32_t *px, int w, int h, int stride)
{
    size_t n = (size_t)w * h;
    uint8_t *g = kmalloc(n), *rlo = kmalloc(n), *rhi = kmalloc(n), *dark = kmalloc(n), *ink = kmalloc(n);
    uint16_t *hs = kmalloc(n * 2);
    uint32_t *col = kzalloc(sizeof(uint32_t) * (size_t)w);
    if (!g || !rlo || !rhi || !dark || !ink || !hs || !col) {
        kfree(g), kfree(rlo), kfree(rhi), kfree(dark), kfree(ink), kfree(hs), kfree(col);
        return NULL;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t p = px[y * stride + x], al = p >> 24;
            uint32_t v = (((p >> 16) & 255) * 77 + ((p >> 8) & 255) * 150 + (p & 255) * 29) >> 8;
            g[y * w + x] = (uint8_t)((v * al + 255 * (255 - al)) / 255); /* see-through: on white */
        }
    /* along each row: the darkest and lightest values near each pixel, and their sum */
    for (int y = 0; y < h; y++) {
        const uint8_t *r = g + y * w;
        uint32_t sum = 0;
        for (int x = 0; x < MIN(RADIUS, w); x++)
            sum += r[x];
        for (int x = 0; x < w; x++) {
            if (x + RADIUS < w)
                sum += r[x + RADIUS];
            if (x - RADIUS - 1 >= 0)
                sum -= r[x - RADIUS - 1];
            hs[y * w + x] = (uint16_t)sum;
            uint8_t mn = 255, mx = 0;
            for (int k = MAX(0, x - RADIUS); k <= MIN(w - 1, x + RADIUS); k++) {
                mn = MIN(mn, r[k]);
                mx = MAX(mx, r[k]);
            }
            rlo[y * w + x] = mn;
            rhi[y * w + x] = mx;
        }
    }
    /* down each column: the same over the square around the pixel; the light values go where rlo was */
    for (int x = 0; x < w; x++)
        for (int y = 0; y < h; y++) {
            uint8_t mn = 255;
            for (int k = MAX(0, y - RADIUS); k <= MIN(h - 1, y + RADIUS); k++)
                mn = MIN(mn, rlo[k * w + x]);
            dark[y * w + x] = mn;
        }
    uint8_t *light = rlo;
    for (int x = 0; x < w; x++)
        for (int y = 0; y < h; y++) {
            uint8_t mx = 0;
            for (int k = MAX(0, y - RADIUS); k <= MIN(h - 1, y + RADIUS); k++)
                mx = MAX(mx, rhi[k * w + x]);
            light[y * w + x] = mx;
        }
    /* the mean around a pixel is near the background, which most of the square is */
    for (int y = 0; y < h + RADIUS; y++) {
        if (y < h)
            for (int x = 0; x < w; x++)
                col[x] += hs[y * w + x];
        int c = y - RADIUS;
        if (c < 0)
            continue;
        int rows = MIN(h - 1, c + RADIUS) - MAX(0, c - RADIUS) + 1;
        for (int x = 0; x < w; x++) {
            int cols = MIN(w - 1, x + RADIUS) - MAX(0, x - RADIUS) + 1;
            int mean = (int)(col[x] / (uint32_t)(rows * cols));
            int lo = dark[c * w + x], hi = light[c * w + x], v = g[c * w + x], range = hi - lo, s = 0;
            if (range >= MIN_CONTRAST)
                s = mean * 2 > hi + lo ? (hi - v) * 255 / range : (v - lo) * 255 / range;
            ink[c * w + x] = (uint8_t)CLAMP(s, 0, 255);
        }
        if (c - RADIUS >= 0)
            for (int x = 0; x < w; x++)
                col[x] -= hs[(c - RADIUS) * w + x];
    }
    /* each stroke to full strength: grey text beside white text is as much text */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t mx = 0;
            for (int k = MAX(0, x - STROKE); k <= MIN(w - 1, x + STROKE); k++)
                mx = MAX(mx, ink[y * w + k]);
            rhi[y * w + x] = mx;
        }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t mx = 0;
            for (int k = MAX(0, y - STROKE); k <= MIN(h - 1, y + STROKE); k++)
                mx = MAX(mx, rhi[k * w + x]);
            if (mx >= 96)
                ink[y * w + x] = (uint8_t)MIN(255, ink[y * w + x] * 255 / mx);
        }
    kfree(g), kfree(rlo), kfree(rhi), kfree(dark), kfree(hs), kfree(col);
    return ink;
}

/* ---- blobs and lines */

struct comp {
    int16_t x0, y0, x1, y1; /* x1, y1: one past */
    int line;
};

struct line {
    int x0, y0, x1, y1, base, cap;
    int count;
};

struct page {
    int w, h;
    uint8_t *a;
    struct comp *comps;
    int ncomps;
    struct line *lines;
    int nlines;
};

static int find_comps(struct page *p)
{
    int w = p->w, h = p->h;
    uint8_t *seen = kzalloc((size_t)w * h);
    int cap = 4096;
    int32_t *stack = kmalloc(sizeof(int32_t) * (size_t)cap);
    p->comps = kmalloc(sizeof(struct comp) * MAX_COMPS);
    if (!seen || !stack || !p->comps) {
        kfree(seen), kfree(stack);
        return E_NOMEM;
    }
    for (int start = 0; start < w * h; start++) {
        if (seen[start] || p->a[start] < INK)
            continue;
        int n = 0, top = 0;
        int x0 = w, y0 = h, x1 = 0, y1 = 0;
        stack[top++] = start;
        seen[start] = 1;
        while (top) {
            int i = stack[--top], x = i % w, y = i / w;
            n++;
            x0 = MIN(x0, x), x1 = MAX(x1, x + 1), y0 = MIN(y0, y), y1 = MAX(y1, y + 1);
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                        continue;
                    int j = ny * w + nx;
                    if (seen[j] || p->a[j] < INK)
                        continue;
                    seen[j] = 1;
                    if (top == cap) {
                        int32_t *grown = krealloc(stack, sizeof(int32_t) * (size_t)cap * 2);
                        if (!grown)
                            continue;
                        stack = grown;
                        cap *= 2;
                    }
                    stack[top++] = j;
                }
        }
        int bw = x1 - x0, bh = y1 - y0;
        if (bh > 96 || bw > 160 || (bw >= 6 && bh >= 6 && n * 10 > bw * bh * 9)) /* pictures, boxes */
            continue;
        if (p->ncomps < MAX_COMPS)
            p->comps[p->ncomps++] = (struct comp){(int16_t)x0, (int16_t)y0, (int16_t)x1, (int16_t)y1, -1};
    }
    kfree(seen);
    kfree(stack);
    return 0;
}

static void sort_by_x(struct comp *c, int n)
{
    for (int gap = n / 2; gap > 0; gap /= 2)
        for (int i = gap; i < n; i++) {
            struct comp t = c[i];
            int j = i;
            for (; j >= gap && c[j - gap].x0 > t.x0; j -= gap)
                c[j] = c[j - gap];
            c[j] = t;
        }
}

static void grow(struct line *l, const struct comp *c)
{
    l->x0 = MIN(l->x0, c->x0), l->x1 = MAX(l->x1, c->x1);
    l->y0 = MIN(l->y0, c->y0), l->y1 = MAX(l->y1, c->y1);
    l->count++;
}

static void sort_ints(int *v, int n, const int *key)
{
    for (int gap = n / 2; gap > 0; gap /= 2)
        for (int i = gap; i < n; i++) {
            int t = v[i], j = i;
            for (; j >= gap && key[v[j - gap]] > key[t]; j -= gap)
                v[j] = v[j - gap];
            v[j] = t;
        }
}

/* A line much taller than its letters took in two rows (through a picture's edge, a tall mark): its blobs are
   sorted into rows again by where their middles are. */
static void split_tall(struct page *p)
{
    int *idx = kmalloc(sizeof(int) * 4096), *mid = kmalloc(sizeof(int) * (size_t)MAX(p->ncomps, 1));
    int *hs = kmalloc(sizeof(int) * 4096);
    if (!idx || !mid || !hs) {
        kfree(idx), kfree(mid), kfree(hs);
        return;
    }
    for (int i = 0; i < p->ncomps; i++)
        mid[i] = (p->comps[i].y0 + p->comps[i].y1) / 2;
    int lines = p->nlines;
    for (int k = 0; k < lines; k++) {
        struct line *l = &p->lines[k];
        int n = 0, nh = 0;
        for (int i = 0; i < p->ncomps && n < 4096; i++)
            if (p->comps[i].line == k) {
                idx[n++] = i;
                if (p->comps[i].y1 - p->comps[i].y0 >= 5)
                    hs[nh++] = p->comps[i].y1 - p->comps[i].y0;
            }
        if (nh < 3)
            continue;
        for (int a = 1; a < nh; a++) /* the median height */
            for (int b = a; b > 0 && hs[b - 1] > hs[b]; b--) {
                int t = hs[b];
                hs[b] = hs[b - 1];
                hs[b - 1] = t;
            }
        int m = hs[nh / 2];
        if ((l->y1 - l->y0) * 10 <= m * 26)
            continue;
        sort_ints(idx, n, mid);
        int first = p->nlines, prev = INT32_MIN / 2;
        for (int j = 0; j < n; j++) { /* rows from the letter-sized blobs */
            struct comp *c = &p->comps[idx[j]];
            if (c->y1 - c->y0 < m / 2)
                continue;
            if (mid[idx[j]] - prev > m * 8 / 10) {
                if (p->nlines >= MAX_LINES)
                    break;
                p->lines[p->nlines++] = (struct line){c->x0, c->y0, c->x1, c->y1, 0, 0, 0};
            }
            prev = mid[idx[j]];
            c->line = p->nlines - 1;
            grow(&p->lines[c->line], c);
        }
        if (p->nlines == first)
            continue;
        for (int j = 0; j < n; j++) { /* dots and dashes to the nearest row */
            struct comp *c = &p->comps[idx[j]];
            if (c->line != k)
                continue;
            int best = first;
            for (int r = first; r < p->nlines; r++)
                if (ABS(mid[idx[j]] - (p->lines[r].y0 + p->lines[r].y1) / 2) <
                    ABS(mid[idx[j]] - (p->lines[best].y0 + p->lines[best].y1) / 2))
                    best = r;
            c->line = best;
            grow(&p->lines[best], c);
        }
        l->count = 0;
    }
    kfree(idx), kfree(mid), kfree(hs);
}

static int find_lines(struct page *p)
{
    p->lines = kzalloc(sizeof(struct line) * MAX_LINES);
    if (!p->lines)
        return E_NOMEM;
    sort_by_x(p->comps, p->ncomps);
    for (int pass = 0; pass < 2; pass++) /* letters first, then dots and dashes join them */
        for (int i = 0; i < p->ncomps; i++) {
            struct comp *c = &p->comps[i];
            int ch = c->y1 - c->y0;
            if ((pass == 0) != (ch >= 5) || c->line >= 0)
                continue;
            int best = -1, best_score = 0;
            for (int k = 0; k < p->nlines; k++) {
                struct line *l = &p->lines[k];
                int lh = l->y1 - l->y0;
                if (pass == 0) {
                    int ov = MIN(l->y1, c->y1) - MAX(l->y0, c->y0), mid = (c->y0 + c->y1) / 2;
                    bool mark = ch * 5 < lh * 3 && mid >= l->y0 - lh / 3 && mid <= l->y1 + lh / 3; /* , ; - */
                    if ((ov * 2 < MIN(lh, ch) && !mark) || ch > lh * 5 / 2 + 2 || lh > ch * 5 / 2 + 2 ||
                        c->x0 - l->x1 > MAX(lh, ch) * 5 / 2 + 2 || c->x0 < l->x0)
                        continue;
                    ov = MAX(ov, 1);
                    if (ov > best_score)
                        best = k, best_score = ov;
                } else {
                    int mid = (c->y0 + c->y1) / 2;
                    if (mid < l->y0 - lh / 3 || mid > l->y1 + lh / 3 || c->x1 < l->x0 - lh || c->x0 > l->x1 + lh)
                        continue;
                    int d = ABS(mid - (l->y0 + l->y1) / 2);
                    if (best < 0 || d < best_score)
                        best = k, best_score = d;
                }
            }
            if (best < 0 && pass == 0 && p->nlines < MAX_LINES) {
                best = p->nlines++;
                p->lines[best] = (struct line){c->x0, c->y0, c->x1, c->y1, 0, 0, 0};
                p->lines[best].count = 0;
            }
            if (best >= 0) {
                c->line = best;
                grow(&p->lines[best], c);
            }
        }
    /* lines started apart that are one: a word after wide punctuation, a mark that began a line of its own */
    for (bool again = true; again;) {
        again = false;
        for (int k = 0; k < p->nlines; k++)
            for (int j = k + 1; j < p->nlines && p->lines[k].count; j++) {
                struct line *a = &p->lines[k], *b = &p->lines[j];
                int ha = a->y1 - a->y0, hb = b->y1 - b->y0, ov = MIN(a->y1, b->y1) - MAX(a->y0, b->y0);
                int gap = MAX(b->x0 - a->x1, a->x0 - b->x1);
                if (!b->count || ov * 10 < MIN(ha, hb) * 7 || gap > MAX(ha, hb) * 3)
                    continue;
                a->x0 = MIN(a->x0, b->x0), a->x1 = MAX(a->x1, b->x1);
                a->y0 = MIN(a->y0, b->y0), a->y1 = MAX(a->y1, b->y1);
                a->count += b->count;
                b->count = 0;
                for (int i = 0; i < p->ncomps; i++)
                    if (p->comps[i].line == j)
                        p->comps[i].line = k;
                again = true;
            }
    }
    split_tall(p);
    /* the baseline: where most letters end */
    for (int k = 0; k < p->nlines; k++) {
        struct line *l = &p->lines[k];
        if (!l->count)
            continue;
        int lh = l->y1 - l->y0, best = 0, top = l->y1;
        uint8_t votes[100] = {0};
        for (int i = 0; i < p->ncomps; i++) {
            struct comp *c = &p->comps[i];
            if (c->line != k || c->y1 - c->y0 < 5)
                continue;
            int at = c->y1 - l->y0;
            if (at >= 0 && at < 100 && votes[at] < 255)
                votes[at]++;
            top = MIN(top, c->y0);
        }
        for (int i = 0; i < 100 && i <= lh; i++)
            if (votes[i] > votes[best] || (votes[i] == votes[best] && i < best))
                best = i;
        l->base = l->y0 + best;
        l->cap = l->base - top;
    }
    return 0;
}

/* ---- reading a line */

struct placed {
    int16_t x, t; /* where, which letter */
    uint32_t cost;
};

/* How badly letter t at column x (top at row ty) explains the ink of its columns of the band. A shared column
   (the first or the last, where a neighbour's ink overlaps: kerning, bold letters) counts only missing ink. */
static uint32_t place_cost(const struct page *p, const struct line *l, const struct tmpl *t, int x, int ty,
                           const uint32_t *colink, int L, uint32_t limit, int shared)
{
    uint32_t cost = 0;
    for (int dx = 0; dx < t->w; dx++) {
        int X = x + dx;
        bool lenient = (dx == 0 && (shared & 1)) || (dx == t->w - 1 && (shared & 2));
        uint32_t inside = 0, diff = 0;
        for (int dy = 0; dy < t->h; dy++) {
            int Y = ty + dy;
            int v = Y >= l->y0 && Y < l->y1 && X >= 0 && X < p->w ? p->a[Y * p->w + X] : 0;
            int tv = t->a[dy * t->w + dx];
            inside += (uint32_t)v;
            diff += (uint32_t)(lenient ? MAX(0, tv - v) : ABS(v - tv));
        }
        uint32_t all = colink[X - L];
        if (!lenient)
            cost += all > inside ? all - inside : 0; /* ink above or below the letter is unexplained */
        cost += diff;
        if (cost >= limit)
            return cost;
    }
    return cost;
}

/* letters of the other alphabet cost this much more once a line is known to be in one */
static uint32_t foreign_cost(const struct tmpl *t, int script)
{
    bool cyr = t->code >= 0x400, lat = (t->code | 0x20) >= 'a' && (t->code | 0x20) <= 'z';
    return (script == 1 && lat) || (script == 2 && cyr) ? t->mass / 6 + 64 : 0;
}

/* The cheapest way to read the line in font f (script: 0 any, 1 Cyrillic, 2 Latin); returns its cost and fills
   out[]. State [i][0]: column i starts afresh; [i][1]: column i is shared with the letter before. */
static uint32_t read_line(const struct page *p, const struct line *l, int f, int script, bool full,
                          struct placed *out, int *nout, int maxout)
{
    int L = MAX(0, l->x0 - 1), R = MIN(p->w, l->x1 + 1), W = R - L;
    size_t states = (size_t)(W + 1) * 2;
    uint32_t *best = kmalloc(sizeof(uint32_t) * states);
    int32_t *from = kmalloc(sizeof(int32_t) * states);
    int16_t *which = kmalloc(sizeof(int16_t) * states);
    uint32_t *colink = kzalloc(sizeof(uint32_t) * (size_t)W);
    if (!best || !from || !which || !colink) {
        kfree(best), kfree(from), kfree(which), kfree(colink);
        *nout = 0;
        return UINT32_MAX;
    }
    for (int x = 0; x < W; x++)
        for (int y = l->y0; y < l->y1; y++)
            colink[x] += p->a[y * p->w + L + x];
    for (size_t i = 0; i < states; i++)
        best[i] = UINT32_MAX, from[i] = -1, which[i] = -1;
    best[0] = 0;
    int bandh = l->y1 - l->y0;
    for (int i = 0; i < W; i++)
        for (int st = 0; st < 2; st++) {
            uint32_t here = best[i * 2 + st];
            if (here == UINT32_MAX)
                continue;
            if (!st) {
                uint32_t skip = here + colink[i] + SKIP_COST;
                if (skip < best[(i + 1) * 2])
                    best[(i + 1) * 2] = skip, from[(i + 1) * 2] = i * 2, which[(i + 1) * 2] = -1;
                if (!colink[i])
                    continue;
            }
            for (int k = 0; k < ntmpl[f]; k++) {
                const struct tmpl *t = &tmpls[f][k];
                if (i + t->w > W || t->h > bandh + 2 || (st && t->w < 3))
                    continue;
                uint32_t extra = foreign_cost(t, script), bound = extra;
                for (int dx = st; dx < t->w - 1; dx++) { /* columns' ink can only differ by at least this much */
                    uint32_t a = colink[i + dx], b = t->col[dx];
                    bound += a > b ? a - b : b - a;
                }
                for (int end = 0; end < 2; end++) { /* the last column on its own, or shared with the next */
                    int to = (i + t->w - end) * 2 + end;
                    if (end && (t->w < 3 || !full))
                        continue;
                    if (here + bound >= best[to])
                        continue;
                    for (int dy = 0; dy <= 2; dy++) {
                        int ty = l->base + t->top + (dy == 0 ? 0 : dy == 1 ? -1 : 1);
                        uint32_t c = extra + place_cost(p, l, t, L + i, ty, colink, L, best[to] - here, st | end << 1);
                        if (here + c < best[to])
                            best[to] = here + c, from[to] = i * 2 + st, which[to] = (int16_t)k;
                        if (c * 8 < t->mass)
                            break; /* good enough where it is */
                    }
                }
            }
        }
    uint32_t total = best[W * 2];
    int n = 0;
    int shared[512];
    for (int s = W * 2; s > 0 && from[s] >= 0; s = from[s])
        if (which[s] >= 0 && n < maxout) {
            shared[n] = (from[s] & 1) | (s & 1) << 1;
            out[n++] = (struct placed){(int16_t)(L + from[s] / 2), which[s], 0};
        }
    for (int a = 0, b = n - 1; a < b; a++, b--) {
        struct placed t = out[a];
        out[a] = out[b];
        out[b] = t;
        int sh = shared[a];
        shared[a] = shared[b];
        shared[b] = sh;
    }
    /* how well each letter fits, for dropping the ones that are not letters */
    for (int k = 0; k < n; k++) {
        const struct tmpl *t = &tmpls[f][out[k].t];
        uint32_t c = UINT32_MAX;
        for (int d = -1; d <= 1; d++)
            c = MIN(c, place_cost(p, l, t, out[k].x, l->base + t->top + d, colink, L, UINT32_MAX, shared[k]));
        out[k].cost = c;
    }
    *nout = n;
    kfree(best), kfree(from), kfree(which), kfree(colink);
    return total;
}

/* Latin and Cyrillic letters drawn the same */
static const uint16_t twins[][2] = {{'a', 0x430}, {'e', 0x435}, {'o', 0x43e}, {'p', 0x440}, {'c', 0x441},
                                    {'x', 0x445}, {'y', 0x443}, {'A', 0x410}, {'B', 0x412}, {'E', 0x415},
                                    {'K', 0x41a}, {'M', 0x41c}, {'H', 0x41d}, {'O', 0x41e}, {'P', 0x420},
                                    {'C', 0x421}, {'T', 0x422}, {'X', 0x425}};

static int twin_of(uint32_t c, bool to_cyr)
{
    for (size_t i = 0; i < ARRAY_SIZE(twins); i++)
        if (c == twins[i][!to_cyr])
            return twins[i][to_cyr];
    return -1;
}

static void put(char *out, size_t cap, size_t *len, uint32_t code)
{
    char u[4];
    size_t n = utf8_encode(code, u);
    if (*len + n < cap) {
        memcpy(out + *len, u, n);
        *len += n;
        out[*len] = 0;
    }
}

/* the words of one line; false when it does not look like text */
/* One stretch of a line, read in the font that fits it best: its letters go to codes[], space[] says where a
   space comes before one. Returns how many, 0 when it does not look like text. */
static int chunk_text(const struct page *p, const struct line *l, uint32_t *codes, bool *space, int max)
{
    struct placed *pl = kmalloc(sizeof(struct placed) * 512), *got = kmalloc(sizeof(struct placed) * 512);
    if (!pl || !got) {
        kfree(pl), kfree(got);
        return 0;
    }
    int f_best = -1, n_best = 0;
    uint32_t c_best = UINT32_MAX;
    for (int f = 0; f < NFONTS; f++) {
        if (l->cap && cap_h[f] && (cap_h[f] * 10 < l->cap * 6 || cap_h[f] * 10 > l->cap * 18 + 20))
            continue;
        int n;
        uint32_t c = read_line(p, l, f, 0, false, got, &n, 512); /* quickly: which font */
        if (c < c_best) {
            c_best = c, f_best = f, n_best = n;
            memcpy(pl, got, sizeof(struct placed) * (size_t)n);
        }
    }
    /* again in the alphabet most of it is in, so a letter is not read as its look-alike in the other */
    int cyr = 0, lat = 0;
    for (int k = 0; f_best >= 0 && k < n_best; k++) {
        uint32_t code = tmpls[f_best][pl[k].t].code;
        if (twin_of(code, true) < 0 && twin_of(code, false) < 0) {
            cyr += code >= 0x400;
            lat += (code | 0x20) >= 'a' && (code | 0x20) <= 'z';
        }
    }
    if (f_best >= 0) {
        int n;
        read_line(p, l, f_best, cyr && lat && (cyr >= lat * 3 || lat >= cyr * 3) ? (cyr > lat ? 1 : 2) : 0, true,
                  got, &n, 512);
        n_best = n;
        memcpy(pl, got, sizeof(struct placed) * (size_t)n);
    }
    kfree(got);
    int good = 0;
    for (int k = 0; f_best >= 0 && k < n_best; k++)
        good += pl[k].cost * 2 < tmpls[f_best][pl[k].t].mass;
    if (debug)
        sh_printf(debug, "  chunk x %d-%d font %d: %d letters, %d good\n", l->x0, l->x1, f_best, n_best, good);
    if (f_best < 0 || !n_best || good * 2 < n_best) {
        kfree(pl);
        return 0;
    }
    int n = 0, last = -1;
    for (int k = 0; k < n_best && n < max; k++) {
        const struct tmpl *t = &tmpls[f_best][pl[k].t];
        if (pl[k].cost * 2 >= t->mass || (strchr("'`\".,", (int)t->code) && pl[k].cost * 3 >= t->mass))
            continue; /* a mark that is not a letter; quotes and dots, which any speck looks like, must fit well */
        space[n] = false;
        if (last >= 0) {
            const struct tmpl *pt = &tmpls[f_best][pl[last].t];
            int expect = pl[last].x - pt->lb + pt->adv + t->lb;
            space[n] = (pl[k].x - expect) * 2 >= space_adv[f_best];
        }
        codes[n++] = t->code;
        last = k;
    }
    kfree(pl);
    return n;
}

/* the words of one line; false when it does not look like text. Stretches far apart (menu titles, columns) are
   read on their own, each in its own font. */
static bool line_text(const struct page *p, const struct line *l, char *out, size_t cap, size_t *len)
{
    uint32_t codes[512];
    bool space[512];
    int n = 0, wide = MAX(6, l->cap);
    for (int x = l->x0; x < l->x1 && n < 512;) {
        int end = x, blank = 0;
        while (end < l->x1 && blank < wide) {
            int ink = 0;
            for (int y = l->y0; y < l->y1 && !ink; y++)
                ink = p->a[y * p->w + end] >= INK / 2;
            blank = ink ? 0 : blank + 1;
            end++;
        }
        struct line part = *l;
        part.x0 = x;
        part.x1 = end - blank;
        int k = part.x1 > part.x0 ? chunk_text(p, &part, codes + n, space + n, 512 - n) : 0;
        bool strokes = k > 0;
        for (int j = 0; j < k && strokes; j++)
            strokes = codes[n + j] < 0x80 && strchr("Il1|!'`.,-_:;", (int)codes[n + j]);
        if (strokes && k <= 3)
            k = 0; /* lone strokes: a window's edge, a caret */
        if (k) {
            space[n] = n > 0;
            n += k;
        }
        x = end;
    }
    /* each word in one alphabet; a word of letters both have, in the line's */
    int line_cyr = 0, line_lat = 0;
    for (int k = 0; k < n; k++)
        if (twin_of(codes[k], true) < 0 && twin_of(codes[k], false) < 0) {
            line_cyr += codes[k] >= 0x400;
            line_lat += (codes[k] | 0x20) >= 'a' && (codes[k] | 0x20) <= 'z';
        }
    for (int s = 0; s < n;) {
        int e = s + 1;
        while (e < n && !space[e])
            e++;
        int cyr = 0, lat = 0;
        for (int k = s; k < e; k++)
            if (twin_of(codes[k], true) < 0 && twin_of(codes[k], false) < 0) {
                cyr += codes[k] >= 0x400;
                lat += (codes[k] | 0x20) >= 'a' && (codes[k] | 0x20) <= 'z';
            }
        if (!cyr && !lat)
            cyr = line_cyr, lat = line_lat;
        for (int k = s; k < e; k++) {
            int t = twin_of(codes[k], cyr > lat);
            if (t >= 0)
                codes[k] = (uint32_t)t;
        }
        s = e;
    }
    int words = 0; /* a line without a letter or digit is marks on a picture */
    for (int k = 0; k < n; k++)
        words += codes[k] >= 0x400 || ((codes[k] | 0x20) >= 'a' && (codes[k] | 0x20) <= 'z') ||
                 (codes[k] >= '0' && codes[k] <= '9');
    if (!words)
        return false;
    for (int k = 0; k < n; k++) {
        if (space[k] && k)
            put(out, cap, len, ' ');
        put(out, cap, len, codes[k]);
    }
    return n > 0;
}

/* reads px into out (lines end in \n); returns how many lines were read, or an error */
static int ocr_read(const uint32_t *px, int w, int h, int stride, char *out, size_t cap)
{
    if (cap)
        out[0] = 0;
    if (!build())
        return E_NOMEM;
    struct page p = {w, h, NULL, NULL, 0, NULL, 0};
    p.a = ink_map(px, w, h, stride);
    if (!p.a)
        return E_NOMEM;
    int err = find_comps(&p);
    if (!err)
        err = find_lines(&p);
    int lines = 0;
    size_t len = 0;
    if (!err) {
        /* top to bottom, then left to right */
        int *order = kmalloc(sizeof(int) * (size_t)MAX(p.nlines, 1));
        if (!order)
            err = E_NOMEM;
        for (int i = 0; order && i < p.nlines; i++) {
            int j = i;
            for (; j > 0; j--) {
                const struct line *a = &p.lines[order[j - 1]], *b = &p.lines[i];
                bool after = a->base > b->base + 2 || (ABS(a->base - b->base) <= 2 && a->x0 > b->x0);
                if (!after)
                    break;
                order[j] = order[j - 1];
            }
            order[j] = i;
        }
        for (int i = 0; order && i < p.nlines; i++) {
            size_t before = len;
            const struct line *dl = &p.lines[order[i]];
            if (debug && dl->count)
                sh_printf(debug, "line x %d-%d y %d-%d base %d cap %d, %d blobs\n", dl->x0, dl->x1, dl->y0, dl->y1,
                          dl->base, dl->cap, dl->count);
            if (p.lines[order[i]].count && line_text(&p, &p.lines[order[i]], out, cap, &len)) {
                put(out, cap, &len, '\n');
                lines++;
            } else if (len > before) {
                len = before;
                out[len] = 0;
            }
        }
        kfree(order);
    }
    kfree(p.a), kfree(p.comps), kfree(p.lines);
    return err ? err : lines;
}

static const struct ocr_service service = {ocr_read};

/* ---- the command */

static int show(struct shell *sh, const uint32_t *px, int w, int h, int stride, bool copy)
{
    size_t cap = 64 * 1024;
    char *text = kmalloc(cap);
    if (!text)
        return sh_error(sh, "ocr", "out of memory");
    int n = ocr_read(px, w, h, stride, text, cap);
    if (n < 0) {
        kfree(text);
        return sh_error(sh, "ocr", "%s", err_str(n));
    }
    if (!n)
        sh_printf(sh, "no text found\n");
    else
        sh_printf(sh, "%s", text);
    if (copy && n)
        gui_set_clipboard(text, strlen(text));
    kfree(text);
    return 0;
}

/* draws text in each font, dark on light and light on dark, and reads it back */
static int self_test(struct shell *sh, const char *text)
{
    for (int f = 0; f < NFONTS; f++)
        for (int dark = 0; dark < 2; dark++) {
            struct canvas c;
            int tw = gfx_text_width(fonts[f], text);
            if (!canvas_alloc(&c, tw + 40, fonts[f]->height + 30))
                return sh_error(sh, "ocr", "out of memory");
            gfx_clear(&c, (struct rect){0, 0, c.w, c.h}, dark ? RGB(30, 30, 34) : RGB(250, 250, 250));
            gfx_text(&c, 20, 15, fonts[f], text, dark ? RGB(235, 235, 235) : RGB(20, 20, 20));
            char got[512];
            int n = ocr_read(c.px, c.w, c.h, c.stride, got, sizeof(got));
            canvas_free(&c);
            size_t k = strlen(got);
            while (k && got[k - 1] == '\n')
                got[--k] = 0;
            const char *how = dark ? "light on dark" : "dark on light";
            if (n < 0)
                sh_printf(sh, "font %d %s: %s\n", f, how, err_str(n));
            else if (!strcmp(got, text))
                sh_printf(sh, "font %d %s: read right\n", f, how);
            else
                sh_printf(sh, "font %d %s: read \"%s\"\n", f, how, got);
        }
    return 0;
}

COMMAND(ocr, NULL, "text", "ocr [--copy] [--debug] PICTURE | ocr --screen [--copy] | ocr --test TEXT",
        "read the text in a picture or on the screen (letters in the system's fonts)")
{
    bool copy = false, screen = false;
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--copy"))
            copy = true;
        else if (!strcmp(argv[i], "--debug"))
            debug = sh;
        else if (!strcmp(argv[i], "--screen"))
            screen = true;
        else if (!strcmp(argv[i], "--test") && i + 1 < argc)
            return self_test(sh, argv[i + 1]);
        else
            file = argv[i];
    }
    if (screen) {
        struct canvas c;
        if (!wm_capture(wm_screen_rect(0), &c))
            return sh_error(sh, "ocr", "no screen to read");
        int rc = show(sh, c.px, c.w, c.h, c.stride, copy);
        canvas_free(&c);
        return rc;
    }
    if (!file)
        return command_usage(sh, command_find("ocr"));
    char path[160];
    sh_resolve(sh, file, path, sizeof(path));
    struct picture pic;
    int err = picture_load(path, &pic);
    if (err)
        return sh_error(sh, "ocr", "%s: %s", path, err_str(err));
    int rc = show(sh, pic.px, pic.w, pic.h, pic.w, copy);
    picture_free(&pic);
    debug = NULL;
    return rc;
}

static const struct command *const commands[] = {&cmddef_ocr};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, "ocr", &service};
GUI_APP_FULL(NULL, NULL, &ext);
