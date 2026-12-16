/* EDID, the block of bytes a monitor gives about itself over DDC: VESA E-EDID 1.3/1.4 (header, vendor and
   product, size, established and standard timings, four 18-byte descriptors: detailed timings, name, serial,
   range limits, more standard timings) and CTA-861 extension blocks (detailed timings, short video descriptors as
   VIC numbers, HDMI and HDR blocks). The first detailed timing is the monitor's native mode. */

#ifdef __x86_64__ /* the 32-bit kernel has no room left; it shows no monitor details */

#include <synth/edid.h>
#include <synth/error.h>
#include <synth/string.h>

static const uint8_t header[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};

/* the established timings: bytes 35, 36 and the top bit of 37, highest bit first */
static const struct {
    uint16_t w, h;
    uint8_t hz;
} established[17] = {
    {720, 400, 70},   {720, 400, 88},   {640, 480, 60},  {640, 480, 67},   {640, 480, 72},  {640, 480, 75},
    {800, 600, 56},   {800, 600, 60},   {800, 600, 72},  {800, 600, 75},   {832, 624, 75},  {1024, 768, 87},
    {1024, 768, 60},  {1024, 768, 70},  {1024, 768, 75}, {1280, 1024, 75}, {1152, 870, 75},
};

/* CTA-861 video identification codes: the ones monitors and TVs list (progressive unless marked) */
static const struct {
    uint8_t vic;
    uint16_t w, h;
    uint32_t mhz;
    bool interlaced;
} vics[] = {
    {1, 640, 480, 59940, false},      {2, 720, 480, 59940, false},      {3, 720, 480, 59940, false},
    {4, 1280, 720, 60000, false},     {5, 1920, 1080, 60000, true},     {16, 1920, 1080, 60000, false},
    {17, 720, 576, 50000, false},     {18, 720, 576, 50000, false},     {19, 1280, 720, 50000, false},
    {20, 1920, 1080, 50000, true},    {31, 1920, 1080, 50000, false},   {32, 1920, 1080, 24000, false},
    {33, 1920, 1080, 25000, false},   {34, 1920, 1080, 30000, false},   {60, 1280, 720, 24000, false},
    {61, 1280, 720, 25000, false},    {62, 1280, 720, 30000, false},    {63, 1920, 1080, 120000, false},
    {64, 1920, 1080, 100000, false},  {93, 3840, 2160, 24000, false},   {94, 3840, 2160, 25000, false},
    {95, 3840, 2160, 30000, false},   {96, 3840, 2160, 50000, false},   {97, 3840, 2160, 60000, false},
    {98, 4096, 2160, 24000, false},   {99, 4096, 2160, 25000, false},   {100, 4096, 2160, 30000, false},
    {101, 4096, 2160, 50000, false},  {102, 4096, 2160, 60000, false},  {117, 3840, 2160, 100000, false},
    {118, 3840, 2160, 120000, false},
};

static void add_mode(struct edid_info *e, uint16_t w, uint16_t h, uint32_t mhz, uint32_t khz, uint8_t flags)
{
    if (w < 320 || h < 200 || !mhz)
        return;
    for (int i = 0; i < e->mode_count; i++) {
        struct edid_mode *m = &e->modes[i];
        /* the same mode again (59.94 and 60 Hz count as one): keep the exact timing and the native mark */
        if (m->width == w && m->height == h && (m->flags & EDID_MODE_INTERLACED) == (flags & EDID_MODE_INTERLACED) &&
            (m->millihertz > mhz ? m->millihertz - mhz : mhz - m->millihertz) < 500) {
            if ((flags & EDID_MODE_DETAILED) && !(m->flags & EDID_MODE_DETAILED)) {
                m->millihertz = mhz;
                m->pixel_khz = khz;
            }
            m->flags |= flags;
            return;
        }
    }
    if (e->mode_count < EDID_MAX_MODES)
        e->modes[e->mode_count++] = (struct edid_mode){w, h, mhz, khz, flags};
}

/* a standard timing: two bytes, the width in units of 8 and the aspect ratio with the rate */
static void standard(struct edid_info *e, uint8_t a, uint8_t b)
{
    if ((a == 0x01 && b == 0x01) || !a || (a == 0x20 && b == 0x20))
        return;
    uint16_t w = (uint16_t)((a + 31) * 8), h;
    switch (b >> 6) {
    case 0: h = e->version == 1 && e->revision < 3 ? w : (uint16_t)(w * 10 / 16); break;
    case 1: h = (uint16_t)(w * 3 / 4); break;
    case 2: h = (uint16_t)(w * 4 / 5); break;
    default: h = (uint16_t)(w * 9 / 16); break;
    }
    if (w == 1360 && h == 765) /* 16:9 with a width that is not a multiple of 8 */
        h = 768;
    add_mode(e, w, h, (uint32_t)((b & 0x3f) + 60) * 1000, 0, 0);
}

