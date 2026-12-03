/* The ciphers of WPA2 (IEEE 802.11i): the passphrase hash (PBKDF2-SHA1), the key expansion (PRF-SHA1), the AES key
   wrap of the group key (RFC 3394) and AES-CCM, which seals every Wi-Fi data frame (CCMP). 64-bit kernel only. */
#if defined(__x86_64__) || defined(RS_HOST)
#include <synth/crypto.h>
#include <synth/string.h>

void pbkdf2(const struct hash_alg *h, const void *pass, size_t pass_len, const void *salt, size_t salt_len,
            uint32_t rounds, uint8_t *out, size_t len)
{
    uint8_t u[HASH_MAX], t[HASH_MAX], be[4];
    struct hmac keyed, m;
    hmac_init(&keyed, h, pass, pass_len);
    for (uint32_t block = 1; len; block++) {
        be[0] = (uint8_t)(block >> 24);
        be[1] = (uint8_t)(block >> 16);
        be[2] = (uint8_t)(block >> 8);
        be[3] = (uint8_t)block;
        m = keyed;
        hmac_update(&m, salt, salt_len);
        hmac_update(&m, be, 4);
        hmac_final(&m, u);
        memcpy(t, u, h->digest);
        for (uint32_t r = 1; r < rounds; r++) {
            m = keyed;
            hmac_update(&m, u, h->digest);
            hmac_final(&m, u);
            for (size_t i = 0; i < h->digest; i++)
                t[i] ^= u[i];
        }
        size_t n = MIN(len, h->digest);
        memcpy(out, t, n);
        out += n;
        len -= n;
    }
}

/* PRF-n of 802.11i: HMAC-SHA1(key, label 0 data counter), counter from 0 */
void wpa_prf(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len,
             uint8_t *out, size_t len)
{
    uint8_t digest[20], zero = 0;
    for (uint8_t counter = 0; len; counter++) {
        struct hmac m;
        hmac_init(&m, &hash_sha1, key, key_len);
        hmac_update(&m, label, strlen(label));
        hmac_update(&m, &zero, 1);
        hmac_update(&m, data, data_len);
        hmac_update(&m, &counter, 1);
        hmac_final(&m, digest);
        size_t n = MIN(len, (size_t)20);
        memcpy(out, digest, n);
        out += n;
        len -= n;
    }
}

/* RFC 3394: n 64-bit blocks in, n + 1 out */
void aes_wrap(const uint8_t *kek, size_t kek_len, const uint8_t *in, size_t n, uint8_t *out)
{
    struct aes a;
    aes_init(&a, kek, kek_len);
    uint8_t b[16];
    memset(out, 0xa6, 8);
    memmove(out + 8, in, n * 8);
    for (uint32_t j = 0, t = 1; j < 6; j++)
        for (size_t i = 1; i <= n; i++, t++) {
            memcpy(b, out, 8);
            memcpy(b + 8, out + i * 8, 8);
            aes_encrypt(&a, b, b);
            memcpy(out, b, 8);
            out[4] ^= (uint8_t)(t >> 24);
            out[5] ^= (uint8_t)(t >> 16);
            out[6] ^= (uint8_t)(t >> 8);
            out[7] ^= (uint8_t)t;
            memcpy(out + i * 8, b + 8, 8);
        }
}

/* n + 1 blocks in, n out; false when the check value is wrong (a wrong key or a changed message) */
bool aes_unwrap(const uint8_t *kek, size_t kek_len, const uint8_t *in, size_t n, uint8_t *out)
{
    struct aes a;
    aes_init(&a, kek, kek_len);
    uint8_t b[16], iv[8];
    memcpy(iv, in, 8);
    memmove(out, in + 8, n * 8);
    uint32_t t = (uint32_t)(6 * n);
    for (int j = 5; j >= 0; j--)
        for (size_t i = n; i >= 1; i--, t--) {
            memcpy(b, iv, 8);
            b[4] ^= (uint8_t)(t >> 24);
            b[5] ^= (uint8_t)(t >> 16);
            b[6] ^= (uint8_t)(t >> 8);
            b[7] ^= (uint8_t)t;
            memcpy(b + 8, out + (i - 1) * 8, 8);
            aes_decrypt(&a, b, b);
            memcpy(iv, b, 8);
            memcpy(out + (i - 1) * 8, b + 8, 8);
        }
    static const uint8_t check[8] = {0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6};
    return crypto_equal(iv, check, 8);
}

/* AES-CCM with a 13-byte nonce (a two-byte length) and an 8-byte tag, as CCMP uses it */
static void ccm_mac(const struct aes *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len,
                    const uint8_t *msg, size_t n, uint8_t mac[16])
{
    uint8_t b[16];
    b[0] = (uint8_t)((aad_len ? 0x40 : 0) | ((8 - 2) / 2) << 3 | (2 - 1));
    memcpy(b + 1, nonce, 13);
    b[14] = (uint8_t)(n >> 8);
    b[15] = (uint8_t)n;
    aes_encrypt(a, b, mac);
    if (aad_len) {
        uint8_t blk[16] = {(uint8_t)(aad_len >> 8), (uint8_t)aad_len};
        size_t fill = 2;
        for (size_t i = 0; i < aad_len; i++) {
            blk[fill++] = aad[i];
            if (fill == 16 || i + 1 == aad_len) {
                for (int k = 0; k < 16; k++)
                    mac[k] ^= blk[k];
                aes_encrypt(a, mac, mac);
                memset(blk, 0, 16);
                fill = 0;
            }
        }
    }
    for (size_t i = 0; i < n; i += 16) {
        for (size_t k = 0; k < 16 && i + k < n; k++)
            mac[k] ^= msg[i + k];
        aes_encrypt(a, mac, mac);
    }
}

static void ccm_ctr(const struct aes *a, const uint8_t nonce[13], uint16_t counter, uint8_t out[16])
{
    uint8_t b[16];
    b[0] = 2 - 1;
    memcpy(b + 1, nonce, 13);
    b[14] = (uint8_t)(counter >> 8);
    b[15] = (uint8_t)counter;
    aes_encrypt(a, b, out);
}

static void ccm_crypt(const struct aes *a, const uint8_t nonce[13], const uint8_t *in, size_t n, uint8_t *out)
{
    uint8_t s[16];
    for (size_t i = 0; i < n; i += 16) {
        ccm_ctr(a, nonce, (uint16_t)(i / 16 + 1), s);
        for (size_t k = 0; k < 16 && i + k < n; k++)
            out[i + k] = in[i + k] ^ s[k];
    }
}

void ccm_seal(const struct aes *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len, const uint8_t *in,
              size_t n, uint8_t *out, uint8_t tag[8])
{
    uint8_t mac[16], s0[16];
    ccm_mac(a, nonce, aad, aad_len, in, n, mac);
    ccm_crypt(a, nonce, in, n, out);
    ccm_ctr(a, nonce, 0, s0);
    for (int i = 0; i < 8; i++)
        tag[i] = mac[i] ^ s0[i];
}

bool ccm_open(const struct aes *a, const uint8_t nonce[13], const uint8_t *aad, size_t aad_len, const uint8_t *in,
              size_t n, uint8_t *out, const uint8_t tag[8])
{
    uint8_t mac[16], s0[16];
    ccm_crypt(a, nonce, in, n, out);
    ccm_mac(a, nonce, aad, aad_len, out, n, mac);
    ccm_ctr(a, nonce, 0, s0);
    for (int i = 0; i < 8; i++)
        mac[i] ^= s0[i];
    if (crypto_equal(mac, tag, 8))
        return true;
    memset(out, 0, n);
    return false;
}
#endif
