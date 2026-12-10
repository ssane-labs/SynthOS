#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/net.h>
#include <synth/path.h>
#include <synth/power.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/users.h>

#include "image.h"
#include "internal.h"
#include "widgets.h"

#ifdef __x86_64__ /* the 32-bit kernel keeps the simpler lock screen in lock.c */

/* The lock screen: the wallpaper itself under pieces of liquid glass. Top left the status (battery, network,
   the keyboard layout, the Control Center) and a greeting; in the middle a large clock whose digits are
   glass; on the right widgets of its own, edited as on the desktop; on the left the users, a list the wheel
   turns; at the bottom one glass bar with the user's picture and the password. What someone who has not
   signed in may do here (open the Control Center and which of its tiles, edit the widgets, switch the layout,
   sleep or shut down) is the lockallow setting. Five wrong passwords in a row lock the field for 30 seconds,
   again after each further miss. */

#define BAR_W U(190)
#define BAR_H U(34)
#define CARD_W U(115)
#define CARD_H U(30)
#define PIC (CARD_H - 14)
#define SCREEN_OFF_MS 120000
#define TRIES 5
#define LOCKOUT_MS 30000
#define INTRO_MS 520
#define WHITE(a) ALPHA(0xffffffffu, MIN((a), 255))
#define MAX_PICS 8

enum hot_id { H_NONE, H_SLEEP, H_RESTART, H_OFF, H_SUBMIT, H_EYE, H_LAYOUT, H_CONTROL, H_BAR, H_USER = 100 };

struct digits { /* the clock's digits as a distance field, for their glass */
    char text[16];
    int x, y, w, h, pad;
    int16_t *d;
};

struct lockscreen {
    struct ui_state st;
    struct ui_text pass;
    int user, tries;
    bool login, error, asleep, reveal, unlocked, luma_known;
    bool editor; /* opened from Settings to arrange its widgets: no password, a Done button */
    int hot, hot_seen, mx, my;
    int scroll, scroll_to;
    uint64_t shake_until, lockout_until, last_input, opened;
    struct digits clock;
    struct canvas pics[MAX_PICS];
    bool pic_tried[MAX_PICS];
};

static struct window *lock_win;

/* The layout is the concept's, drawn 560 by 316: U scales its sizes and widths to the screen, V its heights
   (the same on a 16:9 screen). The text is navy on a light wallpaper, as there, and white on a dark one. */
static int scr_w = 1024, scr_h = 768;
#define U(v) ((v) * scr_w / 560)
#define V(v) ((v) * scr_h / 316)
#define NAVY RGB(42, 50, 104)
static bool light_wallpaper;

uint32_t lock_ink(void)
{
    return light_wallpaper ? NAVY : RGB(255, 255, 255);
}

/* the font nearest to a size in pixels */
static const struct ui_font *font_px(int px)
{
    static const struct ui_font *const fonts[5] = {&font_small, &font_sans, &font_title, &font_large,
                                                   &font_hero};
    const struct ui_font *best = fonts[0];
    for (int i = 1; i < 5; i++)
        if (ABS(fonts[i]->height - px) < ABS(best->height - px))
            best = fonts[i];
    return best;
}
static char lock_message[96];
static char lock_allow[192] =
    "control,widgets,layout,power,network,connect,dark,night,focus,display,sound,media";

static const char *const day_names[7] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                         "Thursday", "Friday", "Saturday"};
static const char *const month_names[12] = {"January",   "February", "March",    "April",
                                            "May",       "June",     "July",     "August",
                                            "September", "October",  "November", "December"};

static void get_message(char *buf, size_t cap)
{
    str_copy(buf, lock_message, cap);
}

static int set_message(struct shell *sh, const char *value)
{
    UNUSED(sh);
    str_copy(lock_message, value, sizeof(lock_message));
    if (lock_win)
        wm_invalidate(lock_win);
    return 0;
}

static const struct setting s_message = {"lockmessage", "text",
                                         "a line shown on the lock screen (a name, a phone "
                                         "number to call if found)",
                                         get_message, set_message};
SETTING(s_message);

static void get_allow(char *buf, size_t cap)
{
    str_copy(buf, lock_allow, cap);
}

static int set_allow(struct shell *sh, const char *value)
{
    UNUSED(sh);
    str_copy(lock_allow, value, sizeof(lock_allow));
    return 0;
}

static const struct setting s_allow = {
    "lockallow", "control,widgets,layout,power,<tile>,…",
    "what can be done on the lock screen without signing in: the Control Center "
    "and its tiles (network connect dark night focus display sound media), "
    "the keyboard layout, sleep and shut down (its widgets are arranged in Settings)",
    get_allow, set_allow};
SETTING(s_allow);

bool lock_allows(const char *what)
{
    if (!lock_win)
        return true;
    size_t n = strlen(what);
    for (const char *p = lock_allow; *p;) {
        const char *e = p;
        while (*e && *e != ',')
            e++;
        if ((size_t)(e - p) == n && !strncmp(p, what, n))
            return true;
        p = *e ? e + 1 : e;
    }
    return false;
}

bool gui_locked(void)
{
    return lock_win != NULL || gui_setup_active();
}

void lock_widgets_damaged(void)
{
    if (lock_win)
        wm_invalidate(lock_win);
}