/* an 18-byte detailed timing descriptor */
static void detailed(struct edid_info *e, const uint8_t *d, bool first)
{
    uint32_t clock = (uint32_t)(d[0] | d[1] << 8); /* in 10 kHz */
    uint32_t hact = (uint32_t)(d[2] | (d[4] >> 4) << 8), hblank = (uint32_t)(d[3] | (d[4] & 0xf) << 8);
    uint32_t vact = (uint32_t)(d[5] | (d[7] >> 4) << 8), vblank = (uint32_t)(d[6] | (d[7] & 0xf) << 8);
    uint32_t htotal = hact + hblank, vtotal = vact + vblank;
    if (!clock || !htotal || !vtotal)
        return;
    bool interlaced = d[17] & 0x80;
    uint64_t mhz = (uint64_t)clock * 10000u * 1000u / ((uint64_t)htotal * vtotal);
    uint8_t flags = EDID_MODE_DETAILED | (interlaced ? EDID_MODE_INTERLACED : 0) | (first ? EDID_MODE_PREFERRED : 0);
    add_mode(e, (uint16_t)hact, (uint16_t)(interlaced ? vact * 2 : vact), (uint32_t)mhz, clock * 10, flags);
    uint16_t wmm = (uint16_t)(d[12] | (d[14] >> 4) << 8), hmm = (uint16_t)(d[13] | (d[14] & 0xf) << 8);
    /* sizes in the native timing are exact; TVs put the aspect ratio there (16 x 9) */
    if (first && wmm > 50 && hmm > 30 && wmm < 4000 && hmm < 3000) {
        e->width_mm = wmm;
        e->height_mm = hmm;
    }
}

/* text in a descriptor: up to 13 characters, ended by a line feed, padded with spaces */
static void text(char *out, const uint8_t *d)
{
    int n = 0;
    for (int i = 5; i < 18 && d[i] != '\n' && d[i]; i++)
        out[n++] = d[i] >= 0x20 && d[i] < 0x7f ? (char)d[i] : '?';
    while (n && out[n - 1] == ' ')
        n--;
    out[n] = 0;
}

static void descriptor(struct edid_info *e, const uint8_t *d, bool *first)
{
    if (d[0] || d[1]) {
        detailed(e, d, *first);
        *first = false;
        return;
    }
    switch (d[3]) {
    case 0xfc: text(e->name, d); break;
    case 0xff: text(e->serial_text, d); break;
    case 0xfd: /* range limits: in 1.4 the offsets add 255 */
        e->min_hz = (uint16_t)(d[5] + ((d[4] & 0x03) == 0x03 ? 255 : 0));
        e->max_hz = (uint16_t)(d[6] + (d[4] & 0x02 ? 255 : 0));
        if (e->min_hz > e->max_hz)
            e->min_hz = e->max_hz = 0;
        break;
    case 0xfa:
        for (int i = 5; i + 1 < 17; i += 2)
            standard(e, d[i], d[i + 1]);
        break;
    }
}

static bool checksum(const uint8_t *b)
{
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++)
        sum = (uint8_t)(sum + b[i]);
    return sum == 0;
}

static void cta(struct edid_info *e, const uint8_t *b, bool *first)
{
    uint8_t dtd = b[2];
    if (b[1] < 1 || dtd > 127 || (dtd && dtd < 4))
        return;
    /* the data blocks (revision 3): a byte of tag (bits 7..5) and length, then the payload */
    for (int at = 4; b[1] >= 3 && dtd && at < dtd;) {
        int tag = b[at] >> 5, len = b[at] & 0x1f;
        if (at + 1 + len > dtd)
            break;
        const uint8_t *p = b + at + 1;
        if (tag == 2) { /* video: short video descriptors */
            for (int i = 0; i < len; i++) {
                uint8_t v = p[i], vic = (v & 0x80) && (v & 0x7f) <= 64 ? v & 0x7f : v;
                for (size_t k = 0; k < ARRAY_SIZE(vics); k++)
                    if (vics[k].vic == vic)
                        add_mode(e, vics[k].w, vics[k].h, vics[k].mhz, 0,
                                 vics[k].interlaced ? EDID_MODE_INTERLACED : 0);
            }
        } else if (tag == 3 && len >= 3 && p[0] == 0x03 && p[1] == 0x0c && p[2] == 0x00) {
            e->hdmi = true; /* HDMI Licensing's OUI 00-0C-03 */
        } else if (tag == 7 && len >= 1 && p[0] == 6) {
            e->hdr = true; /* extended tag 6: HDR static metadata */
        }
        at += 1 + len;
    }
    for (int at = dtd; dtd && at + 18 <= 127; at += 18)
        if (b[at] || b[at + 1])
            detailed(e, b + at, *first), *first = false;
}

