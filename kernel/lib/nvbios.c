/* The video BIOS of an NVIDIA card. Its first image starts with the PCI option ROM header (55 AA, the length in 512
   byte blocks). The BIT table ("BIT" after FF B8) lists tokens: 'i' holds the version. The 16-bit word at 0x36
   points to the DCB (Device Control Block), a header with the signature 4EDCBDCB and an entry of 8 bytes for each
   display output: its type, I2C port, heads, connector and output resource; a table of connectors follows the
   header's pointer at +20. Every check here stays inside the image, whatever its bytes say. */

#ifdef __x86_64__ /* the 32-bit kernel has no room left */

#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/nvbios.h>
#include <synth/string.h>

static uint16_t rd16(const uint8_t *b, size_t len, size_t at)
{
    return at + 2 <= len ? (uint16_t)(b[at] | b[at + 1] << 8) : 0;
}

static uint32_t rd32(const uint8_t *b, size_t len, size_t at)
{
    return at + 4 <= len ? (uint32_t)rd16(b, len, at) | (uint32_t)rd16(b, len, at + 2) << 16 : 0;
}

static void parse_bit(const uint8_t *b, size_t len, struct nvbios_info *e)
{
    static const uint8_t sig[6] = {0xff, 0xb8, 'B', 'I', 'T', 0};
    size_t at = 0;
    for (; at + sizeof(sig) <= len; at++)
        if (!memcmp(b + at, sig, sizeof(sig)))
            break;
    if (at + 12 > len)
        return;
    e->bit = true;
    uint8_t hdr = b[at + 8], size = b[at + 9], count = b[at + 10];
    if (size < 6)
        return;
    for (int i = 0; i < count; i++) {
        size_t t = at + hdr + (size_t)i * size;
        if (t + 6 > len)
            break;
        uint16_t data = rd16(b, len, t + 4), dlen = rd16(b, len, t + 2);
        if (b[t] == 'i' && dlen >= 5 && (size_t)data + 5 <= len)
            ksnprintf(e->version, sizeof(e->version), "%02x.%02x.%02x.%02x.%02x", b[data + 3], b[data + 2],
                      b[data + 1], b[data], b[data + 4]);
    }
}

static void parse_dcb(const uint8_t *b, size_t len, struct nvbios_info *e)
{
    size_t dcb = rd16(b, len, 0x36);
    if (!dcb || dcb + 10 > len)
        return;
    uint8_t version = b[dcb];
    if (version < 0x30 || rd32(b, len, dcb + 6) != 0x4edcbdcb)
        return;
    e->dcb_version = version;
    uint8_t hdr = b[dcb + 1], count = b[dcb + 2], size = b[dcb + 3];
    size_t conn = hdr >= 22 ? rd16(b, len, dcb + 20) : 0;
    uint8_t conn_hdr = 0, conn_count = 0, conn_size = 0;
    if (conn && conn + 4 <= len && b[conn] >= 0x30) {
        conn_hdr = b[conn + 1];
        conn_count = b[conn + 2];
        conn_size = b[conn + 3];
    }
    if (size < 8)
        return;
    for (int i = 0; i < count && e->output_count < NVBIOS_MAX_OUTPUTS; i++) {
        size_t at = dcb + hdr + (size_t)i * size;
        if (at + 8 > len)
            break;
        uint32_t d0 = rd32(b, len, at), d1 = rd32(b, len, at + 4);
        uint8_t type = d0 & 0xf;
        if (type == 0xe) /* the end of the list */
            break;
        if (type == 0xf || d0 == 0 || d0 == 0xffffffffu) /* an entry to skip */
            continue;
        struct nvbios_output *o = &e->outputs[e->output_count++];
        o->type = type;
        o->i2c = d0 >> 4 & 0xf;
        o->heads = d0 >> 8 & 0xf;
        o->connector = d0 >> 12 & 0xf;
        o->or_mask = d0 >> 24 & 0xf;
        o->link = type == NV_OUT_TMDS || type == NV_OUT_LVDS || type == NV_OUT_DP ? (uint8_t)(d1 >> 4 & 3) : 0;
        o->conn_type = 0xff;
        size_t c = conn + conn_hdr + (size_t)o->connector * conn_size;
        if (conn_size && o->connector < conn_count && c < len)
            o->conn_type = b[c];
    }
}

int nvbios_parse(const uint8_t *rom, size_t len, struct nvbios_info *out)
{
    memset(out, 0, sizeof(*out));
    if (!rom || len < 512 || rom[0] != 0x55 || rom[1] != 0xaa)
        return E_INVAL;
    size_t image = (size_t)rom[2] * 512;
    out->image_size = (uint32_t)image;
    if (image && image < len)
        len = image; /* the BIT and the DCB are in the first (x86) image */
    parse_bit(rom, len, out);
    parse_dcb(rom, len, out);
    return 0;
}

const char *nvbios_output_type(uint8_t type)
{
    switch (type) {
    case NV_OUT_CRT: return "analog (VGA)";
    case NV_OUT_TV: return "TV";
    case NV_OUT_TMDS: return "TMDS (DVI/HDMI)";
    case NV_OUT_LVDS: return "LVDS (built-in panel)";
    case NV_OUT_DP: return "DisplayPort";
    default: return "other";
    }
}

const char *nvbios_connector_type(uint8_t type)
{
    switch (type) {
    case 0x00: return "VGA";
    case 0x10: case 0x11: case 0x13: return "TV";
    case 0x30: return "DVI-I";
    case 0x31: return "DVI-D";
    case 0x38: case 0x39: return "DMS-59";
    case 0x40: case 0x41: return "LVDS panel";
    case 0x46: return "DisplayPort";
    case 0x47: return "eDP panel";
    case 0x48: return "mini DisplayPort";
    case 0x60: case 0x61: case 0x62: return "HDMI";
    case 0x63: return "mini HDMI";
    case 0x64: case 0x65: return "DMS-59 DisplayPort";
    case 0x71: return "USB-C";
    case 0xff: return "unknown";
    default: return "other";
    }
}

#endif
