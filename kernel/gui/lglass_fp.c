/* Liquid Glass's tables and springs, in floating point (see lglass.h). The formulas are those of the kit's
   fragment shader (engine.ts, FRAGMENT) and of the values its layers give it (glass-layer.tsx,
   glass-popup.tsx, glass-card.tsx); the names follow the shader's. */
#ifdef __x86_64__
#include <synth/heap.h>
#include <synth/string.h>

#include "internal.h"
#include "lglass.h"

uint16_t lg_dim[LG_ONE + 1];
uint16_t lg_glow_tab[1025];
uint8_t lg_lift[16][256];

static inline double lg_sqrt(double x)
{
    double r;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}

static double lg_exp(double x)
{
    if (x < -40)
        return 0;
    if (x > 40)
        x = 40;
    int k = (int)(x / 0.6931471805599453 + (x < 0 ? -0.5 : 0.5));
    double r = x - k * 0.6931471805599453, term = 1, sum = 1;
    for (int i = 1; i < 16; i++) {
        term *= r / i;
        sum += term;
    }
    while (k > 0) {
        sum *= 2;
        k--;
    }
    while (k < 0) {
        sum *= 0.5;
        k++;
    }
    return sum;
}

static double lg_log(double x)
{
    if (x <= 0)
        return -1e30;
    int e = 0;
    while (x > 2) {
        x *= 0.5;
        e++;
    }
    while (x < 1) {
        x *= 2;
        e--;
    }
    double y = (x - 1) / (x + 1), y2 = y * y, term = y, sum = 0;
    for (int i = 1; i < 40; i += 2) {
        sum += term / i;
        term *= y2;
    }
    return 2 * sum + e * 0.6931471805599453;
}

static double lg_pow(double a, double b)
{
    if (a <= 0)
        return 0;
    return lg_exp(b * lg_log(a));
}

static double clamp01(double v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

static double smooth(double a, double b, double v)
{
    double t = clamp01((v - a) / (b - a));
    return t * t * (3 - 2 * t);
}

static double lerp(double a, double b, double t)
{
    return a + (b - a) * t;
}

static uint16_t q(double v)
{
    v = v * LG_ONE + 0.5;
    return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v);
}

static void dim_init(void)
{
    if (lg_dim[LG_ONE])
        return;
    for (int i = 0; i <= LG_ONE; i++)
        lg_dim[i] = q(lg_pow((double)i / LG_ONE, 1 / 2.2));
    for (int i = 0; i <= 1024; i++)
        lg_glow_tab[i] = q(lg_exp(-i / 256.0));
    for (int g = 0; g < 16; g++)
        for (int l = 0; l < 256; l++)
            lg_lift[g][l] = (uint8_t)(lg_pow(MAX(l, 1) / 255.0, 1 / (1 + g * 0.25)) * 255 + 0.5);
}

void lg_free(struct lg_params *p)
{
    kfree(p);
}

/* height(p, bevel): the bevel's height field, 0 at the rim to 1 at its inner end */
static double height(double d, double bevel)
{
    double t = lg_pow(clamp01(d / bevel), 1 / 1.4);
    return lg_sqrt(1 - (1 - t) * (1 - t));
}

