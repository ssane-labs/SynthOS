/* NTLMv2 sign-in for SMB (MS-NLMP), wrapped in SPNEGO (RFC 4178) the way Windows and Samba expect it. */

/* ---- MD4 (RFC 1320), only for the NT hash of a password ---- */

#define MD4_ROT(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void md4_block(uint32_t h[4], const uint8_t *p)
{
    uint32_t x[16], a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 16; i++)
        x[i] = (uint32_t)p[i * 4] | (uint32_t)p[i * 4 + 1] << 8 | (uint32_t)p[i * 4 + 2] << 16 |
               (uint32_t)p[i * 4 + 3] << 24;
    static const uint8_t s1[4] = {3, 7, 11, 19}, s2[4] = {3, 5, 9, 13}, s3[4] = {3, 9, 11, 15};
    static const uint8_t o3[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    for (int i = 0; i < 16; i++) {
        uint32_t t = a + ((b & c) | (~b & d)) + x[i];
        a = d, d = c, c = b, b = MD4_ROT(t, s1[i & 3]);
    }
    for (int i = 0; i < 16; i++) {
        uint32_t t = a + ((b & c) | (b & d) | (c & d)) + x[(i & 3) * 4 + (i >> 2)] + 0x5a827999u;
        a = d, d = c, c = b, b = MD4_ROT(t, s2[i & 3]);
    }
    for (int i = 0; i < 16; i++) {
        uint32_t t = a + (b ^ c ^ d) + x[o3[i]] + 0x6ed9eba1u;
        a = d, d = c, c = b, b = MD4_ROT(t, s3[i & 3]);
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
}

static void md4(const uint8_t *data, size_t n, uint8_t out[16])
{
    uint32_t h[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    uint8_t tail[128] = {0};
    size_t full = n & ~(size_t)63, rest = n - full;
    for (size_t i = 0; i < full; i += 64)
        md4_block(h, data + i);
    memcpy(tail, data + full, rest);
    tail[rest] = 0x80;
    size_t len = rest < 56 ? 64 : 128;
    uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; i++)
        tail[len - 8 + i] = (uint8_t)(bits >> (8 * i));
    md4_block(h, tail);
    if (len == 128)
        md4_block(h, tail + 64);
    for (int i = 0; i < 16; i++)
        out[i] = (uint8_t)(h[i / 4] >> (8 * (i & 3)));
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v), put16(p + 2, v >> 16);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v), put32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | get16(p + 2) << 16;
}

static uint64_t get64(const uint8_t *p)
{
    return get32(p) | (uint64_t)get32(p + 4) << 32;
}

/* UTF-8 to UTF-16LE (characters outside the first plane as surrogate pairs); the byte count */
static size_t to_utf16(const char *s, uint8_t *out, size_t cap, bool upper)
{
    size_t n = 0;
    while (*s && n + 4 <= cap) {
        uint32_t cp = utf8_next(&s);
        if (upper && cp >= 'a' && cp <= 'z')
            cp -= 32;
        else if (upper && cp >= 0x430 && cp <= 0x44f) /* Cyrillic */
            cp -= 32;
        else if (upper && cp >= 0x450 && cp <= 0x45f)
            cp -= 80;
        if (cp >= 0x10000) {
            uint32_t v = cp - 0x10000, hi = 0xd800 | (v >> 10), lo = 0xdc00 | (v & 0x3ff);
            put16(out + n, hi);
            put16(out + n + 2, lo);
            n += 4;
        } else {
            out[n++] = (uint8_t)cp, out[n++] = (uint8_t)(cp >> 8);
        }
    }
    return n;
}

/* UTF-16LE back to UTF-8 */
static void from_utf16(const uint8_t *p, size_t bytes, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        uint32_t cp = (uint32_t)p[i] | (uint32_t)p[i + 1] << 8;
        if (cp >= 0xd800 && cp < 0xdc00 && i + 3 < bytes) {
            uint32_t lo = (uint32_t)p[i + 2] | (uint32_t)p[i + 3] << 8;
            cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
            i += 2;
        }
        char u[4];
        size_t k = utf8_encode(cp, u);
        if (o + k + 1 > cap)
            break;
        memcpy(out + o, u, k);
        o += k;
    }
    out[o] = 0;
}

/* ---- NTLMSSP messages ---- */

