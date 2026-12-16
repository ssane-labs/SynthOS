#ifndef SYNTH_EDID_H
#define SYNTH_EDID_H

/* EDID: what a monitor says about itself (VESA E-EDID 1.3/1.4 with CTA-861 extensions): who made it, its name, its
   size and the picture modes it takes, the first detailed one being its native resolution. */

#include <synth/types.h>

#define EDID_MAX_MODES 48

enum {
    EDID_MODE_PREFERRED = 1, /* the monitor's native mode */
    EDID_MODE_INTERLACED = 2,
    EDID_MODE_DETAILED = 4, /* given with its exact timing */
};

struct edid_mode {
    uint16_t width, height;
    uint32_t millihertz; /* the refresh rate in thousandths: 59940 for 59.94 Hz */
    uint32_t pixel_khz;  /* 0 when only the size and rate are known */
    uint8_t flags;
};

struct edid_info {
    char maker[4];        /* the PNP id of three letters, "DEL", "SAM" */
    uint16_t product;     /* the maker's product code */
    uint32_t serial;      /* its serial number (0 if none) */
    char name[14];        /* the model's name from the monitor ("DELL U2720Q"); empty if it gives none */
    char serial_text[14]; /* the serial number as text */
    uint8_t version, revision;
    uint8_t week;  /* of manufacture (0 unknown, 255: year is the model year) */
    uint16_t year; /* of manufacture or the model year */
    bool digital;
    uint8_t bits;                /* bits per colour (1.4 digital), 0 unknown */
    uint16_t width_mm, height_mm; /* the picture's size: from the native timing, else the 1 cm values */
    uint16_t min_hz, max_hz;     /* vertical range from the range limits, 0 if not given */
    uint8_t extensions;          /* extension blocks the monitor said follow */
    bool hdmi, hdr;              /* a CTA block says HDMI / HDR static metadata */
    int preferred;               /* the index of the native mode in modes, -1 when there is none */
    int mode_count;
    struct edid_mode modes[EDID_MAX_MODES]; /* the native mode first, then the largest first */
};

/* Reads len bytes of EDID (128 per block). 0, or E_INVAL when the first block is not an EDID or its checksum is
   wrong; extension blocks with a wrong checksum are skipped. */
int edid_parse(const uint8_t *data, size_t len, struct edid_info *out);

/* the screen's diagonal in tenths of an inch from its size (0 when unknown) */
int edid_diagonal_tenths(const struct edid_info *e);

#endif