struct lg_params *lg_build(const struct lg_in *in, struct lg_params *old)
{
    if (old && !memcmp(&old->in, in, sizeof(*in)))
        return old;
    dim_init();
    int w = MAX(in->w, 2), h = MAX(in->h, 2);
    double hx = w / 2.0, hy = h / 2.0;
    double pc = clamp01(in->press / 1000.0);
    bool surface = in->mode == LG_SURFACE, card = in->mode == LG_CARD;
    double unit =
        surface ? 48.0 / 120 : h / 120.0; /* CSS px per design unit: shaded for a 120-unit-tall lens */
    double strength = (surface ? 0 : 1) * in->light / 1000.0;
    double bevel_du = surface ? 120 * 0.42 : lerp(120 * 0.42, 62, pc);
    bool pill = in->radius * 2 >= MIN(w, h) - 1;
    double bend_depth = surface || card ? 0.7 : 1;
    double band_du = bevel_du * 0.35 * bend_depth;
    if (!pill)
        bevel_du = MIN(bevel_du, in->radius / unit * 1.2);
    double bevel = MAX(bevel_du, 2) * unit, band = MAX(band_du * unit, 0.5);
    double curve = surface || card ? 12 : 1.6;
    double refract = (surface ? 44 : lerp(44, 37, pc)) * unit * in->refraction / 1000.0;
    double rim_w = MAX(1.1, unit); /* the rim line's width: 1.1 device px at least */
    double radial = card ? 0.065 * in->viewport * in->refraction / 1000.0 : 0;
    double reach = MIN(hx, hy) * 0.7; /* the card's bend fades over this */
    double deepest = MAX(MAX(bevel, band), card ? reach : 0) + 4;
    int n = (int)(deepest * 16) + 2;
    size_t rows = (size_t)h, cols = (size_t)w;
    size_t size = sizeof(struct lg_params) + (size_t)n * (sizeof(int32_t) + 9 * sizeof(uint16_t)) +
                  (rows * 2 + cols) * sizeof(uint16_t);
    struct lg_params *p = kzalloc(size);
    if (!p)
        return old;
    lg_free(old);
    p->in = *in;
    p->n = n;
    p->bend = (int32_t *)(p + 1);
    uint16_t *u16 = (uint16_t *)(p->bend + n);
    uint16_t **tables[] = {&p->rim, &p->fres, &p->ib, &p->db, &p->ring, &p->caus, &p->edge, &p->line};
    for (size_t i = 0; i < ARRAY_SIZE(tables); i++, u16 += n)
        *tables[i] = u16;
    u16 += n; /* (one spare) */
    p->top = u16;
    p->fall = u16 + rows;
    p->topx = u16 + rows * 2;
    double inner = 0.1 * strength;
    double line_w = 0.3;
    for (int i = 0; i < n; i++) {
        double d = i / 16.0; /* in from the rim, px */
        double ht = height(d, bevel), e = 1.25 * unit;
        double slope = (height(d + e, bevel) - ht) / 1.25; /* per design unit */
        double nz = 1 / lg_sqrt(1 + 42 * slope * 42 * slope);
        double fresnel = lg_pow(clamp01(1 - nz), 6);
        double edge = 1 - smooth(0, band, d);
        if (card) {
            double ratio = clamp01(1 - d / MAX(reach, 1));
            p->bend[i] = (int32_t)(lg_pow(ratio, 12) * radial * 256);
        } else {
            p->bend[i] = (int32_t)(refract * lg_pow(edge, curve) * 256);
        }
        double rim_line = 1 - smooth(0, rim_w * 1.6, __builtin_fabs(d - rim_w * 1.8));
        p->rim[i] = q(rim_line * 0.55 * strength);
        p->fres[i] = q(fresnel * 0.02 * (surface ? 0 : 1) * in->light / 1000.0);
        p->ib[i] = q(smooth(-0.19 * bevel, -0.024 * bevel, -d) * inner * 2.2);
        p->db[i] = q(smooth(-0.73 * bevel, -0.13 * bevel, -d) * inner * 2.0);
        double hx2 = (-d + bevel * 0.45) / (bevel * 0.26);
        p->ring[i] = q(lg_exp(-hx2 * hx2) * inner * 1.5);
        p->caus[i] = q(smooth(0.72, 0.98, 1 - ht) * 0.08 * strength);
        p->edge[i] = q(1 - smooth(0, bevel * 0.35 * bend_depth, d));
        p->line[i] = q(smooth(-line_w - 1, -line_w + 1, -d));
    }
    for (size_t y = 0; y < rows; y++) {
        double ly = y + 0.5 - hy, ny = ly / hy;
        p->top[y] = q((1 - smooth(-0.05, 0.75, ny)) * 0.3 * strength * 0.6);
        double f = ly / unit / 30;
        p->fall[y] = q(lg_exp(-f * f));
    }
    for (size_t x = 0; x < cols; x++)
        p->topx[x] = q(1 - (x + 0.5 - hx) / hx * 0.12);
    p->top_base = q(0.02 * strength);
    p->split = q(surface || card ? 0 : 0.12 * 0.35 * in->dispersion / 1000.0);
    p->frost = q(in->frost / 1000.0);
    p->frost_mix = q(card ? 1 : surface ? 0.89 : 0);
    p->sat = q(surface || card ? 1.5 * in->saturation / 1000.0 : in->saturation / 1000.0);
    p->line_alpha = surface ? q(in->dark ? 0.79 : 0.08) : card && in->dark ? q(0.45) : 0;
    p->line_color = in->dark ? 0xffffffu : 0;
    p->radial_reach = card ? (int)(reach * 16) : 0;
    return p;
}

