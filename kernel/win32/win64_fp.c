#include <synth/string.h>

#include "win64.h"

static double D(uint64_t v)
{
    double d;
    memcpy(&d, &v, 8);
    return d;
}

static float F(uint64_t v)
{
    float x;
    uint32_t lo = (uint32_t)v;
    memcpy(&x, &lo, 4);
    return x;
}

static uint64_t RD(double d)
{
    uint64_t v;
    memcpy(&v, &d, 8);
    return v;
}

static uint64_t RF(float x)
{
    uint32_t v;
    memcpy(&v, &x, 4);
    return v;
}

uint64_t w64_math(void *target, int kind, const uint64_t *a, const uint64_t *f)
{
    switch (kind) {
    case M_D_D:
        return RD(((double (*)(double))target)(D(f[0])));
    case M_D_DD:
        return RD(((double (*)(double, double))target)(D(f[0]), D(f[1])));
    case M_D_DI:
        return RD(((double (*)(double, int))target)(D(f[0]), (int)a[1]));
    case M_D_DP:
        return RD(((double (*)(double, void *))target)(D(f[0]), w64_ptr(a[1])));
    case M_F_F:
        return RF(((float (*)(float))target)(F(f[0])));
    case M_F_FF:
        return RF(((float (*)(float, float))target)(F(f[0]), F(f[1])));
    case M_I_D:
        return w64_sx((uint32_t)((int (*)(double))target)(D(f[0])));
    case M_F_FP:
        return RF(((float (*)(float, void *))target)(F(f[0]), w64_ptr(a[1])));
    case M_D_LL:
        return RD(((double (*)(int64_t, int64_t))target)((int64_t)a[0], (int64_t)a[1]));
    case M_F_FFF:
        return RF(((float (*)(float, float, float))target)(F(f[0]), F(f[1]), F(f[2])));
    case M_D_DDD:
        return RD(((double (*)(double, double, double))target)(D(f[0]), D(f[1]), D(f[2])));
    case M_F_FI:
        return RF(((float (*)(float, int))target)(F(f[0]), (int)a[1]));
    case M_I_F:
        return w64_sx((uint32_t)((int (*)(float))target)(F(f[0])));
    case M_L_D:
        return (uint64_t)((long long (*)(double))target)(D(f[0]));
    case M_L_F:
        return (uint64_t)((long long (*)(float))target)(F(f[0]));
    case M_D_ID:
        return RD(((double (*)(int, double))target)((int)a[0], D(f[1])));
    default:
        return 0;
    }
}

uint64_t w64_strtod(uint64_t *a, const uint64_t *f, void *target, bool wide, bool single)
{
    UNUSED(f);
    uint32_t end = 0;
    double d = wide ? ((double (*)(const WCHAR *, uint32_t *))target)(w64_ptr(a[0]), a[1] ? &end : NULL)
                    : ((double (*)(const char *, uint32_t *))target)(w64_ptr(a[0]), a[1] ? &end : NULL);
    if (a[1]) {
        uint64_t e = end;
        memcpy(w64_ptr(a[1]), &e, 8);
    }
    return single ? RF((float)d) : RD(d);
}

uint64_t w64_atof(void *target, uint64_t s)
{
    return RD(((double (*)(const char *))target)(w64_ptr(s)));
}

static uint64_t h_modff(uint64_t *a, const uint64_t *f, void *t)
{
    float x = F(f[0]), whole = x, frac;
    if (x == x && x < 8388608.0f && x > -8388608.0f)
        whole = (float)(int32_t)x;
    frac = whole == x ? (x < 0 ? -0.0f : 0.0f) : x - whole;
    if (a[1]) {
        uint32_t v = (uint32_t)RF(whole);
        memcpy(w64_ptr(a[1]), &v, 4);
    }
    return RF(frac);
}

/* nan("tag"), nanf("tag"): a quiet NaN whatever the tag says */
static uint64_t h_nan(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(a);
    UNUSED(f);
    UNUSED(t);
    return 0x7ff8000000000000ull;
}

static uint64_t h_nanf(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(a);
    UNUSED(f);
    UNUSED(t);
    return 0x7fc00000u;
}

/* difftime of 32-bit and 64-bit times: the seconds between them, as a double */
static uint64_t h_difftime32(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return RD((double)(int32_t)a[0] - (double)(int32_t)a[1]);
}

static uint64_t h_difftime64(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return RD((double)(int64_t)a[0] - (double)(int64_t)a[1]);
}

static const struct w64_export fp_exports[] = {
    W64_FN("modff", h_modff),
    W64_FN("nan", h_nan),
    W64_FN("nanf", h_nanf),
    W64_FN("_difftime32", h_difftime32),
    W64_FN("_difftime64", h_difftime64),
};
W64_EXPORTS(fp_module, "msvcrt.dll", fp_exports);
