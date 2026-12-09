/* Remote Management: a VNC server (RFB 3.8), so another computer can see this screen and use its mouse and
   keyboard with any VNC viewer (RealVNC, TigerVNC, the Mac's Screen Sharing). It runs in the GUI loop: the
   socket never blocks, a frame goes out only when the viewer asks for one and the last one has left, and only
   the 64-pixel tiles that changed since the last frame are sent. A password (VNC authentication) is required;
   without one the server does not listen. Settings → General → Sharing turns it on. */
#ifdef __x86_64__
#include "internal.h"

#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/net.h>
#include <synth/shell.h>
#include <synth/string.h>

#define PORT 5900
#define TILE 64
#define FRAME_MS 50

/* ---- DES, only as VNC authentication uses it: the challenge enciphered under the password */

static const uint8_t ip_t[64] = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4,
                                 62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
                                 57, 49, 41, 33, 25, 17, 9,  1, 59, 51, 43, 35, 27, 19, 11, 3,
                                 61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
static const uint8_t fp_t[64] = {40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31,
                                 38, 6, 46, 14, 54, 22, 62, 30, 37, 5, 45, 13, 53, 21, 61, 29,
                                 36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27,
                                 34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9,  49, 17, 57, 25};
static const uint8_t e_t[48] = {32, 1,  2,  3,  4,  5,  4,  5,  6,  7,  8,  9,  8,  9,  10, 11,
                                12, 13, 12, 13, 14, 15, 16, 17, 16, 17, 18, 19, 20, 21, 20, 21,
                                22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1};
static const uint8_t p_t[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
                                2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25};
static const uint8_t pc1_t[56] = {57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18, 10, 2,  59, 51, 43,
                                  35, 27, 19, 11, 3,  60, 52, 44, 36, 63, 55, 47, 39, 31, 23, 15, 7,  62, 54,
                                  46, 38, 30, 22, 14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4};
