/* EDID: up to four blocks of 128 bytes; the checksums are put right first so the fuzzer reaches the parser */
#include <string.h>

#include <synth/edid.h>

#include "targets.h"

void fuzz_edid(const uint8_t *d, size_t n)
{
    static uint8_t b[512];
    static struct edid_info e;
    if (n > sizeof(b))
        n = sizeof(b);
    memcpy(b, d, n);
    if (n >= 8)
        memcpy(b, "\x00\xff\xff\xff\xff\xff\xff\x00", 8);
    for (size_t blk = 0; (blk + 1) * 128 <= n; blk++) {
        uint8_t sum = 0;
        for (int i = 0; i < 127; i++)
            sum = (uint8_t)(sum + b[blk * 128 + i]);
        b[blk * 128 + 127] = (uint8_t)-sum;
    }
    if (edid_parse(b, n, &e) == 0)
        (void)edid_diagonal_tenths(&e);
}