int edid_parse(const uint8_t *data, size_t len, struct edid_info *out)
{
    memset(out, 0, sizeof(*out));
    out->preferred = -1;
    if (!data || len < 128 || memcmp(data, header, sizeof(header)) || !checksum(data))
        return E_INVAL;
    struct edid_info *e = out;
    uint16_t id = (uint16_t)(data[8] << 8 | data[9]);
    for (int i = 0; i < 3; i++) {
        int c = id >> (10 - 5 * i) & 0x1f;
        e->maker[i] = c >= 1 && c <= 26 ? (char)('A' + c - 1) : '?';
    }
    e->product = (uint16_t)(data[10] | data[11] << 8);
    e->serial = (uint32_t)data[12] | (uint32_t)data[13] << 8 | (uint32_t)data[14] << 16 | (uint32_t)data[15] << 24;
    e->week = data[16];
    e->year = data[17] ? (uint16_t)(1990 + data[17]) : 0;
    e->version = data[18];
    e->revision = data[19];
    e->digital = data[20] & 0x80;
    if (e->digital && e->version == 1 && e->revision >= 4) {
        int depth = data[20] >> 4 & 7;
        e->bits = depth >= 1 && depth <= 6 ? (uint8_t)(4 + depth * 2) : 0;
    }
    if (data[21] && data[22]) {
        e->width_mm = (uint16_t)(data[21] * 10);
        e->height_mm = (uint16_t)(data[22] * 10);
    }
    e->extensions = data[126];
    bool first = true;
    /* detailed timings and descriptors before the rest, so the native mode keeps its exact timing */
    for (int i = 0; i < 4; i++)
        descriptor(e, data + 54 + i * 18, &first);
    for (size_t b = 1; b <= e->extensions && (b + 1) * 128 <= len; b++) {
        const uint8_t *x = data + b * 128;
        if (checksum(x) && x[0] == 0x02)
            cta(e, x, &first);
    }
    for (int i = 0; i < 17; i++)
        if (data[35 + i / 8] & (0x80 >> (i % 8)))
            add_mode(e, established[i].w, established[i].h, established[i].hz * 1000u, 0,
                     i == 11 ? EDID_MODE_INTERLACED : 0);
    for (int i = 0; i < 8; i++)
        standard(e, data[38 + i * 2], data[39 + i * 2]);
    /* the native mode first, then by size and rate */
    for (int i = 1; i < e->mode_count; i++) {
        struct edid_mode m = e->modes[i];
        int j = i;
        for (; j > 0; j--) {
            const struct edid_mode *p = &e->modes[j - 1];
            bool before = (m.flags & EDID_MODE_PREFERRED) && !(p->flags & EDID_MODE_PREFERRED);
            if (!before && !(p->flags & EDID_MODE_PREFERRED) == !(m.flags & EDID_MODE_PREFERRED)) {
                uint32_t ma = (uint32_t)m.width * m.height, pa = (uint32_t)p->width * p->height;
                before = ma > pa || (ma == pa && (m.millihertz > p->millihertz));
            }
            if (!before)
                break;
            e->modes[j] = e->modes[j - 1];
        }
        e->modes[j] = m;
    }
    if (e->mode_count && (e->modes[0].flags & EDID_MODE_PREFERRED))
        e->preferred = 0;
    return 0;
}

int edid_diagonal_tenths(const struct edid_info *e)
{
    if (!e->width_mm || !e->height_mm)
        return 0;
    uint32_t sq = (uint32_t)e->width_mm * e->width_mm + (uint32_t)e->height_mm * e->height_mm, r = 0;
    for (uint32_t bit = 1u << 30; bit; bit >>= 2) /* integer square root of the diagonal in mm squared */
        if (r + bit <= sq) {
            sq -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
    return (int)((r * 100 + 127) / 254); /* tenths of an inch */
}

#endif