static const uint8_t pc2_t[48] = {14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
                                  26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
                                  51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
static const uint8_t shifts[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
static const uint8_t sbox[8][64] = {
    {14, 4,  13, 1, 2,  15, 11, 8, 3, 10, 6, 12, 5,  9,  0,  7,  0,  15, 7,  4,  14, 2,
     13, 1,  10, 6, 12, 11, 9,  5, 3, 8,  4, 1,  14, 8,  13, 6,  2,  11, 15, 12, 9,  7,
     3,  10, 5,  0, 15, 12, 8,  2, 4, 9,  1, 7,  5,  11, 3,  14, 10, 0,  6,  13},
    {15, 1,  8,  14, 6,  11, 3,  4, 9,  7,  2, 13, 12, 0,  5,  10, 3,  13, 4,  7, 15, 2,
     8,  14, 12, 0,  1,  10, 6,  9, 11, 5,  0, 14, 7,  11, 10, 4,  13, 1,  5,  8, 12, 6,
     9,  3,  2,  15, 13, 8,  10, 1, 3,  15, 4, 2,  11, 6,  7,  12, 0,  5,  14, 9},
    {10, 0,  9,  14, 6, 3,  15, 5,  1,  13, 12, 7, 11, 4,  2,  8,  13, 7, 0,  9, 3, 4,
     6,  10, 2,  8,  5, 14, 12, 11, 15, 1,  13, 6, 4,  9,  8,  15, 3,  0, 11, 1, 2, 12,
     5,  10, 14, 7,  1, 10, 13, 0,  6,  9,  8,  7, 4,  15, 14, 3,  11, 5, 2,  12},
    {7, 13, 14, 3, 0, 6,  9, 10, 1,  2, 8,  5, 11, 12, 4,  15, 13, 8,  11, 5, 6, 15,
     0, 3,  4,  7, 2, 12, 1, 10, 14, 9, 10, 6, 9,  0,  12, 11, 7,  13, 15, 1, 3, 14,
     5, 2,  8,  4, 3, 15, 0, 6,  10, 1, 13, 8, 9,  4,  5,  11, 12, 7,  2,  14},
    {2,  12, 4, 1,  7,  10, 11, 6, 8, 5,  3, 15, 13, 0,  14, 9,  14, 11, 2,  12, 4,  7,
     13, 1,  5, 0,  15, 10, 3,  9, 8, 6,  4, 2,  1,  11, 10, 13, 7,  8,  15, 9,  12, 5,
     6,  3,  0, 14, 11, 8,  12, 7, 1, 14, 2, 13, 6,  15, 0,  9,  10, 4,  5,  3},
    {12, 1,  10, 15, 9,  2,  6, 8,  0, 13, 3,  4,  14, 7,  5, 11, 10, 15, 4, 2, 7, 12,
     9,  5,  6,  1,  13, 14, 0, 11, 3, 8,  9,  14, 15, 5,  2, 8,  12, 3,  7, 0, 4, 10,
     1,  13, 11, 6,  4,  3,  2, 12, 9, 5,  15, 10, 11, 14, 1, 7,  6,  0,  8, 13},
    {4, 11, 2,  14, 15, 0,  8,  13, 3, 12, 9,  7, 5,  10, 6,  1,  13, 0,  11, 7,  4, 9,
     1, 10, 14, 3,  5,  12, 2,  15, 8, 6,  1,  4, 11, 13, 12, 3,  7,  14, 10, 15, 6, 8,
     0, 5,  9,  2,  6,  11, 13, 8,  1, 4,  10, 7, 9,  5,  0,  15, 14, 2,  3,  12},
    {13, 2, 8,  4, 6, 15, 11, 1,  10, 9,  3, 14, 5,  0,  12, 7,  1,  15, 13, 8, 10, 3,
     7,  4, 12, 5, 6, 11, 0,  14, 9,  2,  7, 11, 4,  1,  9,  12, 14, 2,  0,  6, 10, 13,
     15, 3, 5,  8, 2, 1,  14, 7,  4,  10, 8, 13, 15, 12, 9,  0,  3,  5,  6,  11},
};

static uint64_t permute(uint64_t in, const uint8_t *t, int n, int width)
{
    uint64_t out = 0;
    for (int i = 0; i < n; i++)
        out = out << 1 | (in >> (width - t[i]) & 1);
    return out;
}

static void des_encrypt(const uint8_t key[8], const uint8_t in[8], uint8_t out[8])
{
    uint64_t k = 0, b = 0;
    for (int i = 0; i < 8; i++) {
        k = k << 8 | key[i];
        b = b << 8 | in[i];
    }
    uint64_t cd = permute(k, pc1_t, 56, 64);
    uint32_t c = (uint32_t)(cd >> 28), d = (uint32_t)(cd & 0xfffffff);
    uint64_t sub[16];
    for (int i = 0; i < 16; i++) {
        for (int s = 0; s < shifts[i]; s++) {
            c = (c << 1 | c >> 27) & 0xfffffff;
            d = (d << 1 | d >> 27) & 0xfffffff;
        }
        sub[i] = permute((uint64_t)c << 28 | d, pc2_t, 48, 56);
    }
    b = permute(b, ip_t, 64, 64);
    uint32_t l = (uint32_t)(b >> 32), r = (uint32_t)b;
    for (int i = 0; i < 16; i++) {
        uint64_t x = permute(r, e_t, 48, 32) ^ sub[i];
        uint32_t f = 0;
        for (int s = 0; s < 8; s++) {
            int six = (int)(x >> (42 - 6 * s) & 63);
            f = f << 4 | sbox[s][(six & 32) | (six & 1) << 4 | (six >> 1 & 15)];
        }
        f = (uint32_t)permute(f, p_t, 32, 32);
        uint32_t t = r;
        r = l ^ f;
        l = t;
    }
    b = permute((uint64_t)r << 32 | l, fp_t, 64, 64);
    for (int i = 7; i >= 0; i--, b >>= 8)
        out[i] = (uint8_t)b;
}

/* ---- the server */

struct pixfmt {
    uint8_t bpp, depth, big, truecolor;
    uint16_t rmax, gmax, bmax;
    uint8_t rs, gs, bs;
};

/* Two servers: port 5900 shows the first screen, port 5901 the Virtual Display (when on); rs is the one at
 * work */
struct rfb {
    int listen, sock, which;
    int state; /* 0 version, 1 security choice, 2 password, 3 shared flag, 4 running */
    uint8_t in[4096];
    size_t in_n;
    uint8_t *out;
    size_t out_n, out_sent;
    uint8_t challenge[16];
    struct pixfmt fmt;
    struct rect screen;
    struct canvas last;
    bool want, full;
    uint64_t sent_at;
    unsigned buttons;
    uint32_t peer;
};
static struct rfb servers[2] = {{.listen = -1, .sock = -1, .which = 0},
                                {.listen = -1, .sock = -1, .which = 1}};
static struct rfb *cur = &servers[0];

static int served_screen(void)
{
    return cur->which ? gui_virtual_screen() : 0;
}

static void out_free(void)
{
    kfree(cur->out);
    cur->out = NULL;
    cur->out_n = cur->out_sent = 0;
}

static void drop(void)
{
    if (cur->sock >= 0) {
        net_close(cur->sock);
        gui_notify("Remote Management", "The remote viewer disconnected.");
    }
    cur->sock = -1;
    out_free();
    canvas_free(&cur->last);
    cur->in_n = 0;
}

static bool queue(const void *p, size_t n)
{
    uint8_t *b = krealloc(cur->out, cur->out_n + n);
    if (!b)
        return false;
    memcpy(b + cur->out_n, p, n);
    cur->out = b;
    cur->out_n += n;
    return true;
}

static void flush(void)
{
    while (cur->out && cur->out_sent < cur->out_n) {
        long n = net_send(cur->sock, cur->out + cur->out_sent, cur->out_n - cur->out_sent);
        if (n == E_AGAIN || n == 0)
            return;
        if (n < 0) {
            drop();
            return;
        }
        cur->out_sent += (size_t)n;
    }
    out_free();
}

static void put16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v >> 16);
    put16(p + 2, v & 0xffff);
}

