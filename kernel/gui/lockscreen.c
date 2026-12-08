#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/net.h>
#include <synth/power.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/users.h>

#include "internal.h"

#ifdef __x86_64__ /* the 32-bit kernel keeps the simpler lock screen in lock.c */

/* The lock screen in two steps, as on a phone: first the wallpaper itself with a large clock, the
   notifications and what is playing; a key, a click or the wheel blurs it and brings up the sign-in, which
   goes back after a while without input. Five wrong passwords in a row lock the field for 30 seconds, again
   after each further miss. */

#define AVATAR 96
#define SMALL 44
#define FIELD_W 264
#define FIELD_H 36
#define BLUR_MS 280
#define AUTH_IDLE_MS 20000
#define SCREEN_OFF_MS 120000
#define TRIES 5
#define LOCKOUT_MS 30000
#define WHITE(a) ALPHA(0xffffffffu, MIN((a), 255))

enum hot_id {
    H_NONE,
    H_SLEEP,
    H_RESTART,
    H_OFF,
    H_SUBMIT,
    H_EYE,
    H_SWITCH,
    H_CANCEL,
    H_LAYOUT,
    H_MEDIA = 100,
    H_USER = 200
};

struct lockscreen {
    struct ui_state st;
    struct ui_text pass;
    int user, tries;
    bool choosing, login, error, asleep, auth, reveal, unlocked;
    int hot, hot_seen, mx, my;
    int blur_from, blur_to;
    uint64_t blur_at, shake_until, lockout_until, last_input;
    struct canvas backdrop;
};

static struct window *lock_win;
static char lock_message[96];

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
    return 0;
}

static const struct setting s_message = {"lockmessage", "text",
                                         "a line shown on the lock screen (a name, a phone "
                                         "number to call if found)",
                                         get_message, set_message};
SETTING(s_message);

bool gui_locked(void)
{
    return lock_win != NULL || gui_setup_active();
}

