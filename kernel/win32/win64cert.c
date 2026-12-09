#include <synth/string.h>

#include "win64.h"

/* crypt32 for 64-bit programs: CERT_CONTEXT, CERT_INFO and the data blobs hold pointers, so a 64-bit program gets
   a copy of each certificate context in its own layout. The copy stays as long as the program runs and leads back to
   the 32-bit context when the program hands it in again. */

#define P(v) w64_ptr(v)
#define U(v) ((uint32_t)(uintptr_t)(v))

#define CTX64 40
#define INFO64 208

struct wrapped {
    uint32_t real;
    uint8_t *shadow;
};

static W32_STATE struct wrapped *wraps;
static W32_STATE int wrap_count, wrap_cap;

static uint32_t rd32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint64_t rd64(const void *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static void put32(void *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void put64(void *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

/* CERT_INFO: version, issuer, validity and subject are what the 32-bit code fills in */
static void info_to64(const uint8_t *i, uint8_t *o)
{
    memset(o, 0, INFO64);
    put32(o, rd32(i));
    put32(o + 48, rd32(i + 24));
    put64(o + 56, rd32(i + 28));
    memcpy(o + 64, i + 32, 16);
    put32(o + 80, rd32(i + 48));
    put64(o + 88, rd32(i + 52));
}

static uint64_t wrap(uint32_t real)
{
    if (!real)
        return 0;
    for (int i = 0; i < wrap_count; i++)
        if (wraps[i].real == real)
            return U(wraps[i].shadow);
    if (wrap_count == wrap_cap) {
        int cap = wrap_cap ? wrap_cap * 2 : 64;
        struct wrapped *grown = w32_zalloc(sizeof(*grown) * (size_t)cap);
        if (!grown)
            return 0;
        if (wraps) {
            memcpy(grown, wraps, sizeof(*grown) * (size_t)wrap_count);
            w32_free(wraps);
        }
        wraps = grown;
        wrap_cap = cap;
    }
    uint8_t *s = w32_zalloc(CTX64 + INFO64);
    if (!s)
        return 0;
    const uint8_t *c = (const uint8_t *)(uintptr_t)real;
    put32(s, rd32(c));
    put64(s + 8, rd32(c + 4));
    put32(s + 16, rd32(c + 8));
    if (rd32(c + 12)) {
        info_to64((const uint8_t *)(uintptr_t)rd32(c + 12), s + CTX64);
        put64(s + 24, U(s + CTX64));
    }
    put64(s + 32, rd32(c + 16));
    wraps[wrap_count++] = (struct wrapped){real, s};
    return U(s);
}

static uint32_t unwrap(uint64_t shadow)
{
    for (int i = 0; shadow && i < wrap_count; i++)
        if (U(wraps[i].shadow) == shadow)
            return wraps[i].real;
    return shadow ? U(P(shadow)) : 0;
}

/* CRYPT_DATA_BLOB {DWORD cbData; BYTE *pbData} */
static uint32_t blob32(uint64_t blob64, uint32_t *tmp)
{
    if (!blob64)
        return 0;
    const uint8_t *b = P(blob64);
    tmp[0] = rd32(b);
    tmp[1] = U(P(rd64(b + 8)));
    return U(tmp);
}

static uint64_t h_enum(uint64_t *a, const uint64_t *f, void *t)
{
    return wrap((uint32_t)T32(t, U(P(a[0])), unwrap(a[1])));
}

static uint64_t h_find(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t type = (uint32_t)a[3], tmp[2], para;
    if (type == 0x000d0000u)
        para = unwrap(a[4]);
    else if (type == 0x00010000u || type == 0x00200000u || type == 0x00020007u || type == 0x00020004u)
        para = blob32(a[4], tmp);
    else
        para = U(P(a[4]));
    return wrap((uint32_t)T32(t, U(P(a[0])), (uint32_t)a[1], (uint32_t)a[2], type, para, unwrap(a[5])));
}

static uint64_t h_duplicate(uint64_t *a, const uint64_t *f, void *t)
{
    return wrap((uint32_t)T32(t, unwrap(a[0])));
}

static uint64_t h_create(uint64_t *a, const uint64_t *f, void *t)
{
    return wrap((uint32_t)T32(t, (uint32_t)a[0], U(P(a[1])), (uint32_t)a[2]));
}

static uint64_t h_free(uint64_t *a, const uint64_t *f, void *t)
{
    return 1;
}

static uint64_t h_add_context(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t out = 0;
    uint32_t ok = (uint32_t)T32(t, U(P(a[0])), unwrap(a[1]), (uint32_t)a[2], a[3] ? U(&out) : 0);
    if (ok && a[3])
        put64(P(a[3]), wrap(out));
    return ok;
}

static uint64_t h_compare_name(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t x[2], y[2];
    return (uint32_t)T32(t, (uint32_t)a[0], blob32(a[1], x), blob32(a[2], y));
}

/* CERT_ENHKEY_USAGE {DWORD cUsageIdentifier; LPSTR *rgpszUsageIdentifier}: the 32-bit code reports no usages */
static uint64_t h_key_usage(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *size = a[3] ? P(a[3]) : NULL;
    if (!size)
        return 0;
    if (a[2]) {
        if (rd32(size) < 16) {
            put32(size, 16);
            w32_set_error(234);
            return 0;
        }
        memset(P(a[2]), 0, 16);
    }
    put32(size, 16);
    return 1;
}

/* Chains are built by the 32-bit code; a 64-bit program gets a copy in its layout: CERT_CHAIN_CONTEXT (48
   bytes), one CERT_SIMPLE_CHAIN (40), its element pointers and CERT_CHAIN_ELEMENTs (56). The copy leads back
   to the real chain for the policy check and the free. */
#ifdef __x86_64__
#define CHAIN_BLOCK                                                                                          \
    1436 /* sizeof(struct chain_block) in sysdlls.c: the 32-bit chain and its borrowed roots */

struct chain64 {
    uint32_t real;
    uint8_t *copy;
};

static W32_STATE struct chain64 chains[32];

static uint32_t chain_real(uint64_t copy)
{
    for (int i = 0; copy && i < (int)ARRAY_SIZE(chains); i++)
        if (chains[i].copy && U(chains[i].copy) == copy)
            return chains[i].real;
    return 0;
}

static uint64_t h_get_chain(uint64_t *a, const uint64_t *f, void *t)
{
    if (!a[7]) {
        w32_set_error(87);
        return 0;
    }
    put64(P(a[7]), 0);
    /* CERT_CHAIN_PARA: the requested usage, with its list of OID string pointers made 32-bit */
    uint32_t para[4] = {16}, *oids = NULL;
    if (a[4]) {
        const uint8_t *p = P(a[4]);
        para[1] = rd32(p + 4);
        para[2] = rd32(p + 8);
        if (para[2] && rd64(p + 16)) {
            if (!(oids = w32_zalloc(4 * para[2])))
                return 0;
            const uint8_t *list = P(rd64(p + 16));
            for (uint32_t i = 0; i < para[2]; i++)
                oids[i] = U(P(rd64(list + 8 * i)));
        }
        para[3] = U(oids);
    }
    uint32_t real = 0;
    uint32_t ok = (uint32_t)T32(t, (uint32_t)a[0], unwrap(a[1]), a[2] ? U(P(a[2])) : 0, a[3] ? U(P(a[3])) : 0,
                                a[4] ? U(para) : 0, (uint32_t)a[5], 0, U(&real));
    w32_free(oids);
    if (!ok || !real)
        return ok;
    const uint8_t *ctx = (const uint8_t *)(uintptr_t)real;
    const uint8_t *simple =
        rd32(ctx + 12) ? (const uint8_t *)(uintptr_t)rd32((void *)(uintptr_t)rd32(ctx + 16)) : 0;
    uint32_t n = simple ? rd32(simple + 12) : 0;
    const uint8_t *elems = simple ? (const uint8_t *)(uintptr_t)rd32(simple + 16) : NULL;
    int slot = -1;
    for (int i = 0; i < (int)ARRAY_SIZE(chains) && slot < 0; i++)
        if (!chains[i].copy)
            slot = i;
    uint8_t *c = slot >= 0 ? w32_zalloc(48 + 8 + 40 + n * (8 + 56)) : NULL;
    if (!c) {
        CALL("crypt32.dll", "CertFreeCertificateChain", real);
        w32_set_error(8);
        return 0;
    }
    uint8_t *sp = c + 48, *sc = sp + 8, *ep = sc + 40, *el = ep + 8 * n;
    put32(c, 48);
    memcpy(c + 4, ctx + 4, 8);
    if (simple) {
        put32(c + 12, 1);
        put64(c + 16, U(sp));
        put64(sp, U(sc));
        put32(sc, 40);
        memcpy(sc + 4, simple + 4, 8);
        put32(sc + 12, n);
        put64(sc + 16, U(ep));
    }
    for (uint32_t i = 0; i < n; i++, el += 56) {
        const uint8_t *e = (const uint8_t *)(uintptr_t)rd32(elems + 4 * i);
        put64(ep + 8 * i, U(el));
        put32(el, 56);
        put64(el + 8, wrap(rd32(e + 4)));
        memcpy(el + 16, e + 8, 8);
        put64(el + 48, rd32(e + 28));
    }
    chains[slot] = (struct chain64){real, c};
    put64(P(a[7]), U(c));
    return 1;
}

static uint64_t h_free_chain(uint64_t *a, const uint64_t *f, void *t)
{
    for (int i = 0; a[0] && i < (int)ARRAY_SIZE(chains); i++) {
        if (!chains[i].copy || U(chains[i].copy) != a[0])
            continue;
        /* the roots the chain borrowed live in its block: their copies go with it */
        uint32_t lo = chains[i].real, hi = lo + CHAIN_BLOCK;
        for (int k = 0; k < wrap_count; k++)
            if (wraps[k].real >= lo && wraps[k].real < hi) {
                w32_free(wraps[k].shadow);
                wraps[k--] = wraps[--wrap_count];
            }
        T32(t, chains[i].real);
        w32_free(chains[i].copy);
        chains[i] = (struct chain64){0};
    }
    return 0;
}

static uint64_t h_dup_chain(uint64_t *a, const uint64_t *f, void *t)
{
    return a[0];
}

/* CERT_CHAIN_POLICY_PARA, its SSL extra (the server name) and CERT_CHAIN_POLICY_STATUS in the 32-bit layout
 */
static uint64_t h_chain_policy(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t real = chain_real(a[1]);
    if (!real || !a[3]) {
        w32_set_error(87);
        return 0;
    }
    uint32_t policy = a[0] <= 0xffff ? (uint32_t)a[0] : U(P(a[0]));
    uint32_t para[3] = {12}, ssl[4] = {16}, status[5] = {20};
    if (a[2]) {
        const uint8_t *p = P(a[2]);
        para[1] = rd32(p + 4);
        if (policy == 4 && rd64(p + 8)) {
            const uint8_t *x = P(rd64(p + 8));
            ssl[1] = rd32(x + 4);
            ssl[2] = rd32(x + 8);
            ssl[3] = rd64(x + 16) ? U(P(rd64(x + 16))) : 0;
            para[2] = U(ssl);
        }
    }
    uint32_t ok = (uint32_t)T32(t, policy, real, a[2] ? U(para) : 0, U(status));
    uint8_t *out = P(a[3]);
    memcpy(out + 4, status + 1, 12);
    return ok;
}

#else
/* a 32-bit kernel runs no 64-bit programs */
static uint64_t h_get_chain(uint64_t *a, const uint64_t *f, void *t)
{
    w32_set_error(0x80092004u);
    return 0;
}
#define h_chain_policy h_get_chain
#endif

#ifdef __x86_64__
/* CertGetNameStringA/W (context, type, flags, type parameter, out, size) */
static uint64_t h_name(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, unwrap(a[0]), (uint32_t)a[1], (uint32_t)a[2], a[3] ? U(P(a[3])) : 0,
                         a[4] ? U(P(a[4])) : 0, (uint32_t)a[5]);
}
#endif

static const struct w64_export cert_exports[] = {
    W64_FN("CertEnumCertificatesInStore", h_enum),
    W64_FN("CertFindCertificateInStore", h_find),
    W64_FN("CertDuplicateCertificateContext", h_duplicate),
    W64_FN("CertCreateCertificateContext", h_create),
    W64_FN("CertFreeCertificateContext", h_free),
    W64_FN("CertAddCertificateContextToStore", h_add_context),
    W64_FN("CertCompareCertificateName", h_compare_name),
    W64_FN("CertGetEnhancedKeyUsage", h_key_usage),
    W64_FN("CertGetCertificateChain", h_get_chain),
    W64_FN("CertVerifyCertificateChainPolicy", h_chain_policy),
#ifdef __x86_64__
    W64_FN("CertFreeCertificateChain", h_free_chain),
    W64_FN("CertDuplicateCertificateChain", h_dup_chain),
    W64_FN("CertGetNameStringA", h_name),
    W64_FN("CertGetNameStringW", h_name),
#endif
};
W64_EXPORTS(cert_module, "crypt32.dll", cert_exports);