static unsigned get16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)get16(p) << 16 | get16(p + 2);
}

static void read_fmt(struct pixfmt *f, const uint8_t *p)
{
    f->bpp = p[0];
    f->depth = p[1];
    f->big = p[2];
    f->truecolor = p[3];
    f->rmax = (uint16_t)get16(p + 4);
    f->gmax = (uint16_t)get16(p + 6);
    f->bmax = (uint16_t)get16(p + 8);
    f->rs = p[10];
    f->gs = p[11];
    f->bs = p[12];
}

static void server_init(void)
{
    cur->screen = wm_screen_rect(served_screen());
    cur->fmt = (struct pixfmt){32, 24, 0, 1, 255, 255, 255, 16, 8, 0};
    uint8_t m[24 + 7] = {0};
    put16(m, (unsigned)cur->screen.w);
    put16(m + 2, (unsigned)cur->screen.h);
    m[4] = 32, m[5] = 24, m[6] = 0, m[7] = 1;
    put16(m + 8, 255), put16(m + 10, 255), put16(m + 12, 255);
    m[14] = 16, m[15] = 8, m[16] = 0;
    put32(m + 20, 7);
    memcpy(m + 24, "SynthOS", 7);
    queue(m, sizeof(m));
    cur->full = true;
}

/* The settings: "remote" turns the server on; "remotepass" is the password, kept only as the VNC key (the
   password's first 8 bytes, each with its bits reversed), shown and saved as "k:" and its hex */
static bool remote_on;
static uint8_t vnc_key_bytes[8];
static bool has_key;

static void get_on(char *buf, size_t cap)
{
    setting_flag_get(remote_on, buf, cap);
}

static int set_on(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return setting_flag(value, &remote_on);
}