enum {
    NTLM_UNICODE = 0x1,
    NTLM_REQUEST_TARGET = 0x4,
    NTLM_SIGN = 0x10,
    NTLM_NTLM = 0x200,
    NTLM_ANONYMOUS = 0x800,
    NTLM_ALWAYS_SIGN = 0x8000,
    NTLM_EXTENDED = 0x80000,
    NTLM_TARGET_INFO = 0x800000,
    NTLM_VERSION = 0x2000000,
    NTLM_128 = 0x20000000,
    NTLM_KEY_EXCH = 0x40000000,
    NTLM_56 = 0x80000000u,
};

#define NTLM_FLAGS                                                                                                   \
    (NTLM_UNICODE | NTLM_REQUEST_TARGET | NTLM_SIGN | NTLM_NTLM | NTLM_ALWAYS_SIGN | NTLM_EXTENDED |                  \
     NTLM_TARGET_INFO | NTLM_128 | NTLM_56)

static size_t ntlm_negotiate(uint8_t *out)
{
    memset(out, 0, 32);
    memcpy(out, "NTLMSSP", 8);
    put32(out + 8, 1);
    put32(out + 12, NTLM_FLAGS);
    return 32; /* no domain or workstation fields */
}

struct ntlm_challenge {
    uint8_t server[8];
    uint32_t flags;
    const uint8_t *info; /* target information (AV pairs), inside the received message */
    size_t info_len;
    uint64_t timestamp; /* MsvAvTimestamp, 0 when the server sent none */
};

static bool ntlm_parse_challenge(const uint8_t *m, size_t n, struct ntlm_challenge *c)
{
    if (n < 48 || memcmp(m, "NTLMSSP", 8) || get32(m + 8) != 2)
        return false;
    c->flags = get32(m + 20);
    memcpy(c->server, m + 24, 8);
    uint32_t len = get16(m + 40), off = get32(m + 44);
    if (off > n || len > n - off)
        return false;
    c->info = m + off;
    c->info_len = len;
    c->timestamp = 0;
    for (size_t i = 0; i + 4 <= len;) { /* AV pairs: id, length, value */
        uint32_t id = get16(c->info + i), l = get16(c->info + i + 2);
        if (id == 0 || i + 4 + l > len)
            break;
        if (id == 7 && l == 8)
            c->timestamp = get64(c->info + i + 4);
        i += 4 + l;
    }
    return true;
}

/* seconds since 1970 as FILETIME (100 ns since 1601) */
static uint64_t filetime_of(uint32_t unix_time)
{
    return ((uint64_t)unix_time + 11644473600ull) * 10000000ull;
}

static uint32_t unix_of(uint64_t ft)
{
    uint64_t s = (ft >> 7) / (10000000ull >> 7); /* 10^7 = 2^7 * 78125: a 64-bit by 32-bit division */
    return s > 11644473600ull ? (uint32_t)(s - 11644473600ull) : 0;
}

/* the AUTHENTICATE message for user/password (an anonymous one when user is empty); the session key in key */
static size_t ntlm_authenticate(const struct ntlm_challenge *c, const char *user, const char *password,
                                const char *domain, uint8_t *out, size_t cap, uint8_t key[16])
{
    uint8_t uu[256], dd[256], pw[512], nt_hash[16], v2[16], ident[512];
    size_t ul = to_utf16(user, uu, sizeof(uu), false), dl = to_utf16(domain, dd, sizeof(dd), false);
    bool anon = !user[0];
    uint8_t *nt = kmalloc(48 + c->info_len);
    if (!nt)
        return 0;
    size_t ntl = 0;
    memset(key, 0, 16);
    if (!anon) {
        md4(pw, to_utf16(password, pw, sizeof(pw), false), nt_hash);
        size_t il = to_utf16(user, ident, sizeof(ident) / 2, true);
        il += to_utf16(domain, ident + il, sizeof(ident) - il, false);
        hmac(&hash_md5, nt_hash, 16, ident, il, v2);
        /* the blob: version, time, our challenge, the server's target information */
        uint8_t *blob = nt + 16;
        memset(blob, 0, 28);
        blob[0] = blob[1] = 1;
        put64(blob + 8, c->timestamp ? c->timestamp : filetime_of(time_now()));
        random_bytes(blob + 16, 8);
        memcpy(blob + 28, c->info, c->info_len);
        memset(blob + 28 + c->info_len, 0, 4);
        size_t bl = 32 + c->info_len;
        uint8_t *both = kmalloc(8 + bl);
        if (!both) {
            kfree(nt);
            return 0;
        }
        memcpy(both, c->server, 8);
        memcpy(both + 8, blob, bl);
        hmac(&hash_md5, v2, 16, both, 8 + bl, nt); /* NTProofStr */
        kfree(both);
        hmac(&hash_md5, v2, 16, nt, 16, key); /* the session base key */
        ntl = 16 + bl;
    }
    uint32_t flags = NTLM_FLAGS & c->flags;
    if (anon)
        flags |= NTLM_ANONYMOUS;
    size_t lml = anon ? 1 : 24, need = 64 + lml + ntl + dl + ul;
    if (need > cap) {
        kfree(nt);
        return 0;
    }
    memset(out, 0, 64);
    memcpy(out, "NTLMSSP", 8);
    put32(out + 8, 3);
    size_t at = 64;
    const struct {
        int field;
        const uint8_t *p;
        size_t n;
    } parts[] = {{12, NULL, lml}, {20, nt, ntl}, {28, dd, dl}, {36, uu, ul}, {44, NULL, 0}, {52, NULL, 0}};
    for (size_t i = 0; i < ARRAY_SIZE(parts); i++) {
        put16(out + parts[i].field, (uint32_t)parts[i].n);
        put16(out + parts[i].field + 2, (uint32_t)parts[i].n);
        put32(out + parts[i].field + 4, (uint32_t)at);
        if (parts[i].p)
            memcpy(out + at, parts[i].p, parts[i].n);
        else
            memset(out + at, 0, parts[i].n); /* LMv2: zeros, the NT response carries the proof */
        at += parts[i].n;
    }
    put32(out + 60, flags);
    kfree(nt);
    return at;
}

