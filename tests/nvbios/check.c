/* kernel/lib/nvbios.c on a video BIOS made here the way a GeForce GTX 1660 Ti's is laid out: a BIT table with its
   version, and a DCB with a DisplayPort, an HDMI and a DVI-D output; then broken ones, which must not read past
   the image. Run by make test-nvbios. */
#include <stdio.h>
#include <string.h>

#include <synth/error.h>
#include <synth/nvbios.h>

static int failures;

#define CHECK(c)                                                                                                     \
    do {                                                                                                             \
        if (!(c)) {                                                                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                      \
            failures++;                                                                                              \
        }                                                                                                            \
    } while (0)

static uint8_t rom[0x10000 + 0x200];

static void put16(size_t at, unsigned v)
{
    rom[at] = (uint8_t)v, rom[at + 1] = (uint8_t)(v >> 8);
}

static void put32(size_t at, unsigned v)
{
    put16(at, v & 0xffff), put16(at + 2, v >> 16);
}

/* the same image as the fuzz seed in tests/fuzz/seeds.py */
static void make_rom(void)
{
    memset(rom, 0, sizeof(rom));
    rom[0] = 0x55, rom[1] = 0xaa, rom[2] = 0x80; /* 64 KB */
    put16(0x18, 0x40);                            /* the PCI data structure */
    memcpy(rom + 0x40, "PCIR", 4), put16(0x44, 0x10de), put16(0x46, 0x2182), rom[0x4f] = 3, rom[0x50] = 0x80;
    rom[0x55] = 0x80;
    static const uint8_t bit[] = {0xff, 0xb8, 'B', 'I', 'T', 0, 0x00, 0x01, 12, 6, 2, 0};
    memcpy(rom + 0x100, bit, sizeof(bit));
    rom[0x10c] = 'B', rom[0x10d] = 1, put16(0x10e, 4), put16(0x110, 0x200);
    rom[0x112] = 'i', rom[0x113] = 2, put16(0x114, 0x26), put16(0x116, 0x220);
    static const uint8_t version[] = {0x00, 0x20, 0x16, 0x90, 0x4c};
    memcpy(rom + 0x220, version, sizeof(version));
    put16(0x36, 0x400);
    rom[0x400] = 0x41, rom[0x401] = 27, rom[0x402] = 5, rom[0x403] = 8;
    put16(0x404, 0x500), put32(0x406, 0x4edcbdcb), put16(0x414, 0x600);
    put32(0x41b, 6 | 8 << 4 | 0xf << 8 | 0 << 12 | 1u << 24), put32(0x41f, 1 << 4); /* DisplayPort, link A */
    put32(0x423, 2 | 2 << 4 | 0xf << 8 | 1 << 12 | 2u << 24), put32(0x427, 1 << 4); /* HDMI */
    put32(0x42b, 2 | 1 << 4 | 0xf << 8 | 2 << 12 | 4u << 24), put32(0x42f, 3 << 4); /* DVI-D, both links */
    put32(0x433, 0xf), put32(0x43b, 0xe);                                             /* skipped, the end */
    rom[0x600] = 0x40, rom[0x601] = 5, rom[0x602] = 3, rom[0x603] = 4;
    rom[0x605] = 0x46, rom[0x609] = 0x61, rom[0x60d] = 0x31;
}

int main(void)
{
    struct nvbios_info info;
    make_rom();
    CHECK(nvbios_parse(rom, sizeof(rom), &info) == 0);
    CHECK(info.image_size == 0x10000);
    CHECK(info.bit);
    CHECK(!strcmp(info.version, "90.16.20.00.4c"));
    CHECK(info.dcb_version == 0x41);
    CHECK(info.output_count == 3);
    CHECK(info.outputs[0].type == NV_OUT_DP && info.outputs[0].i2c == 8 && info.outputs[0].conn_type == 0x46);
    CHECK(info.outputs[0].heads == 0xf && info.outputs[0].or_mask == 1 && info.outputs[0].link == 1);
    CHECK(info.outputs[1].type == NV_OUT_TMDS && info.outputs[1].connector == 1);
    CHECK(!strcmp(nvbios_connector_type(info.outputs[1].conn_type), "HDMI"));
    CHECK(!strcmp(nvbios_connector_type(info.outputs[2].conn_type), "DVI-D") && info.outputs[2].link == 3);
    CHECK(!strcmp(nvbios_output_type(info.outputs[0].type), "DisplayPort"));

    /* not a ROM */
    CHECK(nvbios_parse(rom + 1, sizeof(rom) - 1, &info) == E_INVAL);
    CHECK(nvbios_parse(rom, 100, &info) == E_INVAL);

    /* a connector the table does not have */
    rom[0x602] = 1;
    CHECK(nvbios_parse(rom, sizeof(rom), &info) == 0 && info.outputs[1].conn_type == 0xff);
    CHECK(!strcmp(nvbios_connector_type(0xff), "unknown"));

    /* a DCB past the image: the parser keeps to the first image even with more bytes after it */
    make_rom();
    memcpy(rom + 0x10000, rom + 0x400, 0x100);
    put16(0x36, 0x10000);
    CHECK(nvbios_parse(rom, sizeof(rom), &info) == 0 && info.output_count == 0 && info.bit);

    /* a bad signature, then entries running off the end */
    make_rom();
    put32(0x406, 0x12345678);
    CHECK(nvbios_parse(rom, sizeof(rom), &info) == 0 && info.output_count == 0 && info.dcb_version == 0);
    make_rom();
    rom[2] = 0;
    put16(0x36, 0x1f8), rom[0x1f8] = 0x40, rom[0x1f9] = 6, rom[0x1fa] = 200, rom[0x1fb] = 8;
    put32(0x1fe, 0x4edcbdcb);
    CHECK(nvbios_parse(rom, 0x204, &info) == 0 && info.output_count == 0);

    /* a BIT table cut short */
    make_rom();
    rom[0x10a] = 200;
    CHECK(nvbios_parse(rom, 0x200, &info) == 0 && info.bit && !info.version[0]);

    if (failures)
        return 1;
    puts("nvbios: all checks passed");
    return 0;
}