static const struct setting s_remote = {"remote", "on|off", "Remote Management: a VNC server on port 5900",
                                        get_on, set_on};
SETTING(s_remote);

static void get_pass(char *buf, size_t cap)
{
    if (!has_key) {
        str_copy(buf, "", cap);
        return;
    }
    size_t n = str_copy(buf, "k:", cap);
    for (int i = 0; i < 8 && n + 2 < cap; i++)
        n += (size_t)ksnprintf(buf + n, cap - n, "%02x", vnc_key_bytes[i]);
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int set_pass(struct shell *sh, const char *value)
{
    UNUSED(sh);
    uint8_t key[8] = {0};
    if (!value[0]) {
        has_key = false;
        return 0;
    }
    if (str_starts(value, "k:") && strlen(value) == 18) {
        for (int i = 0; i < 8; i++) {
            int hi = hexval(value[2 + 2 * i]), lo = hexval(value[3 + 2 * i]);
            if (hi < 0 || lo < 0)
                return E_INVAL;
            key[i] = (uint8_t)(hi << 4 | lo);
        }
    } else {
        for (int i = 0; i < 8 && value[i]; i++) {
            uint8_t c = (uint8_t)value[i], r = 0;
            for (int b = 0; b < 8; b++)
                r |= (uint8_t)((c >> b & 1) << (7 - b));
            key[i] = r;
        }
    }
    memcpy(vnc_key_bytes, key, 8);
    has_key = true;
    return 0;
}

static const struct setting s_pass = {
    "remotepass", "password", "the password a VNC viewer asks for (kept as its VNC key)", get_pass, set_pass};
SETTING(s_pass);

bool remote_has_password(void)
{
    return has_key;
}

static void key_event(bool down, uint32_t sym);

static void pointer_event(unsigned mask, int x, int y)
{
    struct rect all = wm_screen_rect(0);
    for (int i = 1; i < wm_screen_count(); i++)
        all = rect_union(all, wm_screen_rect(i));
    x = cur->screen.x + CLAMP(x, 0, cur->screen.w - 1) - all.x;
    y = cur->screen.y + CLAMP(y, 0, cur->screen.h - 1) - all.y;
    unsigned buttons = (mask & 1) | (mask & 4 ? 2 : 0) | (mask & 2 ? 4 : 0); /* VNC: left, middle, right */
    int wheel = mask & 8 && !(cur->buttons & 8) ? -1 : mask & 16 && !(cur->buttons & 16) ? 1 : 0;
    cur->buttons = mask;
    hal_pointer_absolute((int)((int64_t)x * 65535 / MAX(all.w - 1, 1)),
                         (int)((int64_t)y * 65535 / MAX(all.h - 1, 1)), wheel, buttons);
}

/* one message from the viewer, if all of it is in: the bytes it took, or 0 to wait for more */
static size_t message(const uint8_t *p, size_t n)
{
    switch (cur->state) {
    case 0:
        if (n < 12)
            return 0;
        {
            uint8_t types[2] = {1, 2}; /* one type: VNC authentication */
            queue(types, 2);
        }
        cur->state = 1;
        return 12;
    case 1:
        if (n < 1)
            return 0;
        if (p[0] != 2) {
            drop();
            return 0;
        }
        for (int i = 0; i < 16; i++)
            cur->challenge[i] = (uint8_t)hal_entropy();
        queue(cur->challenge, 16);
        cur->state = 2;
        return 1;
    case 2: {
        if (n < 16)
            return 0;
        uint8_t want[16];
        const uint8_t *key = vnc_key_bytes;
        des_encrypt(key, cur->challenge, want);
        des_encrypt(key, cur->challenge + 8, want + 8);
        bool ok = !memcmp(want, p, 16);
        uint8_t res[4] = {0, 0, 0, ok ? 0 : 1};
        queue(res, 4);
        if (!ok) {
            static const char why[] = "\0\0\0\x13Password incorrect.";
            queue(why, sizeof(why) - 1);
            flush();
            drop();
            return 0;
        }
        cur->state = 3;
        return 16;
    }
    case 3:
        if (n < 1)
            return 0;
        server_init();
        cur->state = 4;
        {
            char ip[16], text[64];
            net_format_ip(cur->peer, ip, sizeof(ip));
            ksnprintf(text, sizeof(text), "%s is viewing and controlling this screen.", ip);
            gui_notify("Remote Management", text);
        }
        return 1;
    }
    switch (p[0]) {
    case 0: /* SetPixelFormat */
        if (n < 20)
            return 0;
        read_fmt(&cur->fmt, p + 4);
        if (!cur->fmt.truecolor || (cur->fmt.bpp != 8 && cur->fmt.bpp != 16 && cur->fmt.bpp != 32))
            drop();
        cur->full = true;
        return 20;
    case 2: /* SetEncodings: raw is all this server sends, which every viewer takes */
        if (n < 4 || n < 4 + 4 * (size_t)get16(p + 2))
            return 0;
        return 4 + 4 * (size_t)get16(p + 2);
    case 3: /* FramebufferUpdateRequest */
        if (n < 10)
            return 0;
        cur->want = true;
        if (!p[1])
            cur->full = true;
        return 10;
    case 4: /* KeyEvent */
        if (n < 8)
            return 0;
        key_event(p[1] != 0, get32(p + 4));
        return 8;
    case 5: /* PointerEvent */
        if (n < 6)
            return 0;
        pointer_event(p[1], (int)get16(p + 2), (int)get16(p + 4));
        return 6;
    case 6: { /* ClientCutText: the text is skipped */
        if (n < 8)
            return 0;
        size_t len = get32(p + 4);
        if (len > sizeof(cur->in) - 8) {
            drop();
            return 0;
        }
        return n < 8 + len ? 0 : 8 + len;
    }
    default:
        drop();
        return 0;
    }
}

static size_t pixel_bytes(void)
{
    return cur->fmt.bpp / 8;
}

static void encode(uint8_t *o, uint32_t px)
{
    unsigned r = px >> 16 & 255, g = px >> 8 & 255, b = px & 255;
    uint32_t v = (r * cur->fmt.rmax / 255) << cur->fmt.rs | (g * cur->fmt.gmax / 255) << cur->fmt.gs |
                 (b * cur->fmt.bmax / 255) << cur->fmt.bs;
    size_t k = pixel_bytes();
    for (size_t i = 0; i < k; i++)
        o[i] = (uint8_t)(cur->fmt.big ? v >> (8 * (k - 1 - i)) : v >> (8 * i));
}

/* the tiles that differ from the last frame sent, as raw rectangles */
static void send_frame(void)
{
    struct canvas now;
    if (!wm_capture(cur->screen, &now))
        return;
    bool full = cur->full || !cur->last.px;
    int tw = (cur->screen.w + TILE - 1) / TILE, th = (cur->screen.h + TILE - 1) / TILE;
    size_t k = pixel_bytes(), count = 0, size = 4;
    uint8_t *dirty = kzalloc((size_t)(tw * th));
    if (!dirty) {
        canvas_free(&now);
        return;
    }
    for (int ty = 0; ty < th; ty++)
        for (int tx = 0; tx < tw; tx++) {
            struct rect t = rect_intersect((struct rect){tx * TILE, ty * TILE, TILE, TILE},
                                           (struct rect){0, 0, cur->screen.w, cur->screen.h});
            bool d = full;
            for (int y = t.y; !d && y < t.y + t.h; y++)
                d = memcmp(now.px + y * now.stride + t.x, cur->last.px + y * cur->last.stride + t.x,
                           (size_t)t.w * 4);
            if (d) {
                dirty[ty * tw + tx] = 1;
                count++;
                size += 12 + (size_t)t.w * (size_t)t.h * k;
            }
        }
    if (!count) {
        kfree(dirty);
        canvas_free(&now);
        return;
    }
    uint8_t *buf = kmalloc(size);
    if (!buf) {
        kfree(dirty);
        canvas_free(&now);
        return;
    }
    buf[0] = 0, buf[1] = 0;
    put16(buf + 2, (unsigned)count);
    uint8_t *o = buf + 4;
    for (int ty = 0; ty < th; ty++)
        for (int tx = 0; tx < tw; tx++) {
            if (!dirty[ty * tw + tx])
                continue;
            struct rect t = rect_intersect((struct rect){tx * TILE, ty * TILE, TILE, TILE},
                                           (struct rect){0, 0, cur->screen.w, cur->screen.h});
            put16(o, (unsigned)t.x), put16(o + 2, (unsigned)t.y), put16(o + 4, (unsigned)t.w);
            put16(o + 6, (unsigned)t.h), put32(o + 8, 0);
            o += 12;
            for (int y = t.y; y < t.y + t.h; y++)
                for (int x = t.x; x < t.x + t.w; x++, o += k)
                    encode(o, now.px[y * now.stride + x]);
        }
    kfree(dirty);
    out_free();
    cur->out = buf;
    cur->out_n = size;
    canvas_free(&cur->last);
    cur->last = now;
    cur->full = cur->want = false;
    cur->sent_at = hal_ticks_ms();
}

static bool serve(void)
{
    if (!(cur->which ? served_screen() >= 0 : remote_on) || !has_key) {
        if (cur->sock >= 0)
            drop();
        if (cur->listen >= 0)
            net_close(cur->listen);
        cur->listen = -1;
        return false;
    }
    if (cur->listen < 0) {
        int s = net_socket(NET_TCP);
        if (s < 0)
            return false;
        if (net_bind(s, 0, (uint16_t)(PORT + cur->which)) || net_listen(s, 1)) {
            net_close(s);
            return false;
        }
        cur->listen = s;
    }
    uint32_t ip;
    uint16_t port;
    int c = net_accept(cur->listen, &ip, &port);
    if (c >= 0) {
        if (cur->sock >= 0) { /* one viewer at a time */
            net_close(c);
        } else {
            cur->sock = c;
            cur->peer = ip;
            cur->state = 0;
            cur->in_n = 0;
            cur->want = false;
            queue("RFB 003.008\n", 12);
        }
    }
    if (cur->sock < 0)
        return false;
    flush();
    if (cur->sock < 0)
        return false;
    for (;;) {
        long n = cur->in_n < sizeof(cur->in)
                     ? net_recv(cur->sock, cur->in + cur->in_n, sizeof(cur->in) - cur->in_n)
                     : 0;
        if (n == E_AGAIN || n == 0) {
            if (n == 0 && !net_connected(cur->sock)) {
                drop();
                return false;
            }
            break;
        }
        if (n < 0) {
            drop();
            return false;
        }
        cur->in_n += (size_t)n;
        size_t used;
        while (cur->sock >= 0 && cur->in_n && (used = message(cur->in, cur->in_n)) > 0) {
            memmove(cur->in, cur->in + used, cur->in_n - used);
            cur->in_n -= used;
        }
        if (cur->sock < 0)
            return false;
    }
    if (cur->state == 4) {
        struct rect s = wm_screen_rect(served_screen());
        if (s.w != cur->screen.w || s.h != cur->screen.h || s.x != cur->screen.x ||
            s.y != cur->screen.y) { /* a new resolution: the viewer reconnects */
            drop();
            return false;
        }
        if (cur->want && !cur->out && hal_ticks_ms() - cur->sent_at >= FRAME_MS)
            send_frame();
    }
    flush();
    return true;
}

bool remote_tick(void)
{
    bool busy = false;
    for (int i = 0; i < 2; i++) {
        cur = &servers[i];
        busy |= serve();
    }
    cur = &servers[0];
    return busy;
}

bool remote_active(void)
{
    return servers[0].sock >= 0 && servers[0].state == 4;
}

/* ---- keys: X keysyms to the keyboard's own scancodes (set 1), so layouts and shortcuts work as typed */

static int scancode(uint32_t sym)
{
    static const char row1[] = "1234567890-=", row2[] = "qwertyuiop[]", row3[] = "asdfghjkl;'`",
                      row4[] = "zxcvbnm,./";
    static const char shifted1[] = "!@#$%^&*()_+", shifted2[] = "QWERTYUIOP{}", shifted3[] = "ASDFGHJKL:\"~",
                      shifted4[] = "ZXCVBNM<>?";
    if (sym >= 0x20 && sym < 0x7f) {
        char ch = (char)sym;
        const char *p;
        if ((p = strchr(row1, ch)) || (p = strchr(shifted1, ch)))
            return 0x02 + (int)(p - (strchr(row1, ch) ? row1 : shifted1));
        if ((p = strchr(row2, ch)) || (p = strchr(shifted2, ch)))
            return 0x10 + (int)(p - (strchr(row2, ch) ? row2 : shifted2));
        if ((p = strchr(row3, ch)) || (p = strchr(shifted3, ch))) {
            int i = (int)(p - (strchr(row3, ch) ? row3 : shifted3));
            return i == 11 ? 0x29 : 0x1e + i;
        }
        if ((p = strchr(row4, ch)) || (p = strchr(shifted4, ch)))
            return 0x2c + (int)(p - (strchr(row4, ch) ? row4 : shifted4));
        if (ch == ' ')
            return 0x39;
        if (ch == '\\' || ch == '|')
            return 0x2b;
        return -1;
    }
    if (sym >= 0xffbe && sym <= 0xffc7) /* F1-F10 */
        return 0x3b + (int)(sym - 0xffbe);
    switch (sym) {
    case 0xffc8:
        return 0x57; /* F11 */
    case 0xffc9:
        return 0x58; /* F12 */
    case 0xff08:
        return 0x0e; /* BackSpace */
    case 0xff09:
        return 0x0f; /* Tab */
    case 0xff0d:
        return 0x1c; /* Return */
    case 0xff1b:
        return 0x01; /* Escape */
    case 0xffe1:
        return 0x2a; /* Shift_L */
    case 0xffe2:
        return 0x36; /* Shift_R */
    case 0xffe3:
        return 0x1d; /* Control_L */
    case 0xffe5:
        return 0x3a; /* Caps_Lock */
    case 0xffe9:
        return 0x38; /* Alt_L */
    case 0xff8d:
        return 0x100 | 0x1c; /* KP_Enter */
    case 0xffe4:
        return 0x100 | 0x1d; /* Control_R */
    case 0xffea:
        return 0x100 | 0x38; /* Alt_R */
    case 0xffe7:             /* Meta_L */
    case 0xffeb:
        return 0x100 | 0x5b; /* Super_L */
    case 0xffec:
        return 0x100 | 0x5c; /* Super_R */
    case 0xff50:
        return 0x100 | 0x47; /* Home */
    case 0xff51:
        return 0x100 | 0x4b; /* Left */
    case 0xff52:
        return 0x100 | 0x48; /* Up */
    case 0xff53:
        return 0x100 | 0x4d; /* Right */
    case 0xff54:
        return 0x100 | 0x50; /* Down */
    case 0xff55:
        return 0x100 | 0x49; /* Page_Up */
    case 0xff56:
        return 0x100 | 0x51; /* Page_Down */
    case 0xff57:
        return 0x100 | 0x4f; /* End */
    case 0xff63:
        return 0x100 | 0x52; /* Insert */
    case 0xffff:
        return 0x100 | 0x53; /* Delete */
    }
    return -1;
}

static void key_event(bool down, uint32_t sym)
{
    int sc = scancode(sym);
    if (sc < 0)
        return;
    if (sc & 0x100)
        hal_key_scancode(0xe0);
    hal_key_scancode((uint8_t)((sc & 0x7f) | (down ? 0 : 0x80)));
}
#endif