bool lg_spring_step(struct lg_spring *s, int target, int omega_x100, int zeta_x1000, int dt_ms)
{
    double x = s->x / 65536.0, v = s->v / 65536.0, t = target / 65536.0;
    double omega = omega_x100 / 100.0, zeta = zeta_x1000 / 1000.0, dt = MIN(dt_ms, 64) / 1000.0;
    double d = x - t;
    if (zeta > 0.9995) {
        double b = v + omega * d, e = lg_exp(-omega * dt);
        x = t + (d + b * dt) * e;
        v = (v - omega * b * dt) * e;
    } else {
        double wd = omega * lg_sqrt(1 - zeta * zeta);
        double b = (v + zeta * omega * d) / wd, e = lg_exp(-zeta * omega * dt);
        /* cos and sin of wd·dt (under a radian at these speeds and steps) */
        double a = wd * dt, a2 = a * a;
        double cs = 1 - a2 / 2 + a2 * a2 / 24 - a2 * a2 * a2 / 720,
               sn = a * (1 - a2 / 6 + a2 * a2 / 120 - a2 * a2 * a2 / 5040);
        double xx = (d * cs + b * sn) * e;
        x = t + xx;
        v = e * wd * (b * cs - d * sn) - zeta * omega * xx;
    }
    double scale = MAX(1, __builtin_fabs(t));
    bool settled = __builtin_fabs(x - t) < 5e-4 * scale && __builtin_fabs(v) < 0.005 * scale;
    if (settled) {
        x = t;
        v = 0;
    }
    s->x = (int32_t)(x * 65536);
    s->v = (int32_t)(v * 65536);
    return !settled;
}

/* where a spring let go at 0 towards 1 is after ms (×1000): the kit's spring, worked out in closed form */
int lg_spring_at(int ms, int omega_x100, int zeta_x1000)
{
    double t = ms / 1000.0, omega = omega_x100 / 100.0, zeta = zeta_x1000 / 1000.0;
    double x;
    if (zeta >= 0.9995) {
        x = 1 - (1 + omega * t) * lg_exp(-omega * t);
    } else {
        double wd = omega * lg_sqrt(1 - zeta * zeta), a = wd * t;
        /* cos and sin of a by halving it to under a quarter turn, then doubling back */
        int halvings = 0;
        while (a > 0.5 && halvings < 20) {
            a *= 0.5;
            halvings++;
        }
        double a2 = a * a, c = 1 - a2 / 2 + a2 * a2 / 24 - a2 * a2 * a2 / 720;
        double sn = a * (1 - a2 / 6 + a2 * a2 / 120 - a2 * a2 * a2 / 5040);
        while (halvings-- > 0) {
            double c2 = c * c - sn * sn;
            sn = 2 * sn * c;
            c = c2;
        }
        x = 1 - lg_exp(-zeta * omega * t) * (c + zeta * omega / wd * sn);
    }
    return (int)(x * 1000);
}
#endif
