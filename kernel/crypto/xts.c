/* AES-XTS (IEEE 1619): the cipher of encrypted disks and the vault, a 512-byte sector at a time with the sector
   number as the tweak. Keys: 32 bytes (AES-128) or 64 (AES-256), the data key then the tweak key. 64-bit kernel. */
#if defined(__x86_64__) || defined(RS_HOST)
#include <synth/crypto.h>
#include <synth/string.h>

void xts_init(struct xts *x, const uint8_t *key, size_t key_len)
{
    aes_init(&x->data, key, key_len / 2);
    aes_init(&x->tweak, key + key_len / 2, key_len / 2);
}

static void xts_sector(const struct xts *x, uint64_t sector, const uint8_t *in, uint8_t *out, bool encrypt)
{
    uint8_t t[16] = {0}, b[16];
    for (int i = 0; i < 8; i++)
        t[i] = (uint8_t)(sector >> (8 * i));
    aes_encrypt(&x->tweak, t, t);
    for (int j = 0; j < BLOCK_BYTES / 16; j++) {
        for (int i = 0; i < 16; i++)
            b[i] = in[j * 16 + i] ^ t[i];
        if (encrypt)
            aes_encrypt(&x->data, b, b);
        else
            aes_decrypt(&x->data, b, b);
        for (int i = 0; i < 16; i++)
            out[j * 16 + i] = b[i] ^ t[i];
        uint8_t carry = t[15] >> 7; /* the tweak times x in GF(2^128), little-endian */
        for (int i = 15; i > 0; i--)
            t[i] = (uint8_t)(t[i] << 1 | t[i - 1] >> 7);
        t[0] = (uint8_t)(t[0] << 1 ^ (carry ? 0x87 : 0));
    }
}

void xts_encrypt(const struct xts *x, uint64_t sector, uint32_t count, const void *in, void *out)
{
    for (uint32_t i = 0; i < count; i++)
        xts_sector(x, sector + i, (const uint8_t *)in + i * BLOCK_BYTES, (uint8_t *)out + i * BLOCK_BYTES, true);
}

void xts_decrypt(const struct xts *x, uint64_t sector, uint32_t count, const void *in, void *out)
{
    for (uint32_t i = 0; i < count; i++)
        xts_sector(x, sector + i, (const uint8_t *)in + i * BLOCK_BYTES, (uint8_t *)out + i * BLOCK_BYTES, false);
}
#endif