static int weekday(int y, int m, int d)
{
    static const int t[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3)
        y--;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

/* 0..256 for a piece that comes in delay ms after the screen opened */
static int intro(struct lockscreen *l, int delay)
{
    int t = (int)(hal_ticks_ms() - l->opened) - delay;
    if (t <= 0)
        return 0;
    if (t >= 360)
        return 256;
    t = t * 256 / 360;
    return 256 - (256 - t) * (256 - t) / 256;
}

static bool animating(struct lockscreen *l)
{
    uint64_t now = hal_ticks_ms();
    return now - l->opened < INTRO_MS + 400 || now < l->shake_until || l->scroll != l->scroll_to ||
           widgets_editing() || widget_kind_animating();
}

/* ---- glass */

static void glass_piece(struct canvas *c, struct rect r, int radius, int lift)
{
    struct glass_look look;
    glass_look_for(&look, GLASS_DOCK, radius);
    look.pointer_light = 0;
    look.brightness += lift;
    glass_canvas(c, r, &look);
}

/* text in the one ink of the lock screen: navy on a light wallpaper, white a little shadowed on a dark one */
static void label(struct canvas *c, struct rect r, const struct ui_font *f, const char *s, int a,
                  enum text_align al)
{
    if (light_wallpaper) {
        gfx_text_box(c, r, f, s, ALPHA(NAVY, MIN(a, 255)), al);
        return;
    }
    gfx_text_box(c, (struct rect){r.x, r.y + 1, r.w, r.h}, f, s, ALPHA(0, a * 70 / 256), al);
    gfx_text_box(c, r, f, s, WHITE(a), al);
}

/* text in the ink of the wallpaper: navy on a light one */
static void inked(struct canvas *c, struct rect r, const struct ui_font *f, const char *s, int a,
                  enum text_align al)
{
    label(c, r, f, s, a, al);
}

/* ---- the clock: its digits as glass. The text is drawn large into a mask whose distance field (two passes
   of a 3-4 chamfer, the edge pixels from their coverage) gives the lens its edge and the light its direction.
 */

static int digits_sdf(int x, int y, const void *ctx, int *nx, int *ny)
{
    const struct digits *g = ctx;
    int lx = x - g->x, ly = y - g->y;
    if (lx < 1 || ly < 1 || lx >= g->w - 1 || ly >= g->h - 1) {
        *nx = *ny = 0;
        return -256;
    }
    const int16_t *p = g->d + ly * g->w + lx;
    int gx = p[1] - p[-1], gy = p[g->w] - p[-g->w], len = MAX(gfx_dist16(gx, gy), 1);
    *nx = -gx * 256 / len;
    *ny = -gy * 256 / len;
    return *p;
}

static int digits_cover(int x, int y, const void *ctx)
{
    int nx, ny;
    return gfx_cover(digits_sdf(x, y, ctx, &nx, &ny));
}

static void chamfer(uint16_t *d, int w, int h)
{
    for (int y = 1; y < h - 1; y++)
        for (int x = 1; x < w - 1; x++) {
            uint16_t *p = d + y * w + x;
            int v = *p;
            v = MIN(v, p[-1] + 3);
            v = MIN(v, p[-w] + 3);
            v = MIN(v, p[-w - 1] + 4);
            v = MIN(v, p[-w + 1] + 4);
            *p = (uint16_t)v;
        }
    for (int y = h - 2; y > 0; y--)
        for (int x = w - 2; x > 0; x--) {
            uint16_t *p = d + y * w + x;
            int v = *p;
            v = MIN(v, p[1] + 3);
            v = MIN(v, p[w] + 3);
            v = MIN(v, p[w + 1] + 4);
            v = MIN(v, p[w - 1] + 4);
            *p = (uint16_t)v;
        }
}

/* the hours over the minutes, the minutes stepped right as in the concept, their digits `cap` pixels tall */
static void digits_build(struct digits *g, const char *hh, const char *mm, int cap_px)
{
    char key[16];
    ksnprintf(key, sizeof(key), "%s%s%d", hh, mm, cap_px);
    if (g->d && !strcmp(key, g->text))
        return;
    kfree(g->d);
    g->d = NULL;
    str_copy(g->text, key, sizeof(g->text));
    const struct ui_font *f = &font_clock_round;
    int w1 = gfx_text_width(f, hh), w2 = gfx_text_width(f, mm);
    struct canvas m = {0}, s = {0};
    /* where the ink of the digits is in a line: its top and height */
    if (!canvas_alloc(&m, w1 + 16, f->height + 16))
        return;
    m.clip = (struct rect){0, 0, m.w, m.h};
    gfx_clear(&m, m.clip, RGB(0, 0, 0));
    gfx_text(&m, 8, 8, f, hh, RGB(255, 255, 255));
    int top = -1, bottom = 0;
    for (int y = 0; y < m.h; y++)
        for (int x = 0; x < m.w; x++)
            if ((m.px[y * m.stride + x] >> 16 & 0xff) >= 128) {
                if (top < 0)
                    top = y;
                bottom = y;
                break;
            }
    canvas_free(&m);
    if (top < 0)
        return;
    int cap = bottom - top + 1, pad = 8;
    int pitch = cap * 71 / 62,
        step = cap * 40 / 62; /* lines 71 apart as the concept, the minutes further right than its 25 */
    int mw = pad * 2 + MAX(w1, step + w2), mh = pad * 2 + pitch + cap;
    int k = MAX(64, cap_px * 256 / cap); /* the scale, in 256ths */
    int bold =
        2 * k; /* the digits a little heavier than the font: their field moved out by this, in 1/16 px * 16 */
    int sw = mw * k / 256, sh = mh * k / 256;
    if (!canvas_alloc(&m, mw, mh) || !canvas_alloc(&s, sw, sh)) {
        canvas_free(&m);
        return;
    }
    m.clip = (struct rect){0, 0, mw, mh};
    s.clip = (struct rect){0, 0, sw, sh};
    gfx_clear(&m, m.clip, RGB(0, 0, 0));
    gfx_text(&m, pad, pad - (top - 8), f, hh, RGB(255, 255, 255));
    gfx_text(&m, pad + step, pad - (top - 8) + pitch, f, mm, RGB(255, 255, 255));
    gfx_scale_smooth(&s, s.clip, &m, 255);
    canvas_free(&m);
    uint16_t *in = kmalloc(sizeof(uint16_t) * (size_t)sw * (size_t)sh * 2);
    g->d = kmalloc(sizeof(int16_t) * (size_t)sw * (size_t)sh);
    if (!in || !g->d) {
        kfree(in);
        kfree(g->d);
        g->d = NULL;
        canvas_free(&s);
        return;
    }
    uint16_t *out = in + sw * sh;
    for (int i = 0; i < sw * sh; i++) {
        bool inside = (s.px[i] >> 16 & 0xff) >= 128;
        in[i] = inside ? 4000 : 0;
        out[i] = inside ? 0 : 4000;
    }
    chamfer(in, sw, sh);
    chamfer(out, sw, sh);
    for (int i = 0; i < sw * sh; i++) {
        int a = (int)(s.px[i] >> 16 & 0xff), v;
        if (in[i] > 0)
            v = in[i] <= 3 ? (a - 128) / 16 : in[i] * 16 / 3 - 8;
        else
            v = out[i] <= 3 ? (a - 128) / 16 : -(out[i] * 16 / 3 - 8);
        g->d[i] = (int16_t)CLAMP(v + bold / 16, -2000, 2000);
    }
    kfree(in);
    canvas_free(&s);
    g->w = sw;
    g->h = sh;
    g->pad = pad * k / 256;
}

/* the four-pointed sparkle by the clock: |x|^1/2 + |y|^1/2 under r^1/2, four samples a pixel */
struct sparkle {
    int cx, cy, r;
};

static int root(unsigned v)
{
    unsigned r = 0, bit = 1u << 30;
    while (bit > v)
        bit >>= 2;
    for (; bit; bit >>= 2)
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
    return (int)r;
}

static int sparkle_cover(int x, int y, const void *ctx)
{
    const struct sparkle *k = ctx;
    int n = 0, rr = root((unsigned)k->r * 1024);
    for (int sy = 0; sy < 2; sy++)
        for (int sx = 0; sx < 2; sx++) {
            int dx = ABS((x - k->cx) * 4 + sx * 2 + 1), dy = ABS((y - k->cy) * 4 + sy * 2 + 1);
            if (root((unsigned)dx * 256) + root((unsigned)dy * 256) <= rr)
                n++;
        }
    return n * 255 / 4;
}

/* the clock with the top left of its ink at x, top */
static void draw_clock(struct canvas *c, struct lockscreen *l, int x, int top, int cap, int a)
{
    struct rtc_time t;
    time_local(&t);
    char clock[16], hh[8], mm[8];
    gui_clock_time(&t, clock, sizeof(clock), false, false);
    const char *colon = strchr(clock, ':');
    if (!colon)
        return;
    str_copy(hh, clock, (size_t)MIN(colon - clock + 1, (long)sizeof(hh)));
    str_copy(mm, colon, sizeof(mm));
    mm[3] = 0; /* ":47" without an AM or PM */
    struct digits *g = &l->clock;
    digits_build(g, hh, mm, cap);
    if (!g->d)
        return;
    g->x = x - g->pad;
    g->y = top - g->pad + (256 - a) * 30 / 256;
    struct glass_look look;
    glass_look_for(&look, GLASS_DOCK, 0);
    look.pointer_light = 0;
    look.liquid = true;
    look.band = MAX(look.band, 12);
    look.refract = MAX(look.refract, 14);
    look.tint = 0xffffffu | 80u << 24; /* clear, as the Dock */
    look.brightness += 12;
    look.shape = digits_cover;
    look.shape_sdf = digits_sdf;
    look.shape_ctx = g;
    look.shape_key = (int)(g->w * 131 + g->h) ^ (int)(hal_ticks_ms() / 60000);
    g->x += 3; /* a soft shadow under the glass */
    g->y += 5;
    gfx_shape(c, (struct rect){g->x - 4, g->y - 4, g->w + 8, g->h + 8}, digits_cover, g,
              ALPHA(0, a * 34 / 256));
    g->x -= 3;
    g->y -= 5;
    if (a < 256) { /* coming in: plain frosted digits, fading in */
        gfx_shape(c, (struct rect){g->x, g->y, g->w, g->h}, digits_cover, g, WHITE(a * 200 / 256));
        return;
    }
    glass_canvas(c, (struct rect){g->x, g->y, g->w, g->h}, &look);
}

/* ---- pictures of the users: ~/.face, or their initial on a colour */

static const struct canvas *picture(struct lockscreen *l, int i)
{
    if (i < 0 || i >= MAX_PICS)
        return NULL;
    if (!l->pic_tried[i]) {
        l->pic_tried[i] = true;
        const struct user *u = users_get(i);
        char path[PATH_MAX_LEN];
        struct image img;
        if (u && (path_join(u->home, ".face", path, sizeof(path)), image_load(path, &img))) {
            if (canvas_alloc(&l->pics[i], PIC * 2, PIC * 2)) {
                int side = MIN(img.w, img.h);
                struct canvas sq = {img.px + (img.h - side) / 2 * img.w + (img.w - side) / 2,
                                    side,
                                    side,
                                    img.w,
                                    {0, 0, side, side}};
                l->pics[i].clip = (struct rect){0, 0, PIC * 2, PIC * 2};
                gfx_scale_smooth(&l->pics[i], l->pics[i].clip, &sq, 255);
            }
            image_free(&img);
        }
    }
    return l->pics[i].px ? &l->pics[i] : NULL;
}

static void avatar(struct canvas *c, struct lockscreen *l, int i, int x, int y, int size, int a)
{
    const struct user *u = users_get(i);
    const struct canvas *p = picture(l, i);
    gfx_circle(c, x + size / 2, y + size / 2, size / 2 + 2, WHITE(a * 70 / 256));
    if (p) {
        struct canvas tmp = {0};
        if (canvas_alloc(&tmp, size, size)) {
            tmp.clip = (struct rect){0, 0, size, size};
            gfx_scale_smooth(&tmp, tmp.clip, p, 255);
            gfx_blit_round(c, (struct rect){x, y, size, size}, &tmp, size / 2, false);
            canvas_free(&tmp);
            return;
        }
    }
    static const uint32_t tints[6] = {RGB(110, 130, 230), RGB(230, 120, 140), RGB(90, 180, 160),
                                      RGB(240, 160, 80),  RGB(150, 110, 220), RGB(100, 160, 230)};
    uint32_t col = tints[(u ? u->uid : 0) % 6];
    gfx_circle(c, x + size / 2, y + size / 2, size / 2, ALPHA(col, a * 230 / 256));
    char ch[2] = {u && u->full[0] ? u->full[0] : '?', 0};
    if (ch[0] >= 'a' && ch[0] <= 'z')
        ch[0] = (char)(ch[0] - 32);
    gfx_text_box(c, (struct rect){x, y, size, size}, size > 44 ? &font_title : &font_bold, ch, WHITE(a),
                 ALIGN_CENTER);
}

/* ---- buttons and the hover */

static bool button(struct ui *ui, struct lockscreen *l, struct rect r, int id)
{
    if (!ui->e)
        return false;
    if (ui->e->type == EV_MOUSE_MOVE && rect_contains(r, ui->e->x, ui->e->y))
        l->hot_seen = id;
    if (ui->e->type == EV_MOUSE_DOWN && ui->e->button == BUTTON_LEFT &&
        rect_contains(r, ui->e->x, ui->e->y) && !ui->consumed) {
        ui->consumed = true;
        return true;
    }
    return false;
}

static bool unlock(struct window *w, struct lockscreen *l)
{
    const struct user *u = users_get(l->user);
    if (!u)
        return false;
    uint64_t now = hal_ticks_ms();
    if (now < l->lockout_until)
        return false;
    if (u->has_password && !user_check(u->name, l->pass.buf)) {
        ui_text_set(&l->pass, "");
        l->error = true;
        l->reveal = false;
        l->shake_until = now + 450;
        if (++l->tries >= TRIES)
            l->lockout_until = now + LOCKOUT_MS;
        wm_set_timer(w, 16);
        return false;
    }
    ui_text_set(&l->pass, "");
    char name[USER_NAME_MAX];
    str_copy(name, u->name, sizeof(name));
    bool login = l->login;
    l->unlocked = true;
    wm_crossfade();
    wm_destroy(w);
    if (login)
        gui_session_login(name);
    return true;
}

/* ---- top left: the status and a greeting */

static void status(struct ui *ui, struct lockscreen *l, int a)
{
    struct canvas *c = a > 0 ? ui->c : NULL;
    bool charging = false;
    int minutes, pct = power_battery_percent(&charging, &minutes);
    const char *title = NULL;
    const char *code = keymap_layout_name(keymap_active(), &title);
    char up[8] = "", bat[8] = "";
    for (int n = 0; code && code[n] && n < 7; n++) {
        up[n] = (char)(code[n] >= 'a' && code[n] <= 'z' ? code[n] - 32 : code[n]);
        up[n + 1] = 0;
    }
    if (pct >= 0)
        ksnprintf(bat, sizeof(bat), "%d%%", pct);
    bool cc = lock_allows("control");
    const struct ui_font *fs = font_px(U(8));
    int cy = V(22) - (256 - a) * 10 / 256, x = U(18), sym = MAX(14, U(11));
    if (pct >= 0) { /* the battery and its percentage in a thin outline */
        int tw = gfx_text_width(fs, bat), h = MAX(16, U(11));
        struct rect p = {x, cy - h / 2, U(18) + tw + U(4), h};
        if (c) {
            gfx_round_frame(c, p, h / 2, WHITE(a * 170 / 256));
            struct rect b = {p.x + U(4), cy - U(3), U(10), MAX(7, U(6))};
            gfx_round_frame(c, b, 2, WHITE(a * 230 / 256));
            gfx_round(c, (struct rect){b.x + 2, b.y + 2, (b.w - 4) * CLAMP(pct, 0, 100) / 100, b.h - 4}, 1,
                      pct <= 15 && !charging ? RGB(255, 80, 70)
                      : charging             ? RGB(110, 220, 120)
                                             : WHITE(a));
            gfx_fill(c, (struct rect){b.x + b.w, b.y + b.h / 4, 2, b.h / 2}, WHITE(a * 230 / 256));
            label(c, (struct rect){p.x + U(17), p.y, tw + 4, h}, fs, bat, a, ALIGN_LEFT);
        }
        x = p.x + p.w + U(10);
    }
    if (c)
        gfx_symbol(c, x, cy - sym / 2, net_enabled() ? SYM_WIFI : SYM_WIFI_OFF, sym, WHITE(a));
    x += sym + U(8);
    if (cc) { /* the concept's dot: the Control Center */
        struct rect cr = {x - 4, cy - sym / 2 - 4, sym + 8, sym + 8};
        if (c) {
            if (l->hot == H_CONTROL)
                gfx_circle(c, cr.x + cr.w / 2, cr.y + cr.h / 2, cr.w / 2, WHITE(a * 60 / 256));
            gfx_symbol(c, x, cy - sym / 2, SYM_CONTROL, sym, WHITE(a));
        }
        if (button(ui, l, cr, H_CONTROL)) {
            control_module_toggle(CONTROL_FULL, cr.x + 300, cy + U(14));
            ui->win = NULL;
            return;
        }
        x += sym + U(8);
    }
    if (up[0]) {
        int lw = gfx_text_width(fs, up) + 14;
        struct rect lr = {x, cy - U(6), lw, U(12)};
        if (c) {
            gfx_round(c, lr, lr.h / 2, WHITE(a * (l->hot == H_LAYOUT ? 70 : 36) / 256));
            gfx_text_box(c, lr, fs, up, WHITE(a), ALIGN_CENTER);
        }
        if (button(ui, l, lr, H_LAYOUT) && keymap_multi() && lock_allows("layout")) {
            keymap_next();
            chrome_changed();
        }
    }
    /* the greeting */
    struct rtc_time t;
    time_local(&t);
    const char *hello = t.hour >= 5 && t.hour < 12    ? "Good morning!"
                        : t.hour >= 12 && t.hour < 18 ? "Good afternoon!"
                        : t.hour >= 18 && t.hour < 23 ? "Good evening!"
                                                      : "Good night!";
    int a2 = intro(l, 80);
    if (c && a2 > 0) {
        const struct ui_font *fg = font_px(U(9));
        int tw = gfx_text_width(fg, hello), st = MAX(14, U(10));
        struct rect g = {U(49), V(41) - (256 - a2) * 10 / 256, U(10) + tw + U(6) + st + U(10), U(27)};
        glass_piece(c, g, g.h / 2, 0);
        label(c, (struct rect){g.x + U(10), g.y, tw + 4, g.h}, fg, hello, a2, ALIGN_LEFT);
        struct sparkle k = {g.x + g.w - U(10) - st / 2, g.y + g.h / 2, st / 2};
        gfx_shape(c, (struct rect){k.cx - k.r - 1, k.cy - k.r - 1, k.r * 2 + 3, k.r * 2 + 3}, sparkle_cover,
                  &k, ALPHA(lock_ink(), a2 * 230 / 256));
    }
}

/* ---- the users on the left; the wheel turns the list */

static void users_list(struct ui *ui, struct lockscreen *l, int H, int a)
{
    struct canvas *c = a > 0 ? ui->c : NULL;
    int n = users_count(), top = V(84), bottom = V(250), step = CARD_H + 10;
    (void)H;
    if (n <= 1) /* only one person: the password bar names them already */
        return;
    int room = MAX(step, bottom - top), content = n * step - 10;
    int max_scroll = MAX(0, content - room);
    l->scroll_to = CLAMP(l->scroll_to, 0, max_scroll);
    if (ui->e && ui->e->type == EV_WHEEL && ui->e->x < U(18) + CARD_W + 20) {
        l->scroll_to = CLAMP(l->scroll_to + ui->e->wheel * step, 0, max_scroll);
        ui->consumed = true;
        wm_set_timer(ui->win, 16);
    }
    int y0 = top + MAX(0, (room - content) / 2) - l->scroll;
    struct canvas clip = {0};
    if (c) {
        clip = *c;
        clip.clip = rect_intersect(c->clip, (struct rect){0, top - 8, U(18) + CARD_W + 30, room + 16});
    }
    for (int i = 0; i < n; i++) {
        const struct user *u = users_get(i);
        int ai = a * intro(l, 140 + i * 50) / 256;
        struct rect r = {U(18) - (256 - ai) * 40 / 256, y0 + i * step, CARD_W, CARD_H};
        if (r.y + r.h < top - 8 || r.y > top + room + 8)
            continue;
        if (c && ai > 0) {
            bool sel = i == l->user, hot = l->hot == H_USER + i;
            glass_piece(&clip, r, CARD_H / 2, sel ? 26 : hot ? 12 : 0);
            if (sel)
                gfx_round(&clip, r, CARD_H / 2, WHITE(ai * 40 / 256));
            avatar(&clip, l, i, r.x + 7, r.y + 7, PIC, ai);
            int tx = r.x + PIC + 16, tw = r.w - PIC - 24;
            inked(&clip, (struct rect){tx, r.y + r.h / 2 - 19, tw, 20}, &font_bold, u->full, ai, ALIGN_LEFT);
            inked(&clip, (struct rect){tx, r.y + r.h / 2, tw, 18}, &font_small,
                  u->admin ? "Administrator" : "Standard", ai * 180 / 256, ALIGN_LEFT);
        }
        if (button(ui, l, r, H_USER + i) && i != l->user) {
            l->user = i;
            l->error = false;
            l->tries = 0;
            ui_text_set(&l->pass, "");
        }
    }
    if (max_scroll && c) { /* more above or below */
        if (l->scroll > 0)
            gfx_symbol(c, U(18) + CARD_W / 2 - 8, top - 26, SYM_UP, 16, WHITE(a * 180 / 256));
        if (l->scroll < max_scroll)
            gfx_symbol(c, U(18) + CARD_W / 2 - 8, top + room + 8, SYM_DOWN, 16, WHITE(a * 180 / 256));
    }
}

/* ---- the bar at the bottom: the picture, the name and the password in one piece of glass */

static void bar(struct ui *ui, struct lockscreen *l, int W, int H, int a)
{
    struct canvas *c = a > 0 ? ui->c : NULL;
    const struct user *u = users_get(l->user);
    uint64_t now = hal_ticks_ms();
    bool locked_out = now < l->lockout_until, secret = u && u->has_password;
    int shake = 0;
    if (now < l->shake_until) {
        int left = (int)(l->shake_until - now);
        shake = (left / 40 & 1 ? 10 : -10) * left / 450;
    }
    (void)W;
    struct rect r = {U(281) - BAR_W / 2 + shake, V(266) + (256 - a) * 40 / 256, BAR_W, BAR_H};
    const struct ui_font *f1 = font_px(U(7)), *f2 = font_px(U(8));
    int pic = BAR_H - U(10), tx = r.x + U(34) + pic + U(8), tw = r.x + r.w - U(40) - tx;
    if (c) {
        glass_piece(c, r, BAR_H / 2, l->hot == H_BAR ? 8 : 0);
        int ls = MAX(16, U(11));
        gfx_symbol(c, r.x + U(20) - ls / 2, r.y + BAR_H / 2 - ls / 2, SYM_LOCK, ls, WHITE(a));
        avatar(c, l, l->user, r.x + U(34), r.y + (BAR_H - pic) / 2, pic, a);
        int line = r.y + BAR_H / 2;
        inked(c, (struct rect){tx, line - f1->height - 1, tw, f1->height}, f1, u ? u->full : "",
              a * 150 / 256, ALIGN_LEFT);
        const char *hint = locked_out ? "Locked for now"
                           : !secret  ? (l->login ? "Press Enter to log in" : "Press Enter to unlock")
                                      : "Enter Password";
        bool blink = now / 530 % 2 == 0;
        struct rect fr = {tx, line + 1, tw - (secret && l->pass.len ? U(18) : 0), f2->height};
        if (secret && hal_caps_lock()) {
            gfx_round(c, (struct rect){fr.x, fr.y, 16, 16}, 5, ALPHA(lock_ink(), a * 60 / 256));
            gfx_symbol(c, fr.x, fr.y, SYM_UP, 16, ALPHA(lock_ink(), MIN(a, 255)));
            fr.x += 22;
            fr.w -= 22;
        }
        uint32_t caret = ALPHA(lock_ink(), a * 220 / 256);
        if (!l->pass.len) {
            inked(c, fr, f2, hint, a, ALIGN_LEFT);
            if (blink && secret && !locked_out)
                gfx_fill(c, (struct rect){fr.x - 1, fr.y + 2, 2, fr.h - 4}, caret);
        } else {
            char shown[3 * 64 + 1];
            if (l->reveal) {
                str_copy(shown, l->pass.buf, sizeof(shown));
            } else {
                int n = CLAMP(l->pass.len, 0, 64);
                for (int i = 0; i < n; i++)
                    memcpy(shown + i * 3, "•", 3);
                shown[n * 3] = 0;
            }
            inked(c, fr, f2, shown, a, ALIGN_LEFT);
            if (blink)
                gfx_fill(c,
                         (struct rect){MIN(fr.x + gfx_text_width(f2, shown) + 2, fr.x + fr.w), fr.y + 2, 2,
                                       fr.h - 4},
                         caret);
        }
    }
    int cx = r.x + U(172);
    if (secret && l->pass.len) {
        struct rect eye = {cx - U(22) - 14, r.y + BAR_H / 2 - 14, 28, 28};
        if (c) {
            int ex = eye.x + 14, ey = eye.y + 14;
            uint32_t ink = lock_ink();
            gfx_ring(c, ex, ey, 8, ALPHA(ink, a * (l->reveal || l->hot == H_EYE ? 240 : 160) / 256));
            gfx_circle(c, ex, ey, 3, ALPHA(ink, a * (l->reveal ? 255 : 160) / 256));
            if (!l->reveal)
                gfx_line(c, ex - 8, ey + 8, ex + 8, ey - 8, ALPHA(ink, a * 160 / 256));
        }
        if (button(ui, l, eye, H_EYE))
            l->reveal = !l->reveal;
    }
    struct rect go = {cx - 16, r.y + BAR_H / 2 - 16, 32, 32};
    if (c && !locked_out) {
        if (l->hot == H_SUBMIT)
            gfx_circle(c, cx, r.y + BAR_H / 2, 16, ALPHA(lock_ink(), a * 40 / 256));
        int cs = MAX(16, U(10));
        gfx_symbol(c, cx - cs / 2, r.y + BAR_H / 2 - cs / 2, SYM_RIGHT, cs, ALPHA(lock_ink(), a * 230 / 256));
    }
    if (button(ui, l, go, H_SUBMIT) && unlock(ui->win, l)) {
        ui->win = NULL;
        return;
    }
    if (ui->e && ui->e->type == EV_MOUSE_MOVE && rect_contains(r, ui->e->x, ui->e->y) && !l->hot_seen)
        l->hot_seen = H_BAR;
    char msg[64] = ""; /* what went wrong, above the bar */
    if (locked_out)
        ksnprintf(msg, sizeof(msg), "Too many attempts. Try again in %u s",
                  (unsigned)((l->lockout_until - now + 999) / 1000));
    else if (l->error)
        ksnprintf(msg, sizeof(msg), "Incorrect password (%d of %d)", MIN(l->tries, TRIES), TRIES);
    else if (secret && hal_caps_lock())
        str_copy(msg, "Caps Lock is on", sizeof(msg));
    if (c && msg[0]) {
        int mw = gfx_text_width(&font_sans, msg) + 32;
        struct rect m = {r.x + r.w / 2 - mw / 2, r.y - 42, mw, 30};
        glass_piece(c, m, 15, 0);
        label(c, m, &font_sans, msg, a, ALIGN_CENTER);
    }
}

static void power_row(struct ui *ui, struct lockscreen *l, int W, int H, int a)
{
    if (!lock_allows("power"))
        return;
    static const enum symbol_id syms[3] = {SYM_MOON, SYM_RESTART, SYM_POWER};
    int first = l->login ? 1 : 0;
    for (int i = 2, k = 0; i >= first; i--, k++) {
        int d = MAX(36, U(22));
        (void)H;
        struct rect b = {W - U(20) - d - k * (d + U(6)), V(266) + BAR_H / 2 - d / 2 + (256 - a) * 30 / 256, d,
                         d};
        if (ui->c && a > 0) {
            glass_piece(ui->c, b, d / 2, l->hot == H_SLEEP + i ? 24 : 0);
            gfx_symbol(ui->c, b.x + d / 2 - 8, b.y + d / 2 - 8, syms[i], 16, WHITE(a));
        }
        if (button(ui, l, b, H_SLEEP + i)) {
            if (i == 0)
                gui_sleep();
            else
                gui_quit(i == 2 ? QUIT_POWEROFF : QUIT_REBOOT);
            ui->win = NULL;
            return;
        }
    }
}

static void key(struct ui *ui, struct lockscreen *l, int key)
{
    struct window *w = ui->win;
    int base = KEY_BASE(key), count = users_count();
    const struct user *u = users_get(l->user);
    if (key == KEY_LANG_SWITCH) {
        if (keymap_multi() && lock_allows("layout")) {
            keymap_next();
            chrome_changed();
        }
        return;
    }
    if (base == KEY_UP || base == KEY_DOWN) { /* another user */
        if (count > 1) {
            l->user = (l->user + (base == KEY_DOWN ? 1 : count - 1)) % count;
            l->error = false;
            l->tries = 0;
            ui_text_set(&l->pass, "");
            l->scroll_to = (l->user - 2) * (CARD_H + 10);
            wm_set_timer(w, 16);
        }
        return;
    }
    if (base == KEY_ENTER || key == '\r') {
        if (unlock(w, l))
            ui->win = NULL;
        return;
    }
    if (base == KEY_ESC) {
        ui_text_set(&l->pass, "");
        l->reveal = false;
        return;
    }
    if (!u || !u->has_password || hal_ticks_ms() < l->lockout_until)
        return;
    l->error = false;
    ui_text_edit(&l->pass, key);
}

/* ---- the editor: the lock screen opened from Settings to arrange its widgets */

static void editor_done(struct window *w, struct lockscreen *l)
{
    widgets_edit(false);
    l->unlocked = true;
    wm_crossfade();
    wm_destroy(w);
}

static void editor_bar(struct ui *ui, struct lockscreen *l, int W, int H)
{
    if (!widgets_editing()) /* the gallery's own Done: back to arranging, not out of the editor */
        widgets_edit_bare(true);
    static const char hint[] = "Drag a widget to move it, its corner to resize it";
    int tw = gfx_text_width(&font_sans, hint), bw = tw + U(24) + 228, bh = 44;
    struct rect r = {(W - bw) / 2, H - bh - U(22), bw, bh};
    if (ui->c) {
        gfx_drop_shadow(ui->c, r, bh / 2, 18, 50, 4);
        gfx_round(ui->c, r, bh / 2, ALPHA(style.menu, 236));
        gfx_round_frame(ui->c, r, bh / 2, style.separator);
        gfx_text_box(ui->c, (struct rect){r.x + U(12), r.y, tw + 4, bh}, &font_sans, hint, style.text,
                     ALIGN_LEFT);
    }
    struct rect add = {r.x + r.w - 220, r.y + 7, 128, bh - 14}, done = {r.x + r.w - 86, r.y + 7, 78, bh - 14};
    if (ui_button(ui, add, "+ Add Widget"))
        widgets_gallery();
    if (ui_button_primary(ui, done, "Done"))
        editor_done(ui->win, l);
}

static void middle(struct canvas *c, struct lockscreen *l, int W, int H)
{
    (void)W;
    int cap = U(76), top = V(66);
    draw_clock(c, l, U(170), top, cap, intro(l, 60));
    int ad = intro(l, 160),
        y = top + cap * 136 / 62 + U(10); /* the clock is 136 tall, the date 12 under it */
    if (ad <= 0)
        return;
    struct rtc_time t;
    time_local(&t);
    int m = CLAMP((int)t.month, 1, 12);
    char date[64];
    ksnprintf(date, sizeof(date), "%s, %u %s", day_names[weekday((int)t.year, m, (int)t.day)], t.day,
              month_names[m - 1]);
    const struct ui_font *fd = font_px(U(12));
    inked(c, (struct rect){U(272) - 250, y + (256 - ad) * 12 / 256, 500, fd->height + 4}, fd, date, ad,
          ALIGN_CENTER);
    y += fd->height + U(4);
    if (lock_message[0]) {
        inked(c, (struct rect){U(272) - 250, y, 500, 22}, &font_sans, lock_message, ad * 220 / 256,
              ALIGN_CENTER);
        y += 26;
    }
    const char *nt, *nx; /* the latest notifications, briefly, under the date */
    uint64_t when;
    int ny = y + U(4), nw = BAR_W;
    for (int i = 0; i < 2 && notify_history(i, &nt, &nx, &when) && ny + 48 < V(266) - 50; i++) {
        struct rect r = {U(281) - nw / 2, ny, nw, 44};
        glass_piece(c, r, 16, 0);
        gfx_icon(c, r.x + 10, r.y + 8, (enum icon_id)notify_history_icon(i), 28);
        inked(c, (struct rect){r.x + 46, r.y + 4, r.w - 56, 18}, &font_bold, nt, ad, ALIGN_LEFT);
        inked(c, (struct rect){r.x + 46, r.y + 22, r.w - 56, 18}, &font_small, nx, ad, ALIGN_LEFT);
        ny += 50;
    }
    (void)H;
}

static void frame(struct ui *ui, void *data)
{
    struct lockscreen *l = data;
    struct window *w = ui->win;
    int W = w->surface.w, H = w->surface.h;
    struct canvas *c = ui->c;
    scr_w = W;
    scr_h = H;
    struct gui_event *e = ui->e;
    uint64_t now = hal_ticks_ms();
    if (e && e->type != EV_TIMER) {
        l->last_input = now;
        if (e->type == EV_MOUSE_MOVE || e->type == EV_MOUSE_DOWN) {
            l->mx = e->x;
            l->my = e->y;
        }
    }
    if (l->asleep) {
        if (c)
            gfx_clear(c, (struct rect){0, 0, W, H}, RGB(0, 0, 0));
        if (e && (e->type == EV_KEY || e->type == EV_MOUSE_DOWN || e->type == EV_MOUSE_MOVE)) {
            ui->consumed = true;
            l->asleep = false;
            l->last_input = now;
            display_screen(true);
            wm_set_cursor_visible(true);
            wm_crossfade();
            wm_invalidate(w);
        }
        return;
    }
    if (e && e->type == EV_TIMER) {
        if (l->scroll != l->scroll_to) {
            int d = l->scroll_to - l->scroll;
            l->scroll += d / 4 ? d / 4 : d;
        }
        if (!l->login && !l->editor && !widgets_editing() && now - l->last_input > SCREEN_OFF_MS &&
            !(media_track() && media_track()->playing)) {
            l->asleep = true;
            wm_set_cursor_visible(false);
            display_screen(false);
        }
        wm_set_timer(w, animating(l) ? 16 : 500);
    }
    l->hot_seen = H_NONE;
    if (c) {
        const struct canvas *wp = desktop_wallpaper(0);
        if (wp && wp->px) {
            gfx_scale(c, (struct rect){0, 0, W, H}, wp, 255);
            if (!l->luma_known) { /* how light the wallpaper is, where the text goes */
                unsigned sum = 0, n = 0;
                for (int y = H / 4; y < H; y += 7)
                    for (int x = W / 4; x < W; x += 11, n++) {
                        uint32_t p = c->px[y * c->stride + x];
                        sum += ((p >> 16 & 0xff) * 77 + (p >> 8 & 0xff) * 151 + (p & 0xff) * 28) >> 8;
                    }
                light_wallpaper = n && sum / n > 130;
                l->luma_known = true;
            }
        } else
            gfx_clear(c, (struct rect){0, 0, W, H}, RGB(40, 44, 70));
        middle(c, l, W, H);
    }
    int a = intro(l, 0);
    status(ui, l, a);
    if (!ui->win)
        return;
    users_list(ui, l, H, a);
    if (c)
        widgets_paint_lock(c);
    if (l->editor) {
        editor_bar(ui, l, W, H);
        if (!ui->win)
            return;
    } else {
        bar(ui, l, W, H, intro(l, 220));
        if (!ui->win)
            return;
        power_row(ui, l, W, H, intro(l, 260));
        if (!ui->win)
            return;
    }
    if (e && e->type == EV_MOUSE_MOVE && l->hot_seen != l->hot) {
        l->hot = l->hot_seen;
        wm_invalidate(w);
    }
    if (ui->consumed)
        return;
    /* the widgets: used here; arranged only from Settings (Lock Screen > Edit Widgets), where this screen
       opens as an editor that works as the desktop's: drag to move, a corner to resize, + for more */
    if (e && (e->type == EV_MOUSE_DOWN || e->type == EV_MOUSE_UP)) {
        if (widgets_mouse(e->x, e->y, e->button, e->type == EV_MOUSE_DOWN, e->clicks)) {
            ui->consumed = true;
            wm_set_timer(w, 16);
            return;
        }
    }
    if (e && e->type == EV_MOUSE_MOVE)
        widgets_hover(e->x, e->y);
    int k = ui_key(ui);
    if (k == KEY_NONE)
        return;
    ui->consumed = true;
    if (l->editor) {
        if (KEY_BASE(k) == KEY_ESC || k == KEY_ENTER)
            editor_done(w, l);
        return;
    }
    key(ui, l, k);
}

static void paint(struct window *w, struct canvas *c)
{
    struct lockscreen *l = w->data;
    ui_run(w, &l->st, c, NULL, frame, l);
}

static void event(struct window *w, struct gui_event *e)
{
    struct lockscreen *l = w->data;
    ui_run(w, &l->st, NULL, e, frame, l);
}

static void show(bool login);

/* A lock screen closed any other way than by signing in (it failed and the desktop closed it) opens again:
   the desktop behind it stays locked. */
static void destroy(struct window *w)
{
    struct lockscreen *l = w->data;
    bool again = !l->unlocked && !gui_quitting(), login = l->login;
    for (int i = 0; i < MAX_PICS; i++)
        canvas_free(&l->pics[i]);
    kfree(l->clock.d);
    memset(&l->pass, 0, sizeof(l->pass));
    kfree(l);
    if (lock_win == w)
        lock_win = NULL;
    widgets_lock_board(false);
    wm_set_cursor_visible(true);
    display_screen(true);
    chrome_changed();
    if (again)
        show(login);
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void show(bool login)
{
    if (lock_win)
        return;
    wm_close_popups();
    struct lockscreen *l = kzalloc(sizeof(*l));
    if (!l)
        return;
    l->login = login;
    const struct user *me = user_current();
    for (int i = 0; i < users_count(); i++)
        if (users_get(i) == me)
            l->user = i;
    l->last_input = l->opened = hal_ticks_ms();
    l->scroll = l->scroll_to = MAX(0, (l->user - 2) * (CARD_H + 10));
    wm_crossfade();
    struct rect s = wm_screen_rect(0);
    lock_win = wm_popup(s.x, s.y, s.w, s.h, &ops, l, NULL);
    if (!lock_win) {
        kfree(l);
        return;
    }
    lock_win->flags &= ~WIN_POPUP;
    lock_win->flags |= WIN_OVERLAY | WIN_NOSHADOW;
    if (lock_win->glass) {
        glass_unregister(lock_win->glass);
        kfree(lock_win->glass);
        lock_win->glass = NULL;
    }
    lock_win->radius = 0;
    wm_move(lock_win, s.x, s.y);
    widgets_lock_board(true);
    wm_set_timer(lock_win, 16);
}

void gui_lock(void)
{
    show(false);
}

/* Settings > Lock Screen > Edit Widgets: the lock screen as an editor, its widgets in edit mode at once */
void gui_lock_edit(void)
{
    show(false);
    if (!lock_win)
        return;
    struct lockscreen *l = lock_win->data;
    l->editor = true;
    widgets_edit_bare(true);
    wm_invalidate(lock_win);
}

/* Sleep: behind the lock screen, in S3 when the machine can (the whole screen is drawn again on waking);
   otherwise the screen goes off and the lock screen waits for a key or the mouse, which is all the sleep
   there is */
void gui_sleep(void)
{
    gui_lock();
    if (!lock_win)
        return;
    struct lockscreen *l = lock_win->data;
    if (hal_suspend() == 0) {
        display_screen(true);
        l->last_input = hal_ticks_ms();
        wm_damage_all();
        return;
    }
    l->asleep = true;
    wm_set_cursor_visible(false);
    display_screen(false);
    wm_invalidate(lock_win);
}

void gui_login(void)
{
    show(true);
}

#endif