static int weekday(int y, int m, int d)
{
    static const int t[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3)
        y--;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

/* 0 = the sharp wallpaper, 256 = blurred under the sign-in; eased */
static int blur_level(struct lockscreen *l)
{
    uint64_t dt = hal_ticks_ms() - l->blur_at;
    if (dt >= BLUR_MS)
        return l->blur_to;
    int t = (int)(dt * 256 / BLUR_MS), e = 256 - (256 - t) * (256 - t) / 256;
    return l->blur_from + (l->blur_to - l->blur_from) * e / 256;
}

static void set_auth(struct window *w, struct lockscreen *l, bool on)
{
    if (l->auth == on)
        return;
    l->blur_from = blur_level(l);
    l->blur_to = on ? 256 : 0;
    l->blur_at = hal_ticks_ms();
    l->auth = on;
    l->reveal = false;
    if (!on) {
        ui_text_set(&l->pass, "");
        l->error = false;
        l->choosing = l->login && users_count() > 1;
    }
    wm_set_timer(w, 16);
    wm_invalidate(w);
}

static bool animating(struct lockscreen *l)
{
    return hal_ticks_ms() - l->blur_at < BLUR_MS || hal_ticks_ms() < l->shake_until;
}

/* a button: hovered on paint, pressed on an event */
static bool button(struct ui *ui, struct lockscreen *l, struct rect r, int id)
{
    if (!ui->e)
        return false;
    if (ui->e->type == EV_MOUSE_MOVE && rect_contains(r, ui->e->x, ui->e->y))
        l->hot_seen = id;
    if (ui->e->type == EV_MOUSE_DOWN && rect_contains(r, ui->e->x, ui->e->y) && !ui->consumed) {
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

static void ago(uint64_t when, char *buf, size_t cap)
{
    uint64_t sec = (hal_ticks_ms() - when) / 1000;
    if (sec < 60)
        str_copy(buf, "now", cap);
    else if (sec < 3600)
        ksnprintf(buf, cap, "%um ago", (unsigned)(sec / 60));
    else
        ksnprintf(buf, cap, "%uh ago", (unsigned)(sec / 3600));
}

/* text in up to two lines, broken at a space */
static void two_lines(struct canvas *c, struct rect r, const char *text, uint32_t color)
{
    int n = (int)strlen(text), cut = n;
    if (gfx_text_width(&font_sans, text) > r.w) {
        char tmp[256];
        cut = 0;
        for (int i = 1; i <= n && i < (int)sizeof(tmp); i++)
            if (text[i] == ' ' || text[i] == 0) {
                memcpy(tmp, text, (size_t)i);
                tmp[i] = 0;
                if (gfx_text_width(&font_sans, tmp) > r.w)
                    break;
                cut = i;
            }
        if (!cut)
            cut = n;
    }
    char line[256];
    str_copy(line, text, (size_t)MIN(cut + 1, (int)sizeof(line)));
    gfx_text_box(c, (struct rect){r.x, r.y, r.w, 18}, &font_sans, line, color, ALIGN_LEFT);
    if (cut < n)
        gfx_text_box(c, (struct rect){r.x, r.y + 18, r.w, 18}, &font_sans, text + cut + 1, color, ALIGN_LEFT);
}

static void card(struct canvas *c, struct rect r, int a)
{
    gfx_round(c, r, 20, WHITE(34 * a / 256));
    gfx_round_frame(c, r, 20, WHITE(36 * a / 256));
}

/* Top right: the keyboard layout (a click switches it), the battery and the network. */
static void status(struct ui *ui, struct lockscreen *l, int W)
{
    struct canvas *c = ui->c;
    int x = W - 20;
    if (c)
        gfx_symbol(c, x - 16, 12, net_enabled() ? SYM_WIFI : SYM_WIFI_OFF, 16, WHITE(225));
    x -= 28;
    bool charging = false;
    int minutes;
    int pct = power_battery_percent(&charging, &minutes);
    if (pct >= 0) {
        char t[8];
        ksnprintf(t, sizeof(t), "%d%%", pct);
        int tw = gfx_text_width(&font_small, t);
        if (c) {
            struct rect b = {x - 26, 14, 22, 11};
            gfx_round_frame(c, b, 3, WHITE(200));
            gfx_round(c, (struct rect){b.x + 2, b.y + 2, (b.w - 4) * CLAMP(pct, 0, 100) / 100, b.h - 4}, 1,
                      pct <= 15 && !charging ? RGB(255, 80, 70) : WHITE(230));
            gfx_fill(c, (struct rect){b.x + b.w, b.y + 3, 2, 5}, WHITE(200));
            gfx_text_box(c, (struct rect){x - 30 - tw - 6, 10, tw + 4, 20}, &font_small, t, WHITE(225),
                         ALIGN_RIGHT);
        }
        x -= 30 + tw + 16;
    }
    const char *title = NULL;
    const char *code = keymap_layout_name(keymap_active(), &title);
    if (code) {
        char up[8];
        int n = 0;
        for (; code[n] && n < 7; n++)
            up[n] = (char)(code[n] >= 'a' && code[n] <= 'z' ? code[n] - 32 : code[n]);
        up[n] = 0;
        int tw = gfx_text_width(&font_bold, up) + 14;
        struct rect r = {x - tw, 10, tw, 21};
        if (c) {
            gfx_round(c, r, 7, WHITE(l->hot == H_LAYOUT ? 70 : 40));
            gfx_text_box(c, r, &font_small, up, WHITE(235), ALIGN_CENTER);
        }
        if (keymap_multi() && button(ui, l, r, H_LAYOUT)) {
            keymap_next();
            chrome_changed();
        }
    }
}

/* the notifications of this session as cards under the clock; returns the height used */
static int notes(struct canvas *c, int W, int y, int max_h, int a)
{
    int card_w = MIN(400, W - 48), x = (W - card_w) / 2, used = 0, shown = 0, total = 0;
    const char *title, *text;
    uint64_t when;
    while (notify_history(total, &title, &text, &when))
        total++;
    for (int i = 0; i < total && shown < 3; i++) {
        if (used + 82 > max_h)
            break;
        notify_history(i, &title, &text, &when);
        bool two = gfx_text_width(&font_sans, text) > card_w - 70;
        struct rect r = {x, y + used, card_w, two ? 74 : 58};
        if (c && a > 0) {
            card(c, r, a);
            char t[16];
            ago(when, t, sizeof(t));
            int tw = gfx_text_width(&font_small, t);
            gfx_icon(c, r.x + 12, r.y + 13, (enum icon_id)notify_history_icon(i), 32);
            gfx_text_box(c, (struct rect){r.x + 54, r.y + 9, r.w - tw - 80, 18}, &font_bold, title,
                         WHITE(a * 255 / 256), ALIGN_LEFT);
            gfx_text_box(c, (struct rect){r.x + r.w - tw - 16, r.y + 9, tw, 18}, &font_small, t,
                         WHITE(a * 170 / 256), ALIGN_RIGHT);
            two_lines(c, (struct rect){r.x + 54, r.y + 30, r.w - 70, 36}, text, WHITE(a * 215 / 256));
        }
        used += r.h + 8;
        shown++;
    }
    if (total > shown && used + 20 <= max_h) {
        char more[48];
        ksnprintf(more, sizeof(more), "%d more notification%s", total - shown, total - shown == 1 ? "" : "s");
        if (c && a > 0)
            gfx_text_box(c, (struct rect){0, y + used, W, 18}, &font_small, more, WHITE(a * 170 / 256),
                         ALIGN_CENTER);
        used += 24;
    }
    return used;
}

static bool playing(void)
{
    const struct media_track *t = media_track();
    return t && t->title && (t->playing || t->position_ms > 0);
}

/* what is playing, with its three buttons, which work without unlocking */
static void now_playing(struct ui *ui, struct lockscreen *l, int W, int y, int a)
{
    const struct media_track *t = media_track();
    if (!playing())
        return;
    int card_w = MIN(400, W - 48), x = (W - card_w) / 2;
    struct rect r = {x, y, card_w, 68};
    struct canvas *c = a > 0 ? ui->c : NULL;
    if (c) {
        card(c, r, a);
        gfx_round(c, (struct rect){r.x + 12, r.y + 12, 44, 44}, 10, WHITE(a * 40 / 256));
        gfx_symbol(c, r.x + 24, r.y + 24, SYM_MUSIC, 20, WHITE(a * 230 / 256));
        gfx_text_box(c, (struct rect){r.x + 66, r.y + 13, r.w - 200, 18}, &font_bold, t->title, WHITE(a),
                     ALIGN_LEFT);
        gfx_text_box(c, (struct rect){r.x + 66, r.y + 34, r.w - 200, 18}, &font_sans,
                     t->artist ? t->artist : "", WHITE(a * 190 / 256), ALIGN_LEFT);
        if (t->length_ms > 0) {
            struct rect bar = {r.x + 66, r.y + r.h - 9, r.w - 82, 3};
            gfx_round(c, bar, 1, WHITE(a * 50 / 256));
            gfx_round(c,
                      (struct rect){bar.x, bar.y,
                                    bar.w * CLAMP(t->position_ms, 0, t->length_ms) / t->length_ms, bar.h},
                      1, WHITE(a * 210 / 256));
        }
    }
    static const enum symbol_id syms[3] = {SYM_PREV, SYM_PLAY, SYM_NEXT};
    for (int i = 0; i < 3; i++) {
        struct rect b = {r.x + r.w - 128 + i * 40, r.y + 16, 32, 32};
        if (c) {
            if (l->hot == H_MEDIA + i || rect_contains(b, l->mx, l->my))
                gfx_circle(c, b.x + 16, b.y + 16, 16, WHITE(a * 40 / 256));
            gfx_symbol(c, b.x + 6, b.y + 6, i == 1 && t->playing ? SYM_PAUSE : syms[i], 20, WHITE(a));
        }
        if (a > 128 && button(ui, l, b, H_MEDIA + i)) {
            if (i == 0)
                media_prev();
            else if (i == 1)
                media_toggle();
            else
                media_next();
        }
    }
}

static void round_button(struct ui *ui, struct lockscreen *l, struct rect b, int id, enum symbol_id sym,
                         const char *label, int a)
{
    if (ui->c && a > 0) {
        bool hot = l->hot == id;
        gfx_circle(ui->c, b.x + b.w / 2, b.y + 18, 18, WHITE(a * (hot ? 90 : 46) / 256));
        gfx_symbol(ui->c, b.x + b.w / 2 - 9, b.y + 9, sym, 18, WHITE(a));
        gfx_text_box(ui->c, (struct rect){b.x - 10, b.y + 42, b.w + 20, 16}, &font_small, label,
                     WHITE(a * 210 / 256), ALIGN_CENTER);
    }
}

static void power_row(struct ui *ui, struct lockscreen *l, int W, int H, int a)
{
    static const char *const labels[3] = {"Sleep", "Restart", "Shut Down"};
    static const enum symbol_id syms[3] = {SYM_MOON, SYM_RESTART, SYM_POWER};
    int first = l->login ? 1 : 0, n = 3 - first;
    for (int i = first; i < 3; i++) {
        struct rect b = {W / 2 - n * 50 + (i - first) * 100 + 14, H - 78, 72, 62};
        round_button(ui, l, b, H_SLEEP + i, syms[i], labels[i], a);
        if (a > 128 && button(ui, l, b, H_SLEEP + i)) {
            if (i == 0)
                gui_sleep();
            else
                gui_quit(i == 2 ? QUIT_POWEROFF : QUIT_REBOOT);
            ui->win = NULL;
            return;
        }
    }
}

static void avatar(struct canvas *c, int cx, int y, int size, int a)
{
    gfx_circle(c, cx, y + size / 2, size / 2 + 3, WHITE(a * 60 / 256));
    gfx_icon(c, cx - size / 2, y, ICON_USER, size);
}

static void field(struct ui *ui, struct lockscreen *l, const struct user *u, struct rect f, int a)
{
    struct canvas *c = ui->c;
    uint64_t now = hal_ticks_ms();
    bool locked_out = now < l->lockout_until;
    bool secret = u && u->has_password;
    if (c) {
        gfx_round(c, f, FIELD_H / 2, WHITE(a * (locked_out ? 24 : 46) / 256));
        gfx_round_frame(c, f, FIELD_H / 2, WHITE(a * 80 / 256));
        bool blink = now / 530 % 2 == 0;
        int left = f.x + 16;
        if (secret && hal_caps_lock()) { /* Caps Lock: a small arrow at the start of the field */
            gfx_round(c, (struct rect){f.x + 8, f.y + 8, 20, 20}, 5, WHITE(a * 60 / 256));
            gfx_symbol(c, f.x + 10, f.y + 10, SYM_UP, 16, WHITE(a));
            left = f.x + 36;
        }
        if (!l->pass.len) {
            const char *hint = locked_out ? "Locked"
                               : !secret  ? (l->login ? "Press Enter to log in" : "Press Enter to unlock")
                                          : "Enter Password";
            gfx_text_box(c, rect_inset(f, 4), &font_sans, hint, WHITE(a * 150 / 256), ALIGN_CENTER);
            if (blink && secret && !locked_out) {
                int tw = gfx_text_width(&font_sans, hint);
                gfx_fill(c, (struct rect){f.x + (f.w - tw) / 2 - 5, f.y + 9, 2, f.h - 18},
                         WHITE(a * 220 / 256));
            }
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
            struct rect tr = {left, f.y, f.x + f.w - 76 - left, f.h};
            gfx_text_box(c, tr, l->reveal ? &font_sans : &font_bold, shown, WHITE(a), ALIGN_LEFT);
            if (blink)
                gfx_fill(
                    c,
                    (struct rect){MIN(tr.x + gfx_text_width(l->reveal ? &font_sans : &font_bold, shown) + 2,
                                      tr.x + tr.w),
                                  f.y + 9, 2, f.h - 18},
                    WHITE(a * 220 / 256));
        }
    }
    if (secret && l->pass.len) { /* show the password while it is typed */
        struct rect eye = {f.x + f.w - 66, f.y + 4, 28, 28};
        if (c) {
            int cx = eye.x + 14, cy = eye.y + 14;
            gfx_ring(c, cx, cy, 8, WHITE(a * (l->reveal || l->hot == H_EYE ? 230 : 150) / 256));
            gfx_circle(c, cx, cy, 3, WHITE(a * (l->reveal ? 255 : 150) / 256));
            if (!l->reveal)
                gfx_line(c, cx - 8, cy + 8, cx + 8, cy - 8, WHITE(a * 150 / 256));
        }
        if (button(ui, l, eye, H_EYE))
            l->reveal = !l->reveal;
    }
    struct rect go = {f.x + f.w - 34, f.y + 4, 28, 28};
    if (c && (l->pass.len || !secret) && !locked_out) {
        gfx_circle(c, go.x + 14, go.y + 14, 13, WHITE(a * (l->hot == H_SUBMIT ? 110 : 70) / 256));
        gfx_symbol(c, go.x + 6, go.y + 6, SYM_RIGHT, 16, WHITE(a));
    }
    if (button(ui, l, go, H_SUBMIT) && unlock(ui->win, l))
        ui->win = NULL;
}

static void sign_in(struct ui *ui, struct lockscreen *l, int W, int y, int a)
{
    struct canvas *c = ui->c;
    int count = users_count(), cx = W / 2;
    if (l->choosing) {
        int slot = 140, x0 = (W - count * slot) / 2;
        for (int i = 0; i < count; i++) {
            struct rect s = {x0 + i * slot, y, slot, AVATAR + 44};
            const struct user *u = users_get(i);
            if (c) {
                if (l->hot == H_USER + i || i == l->user)
                    gfx_round(c, rect_inset(s, 6), 20, WHITE(a * (l->hot == H_USER + i ? 34 : 18) / 256));
                avatar(c, s.x + s.w / 2, s.y + 8, AVATAR - 16, a);
                gfx_text_box(c, (struct rect){s.x, s.y + AVATAR + 4, s.w, 20}, &font_bold, u->full, WHITE(a),
                             ALIGN_CENTER);
            }
            if (button(ui, l, s, H_USER + i)) {
                l->user = i;
                l->choosing = false;
                l->error = false;
                return;
            }
        }
        return;
    }
    const struct user *u = users_get(l->user);
    if (c && u) {
        avatar(c, cx, y, AVATAR, a);
        gfx_text_box(c, (struct rect){0, y + AVATAR + 14, W, 28}, &font_title, u->full, WHITE(a),
                     ALIGN_CENTER);
    }
    int shake = 0;
    uint64_t now = hal_ticks_ms();
    if (now < l->shake_until) {
        int left = (int)(l->shake_until - now);
        shake = (left / 40 & 1 ? 10 : -10) * left / 450;
    }
    struct rect f = {cx - FIELD_W / 2 + shake, y + AVATAR + 54, FIELD_W, FIELD_H};
    field(ui, l, u, f, a);
    if (!ui->win)
        return;
    char msg[64] = "";
    if (now < l->lockout_until)
        ksnprintf(msg, sizeof(msg), "Too many attempts. Try again in %u s",
                  (unsigned)((l->lockout_until - now + 999) / 1000));
    else if (l->error)
        ksnprintf(msg, sizeof(msg), "Incorrect password (%d of %d)", MIN(l->tries, TRIES), TRIES);
    else if (u && u->has_password && hal_caps_lock())
        str_copy(msg, "Caps Lock is on", sizeof(msg));
    if (c && msg[0])
        gfx_text_box(c, (struct rect){0, f.y + FIELD_H + 10, W, 20}, &font_sans, msg, WHITE(a * 225 / 256),
                     ALIGN_CENTER);
    /* Switch User and Cancel */
    int ly = f.y + FIELD_H + 40;
    const char *l1 = count > 1 ? (l->login ? "Other Users" : "Switch User") : NULL;
    const char *l2 = l->login ? NULL : "Cancel";
    int w1 = l1 ? gfx_text_width(&font_sans, l1) + 24 : 0, w2 = l2 ? gfx_text_width(&font_sans, l2) + 24 : 0;
    int x = cx - (w1 + w2 + (l1 && l2 ? 12 : 0)) / 2;
    if (l1) {
        struct rect r = {x, ly, w1, 26};
        if (c) {
            gfx_round(c, r, 13, WHITE(a * (l->hot == H_SWITCH ? 60 : 30) / 256));
            gfx_text_box(c, r, &font_sans, l1, WHITE(a * 220 / 256), ALIGN_CENTER);
        }
        if (button(ui, l, r, H_SWITCH)) {
            l->choosing = true;
            ui_text_set(&l->pass, "");
        }
        x += w1 + 12;
    }
    if (l2) {
        struct rect r = {x, ly, w2, 26};
        if (c) {
            gfx_round(c, r, 13, WHITE(a * (l->hot == H_CANCEL ? 60 : 30) / 256));
            gfx_text_box(c, r, &font_sans, l2, WHITE(a * 220 / 256), ALIGN_CENTER);
        }
        if (button(ui, l, r, H_CANCEL))
            set_auth(ui->win, l, false);
    }
}

static void key(struct ui *ui, struct lockscreen *l, int key)
{
    struct window *w = ui->win;
    int base = KEY_BASE(key), count = users_count();
    const struct user *u = users_get(l->user);
    if (key == KEY_LANG_SWITCH) {
        if (keymap_multi()) {
            keymap_next();
            chrome_changed();
        }
        return;
    }
    if (!l->auth) { /* the first key wakes the sign-in; a letter is already part of the password */
        set_auth(w, l, true);
        if (key < 0x20 || key >= 0x100 || l->choosing)
            return;
    }
    if (l->choosing) {
        if (base == KEY_RIGHT)
            l->user = (l->user + 1) % count;
        else if (base == KEY_LEFT)
            l->user = (l->user + count - 1) % count;
        else if (base == KEY_ENTER || key == '\r')
            l->choosing = false;
        else if (base == KEY_ESC && !l->login)
            set_auth(w, l, false);
        return;
    }
    if (base == KEY_ENTER || key == '\r') {
        if (unlock(w, l))
            ui->win = NULL;
        return;
    }
    if (base == KEY_ESC) {
        if (l->pass.len)
            ui_text_set(&l->pass, "");
        else if (count > 1 && l->login)
            l->choosing = true;
        else if (!l->login)
            set_auth(w, l, false);
        return;
    }
    if (!u || !u->has_password || hal_ticks_ms() < l->lockout_until)
        return;
    l->error = false;
    ui_text_edit(&l->pass, key);
}

static void frame(struct ui *ui, void *data)
{
    struct lockscreen *l = data;
    struct window *w = ui->win;
    int W = w->surface.w, H = w->surface.h;
    struct canvas *c = ui->c;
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
            display_screen(true);
            wm_set_cursor_visible(true);
            wm_crossfade();
            wm_invalidate(w);
        }
        return;
    }
    if (e && e->type == EV_TIMER) { /* back to the clock, then the screen off */
        if (l->auth && !l->pass.len && !l->login && now - l->last_input > AUTH_IDLE_MS)
            set_auth(w, l, false);
        else if (!l->auth && !l->login && !playing() && now - l->last_input > SCREEN_OFF_MS) {
            l->asleep = true;
            wm_set_cursor_visible(false);
            display_screen(false);
        }
        if (!animating(l))
            wm_set_timer(w, 500);
    }
    l->hot_seen = H_NONE;
    int blur = blur_level(l), clear = 256 - blur;
    if (c) {
        const struct canvas *wp = desktop_wallpaper(0);
        if (blur < 256 && wp && wp->px)
            gfx_scale(c, (struct rect){0, 0, W, H}, wp, 255);
        else if (!l->backdrop.px)
            gfx_clear(c, (struct rect){0, 0, W, H}, RGB(30, 30, 40));
        if (l->backdrop.px && blur > 0)
            gfx_scale(c, (struct rect){0, 0, W, H}, &l->backdrop,
                      blur >= 256 || !wp ? 255 : blur * 255 / 256);
        gfx_fill(c, (struct rect){0, 0, W, H}, ALPHA(0, 16 + blur * 34 / 256));
        gfx_gradient(c, (struct rect){0, 0, W, H / 3}, ALPHA(0, 70), ALPHA(0, 0));
        gfx_gradient(c, (struct rect){0, H * 2 / 3, W, H - H * 2 / 3}, ALPHA(0, 0), ALPHA(0, 100));
    }
    status(ui, l, W);
    /* the date and a large clock, which moves up a little under the sign-in */
    int top = MAX(40, H / 12) - blur * 16 / 256;
    if (c) {
        struct rtc_time t;
        time_local(&t);
        int m = CLAMP((int)t.month, 1, 12);
        char date[64], clock[16];
        ksnprintf(date, sizeof(date), "%s, %u %s", day_names[weekday((int)t.year, m, (int)t.day)], t.day,
                  month_names[m - 1]);
        gui_clock_time(&t, clock, sizeof(clock), false, false);
        gfx_text_box(c, (struct rect){0, top, W, 30}, &font_title, date, WHITE(220), ALIGN_CENTER);
        gfx_text_box(c, (struct rect){0, top + 28, W, font_clock.height}, &font_clock, clock, WHITE(240),
                     ALIGN_CENTER);
    }
    int y = top + 28 + font_clock.height + 20;
    if (lock_message[0]) {
        if (c)
            gfx_text_box(c, (struct rect){24, y, W - 48, 20}, &font_bold, lock_message, WHITE(220),
                         ALIGN_CENTER);
        y += 32;
    }
    /* the clock screen: notifications and music; they fade out under the sign-in */
    int block = AVATAR + 54 + FIELD_H + 72;
    int auth_y = MAX(y, H - 96 - block);
    int room = H - 120 - y - (playing() ? 84 : 0);
    int used = notes(clear > 0 ? c : NULL, W, y, room, clear);
    now_playing(ui, l, W, y + used, l->auth ? 0 : clear);
    if (!ui->win)
        return;
    if (clear > 0 && c) { /* the user and a hint at the bottom */
        const struct user *u = users_get(l->user);
        int by = H - 104 + blur * 30 / 256;
        if (u) {
            avatar(c, W / 2, by, SMALL, clear);
            gfx_text_box(c, (struct rect){0, by + SMALL + 8, W, 20}, &font_bold, u->full, WHITE(clear),
                         ALIGN_CENTER);
        }
        gfx_text_box(c, (struct rect){0, by + SMALL + 30, W, 18}, &font_small,
                     l->login ? "Press any key or click to log in" : "Press any key or click to unlock",
                     WHITE(clear * 170 / 256), ALIGN_CENTER);
    }
    if (blur > 0) {
        sign_in(ui, l, W, auth_y + (256 - blur) * 40 / 256, blur);
        if (!ui->win)
            return;
        power_row(ui, l, W, H, blur);
        if (!ui->win)
            return;
    }
    if (e && e->type == EV_MOUSE_MOVE && l->hot_seen != l->hot) {
        l->hot = l->hot_seen;
        wm_invalidate(w);
    }
    if (ui->consumed)
        return;
    if (e && (e->type == EV_MOUSE_DOWN || e->type == EV_WHEEL) && !l->auth) {
        ui->consumed = true;
        set_auth(w, l, true);
        return;
    }
    int k = ui_key(ui);
    if (k == KEY_NONE)
        return;
    ui->consumed = true;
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
    canvas_free(&l->backdrop);
    memset(&l->pass, 0, sizeof(l->pass));
    kfree(l);
    if (lock_win == w)
        lock_win = NULL;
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
    l->choosing = login && users_count() > 1;
    l->last_input = l->blur_at = hal_ticks_ms();
    if (login) /* at login straight to the sign-in */
        l->auth = true, l->blur_from = l->blur_to = 256;
    gui_blurred_wallpaper(&l->backdrop);
    wm_crossfade();
    struct rect s = wm_screen_rect(0);
    lock_win = wm_popup(s.x, s.y, s.w, s.h, &ops, l, NULL);
    if (!lock_win) {
        canvas_free(&l->backdrop);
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
    wm_set_timer(lock_win, 500);
}

void gui_lock(void)
{
    show(false);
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