/* ---- SPNEGO: just enough DER to carry NTLMSSP ---- */

static const uint8_t oid_spnego[] = {0x06, 0x06, 0x2b, 0x06, 0x01, 0x05, 0x05, 0x02};
static const uint8_t oid_ntlm[] = {0x06, 0x0a, 0x2b, 0x06, 0x01, 0x04, 0x01, 0x82, 0x37, 0x02, 0x02, 0x0a};

static size_t der_len(uint8_t *p, size_t n)
{
    if (n < 128) {
        p[0] = (uint8_t)n;
        return 1;
    }
    if (n < 256) {
        p[0] = 0x81, p[1] = (uint8_t)n;
        return 2;
    }
    p[0] = 0x82, p[1] = (uint8_t)(n >> 8), p[2] = (uint8_t)n;
    return 3;
}

/* tag, length, then the n bytes already at body (moved to their place) */
static size_t der_wrap(uint8_t *out, uint8_t tag, const uint8_t *body, size_t n)
{
    uint8_t head[4];
    head[0] = tag;
    size_t h = 1 + der_len(head + 1, n);
    memmove(out + h, body, n);
    memcpy(out, head, h);
    return h + n;
}

/* the first token: NegTokenInit offering NTLM with the NEGOTIATE message */
static size_t spnego_init(const uint8_t *tok, size_t n, uint8_t *out)
{
    uint8_t mech[64], inner[600];
    size_t ml = der_wrap(mech, 0x30, oid_ntlm, sizeof(oid_ntlm));
    ml = der_wrap(mech, 0xa0, mech, ml); /* mechTypes */
    size_t tl = der_wrap(inner, 0x04, tok, n);
    tl = der_wrap(inner, 0xa2, inner, tl); /* mechToken */
    memmove(inner + ml, inner, tl);
    memcpy(inner, mech, ml);
    size_t l = der_wrap(inner, 0x30, inner, ml + tl);
    l = der_wrap(inner, 0xa0, inner, l);
    memmove(inner + sizeof(oid_spnego), inner, l);
    memcpy(inner, oid_spnego, sizeof(oid_spnego));
    return der_wrap(out, 0x60, inner, l + sizeof(oid_spnego));
}

/* the second: NegTokenResp with the AUTHENTICATE message (out has room for n + 16) */
static size_t spnego_resp(uint8_t *tok, size_t n)
{
    size_t l = der_wrap(tok, 0x04, tok, n);
    l = der_wrap(tok, 0xa2, tok, l);
    l = der_wrap(tok, 0x30, tok, l);
    return der_wrap(tok, 0xa1, tok, l);
}

/* the NTLMSSP message inside whatever the server wrapped it in */
static const uint8_t *ntlm_find(const uint8_t *p, size_t n, size_t *len)
{
    for (size_t i = 0; i + 12 <= n; i++)
        if (!memcmp(p + i, "NTLMSSP", 8)) {
            *len = n - i;
            return p + i;
        }
    return NULL;
}
