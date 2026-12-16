#ifndef SYNTH_NVBIOS_H
#define SYNTH_NVBIOS_H

/* The video BIOS of an NVIDIA graphics card: its version (the BIT table) and what the card's outputs are wired to
   (the DCB: each display output with its type, the I2C port of its monitor's DDC and its connector). */

#include <synth/types.h>

#define NVBIOS_MAX_OUTPUTS 16

enum {
    NV_OUT_CRT = 0,
    NV_OUT_TV = 1,
    NV_OUT_TMDS = 2, /* DVI and HDMI */
    NV_OUT_LVDS = 3,
    NV_OUT_DP = 6,
};

struct nvbios_output {
    uint8_t type;      /* NV_OUT_ */
    uint8_t i2c;       /* the I2C (or DisplayPort AUX) port of its monitor */
    uint8_t heads;     /* the heads (display pipes) that can drive it, a bit each */
    uint8_t connector; /* its index in the connector table */
    uint8_t conn_type; /* the connector's type from that table (0xff unknown) */
    uint8_t or_mask;   /* the output resources (SORs, DACs) that can drive it */
    uint8_t link;      /* which link of the output resource: 1 A, 2 B, 3 both */
};

struct nvbios_info {
    uint32_t image_size; /* the first image's length */
    bool bit;            /* it has a BIT table (every card since 2005) */
    char version[24];    /* "90.16.20.00.4c", empty when unknown */
    uint8_t dcb_version; /* 0x40 for cards since 2008 */
    int output_count;
    struct nvbios_output outputs[NVBIOS_MAX_OUTPUTS];
};

/* Reads a video BIOS image (the 55 AA ROM header first). 0, or E_INVAL when it is not one */
int nvbios_parse(const uint8_t *rom, size_t len, struct nvbios_info *out);
const char *nvbios_output_type(uint8_t type);
const char *nvbios_connector_type(uint8_t type); /* "HDMI", "DisplayPort", "DVI-D", ... */

#endif
