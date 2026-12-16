#include <synth/appperm.h>
#include <synth/bundle.h>
#include <synth/codepage.h>
#include <synth/config.h>
#include <synth/console.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/http.h>
#include <synth/net.h>
#include <synth/path.h>
#include <synth/recovery.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/theme.h>
#include <synth/time.h>
#include <synth/tls.h>
#include <synth/users.h>
#include <synth/vfs.h>
#include <synth/winshell.h>

#include <synth/keys.h>
#include <synth/module.h>

#include <synth/vpn.h>
#include <synth/wifi.h>
#include <synth/block.h>

#include "../internal.h"

/* System Settings: a sidebar of panes and, on the right, groups of rows - a label (and a line of explanation) on the
   left, the control on the right. Each pane is drawn twice per frame: a measuring pass finds how tall its groups are
   (and, while searching, which rows match), then the real pass draws them and handles the input. */

#define SIDEBAR_W 236
#define SIDE_ROW 26
#define ROW 40
#define ROW_DESC 54
#define GAP 24
#define SECTIONS 32
#define HISTORY 16
#define WALLS 11
#define LOOK_W 140
#define LOOK_H 88
#define THUMB_W 124
#define THUMB_H 78

struct settings;

struct page {
    struct ui *ui;
    struct settings *s;
    int x, y, w;
    bool measure;
    const char *query;
    int hits;
    int sec, rows, sec_y;
    int *sec_h, *sec_rows;
    const char *thumb, *thumb_before; /* the next row starts with a picture of what this setting does */
};

typedef void (*pane_fn)(struct page *p);

enum pane {
    P_NETWORK,
    P_SOUND,
    P_GENERAL,
    P_ACCESS,
    P_APPEARANCE,
    P_DOCK,
    P_DISPLAYS,
    P_LOCK,
    P_PRIVACY,
    P_USERS,
    P_DEVICES,
    P_LANGUAGE,
    P_APPS,
    P_ABOUT,
    P_STORAGE,
    P_DATETIME,
    P_UPDATE,
    P_KEYBOARD,
    P_MOUSE,
    P_TERMINAL,
    P_SCREENSHOT,
    P_AI,
    P_BATTERY,
    P_COUNT,
};

static void pane_network(struct page *p);
static void pane_sound(struct page *p);
static void pane_general(struct page *p);
static void pane_access(struct page *p);
static void pane_appearance(struct page *p);
static void pane_dock(struct page *p);
static void pane_displays(struct page *p);
static void pane_lock(struct page *p);
static void pane_privacy(struct page *p);
static void pane_users(struct page *p);
static void pane_devices(struct page *p);
static void pane_language(struct page *p);
static void pane_keyboard(struct page *p);
static void pane_mouse(struct page *p);
static void pane_apps(struct page *p);
static void pane_terminal(struct page *p);
static void pane_screenshot(struct page *p);
static void pane_ai(struct page *p);
static void pane_battery(struct page *p);
static void pane_about(struct page *p);
static void pane_storage(struct page *p);
static void pane_datetime(struct page *p);
static void pane_update(struct page *p);
static void browser_popup(struct page *p);
static void wallpaper_sections(struct page *p);
#ifdef __x86_64__
static void sharing_section(struct page *p);
#endif

/* Every setting has one home, the way macOS and Windows arrange them; other panes only link to it. */
static const struct {
    const char *name;
    const char *key;
    enum symbol_id sym;
    uint32_t color;
    int group;
    int parent;
    pane_fn fn;
} panes[P_COUNT] = {
    {"Network", "network", SYM_WIFI, RGB(28, 118, 240), 0, -1, pane_network},
    {"Sound & Notifications", "sound", SYM_VOLUME, RGB(240, 64, 88), 1, -1, pane_sound},
    {"General", "general", SYM_GEAR, RGB(142, 142, 148), 2, -1, pane_general},
    {"Accessibility", "accessibility", SYM_ACCESS, RGB(28, 118, 240), 2, -1, pane_access},
    {"Appearance", "appearance", SYM_APPEARANCE, RGB(44, 44, 48), 2, -1, pane_appearance},
    {"Desktop & Dock", "dock", SYM_DOCK, RGB(44, 44, 48), 2, -1, pane_dock},
    {"Displays", "displays", SYM_DISPLAY, RGB(28, 118, 240), 2, -1, pane_displays},
    {"Lock Screen", "lock", SYM_LOCK, RGB(44, 44, 48), 3, -1, pane_lock},
    {"Privacy & Security", "privacy", SYM_HAND, RGB(28, 118, 240), 3, -1, pane_privacy},
    {"Users & Groups", "users", SYM_USERS, RGB(28, 118, 240), 3, -1, pane_users},
    {"Devices", "devices", SYM_USB, RGB(142, 142, 148), 4, -1, pane_devices},
    {"Language & Region", "language", SYM_GLOBE, RGB(28, 118, 240), 4, -1, pane_language},
    {"Apps", "apps", SYM_APPS, RGB(40, 140, 220), 4, -1, pane_apps},
    {"About", "about", SYM_INFO, RGB(142, 142, 148), 2, P_GENERAL, pane_about},
    {"Storage", "storage", SYM_DISK, RGB(142, 142, 148), 2, P_GENERAL, pane_storage},
    {"Date & Time", "datetime", SYM_CLOCK, RGB(28, 118, 240), 2, P_GENERAL, pane_datetime},
    {"Software Update", "update", SYM_DOWNLOAD, RGB(142, 142, 148), 2, P_GENERAL, pane_update},
    {"Keyboard", "keyboard", SYM_KEYBOARD, RGB(142, 142, 148), 4, P_DEVICES, pane_keyboard},
    {"Mouse", "mouse", SYM_MOUSE, RGB(142, 142, 148), 4, P_DEVICES, pane_mouse},
    {"Terminal", "terminal", SYM_TERMINAL, RGB(60, 60, 64), 4, P_APPS, pane_terminal},
    {"Screenshot", "screenshot", SYM_SCREENSHOT, RGB(142, 142, 148), 4, P_APPS, pane_screenshot},
    {"AI", "ai", SYM_SPARKLE, RGB(124, 92, 236), 2, -1, pane_ai},
    {"Battery & Power", "battery", SYM_BATTERY, RGB(52, 199, 89), 2, -1, pane_battery},
};

static const char *const wall_names[WALLS] = {"From the look", "Mono", "Halo", "Sunrise", "Earthset", "Aurora",
                                              "Milky Way", "Dunes", "Glacier", "Saturn", "Solid"};
static const char *const wall_values[WALLS] = {"auto", "mono", "halo", "sunrise", "earthset", "aurora",
                                               "milkyway", "dunes", "glacier", "saturn", "solid"};

struct settings {
    struct ui_state st;
    int pane;
    int scroll, side_scroll, height;
    int back[HISTORY], back_n, forward[HISTORY], forward_n;
    struct ui_text search;
    int sec_h[SECTIONS], sec_rows[SECTIONS];
    char themes[48][24];
    int theme_count;
    struct ui_list theme_list;
    struct ui_text wallpaper_file, wallpaper_url, computer, lang_filter, vpn_file;
#ifdef __x86_64__
    struct ui_text lock_message;
    bool lock_message_read;
#endif
    char pending_user[USER_NAME_MAX];
    char popup_key[24];
    const char *const *popup_values;
    struct anim { /* the pictures that move, redrawn on their own between full repaints */
        struct rect r;
        const char *key;
        char before[24], after[24];
    } anims[16];
    int anim_n;
    struct rect hero, content;
    uint64_t last_full;
};

SYNTH_TABLE_DECLARE(synth_gui_apps, struct gui_app);

static struct window *instance;

static char last_key[24], last_value[24]; /* the setting changed last and what it was before */

static const struct settings_preview *previews(void)
{
    return module_service ? module_service("settings-preview") : NULL;
}

static void apply(const char *name, const char *value)
{
    char was[24];
    gui_setting_get(name, was, sizeof(was));
    if (strcmp(was, value)) {
        str_copy(last_key, name, sizeof(last_key));
        str_copy(last_value, was, sizeof(last_value));
    }
    gui_setting(name, value);
}

static void current(const char *name, char *buf, size_t cap)
{
    gui_setting_get(name, buf, cap);
}

static bool is_on(const char *name)
{
    return gui_setting_on(name);
}

static long number(const char *name, long fallback)
{
    return gui_setting_number(name, fallback);
}

static void apply_number(const char *name, int v)
{
    char buf[12];
    ksnprintf(buf, sizeof(buf), "%d", v);
    apply(name, buf);
}

static bool found(const char *query, const char *text)
{
    size_t n = strlen(query);
    if (!n || !text)
        return false;
    for (const char *p = text; *p; p++)
        if (!str_ncasecmp(p, query, n))
            return true;
    return false;
}

/* Text that wraps at word boundaries; draws when c is set and returns the number of lines. */
static int wrap(struct canvas *c, struct rect r, const struct ui_font *f, const char *text, uint32_t color,
                enum text_align align)
{
    int lines = 0;
    const char *p = text;
    while (*p) {
        char line[160];
        size_t len = 0, fit = 0;
        while (p[len] && len < sizeof(line) - 1) {
            size_t end = len;
            while (p[end] && p[end] != ' ' && end < sizeof(line) - 1)
                end++;
            memcpy(line, p, end);
            line[end] = 0;
            if (fit && gfx_text_width(f, line) > r.w)
                break;
            fit = len = end;
            if (p[len] == ' ')
                len++;
            if (!p[end])
                break;
        }
        if (!fit)
            fit = len = MAX(len, (size_t)1);
        memcpy(line, p, fit);
        line[fit] = 0;
        if (c)
            gfx_text_box(c, (struct rect){r.x, r.y + lines * (f->height + 3), r.w, f->height + 3}, f, line, color,
                         align);
        lines++;
        p += len;
        while (*p == ' ')
            p++;
    }
    return lines;
}

/* ---- layout: groups and rows */

static void section(struct page *p, const char *title)
{
    if (title) {
        if (!p->measure)
            ui_label(p->ui, (struct rect){p->x + 2, p->y, p->w, 20}, title, &font_bold, style.text, ALIGN_LEFT);
        if (p->query && found(p->query, title))
            p->hits++;
        p->y += 26;
    }
    p->sec_y = p->y;
    p->rows = 0;
    if (p->measure || !p->ui->c || p->sec >= SECTIONS || p->sec_h[p->sec] <= 0)
        return;
    struct rect g = {p->x, p->y, p->w, p->sec_h[p->sec]};
    gfx_round(p->ui->c, g, 10, style.group);
    gfx_round_frame(p->ui->c, g, 10, style.dark ? ALPHA(0xffffffffu, 16) : ALPHA(0, 16));
}

static void end(struct page *p, const char *footer)
{
    if (p->measure && p->sec < SECTIONS) {
        p->sec_h[p->sec] = p->y - p->sec_y;
        p->sec_rows[p->sec] = p->rows;
    }
    p->sec++;
    if (footer) {
        p->y += 6;
        struct rect r = {p->x + 4, p->y, p->w - 8, 0};
        int lines = wrap(p->measure ? NULL : p->ui->c, r, &font_small, footer, style.secondary, ALIGN_LEFT);
        p->y += lines * (font_small.height + 3);
    }
    p->y += GAP;
}

static struct rect ctl(struct rect r, int w, int h)
{
    return (struct rect){r.x + r.w - 14 - w, r.y + (r.h - h) / 2, w, h};
}

/* A row of the current group; cw is how wide its control is, so the label stops before it. */
#define PIC_W 80
#define PIC_H 50

/* The setting the next row is about shows a little screen going from before to after. */
static void picture(struct page *p, const char *key, const char *before)
{
    const struct settings_preview *v = previews();
    if (v && v->shows(key)) {
        p->thumb = key;
        p->thumb_before = before;
    }
}

static void draw_picture(struct page *p, struct rect r, const char *key, const char *before)
{
    struct settings *s = p->s;
    const struct settings_preview *v = previews();
    if (!v || s->anim_n >= (int)ARRAY_SIZE(s->anims))
        return;
    struct anim *a = &s->anims[s->anim_n++];
    a->r = r;
    a->key = key;
    current(key, a->after, sizeof(a->after));
    str_copy(a->before, !strcmp(last_key, key) && strcmp(last_value, a->after) ? last_value : before ? before : "",
             sizeof(a->before));
    v->setting(p->ui->c, r, key, a->before, a->after, (uint32_t)hal_ticks_ms());
}

static struct rect row(struct page *p, const char *label, const char *desc, int h, int cw)
{
    const char *pic = p->thumb, *pic_before = p->thumb_before;
    p->thumb = p->thumb_before = NULL;
    bool fixed = h != 0;
    int lx = pic ? 14 + PIC_W + 14 : 14;
    int tw = p->w - lx - 14 - (cw ? cw + 14 : 0);
    if (!h) /* a description that wraps to more lines makes the row taller */
        h = desc ? MAX(ROW_DESC, 36 + wrap(NULL, (struct rect){0, 0, tw, 0}, &font_small, desc, 0, ALIGN_LEFT) *
                                          (font_small.height + 3))
                 : ROW;
    if (pic)
        h = MAX(h, PIC_H + 16);
    struct rect r = {p->x, p->y, p->w, h};
    bool last = p->sec < SECTIONS && p->rows + 1 >= p->sec_rows[p->sec];
    p->rows++;
    p->y += h;
    bool hit = p->query && (found(p->query, label) || found(p->query, desc));
    if (p->measure) {
        p->hits += hit;
        return r;
    }
    struct canvas *c = p->ui->c;
    if (!c)
        return r;
    if (hit)
        gfx_round(c, rect_inset(r, 3), 8, ALPHA(style.accent, style.dark ? 70 : 46));
    if (label && desc) {
        int lines = wrap(NULL, (struct rect){0, 0, tw, 0}, &font_small, desc, 0, ALIGN_LEFT);
        int top = pic && !fixed ? r.y + (r.h - 19 - lines * (font_small.height + 3)) / 2 : r.y + 9;
        gfx_text_box(c, (struct rect){r.x + lx, top, tw, 18}, &font_sans, label, style.text, ALIGN_LEFT);
        wrap(c, (struct rect){r.x + lx, top + 19, tw, 0}, &font_small, desc, style.secondary, ALIGN_LEFT);
    } else if (label) {
        gfx_text_box(c, (struct rect){r.x + lx, r.y, tw, r.h}, &font_sans, label, style.text, ALIGN_LEFT);
    }
    if (pic)
        draw_picture(p, (struct rect){r.x + 14, r.y + (r.h - PIC_H) / 2, PIC_W, PIC_H}, pic, pic_before);
    if (!last)
        gfx_fill(c, (struct rect){r.x + 14, r.y + r.h - 1, r.w - 28, 1}, style.separator);
    return r;
}

/* A row the pane draws itself; words make it show up in searches. */
static struct rect custom(struct page *p, int h, const char *words)
{
    struct rect r = row(p, NULL, NULL, h, 0);
    if (p->query && found(p->query, words)) {
        if (p->measure)
            p->hits++;
        else if (p->ui->c)
            gfx_round(p->ui->c, rect_inset(r, 3), 8, ALPHA(style.accent, style.dark ? 40 : 26));
    }
    return r;
}

static bool toggle(struct page *p, const char *label, const char *desc, bool *value)
{
    struct rect r = row(p, label, desc, 0, 36);
    return !p->measure && ui_switch(p->ui, ctl(r, 36, 21), value);
}

static void toggle_setting(struct page *p, const char *label, const char *desc, const char *key)
{
    bool on = is_on(key);
    picture(p, key, on ? "off" : "on");
    if (toggle(p, label, desc, &on))
        apply(key, on ? "on" : "off");
}

/* For a picture of a choice: the first of the other values */
static const char *other_value(const char *key, const char *const *values, int n)
{
    char v[48];
    current(key, v, sizeof(v));
    for (int i = 0; i < n; i++)
        if (strcmp(v, values[i]))
            return values[i];
    return NULL;
}

static void choice(struct page *p, const char *label, const char *desc, const char *key,
                   const char *const *labels, const char *const *values, int n, int width)
{
    picture(p, key, other_value(key, values, n));
    int lx = p->thumb ? 14 + PIC_W + 14 : 14, tw = p->w - lx - 14;
    struct rect r, b;
    if (tw - width - 14 < 200) { /* too wide to share the row with the words: under them */
        int h = (desc ? 36 + wrap(NULL, (struct rect){0, 0, tw, 0}, &font_small, desc, 0, ALIGN_LEFT) *
                                  (font_small.height + 3)
                      : 30) + 34;
        if (p->thumb)
            h = MAX(h, PIC_H + 16);
        r = row(p, desc ? label : NULL, desc, h, 0);
        if (!desc && !p->measure && p->ui->c)
            gfx_text_box(p->ui->c, (struct rect){r.x + lx, r.y + 6, tw, 24}, &font_sans, label, style.text, ALIGN_LEFT);
        b = (struct rect){r.x + lx, r.y + r.h - 34, MIN(width, tw), 24};
    } else {
        r = row(p, label, desc, 0, width);
        b = ctl(r, width, 24);
    }
    if (p->measure)
        return;
    char v[48];
    current(key, v, sizeof(v));
    int sel = -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(v, values[i]))
            sel = i;
    if (ui_segmented(p->ui, b, labels, n, &sel))
        apply(key, values[sel]);
}

static struct menu_item popup_items[24];

static void popup_pick(struct window *owner, int index)
{
    struct settings *s = wm_window_alive(owner) ? owner->data : NULL;
    if (s && s->popup_values && s->popup_key[0])
        apply(s->popup_key, s->popup_values[index]);
    if (s)
        wm_invalidate(owner);
}

/* A pop-up button: the current choice and a chevron; a click opens the list of choices under it. */
static void popup(struct page *p, const char *label, const char *desc, const char *key, const char *const *labels,
                  const char *const *values, int n)
{
    int width = 0;
    for (int i = 0; i < n; i++)
        width = MAX(width, gfx_text_width(&font_sans, labels[i]));
    width = MIN(width + 40, p->w / 2);
    picture(p, key, other_value(key, values, n));
    struct rect r = row(p, label, desc, 0, width);
    if (p->measure)
        return;
    char v[48];
    current(key, v, sizeof(v));
    const char *shown = v;
    for (int i = 0; i < n; i++)
        if (!strcmp(v, values[i]))
            shown = labels[i];
    struct rect b = ctl(r, width, 24);
    bool hot = ui_hover(p->ui, b);
    if (p->ui->c) {
        ui_glass_face(p->ui->c, b, 0, hot, false);
        gfx_text_box(p->ui->c, (struct rect){b.x + 12, b.y, b.w - 36, b.h}, &font_sans, shown, style.text, ALIGN_LEFT);
        gfx_symbol(p->ui->c, b.x + b.w - 20, b.y + 4, SYM_DOWN, 16, style.secondary);
    }
    if (p->ui->e && p->ui->e->type == EV_MOUSE_DOWN && hot) {
        p->ui->consumed = true;
        n = MIN(n, (int)ARRAY_SIZE(popup_items));
        for (int i = 0; i < n; i++)
            popup_items[i] = (struct menu_item){labels[i], 0, NULL};
        str_copy(p->s->popup_key, key, sizeof(p->s->popup_key));
        p->s->popup_values = values;
        ui_menu_items(p->ui->win, b.x, b.y + b.h + 2, popup_items, n, popup_pick);
    }
}

static bool slider(struct page *p, const char *label, const char *desc, int *value, int min, int max,
                   const char *lo, const char *hi)
{
    int width = MIN(240, p->w / 2 - 20);
    struct rect r = row(p, label, desc, lo ? MAX(desc ? ROW_DESC : 0, 56) : 0, width);
    if (p->measure)
        return false;
    struct rect s = ctl(r, width, 20);
    if (lo)
        s.y -= 7;
    bool changed = ui_slider(p->ui, s, value, min, max);
    if (lo && p->ui->c) {
        gfx_text_box(p->ui->c, (struct rect){s.x - 4, s.y + 20, width / 2, 14}, &font_small, lo, style.secondary,
                     ALIGN_LEFT);
        gfx_text_box(p->ui->c, (struct rect){s.x + width / 2, s.y + 20, width / 2 + 4, 14}, &font_small, hi,
                     style.secondary, ALIGN_RIGHT);
    }
    return changed;
}

static void info(struct page *p, const char *label, const char *value)
{
    int width = MIN(gfx_text_width(&font_sans, value), p->w - 200);
    struct rect r = row(p, label, NULL, 0, width);
    if (p->query && found(p->query, value))
        p->hits += p->measure;
    if (!p->measure && p->ui->c)
        gfx_text_box(p->ui->c, ctl(r, width, r.h), &font_sans, value, style.secondary, ALIGN_RIGHT);
}

static bool button(struct page *p, const char *label, const char *desc, const char *text)
{
    int width = gfx_text_width(&font_sans, text) + 28;
    struct rect r = row(p, label, desc, 0, width);
    return !p->measure && ui_button(p->ui, ctl(r, width, 26), text);
}

static bool field(struct page *p, const char *label, const char *desc, struct ui_text *t, const char *hint, int width)
{
    struct rect r = row(p, label, desc, 0, width);
    return !p->measure && ui_textbox_hint(p->ui, ctl(r, width, 26), t, hint);
}

/* A row that leads somewhere else: a small icon, the name, a detail and a chevron. */
static bool link(struct page *p, enum symbol_id sym, uint32_t color, const char *label, const char *detail)
{
    struct rect r = row(p, NULL, NULL, 44, 0);
    if (p->query && found(p->query, label))
        p->hits += p->measure;
    if (p->measure)
        return false;
    bool hot = ui_hover(p->ui, r);
    if (p->ui->c) {
        if (p->query && found(p->query, label))
            gfx_round(p->ui->c, rect_inset(r, 3), 8, ALPHA(style.accent, style.dark ? 70 : 46));
        ui_settings_icon(p->ui->c, r.x + 12, r.y + 10, 24, sym, color);
        gfx_text_box(p->ui->c, (struct rect){r.x + 48, r.y, r.w / 2, r.h}, &font_sans, label, style.text, ALIGN_LEFT);
        if (detail)
            gfx_text_box(p->ui->c, (struct rect){r.x + r.w / 2, r.y, r.w / 2 - 36, r.h}, &font_sans, detail,
                         style.secondary, ALIGN_RIGHT);
        gfx_symbol(p->ui->c, r.x + r.w - 26, r.y + 14, SYM_RIGHT, 16, style.tertiary);
    }
    if (p->ui->e && p->ui->e->type == EV_MOUSE_DOWN && hot) {
        p->ui->consumed = true;
        return true;
    }
    return false;
}

/* The card at the top of some panes: a big icon, the name and what the pane is for. */
static void header(struct page *p, enum symbol_id sym, uint32_t color, const char *title, const char *text)
{
    if (previews()) { /* the moving picture at the top says it better; the words still count in a search */
        if (p->query && (found(p->query, title) || found(p->query, text)))
            p->hits += p->measure;
        return;
    }
    section(p, NULL);
    int lines = wrap(NULL, (struct rect){0, 0, p->w - 80, 0}, &font_small, text, 0, ALIGN_CENTER);
    struct rect r = row(p, NULL, NULL, 128 + lines * (font_small.height + 3), 0);
    if (p->query && (found(p->query, title) || found(p->query, text)))
        p->hits += p->measure;
    if (!p->measure && p->ui->c) {
        ui_settings_icon(p->ui->c, r.x + (r.w - 56) / 2, r.y + 18, 56, sym, color);
        gfx_text_box(p->ui->c, (struct rect){r.x, r.y + 84, r.w, 24}, &font_title, title, style.text, ALIGN_CENTER);
        wrap(p->ui->c, (struct rect){r.x + 40, r.y + 112, r.w - 80, 0}, &font_small, text, style.secondary,
             ALIGN_CENTER);
    }
    end(p, NULL);
}

/* words that must be read even under the moving picture: a title and a paragraph in a box of their own */
static void notice(struct page *p, const char *title, const char *text)
{
    section(p, NULL);
    int lines = wrap(NULL, (struct rect){0, 0, p->w - 48, 0}, &font_small, text, 0, ALIGN_LEFT);
    struct rect r = row(p, NULL, NULL, 44 + lines * (font_small.height + 3), 0);
    if (p->query && (found(p->query, title) || found(p->query, text)))
        p->hits += p->measure;
    if (!p->measure && p->ui->c) {
        gfx_text_box(p->ui->c, (struct rect){r.x + 24, r.y + 12, r.w - 48, 22}, &font_sans, title, style.text,
                     ALIGN_LEFT);
        wrap(p->ui->c, (struct rect){r.x + 24, r.y + 38, r.w - 48, 0}, &font_small, text, style.secondary, ALIGN_LEFT);
    }
    end(p, NULL);
}

/* The top of every pane: a computer acting out what the pane is for */
#define HERO_H 260

static void hero(struct page *p, int pane)
{
    const struct settings_preview *v = previews();
    if (!v)
        return;
    struct rect r = {p->x, p->y, p->w, HERO_H};
    p->y += HERO_H + GAP;
    if (p->measure || !p->ui->c)
        return;
    p->s->hero = r;
    v->hero(p->ui->c, r, panes[pane].key, (uint32_t)hal_ticks_ms());
}

/* Between full repaints only the pictures change: redraw them straight into the window. */
static void animate(struct window *w, struct settings *s)
{
    const struct settings_preview *v = previews();
    if (!v)
        return;
    struct canvas c = w->surface;
    c.clip = rect_intersect((struct rect){0, 0, c.w, c.h}, s->content);
    uint32_t ms = (uint32_t)hal_ticks_ms();
    struct rect dirty = {0, 0, 0, 0};
    if (!rect_empty(rect_intersect(s->hero, c.clip))) {
        gfx_fill(&c, s->hero, style.window);
        v->hero(&c, s->hero, panes[s->pane].key, ms);
        dirty = s->hero;
    }
    for (int i = 0; i < s->anim_n; i++) {
        struct anim *a = &s->anims[i];
        if (rect_empty(rect_intersect(a->r, c.clip)))
            continue;
        gfx_fill(&c, a->r, style.group);
        v->setting(&c, a->r, a->key, a->before, a->after, ms);
        dirty = rect_union(dirty, a->r);
    }
    dirty = rect_intersect(dirty, c.clip);
    if (!rect_empty(dirty))
        wm_damage_client(w, dirty);
}

static void go(struct settings *s, int pane)
{
    if (pane == s->pane)
        return;
    if (s->back_n == HISTORY)
        memmove(s->back, s->back + 1, sizeof(s->back[0]) * (HISTORY - 1)), s->back_n--;
    s->back[s->back_n++] = s->pane;
    s->forward_n = 0;
    s->pane = pane;
    s->scroll = 0;
    app_state_set_number("settings", "pane", pane);
}

/* ---- Network */

static void vpn_section(struct page *p)
{
    struct settings *s = p->s;
    struct vpn_status st;
    vpn_status(&st);
    char names[16][32];
    int n = vpn_list(names, 16);
    section(p, "VPN");
    for (int i = 0; i < n; i++) {
        bool mine = st.on && !strcmp(st.name, names[i]), on = mine;
        char desc[128], addr[48];
        net_format_ip(st.address, addr, sizeof(addr));
        if (mine && st.connected)
            ksnprintf(desc, sizeof(desc), "Connected as %s through %s", addr, st.host);
        else if (mine)
            ksnprintf(desc, sizeof(desc), "%s", st.error[0] ? st.error : "Connecting...");
        else
            ksnprintf(desc, sizeof(desc), "WireGuard");
        if (toggle(p, names[i], desc, &on)) {
            int err = gui_setting("vpn", on ? names[i] : "off");
            if (err)
                gui_notify("VPN", "This configuration cannot be used; open it in Notepad to check it.");
        }
    }
    if (!n)
        info(p, "No VPN yet", "Add the .conf file your VPN service gives");
    s->vpn_file.complete = COMPLETE_OFF;
    field(p, "Add a configuration", "The path of a WireGuard .conf file", &s->vpn_file, "/home/me/vpn.conf", 200);
    if (button(p, "Add it to the list", NULL, "Add VPN") && s->vpn_file.len) {
        char name[32], why[96];
        if (vpn_import(s->vpn_file.buf, NULL, name, why, sizeof(why)))
            gui_notify("VPN", why);
        else {
            gui_notify("VPN", "The VPN is added; turn it on here.");
            ui_text_set(&s->vpn_file, "");
        }
    }
    if (st.on && n && button(p, "Remove the VPN that is on", NULL, "Remove")) {
        vpn_remove(st.name);
        gui_setting("vpn", "off");
    }
    end(p, "While a VPN is on, the traffic it covers goes through it, names are looked up by its DNS server, and "
           "IPv6 outside it stops when it takes all traffic.");
}

#ifdef __x86_64__
/* Wi-Fi: on and off, the networks around, joining one (a password asked for in a dialog), the remembered ones */
static char wifi_target[33];
static bool wifi_looked;

static void wifi_password(struct window *owner, const char *value)
{
    UNUSED(owner);
    if (!value || !wifi_target[0])
        return;
    int err = wifi_connect(wifi_target, value);
    if (err == E_RANGE)
        gui_notify("Wi-Fi", "A WPA2 password has 8 to 63 characters.");
    else if (err)
        gui_notify("Wi-Fi", "Wi-Fi cannot join networks right now.");
}

static void wifi_section(struct page *p)
{
    struct wifi_status st;
    wifi_get_status(&st);
    if (st.state == WIFI_NONE)
        return;
    section(p, "Wi-Fi");
    toggle_setting(p, "Wi-Fi", NULL, "wifi");
    if (st.state == WIFI_OFF) {
        end(p, "Wi-Fi is off; Ethernet and the VPN still work.");
        return;
    }
    char text[128];
    if (st.state == WIFI_CONNECTED)
        ksnprintf(text, sizeof(text), "Connected to %s", st.ssid);
    else if (st.state == WIFI_JOINING || st.state == WIFI_HANDSHAKE)
        ksnprintf(text, sizeof(text), "Joining %s...", st.ssid);
    else if (st.state == WIFI_SCANNING)
        ksnprintf(text, sizeof(text), "Looking for networks...");
    else
        ksnprintf(text, sizeof(text), "%s", st.error[0] ? st.error : "Not connected");
    info(p, "Status", text);
    if (st.state == WIFI_CONNECTED && button(p, "Leave this network", "It is not joined again by itself until you "
                                                                        "join it here", "Disconnect"))
        wifi_disconnect();
    struct wifi_network nets[16];
    int n = wifi_results(nets, 16);
    if (!n && !wifi_looked && st.state == WIFI_IDLE && !p->measure) {
        wifi_looked = true;
        wifi_scan_start();
    }
    for (int i = 0; i < n; i++) {
        const struct wifi_network *w = &nets[i];
        static const char *const kinds[] = {"Open", "WPA2", "WPA3 only (not supported yet)",
                                            "WEP, WPA or Enterprise (not supported)"};
        char desc[96];
        ksnprintf(desc, sizeof(desc), "%s · %d dBm · channel %d%s", kinds[w->security], w->rssi, w->channel,
                  w->known ? " · remembered" : "");
        bool here = st.state >= WIFI_JOINING && !strcmp(st.ssid, w->ssid);
        if (here || (w->security != WIFI_OPEN && w->security != WIFI_WPA2)) {
            info(p, w->ssid, here ? (st.state == WIFI_CONNECTED ? "Connected" : "Joining...") : desc);
            continue;
        }
        if (!button(p, w->ssid, desc, "Join"))
            continue;
        if (w->security == WIFI_OPEN || w->known) {
            wifi_connect(w->ssid, NULL);
        } else {
            static char label[96];
            str_copy(wifi_target, w->ssid, sizeof(wifi_target));
            ksnprintf(label, sizeof(label), "The password of %s:", w->ssid);
            ui_prompt_secret(p->ui->win, "Join Wi-Fi Network", label, wifi_password);
        }
    }
    if (button(p, "Look for networks again", NULL, "Scan"))
        wifi_scan_start();
    char known[8][33];
    int k = wifi_known(known, 8);
    for (int i = 0; i < k; i++)
        if (button(p, known[i], "Remembered: joined by itself when in range", "Forget"))
            wifi_forget(known[i]);
    end(p, "Joins WPA2-Personal and open networks; WPA3-only, WEP, WPA and Enterprise networks are not supported yet.");
}
#endif

static void pane_network(struct page *p)
{
    if (!net_interface_count()) {
        const char *unknown = hal_net_unsupported();
        char text[320];
        if (unknown[0])
            ksnprintf(text, sizeof(text),
                      "This computer has %s, and SynthOS has no driver for it yet. Wired networks work with Intel "
                      "(e1000, e1000e, I210/I211, I217-I219, I225/I226) and Realtek (RTL8139, RTL8111/8168, RTL8125) "
                      "cards.", unknown);
        else
            ksnprintf(text, sizeof(text),
                      "No network hardware was found. Wired networks work with Intel (e1000, e1000e, I210/I211, "
                      "I217-I219, I225/I226) and Realtek (RTL8139, RTL8111/8168, RTL8125) cards.");
        notice(p, "No network adapter", text);
        return;
    }
    section(p, NULL);
    for (int i = 0; i < net_interface_count(); i++) {
        struct net_iface *ifc = net_interface(i);
        struct netdev *d = ifc->dev;
        bool link_up = !d->link || d->link(d);
        char title[48];
        ksnprintf(title, sizeof(title), d->wireless ? "Wi-Fi" : "Ethernet %d", i + 1);
        const char *status = !link_up            ? (d->wireless ? "Not connected" : "Cable unplugged")
                             : ifc->configured ? "Connected"
                                               : "Getting an address";
        struct rect r = row(p, title, status, 60, 0);
        if (!p->measure && p->ui->c) {
            uint32_t dot = ifc->configured && link_up ? RGB(52, 199, 89)
                           : link_up                    ? RGB(255, 179, 0)
                                                        : RGB(255, 69, 58);
            gfx_circle(p->ui->c, r.x + r.w - 26, r.y + r.h / 2, 5, dot);
            char drv[48];
            ksnprintf(drv, sizeof(drv), "%s · %s", d->name, d->driver);
            gfx_text_box(p->ui->c, (struct rect){r.x + r.w / 2, r.y, r.w / 2 - 44, r.h}, &font_small, drv,
                         style.tertiary, ALIGN_RIGHT);
        }
    }
    end(p, NULL);
#ifdef __x86_64__
    bool wired = false, wireless = false;
    for (int i = 0; i < net_interface_count(); i++)
        *(net_interface(i)->dev->wireless ? &wireless : &wired) = true;
    if (wired && wireless) {
        static const char *const labels[] = {"Automatic", "Ethernet", "Wi-Fi"};
        static const char *const values[] = {"auto", "ethernet", "wifi"};
        section(p, NULL);
        choice(p, "Use for the internet", "When both are connected", "netuse", labels, values, 3, 260);
        end(p, NULL);
    }
    wifi_section(p);
#endif
    vpn_section(p);
    for (int i = 0; i < net_interface_count(); i++) {
        struct net_iface *ifc = net_interface(i);
        struct netdev *d = ifc->dev;
        char title[48], ip[16], mask[16], gw[16], dns[16], mac[24];
        const char *kind = d->wireless ? "Wi-Fi TCP/IP" : net_interface_count() > 1 ? "Ethernet %d" : "TCP/IP";
        ksnprintf(title, sizeof(title), kind, i + 1);
        net_format_ip(ifc->ip, ip, sizeof(ip));
        net_format_ip(ifc->mask, mask, sizeof(mask));
        net_format_ip(ifc->gateway, gw, sizeof(gw));
        net_format_ip(ifc->dns, dns, sizeof(dns));
        ksnprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", d->mac[0], d->mac[1], d->mac[2], d->mac[3],
                  d->mac[4], d->mac[5]);
        section(p, title);
        info(p, "Configure IPv4", ifc->dhcp ? "Using DHCP" : "Manually");
        info(p, "IP address", ifc->configured ? ip : "-");
        info(p, "Subnet mask", mask);
        info(p, "Router", gw);
        info(p, "DNS server", dns);
        info(p, "Hardware address", mac);
        if (button(p, "Ask the network for a new address", NULL, "Renew DHCP Lease")) {
            net_dhcp_start(ifc);
            gui_notify(d->name, "Asking the network for a new address.");
        }
        end(p, NULL);
        struct net6 *v6 = net_v6_info(i);
        if (v6->ll_ok) {
            char g[48], ll[48], r6[48];
            net_format_ip6(v6->global, g, sizeof(g));
            net_format_ip6(v6->ll, ll, sizeof(ll));
            net_format_ip6(v6->router, r6, sizeof(r6));
            section(p, "IPv6");
            info(p, "IPv6 address", v6->global_ok ? g : "Not offered by the network");
            if (v6->router_ok)
                info(p, "Router", r6);
            info(p, "Link-local address", ll);
            end(p, NULL);
        }
    }
}

/* ---- Sound & Notifications: one place for what you hear and what interrupts you */

static void pane_sound(struct page *p)
{
    section(p, "Output");
    int v = (int)number("volume", 100);
    if (slider(p, "Output volume", NULL, &v, 0, 100, NULL, NULL))
        apply_number("volume", v);
    toggle_setting(p, "Mute", NULL, "mute");
    static const char *const in_labels[] = {"Automatic", "Built-in", "USB"};
    static const char *const in_values[] = {"auto", "builtin", "usb"};
#ifdef __x86_64__
    choice(p, "Play sound through", NULL, "audioout", in_labels, in_values, 3, 260);
    const char *out_builtin = NULL, *out_usb = NULL;
    bool has_out_builtin = hal_audio_output_present(HAL_INPUT_BUILTIN, &out_builtin);
    bool has_out_usb = hal_audio_output_present(HAL_INPUT_USB, &out_usb);
    info(p, "Built-in speakers",
         has_out_builtin ? (out_builtin && *out_builtin ? out_builtin : "Ready") : "None found");
    info(p, "USB speakers or headset",
         has_out_usb ? (out_usb && *out_usb ? out_usb : "Ready") : "None plugged in");
    const char *dev = hal_audio_name();
    info(p, "Playing through", dev && *dev ? dev : "Nothing");
    end(p, "Automatic plays through a USB headset or speaker while one is plugged in, else through Intel HD "
           "Audio or "
           "AC'97. The change takes effect when sound next starts.");
#else
    const char *dev = hal_audio_name();
    info(p, "Output device", dev && *dev ? dev : "Built-in sound");
    end(p, NULL);
#endif
    section(p, "Input");
    choice(p, "Microphone", NULL, "micinput", in_labels, in_values, 3, 260);
    const char *builtin = NULL, *usb = NULL;
    bool has_builtin = hal_audio_input_present(HAL_INPUT_BUILTIN, &builtin);
    bool has_usb = hal_audio_input_present(HAL_INPUT_USB, &usb);
    info(p, "Built-in microphone", has_builtin ? (builtin && *builtin ? builtin : "Ready") : "None found");
    info(p, "USB microphone", has_usb ? (usb && *usb ? usb : "Ready") : "None plugged in");
    end(p, "Automatic records from a USB microphone or headset while one is plugged in, else from the built-in one. "
           "Hey Synth and the assistant record from the microphone chosen here.");
    section(p, "Focus");
    toggle_setting(p, "Do Not Disturb", "Banners stay hidden; they still land in Notification Center", "dnd");
#ifdef __x86_64__
    static const char *const quiet_labels[] = {"Off", "22:00 to 7:00", "23:00 to 8:00", "21:00 to 6:30",
                                               "9:00 to 17:00"};
    static const char *const quiet_values[] = {"off", "22:00-07:00", "23:00-08:00", "21:00-06:30",
                                               "09:00-17:00"};
    popup(p, "Quiet hours", "Do Not Disturb by itself every day", "quiethours", quiet_labels, quiet_values,
          5);
#endif
    end(p, "Control Center and the moon in the menu bar turn it on and off too.");
    section(p, "Notifications");
    info(p, "Banners", "Top right, for a few seconds");
    info(p, "Notification Center", "A click on the clock");
    if (button(p, "See how a notification looks", NULL, "Show Example"))
        gui_notify("Notifications", "This is how a notification looks.");
    end(p, NULL);
}

/* The UEFI boot menu: read once, since every value lives in SYSTEM.CFG on the EFI partition. */
static struct {
    bool loaded;
    int menu, wait, start, n;
    char hide[96], words[6][24], names[6][BOOT_NAME_MAX];
} boot;

static void first_word(const char *name, char *out, size_t cap)
{
    size_t k = 0;
    for (const char *c = name; *c && k + 1 < cap; c++) {
        char ch = (char)to_lower(*c);
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) {
            if (k)
                break;
            continue;
        }
        out[k++] = ch;
    }
    out[k] = 0;
}

static const char *const boot_menu_labels[] = {"When needed", "Every time", "Never"};
static const char *const boot_menu_values[] = {"auto", "always", "never"};
static const char *const boot_wait_labels[] = {"1 s", "3 s", "5 s", "10 s", "30 s"};
static const int boot_wait_values[] = {1, 3, 5, 10, 30};

static void boot_load(void)
{
    char v[32];
    current("bootmenu", v, sizeof(v));
    boot.menu = !strcmp(v, "always") ? 1 : !strcmp(v, "never") ? 2 : 0;
    current("boottimeout", v, sizeof(v));
    long t = str_to_long(v, NULL, 10);
    boot.wait = 1;
    for (int i = 0; i < 5; i++)
        if (t >= boot_wait_values[i])
            boot.wait = i;
    current("boothide", boot.hide, sizeof(boot.hide));
    if (!strcmp(boot.hide, "none"))
        boot.hide[0] = 0;
    boot.n = boot_systems(boot.names, 6);
    for (int i = 0; i < boot.n; i++)
        first_word(boot.names[i], boot.words[i], sizeof(boot.words[i]));
    current("bootdefault", v, sizeof(v));
    boot.start = 0;
    for (int i = boot.n - 1; i >= 0; i--)
        if (strcmp(v, "synthos") && (boot_name_has(boot.names[i], v) || (!strcmp(v, "other") && !i)))
            boot.start = i + 1;
    boot.loaded = true;
}

static void startup_section(struct page *p)
{
    if (!boot.loaded)
        boot_load();
    section(p, "Startup");
    struct rect r = row(p, "Boot menu", "When the menu to pick a system shows at start", 0, 300);
    if (!p->measure && ui_segmented(p->ui, ctl(r, 300, 24), boot_menu_labels, 3, &boot.menu))
        apply("bootmenu", boot_menu_values[boot.menu]);
    r = row(p, "Wait", "How long the menu waits before it starts by itself", 0, 300);
    if (!p->measure && ui_segmented(p->ui, ctl(r, 300, 24), boot_wait_labels, 5, &boot.wait)) {
        char v[8];
        ksnprintf(v, sizeof(v), "%d", boot_wait_values[boot.wait]);
        apply("boottimeout", v);
    }
    const char *labels[4] = {"SynthOS"};
    int n = 1;
    for (int i = 0; i < boot.n && n < 4; i++)
        labels[n++] = boot.names[i];
    if (n == 1)
        labels[n++] = "Windows";
    r = row(p, "Start up with", "What the menu starts when no other system is picked", 0, 300);
    if (!p->measure && ui_segmented(p->ui, ctl(r, 300, 24), labels, n, &boot.start))
        apply("bootdefault", !boot.start ? "synthos" : boot.n ? boot.words[boot.start - 1] : "windows");
    for (int i = 0; i < boot.n; i++) {
        char label[64];
        ksnprintf(label, sizeof(label), "Show %s", boot.names[i]);
        bool on = !boot.hide[0] || !boot_name_has(boot.names[i], boot.hide);
        if (toggle(p, label, NULL, &on)) {
            char list[96] = "";
            for (int k = 0; k < boot.n; k++) {
                bool shown = k == i ? on : !boot.hide[0] || !boot_name_has(boot.names[k], boot.hide);
                if (!shown && boot.words[k][0]) {
                    if (list[0])
                        str_append(list, ",", sizeof(list));
                    str_append(list, boot.words[k], sizeof(list));
                }
            }
            str_copy(boot.hide, list, sizeof(boot.hide));
            apply("boothide", list[0] ? list : "none");
        }
    }
    end(p, boot.n ? "Systems the firmware knows are listed after the next start from SynthOS's menu."
                  : "Other systems appear here once the boot menu has found them.");
}

/* ---- General and its pages */

static void pane_general(struct page *p)
{
    struct settings *s = p->s;
    header(p, SYM_GEAR, panes[P_GENERAL].color, "General",
           "The name of this computer, its storage, the date and time, and system updates.");
    section(p, NULL);
    static const int pages[] = {P_ABOUT, P_UPDATE, P_STORAGE, P_DATETIME};
    for (size_t i = 0; i < ARRAY_SIZE(pages); i++)
        if (link(p, panes[pages[i]].sym, panes[pages[i]].color, panes[pages[i]].name, NULL))
            go(s, pages[i]);
    end(p, NULL);
    section(p, NULL);
    if (!p->measure && !s->computer.len && p->ui->st->focus == 0) {
        char name[48];
        current("hostname", name, sizeof(name));
        ui_text_set(&s->computer, name);
    }
    s->computer.complete = COMPLETE_OFF;
    if (field(p, "Computer name", "Shown in the Terminal prompt and in About", &s->computer, "synth", 180) &&
        s->computer.len)
        apply("hostname", s->computer.buf);
    toggle_setting(p, "Start the desktop when SynthOS starts", NULL, "desktop");
    end(p, NULL);
#ifdef __x86_64__
    sharing_section(p);
#endif
    if (hal_boot_nonce())
        startup_section(p);
    section(p, NULL);
    if (button(p, "Install SynthOS", "Copy SynthOS onto another disk of this computer", "Install..."))
        gui_app_launch(gui_app_find("Install SynthOS"), NULL);
    end(p, NULL);
}

#ifdef __x86_64__
static void remote_password(struct window *owner, const char *value)
{
    if (!value || !*value)
        return;
    if (strlen(value) > 8)
        gui_notify("Remote Management", "VNC viewers send only the first 8 characters of the password.");
    gui_setting("remotepass", value);
    if (owner)
        wm_invalidate(owner);
}

/* Remote Management: the VNC server in remote.c */
static void sharing_section(struct page *p)
{
    section(p, "Sharing");
    toggle_setting(p, "Remote Management", "Lets a VNC viewer on another computer see and use this screen",
                   "remote");
    bool pass = remote_has_password();
    if (button(p, "Password",
               pass ? "Asked by the viewer before it connects" : "Needed before anyone can connect",
               pass ? "Change..." : "Set..."))
        ui_prompt_secret(p->ui->win, "Remote Management",
                         "The password a VNC viewer asks for (up to 8 characters):", remote_password);
    if (gui_setting_on("remote")) {
        char ip[16] = "", where[64];
        for (int i = 0; i < net_interface_count() && !ip[0]; i++)
            if (net_interface(i)->configured)
                net_format_ip(net_interface(i)->ip, ip, sizeof(ip));
        ksnprintf(where, sizeof(where), ip[0] ? "vnc://%s:5900" : "No network address yet", ip);
        info(p, remote_active() ? "Connected: a viewer is using this screen" : "Address", where);
    }
    end(p, pass ? NULL : "Remote Management does not start until a password is set.");
}
#endif

static void pane_about(struct page *p)
{
    section(p, NULL);
    struct rect r = custom(p, 168, "SynthOS version");
    if (!p->measure && p->ui->c) {
        gfx_icon(p->ui->c, r.x + (r.w - 80) / 2, r.y + 16, ICON_LOGO, 80);
        gfx_text_box(p->ui->c, (struct rect){r.x, r.y + 104, r.w, 30}, &font_large, "SynthOS", style.text,
                     ALIGN_CENTER);
        gfx_text_box(p->ui->c, (struct rect){r.x, r.y + 138, r.w, 18}, &font_sans,
                     "Version " SYNTH_VERSION " \"" SYNTH_CODENAME "\"", style.secondary, ALIGN_CENTER);
    }
    end(p, NULL);
    struct heap_stats hs;
    heap_get_stats(&hs);
    char mem[48], used[16], total[16], screen[48], name[48], ip[16] = "-", up[32];
    fmt_size(used, sizeof(used), hs.used);
    fmt_size(total, sizeof(total), hs.total);
    ksnprintf(mem, sizeof(mem), "%s (%s in use)", total, used);
    struct rect a = wm_screen_rect(0);
    ksnprintf(screen, sizeof(screen), "%d x %d%s", a.w, a.h, wm_screen_count() > 1 ? " and more" : "");
    current("hostname", name, sizeof(name));
    if (net_interface_count() && net_interface(0)->configured)
        net_format_ip(net_interface(0)->ip, ip, sizeof(ip));
    uint64_t sec = hal_ticks_ms() / 1000;
    if (sec < 3600)
        ksnprintf(up, sizeof(up), "%u min", (unsigned)(sec / 60));
    else
        ksnprintf(up, sizeof(up), "%u h %u min", (unsigned)(sec / 3600), (unsigned)(sec % 3600 / 60));
    section(p, NULL);
    info(p, "Name", name);
    info(p, "Processor", hal_machine());
    info(p, "Architecture", hal_arch());
    info(p, "Memory", mem);
    info(p, "Display", screen);
    info(p, "Network address", ip);
    info(p, "Up for", up);
    info(p, "User", user_current()->full);
    end(p, NULL);
    section(p, NULL);
    if (button(p, "Hardware, storage, network and software", NULL, "System Report...")) {
        const struct gui_app *info = gui_app_find("System Information");
        gui_app_launch(info ? info : gui_app_find("System Monitor"), NULL);
    }
    if (button(p, "Licenses", "The fonts and other parts SynthOS uses from other projects", "Show..."))
        gui_app_launch(gui_app_find("Viewer"), "/system/LICENSES.txt");
    end(p, NULL);
}

static void pane_update(struct page *p)
{
    int st = sysupdate_state();
    section(p, NULL);
    struct rect r = custom(p, 76, "software update version system new");
    if (!p->measure && p->ui->c) {
        gfx_icon(p->ui->c, r.x + 16, r.y + 14, ICON_LOGO, 48);
        gfx_text_box(p->ui->c, (struct rect){r.x + 78, r.y + 16, r.w - 92, 20}, &font_bold,
                     "SynthOS " SYNTH_VERSION " \"" SYNTH_CODENAME "\"", style.text, ALIGN_LEFT);
        const char *line = st == SYSUPDATE_BUSY        ? "Working..."
                           : st == SYSUPDATE_IDLE      ? "Updates come from the SynthOS releases on the internet."
                           : st == SYSUPDATE_INSTALLED ? "The update is installed. Restart to use it."
                                                       : sysupdate_note();
        gfx_text_box(p->ui->c, (struct rect){r.x + 78, r.y + 40, r.w - 92, 18}, &font_small, line,
                     st == SYSUPDATE_FAILED ? style.error : style.secondary, ALIGN_LEFT);
    }
    end(p, NULL);
    section(p, NULL);
    if (st == SYSUPDATE_INSTALLED) {
        if (button(p, "Restart now", "The settings, files and apps stay as they are", "Restart"))
            gui_quit(QUIT_REBOOT);
    } else if (st == SYSUPDATE_AVAILABLE) {
        if (button(p, "Install the update", "Downloads it, then asks for a restart; files and settings stay",
                   "Update Now"))
            sysupdate_request(true);
    } else if (button(p, "Look for a newer SynthOS", NULL, "Check Now")) {
        sysupdate_request(false);
    }
    toggle_setting(p, "Check for updates automatically", "Once a day, with a notification", "autoupdate");
    end(p, "Updating replaces the system files only. If Secure Boot asks to enroll a key after the restart, choose "
           "the SynthOS key the same way as during the installation.");
}

static void pane_storage(struct page *p)
{
    section(p, NULL);
    int n = 0;
    for (struct mount *m = vfs_mounts(); m; m = m->next) {
        uint64_t total = 0, free = 0;
        if (!m->fs->statfs || m->fs->statfs(m->root, &total, &free) != 0 || !total)
            continue;
        n++;
        const char *title = !strcmp(m->path, "/") ? "System (in memory)" : !strcmp(m->path, "/home") ? "SynthOS HD"
                                                                                                   : m->path;
        char line[96], a[16], b[16];
        fmt_size(a, sizeof(a), free);
        fmt_size(b, sizeof(b), total);
        ksnprintf(line, sizeof(line), "%s available of %s  ·  %s  ·  %s", a, b, m->fs->name, m->path);
        struct rect r = row(p, NULL, NULL, 72, 0);
        if (p->query && found(p->query, title))
            p->hits += p->measure;
        if (p->measure || !p->ui->c)
            continue;
        gfx_symbol(p->ui->c, r.x + 16, r.y + 14, SYM_DISK, 32, style.secondary);
        gfx_text_box(p->ui->c, (struct rect){r.x + 60, r.y + 10, r.w - 80, 18}, &font_bold, title, style.text,
                     ALIGN_LEFT);
        struct rect bar = {r.x + 60, r.y + 34, r.w - 80, 8};
        gfx_round(p->ui->c, bar, 4, style.separator);
        int used = (int)((total - free) * (uint64_t)bar.w / total);
        gfx_round(p->ui->c, (struct rect){bar.x, bar.y, MAX(used, 8), bar.h}, 4, style.accent);
        gfx_text_box(p->ui->c, (struct rect){r.x + 60, r.y + 48, r.w - 80, 16}, &font_small, line, style.secondary,
                     ALIGN_LEFT);
    }
    if (!n)
        info(p, "Disks", "None");
    end(p, "SynthOS HD keeps /home. Files in other places live in memory until the computer turns off.");
}

static const char *const zone_values[] = {"-08:00", "-07:00", "-06:00", "-05:00", "-03:00", "+00:00", "+01:00",
                                          "+02:00", "+03:00", "+04:00", "+05:00", "+05:30", "+06:00", "+07:00",
                                          "+08:00", "+09:00", "+10:00", "+11:00", "+12:00"};
static const char *const zone_labels[] = {
    "UTC-08:00  Los Angeles",    "UTC-07:00  Denver",       "UTC-06:00  Chicago, Mexico City",
    "UTC-05:00  New York",       "UTC-03:00  Sao Paulo",    "UTC  London, Lisbon",
    "UTC+01:00  Berlin, Paris",  "UTC+02:00  Athens, Kaliningrad", "UTC+03:00  Moscow, Istanbul",
    "UTC+04:00  Dubai, Samara",  "UTC+05:00  Yekaterinburg", "UTC+05:30  Delhi",
    "UTC+06:00  Omsk, Almaty",   "UTC+07:00  Novosibirsk, Bangkok", "UTC+08:00  Beijing, Irkutsk",
    "UTC+09:00  Tokyo, Yakutsk", "UTC+10:00  Vladivostok, Sydney", "UTC+11:00  Magadan",
    "UTC+12:00  Kamchatka, Auckland",
};

static void pane_datetime(struct page *p)
{
    struct rtc_time t;
    time_local(&t);
    char now[48], time[24];
    gui_clock_time(&t, time, sizeof(time), false, true);
    ksnprintf(now, sizeof(now), "%s %u %s %u, %s", time_weekday_name(time_weekday(&t)), t.day,
              time_month_name(t.month), t.year, time);
    section(p, NULL);
    info(p, "Date and time", now);
    popup(p, "Time zone", NULL, "timezone", zone_labels, zone_values, (int)ARRAY_SIZE(zone_values));
    end(p, "The computer's clock keeps universal time (UTC); clocks you read, date and cal add the time zone.");
    section(p, "Clock");
    toggle_setting(p, "24-hour time", NULL, "clock24");
    toggle_setting(p, "Show seconds", "In the menu bar and the status pill", "clockseconds");
    toggle_setting(p, "Show the date", "In the menu bar, before the time", "clockdate");
    end(p, NULL);
}

/* ---- Appearance */

/* Wallpaper previews stay painted between openings of the window, on the heap: the kernel image has little room */
static struct canvas *thumbs, *look_thumbs;
static bool thumbs_dark;
static const struct gui_look *thumbs_look;

static bool thumbs_ready(void)
{
    if (!thumbs && (thumbs = kzalloc(sizeof(*thumbs) * (WALLS + 8))))
        look_thumbs = thumbs + WALLS;
    return thumbs;
}

static void make_look_thumbs(struct settings *s)
{
    if (!thumbs_ready())
        return;
    for (int i = 0; i < look_count() && i < 8; i++) {
        if (look_thumbs[i].px || !canvas_alloc(&look_thumbs[i], LOOK_W, LOOK_H))
            continue;
        const struct gui_look *l = look_get(i);
        wallpaper_paint(&look_thumbs[i], l->wallpaper, l->dark);
    }
}

static void draw_layout(struct canvas *c, struct rect r, const struct gui_look *l)
{
    uint32_t glass = l->dark ? RGBA(70, 64, 90, 200) : RGBA(255, 255, 255, 190);
    struct canvas k = *c;
    k.clip = rect_intersect(c->clip, r);
    int u = r.w / 44;
    struct rect win = {r.x + r.w / 4, r.y + r.h / 4, r.w / 2, r.h / 2};
    switch (l->dock) {
    case DOCK_CENTER:
        gfx_fill(&k, (struct rect){r.x, r.y, r.w, 4 * u}, glass);
        gfx_round(&k, (struct rect){r.x + r.w / 4, r.y + r.h - 9 * u, r.w / 2, 6 * u}, 3 * u, glass);
        break;
    case DOCK_RAIL:
        gfx_round(&k, (struct rect){r.x + 2 * u, r.y + 2 * u, 7 * u, r.h - 4 * u}, 3 * u, glass);
        win.x += 4 * u;
        break;
    case DOCK_CORNER:
        gfx_round(&k, (struct rect){r.x - 4 * u, r.y + r.h - 9 * u, 22 * u, 14 * u}, 4 * u, glass);
        win.x += 4 * u;
        break;
    }
    if (l->status == STATUS_PILL)
        gfx_round(&k, (struct rect){r.x + r.w - 15 * u, r.y + 2 * u, 13 * u, 3 * u}, (3 * u) / 2, glass);
    if (l->status == STATUS_ISLANDS) {
        gfx_round(&k, (struct rect){r.x + 2 * u, r.y + 2 * u, 14 * u, 3 * u}, (3 * u) / 2, glass);
        gfx_round(&k, (struct rect){r.x + r.w / 2 - 5 * u, r.y + 2 * u, 10 * u, 3 * u}, (3 * u) / 2, glass);
        gfx_round(&k, (struct rect){r.x + r.w - 11 * u, r.y + 2 * u, 9 * u, 3 * u}, (3 * u) / 2, glass);
    }
    gfx_round(&k, win, 2 * u, l->dark ? RGB(32, 30, 40) : RGB(250, 250, 252));
    gfx_round(&k, (struct rect){win.x, win.y, win.w, 3 * u}, 2 * u, l->dark ? RGB(46, 44, 56) : RGB(236, 236, 240));
}

static void pane_appearance(struct page *p)
{
    struct settings *s = p->s;
    section(p, "Look");
    struct rect r = custom(p, LOOK_H + 52, "Look Mono Halo Dune Mist");
    if (!p->measure) {
        make_look_thumbs(s);
        int n = look_count(), gap = CLAMP((r.w - 28 - n * LOOK_W) / MAX(n - 1, 1), 8, 40);
        int x0 = r.x + (r.w - n * LOOK_W - (n - 1) * gap) / 2;
        for (int i = 0; i < n && i < 8; i++) {
            const struct gui_look *l = look_get(i);
            struct rect t = {x0 + i * (LOOK_W + gap), r.y + 14, LOOK_W, LOOK_H};
            bool sel = l == look_current();
            if (p->ui->c && look_thumbs && look_thumbs[i].px) {
                gfx_blit_round(p->ui->c, t, &look_thumbs[i], 10, false);
                draw_layout(p->ui->c, t, l);
                gfx_round_frame(p->ui->c, t, 10, ALPHA(0, 30));
                if (sel)
                    gfx_round_frame(p->ui->c, rect_inset(t, -3), 13, style.accent);
                gfx_text_box(p->ui->c, (struct rect){t.x, t.y + t.h + 8, t.w, 18}, sel ? &font_bold : &font_sans,
                             l->title, style.text, ALIGN_CENTER);
            }
            struct rect hit = {t.x, t.y, t.w, t.h + 30};
            if (p->ui->e && p->ui->e->type == EV_MOUSE_DOWN && ui_hover(p->ui, hit)) {
                p->ui->consumed = true;
                apply("look", l->name);
            }
        }
    }
    end(p, look_current()->description);
    section(p, NULL);
    static const char *const modes[] = {"Auto", "Light", "Dark", "Timed"};
    static const char *const mode_values[] = {"auto", "light", "dark", "schedule"};
    choice(p, "Appearance", "Auto follows the look; Timed is dark from 19:00 to 7:00", "appearance", modes,
           mode_values, 4, 320);
    static const char *const accents[] = {"auto", "blue", "purple", "pink", "red", "orange", "yellow", "green", "graphite"};
    static const uint32_t swatches[] = {0, RGB(0, 122, 255), RGB(149, 61, 150), RGB(247, 79, 158), RGB(224, 56, 62),
                                        RGB(247, 130, 27), RGB(230, 168, 0), RGB(98, 186, 70), RGB(140, 140, 140)};
    r = row(p, "Accent color", NULL, 0, 9 * 24);
    if (!p->measure) {
        char value[16];
        current("accent", value, sizeof(value));
        for (int i = 0; i < 9; i++) {
            struct rect dot = ctl(r, 9 * 24, 18);
            dot.x += i * 24;
            dot.w = 18;
            uint32_t col = i ? swatches[i] : look_current()->accent;
            if (p->ui->c) {
                gfx_circle(p->ui->c, dot.x + 9, dot.y + 9, 8, col);
                gfx_ring(p->ui->c, dot.x + 9, dot.y + 9, 8, ALPHA(0, 40));
                if (!i)
                    gfx_ring(p->ui->c, dot.x + 9, dot.y + 9, 6, ALPHA(0xffffffffu, 200));
                if (!strcmp(value, accents[i]))
                    gfx_circle(p->ui->c, dot.x + 9, dot.y + 9, 3, RGB(255, 255, 255));
            }
            if (p->ui->e && p->ui->e->type == EV_MOUSE_DOWN && ui_hover(p->ui, dot)) {
                p->ui->consumed = true;
                apply("accent", accents[i]);
            }
        }
    }
    static const char *const shapes[] = {"Squircle", "Rounded", "Circle", "Square", "Leaf"};
    static const char *const shape_values[] = {"squircle", "rounded", "circle", "square", "leaf"};
    choice(p, "Icon shape", "Of every app icon: the Dock, Launchpad, menus and notifications", "iconshape", shapes,
           shape_values, 5, 400);
    end(p, NULL);
    section(p, "Glass");
    static const char *const glass[] = {"Liquid Glass", "Frosted"};
    static const char *const glass_values[] = {"liquid", "frosted"};
    choice(p, "Material", "Of menus, the Dock, widgets and sidebars", "glass", glass, glass_values, 2, 240);
    char material[16];
    current("glass", material, sizeof(material));
    if (!strcmp(material, "liquid")) {
        int k = (int)number("glassstrength", 70);
        picture(p, "glassstrength", k >= 50 ? "10" : "100");
        if (slider(p, "Liquid Glass effect", "How strongly the glass bends and shows what lies behind it", &k, 0,
                   100, "Subtle", "Strong"))
            apply_number("glassstrength", k);
    }
    if (strcmp(material, "solid")) {
        static const char *const effects[] = {"Halo", "Regular", "Clear", "Tinted", "Smoky", "Prism"};
        static const char *const effect_values[] = {"halo", "regular", "clear", "tinted", "smoky", "prism"};
        choice(p, "Effect", "Of every glass surface: menus, panels, widgets, the Dock", "glasseffect", effects,
               effect_values, 6, 420);
        int e = (int)number("glassedge", 0);
#ifdef __x86_64__
        bool edge = e > 0;
        if (toggle(p, "Edge highlight", "A rim of light along menus, panels and the Dock", &edge))
            apply_number("glassedge", e = edge ? 50 : 0);
        if (edge) {
#endif
            picture(p, "glassedge", e >= 50 ? "0" : "100");
            if (slider(p, "Edge brightness", "How bright the rim of light along the glass is", &e, 0, 100,
                       "None", "Bright"))
                apply_number("glassedge", e);
#ifdef __x86_64__
        }
#endif
#ifdef __x86_64__
        toggle_setting(p, "Clear frame", "A clear line round menus, panels, widgets and the Dock",
                       "glassframe");
#endif
        int f = (int)number("glassfrost", 50);
        picture(p, "glassfrost", f >= 50 ? "0" : "100");
        if (slider(p, "Frost", "How much the glass blurs what lies behind it", &f, 0, 100, "Sharp", "Frosted"))
            apply_number("glassfrost", f);
    }
    end(p, !strcmp(material, "solid") ? "Reduce transparency is on in Accessibility, so menus and the Dock are solid."
                                      : NULL);
    wallpaper_sections(p);
}

static void pane_access(struct page *p)
{
    struct settings *s = p->s;
    header(p, SYM_ACCESS, panes[P_ACCESS].color, "Accessibility",
           "Make SynthOS calmer and easier to read and to use with the keyboard and the mouse.");
    section(p, "Vision");
    bool narrator = gui_narrator_on;
    if (toggle(p, "Narrator", "A voice reads the window and control in front, what you type and notifications. "
                              "Ctrl+Win+Enter turns it on or off; Tab moves between controls", &narrator))
        apply("narrator", narrator ? "on" : "off");
    int zoom = wm_zoom() / 100;
    if (slider(p, "Zoom", "Make the screen bigger around the pointer: Win+Plus and Win+Minus, Win+Esc to stop",
               &zoom, 1, 8, "Off", "8x")) {
        char v[8];
        ksnprintf(v, sizeof(v), "%d", zoom * 100);
        apply("zoom", v);
    }
    bool contrast = is_on("highcontrast");
    if (toggle(p, "High contrast", "Black, white and yellow everywhere, nothing see-through (Alt+Shift+PrtScn)",
               &contrast))
        apply("highcontrast", contrast ? "on" : "off");
    bool still = !is_on("animations");
    if (toggle(p, "Reduce motion", "Windows, menus and the Dock appear without moving", &still))
        apply("animations", still ? "off" : "on");
    if (!still) {
        static const char *const speeds[] = {"Relaxed", "Normal", "Fast", "Fastest"};
        static const char *const speed_values[] = {"70", "100", "140", "200"};
        choice(p, "Animation speed", "How quickly windows open, close and move", "animspeed", speeds, speed_values,
               4, 300);
    }
    char glass[16];
    current("glass", glass, sizeof(glass));
    bool solid = !strcmp(glass, "solid");
    if (toggle(p, "Reduce transparency", "Solid colors instead of glass behind menus, the Dock and sidebars", &solid))
        apply("glass", solid ? "solid" : "liquid");
    static const char *const filter_labels[] = {"None", "Grayscale", "Inverted", "Contrast"};
    static const char *const filter_values[] = {"none", "grayscale", "invert", "contrast"};
    choice(p, "Color filter", "Change the colors of the whole screen", "colorfilter", filter_labels, filter_values, 4,
           340);
    end(p, NULL);
    section(p, "Motor");
    bool sticky = hal_sticky_keys(-1) >> 8 & 1;
    if (toggle(p, "Sticky Keys", "Shift, Ctrl and Alt pressed on their own hold for the next key; twice, they lock. "
                                 "Shift five times turns this on or off", &sticky))
        apply("stickykeys", sticky ? "on" : "off");
    if (button(p, "On-screen keyboard", "Type with the mouse or a touch screen into the window you were in",
               "Open"))
        gui_app_launch(gui_app_find("Keyboard"), NULL);
    if (link(p, panes[P_MOUSE].sym, panes[P_MOUSE].color, "Pointer speed and buttons", "Mouse"))
        go(s, P_MOUSE);
    if (link(p, panes[P_KEYBOARD].sym, panes[P_KEYBOARD].color, "Key repeat and shortcuts", "Keyboard"))
        go(s, P_KEYBOARD);
    if (link(p, panes[P_DISPLAYS].sym, panes[P_DISPLAYS].color, "Brightness and Night Shift", "Displays"))
        go(s, P_DISPLAYS);
    end(p, NULL);
}

/* ---- Desktop & Dock */

/* Control Center and the menu bar now live with the Dock: both are the frame of the desktop. */
static void control_sections(struct page *p)
{
    struct settings *s = p->s;
    static const char *const names[] = {"sound", "network", "display", "focus", "search"};
    static const char *const labels[] = {"Sound", "Network", "Display", "Focus", "Spotlight"};
    static const char *const descs[] = {"Volume, mute and the output", "Turn the network on or off, see the address",
                                        "Brightness, Night Shift and Dark Mode", "Do Not Disturb (shows while it is on)",
                                        "Search apps and files"};
    section(p, "Control Center");
    if (button(p, "Controls and their places", "Move, resize, remove and add the tiles of Control Center",
               "Edit Control Center..."))
        control_center_edit();
    if (button(p, "Start over with the standard tiles", NULL, "Reset"))
        apply("ccitems", "default");
    end(p, "Edit Controls at the bottom of Control Center does the same.");
    char list[64];
    current("menuextras", list, sizeof(list));
    section(p, "Show in Menu Bar");
    for (int i = 0; i < 5; i++) {
        bool on = strstr(list, names[i]) != NULL;
        if (toggle(p, labels[i], descs[i], &on)) {
            char out[64] = "";
            for (int k = 0; k < 5; k++) {
                bool want = k == i ? on : strstr(list, names[k]) != NULL;
                if (want) {
                    if (out[0])
                        str_append(out, ",", sizeof(out));
                    str_append(out, names[k], sizeof(out));
                }
            }
            apply("menuextras", out[0] ? out : "none");
        }
    }
    static const char *const bars[] = {"Menu Bar", "Floating Pill", "Islands"};
    static const char *const bar_values[] = {"menubar", "pill", "islands"};
    choice(p, "Status at the top", "The status bar belongs to the current look", "statusbar", bars, bar_values,
           3, 300);
    if (link(p, panes[P_DATETIME].sym, panes[P_DATETIME].color, "Clock", "Date & Time"))
        go(s, P_DATETIME);
    end(p, NULL);
}

static void pane_dock(struct page *p)
{
    section(p, "Dock");
    static const char *const sizes[] = {"Small", "Medium", "Large"};
    static const char *const size_values[] = {"small", "medium", "large"};
    choice(p, "Size", NULL, "docksize", sizes, size_values, 3, 240);
    toggle_setting(p, "Magnification", "Icons grow under the pointer", "magnify");
    static const char *const docks[] = {"Bottom", "Corner", "Side"};
    static const char *const dock_values[] = {"bottom", "corner", "side"};
    choice(p, "Position on screen", NULL, "dockstyle", docks, dock_values, 3, 240);
    static const char *const modes[] = {"Always", "Hide Automatically", "Off"};
    static const char *const mode_values[] = {"show", "autohide", "off"};
    choice(p, "Show the Dock", NULL, "dockmode", modes, mode_values, 3, 240);
    static const char *const naps[] = {"Never", "30 s", "1 min", "5 min"};
    static const char *const nap_values[] = {"0", "30", "60", "300"};
    choice(p, "Sleep when not used", "Only the icons stay, in gray, until the pointer comes", "docksleep",
           naps, nap_values, 4, 280);
    toggle_setting(p, "Animate opening applications", NULL, "dockbounce");
    toggle_setting(p, "Show indicators for open applications", NULL, "dockdots");
#ifdef __x86_64__
    toggle_setting(p, "Blur around the Dock with the Assistant", NULL, "dockfrost");
#endif
    toggle_setting(p, "Show previews of open windows", "Rest the pointer on an app to see and pick its windows",
                   "dockpreviews");
    if (button(p, "Icons in the Dock", "Drag icons onto the Dock, along it or off it", "Reset Icons"))
        apply("dockapps", "default");
    char title[64];
    ksnprintf(title, sizeof(title), "Start over with the layout of %s", look_current()->title);
    if (button(p, title, "Each look keeps its own Dock and menu bar", "Reset Layout"))
        look_reset();
    end(p, NULL);
    section(p, "Dock Effects");
    toggle_setting(p, "Icon colors under the icons", "Each icon pours its color into the glass under it",
                   "dockhalo");
    toggle_setting(p, "Light follows the pointer", "A light moves along the glass with the pointer", "dockspot");
    static const char *const fx[] = {"Subtle", "Normal", "Vivid"};
    static const char *const fx_values[] = {"subtle", "normal", "vivid"};
    choice(p, "Strength", "How strong these effects are", "dockfx", fx, fx_values, 3, 260);
    end(p, "When the Dock sleeps the effects fade with it.");
    section(p, "Desktop");
#ifdef __x86_64__
    static const char *const desks[] = {"Classic", "Board"};
    static const char *const desk_values[] = {"classic", "board"};
    choice(p, "Desktop", "Board: an endless desktop for notes, drawings, pictures and files", "desktopmode",
           desks, desk_values, 2, 200);
#endif
    toggle_setting(p, "Show SynthOS HD", NULL, "desktopdisk");
    toggle_setting(p, "Show other disks and USB drives", NULL, "desktopdrives");
    end(p, "A right click on a disk icon hides it too.");
    section(p, "Windows");
    toggle_setting(p, "Tile windows at the screen edges", "Drag a window to a side, a corner or the top; Super+arrows "
                                                          "do it from the keyboard", "snap");
    toggle_setting(p, "Minimize button", "The yellow button in the corner of every window; Cmd+M minimizes "
                                         "either way", "minbutton");
    end(p, "A right click on a window's title bar has Full Screen, Tile, Keep on Top and Minimize.");
    section(p, "Mission Control");
    static const char *const corners[] = {"Off", "Mission Control", "Desktop", "Launchpad", "Notifications",
                                          "Lock Screen", "Screenshot"};
    static const char *const corner_values[] = {"off", "mission", "desktop", "launchpad", "notifications", "lock",
                                                "screenshot"};
    static const char *const corner_keys[] = {"cornertl", "cornertr", "cornerbl", "cornerbr"};
    static const char *const corner_names[] = {"Top left hot corner", "Top right hot corner",
                                               "Bottom left hot corner", "Bottom right hot corner"};
    for (int i = 0; i < 4; i++)
        popup(p, corner_names[i], NULL, corner_keys[i], corners, corner_values, 7);
    info(p, "Show all windows", "F3 or Ctrl+Up");
    end(p, "Push the pointer into a corner of the screen to run what it is set to.");
    control_sections(p);
}

/* ---- Displays */

static int menu_display;
static struct display_mode menu_modes[24];
static char menu_labels[24][24];
static struct menu_item menu_items[24];

/* a new resolution stays only when confirmed: after 20 seconds without an answer the old one comes back, so a mode
   the screen cannot show undoes itself */
static char kept_key[16], kept_value[96];

static void keep_pick(struct window *owner, int index)
{
    UNUSED(owner);
    if (index == 0)
        apply(kept_key, kept_value);
}

static void pick_mode(struct window *owner, int index)
{
    UNUSED(owner);
    char value[24];
    ksnprintf(value, sizeof(value), "%ux%u", menu_modes[index].width, menu_modes[index].height);
    str_copy(kept_key, menu_display ? "resolution2" : "resolution", sizeof(kept_key));
    current(kept_key, kept_value, sizeof(kept_value));
    if (!strcmp(kept_value, value))
        return;
    apply(kept_key, value);
    static const char *const buttons[] = {"Revert", "Confirm"};
    char text[96];
    ksnprintf(text, sizeof(text), "The display now shows %s. Keep it?", value);
    ui_alert_timed(NULL, "Keep this resolution?", text, ICON_WARNING, buttons, 2, keep_pick, 20, 0);
}

/* a choice that moves the displays around: it asks to be kept, and without an answer goes back, so a screen
   that cannot be seen (a Virtual Display with no viewer) never strands the user */
static void kept_choice(struct page *p, const char *label, const char *desc, const char *key,
                        const char *const *labels, const char *const *values, int n, int width)
{
    char before[48], after[48];
    if (!p->measure)
        current(key, before, sizeof(before));
    choice(p, label, desc, key, labels, values, n, width);
    if (p->measure)
        return;
    current(key, after, sizeof(after));
    if (!strcmp(before, after))
        return;
    str_copy(kept_key, key, sizeof(kept_key));
    str_copy(kept_value, before, sizeof(kept_value));
    static const char *const buttons[] = {"Revert", "Confirm"};
    ui_alert_timed(NULL, "Keep this arrangement?", "Without an answer the displays go back in 20 seconds.",
                   ICON_WARNING, buttons, 2, keep_pick, 20, 0);
}

/* one display's part of a setting that lists every display ("uiscale" 150,auto; "rotation" 0,90) */
static void display_choice(struct page *p, const char *label, const char *key, int index,
                           const char *const *labels, const char *const *values, int n, int width)
{
    struct rect r = row(p, label, NULL, 0, width);
    if (p->measure)
        return;
    char list[96], parts[8][12] = {{0}};
    current(key, list, sizeof(list));
    int count = 0;
    for (const char *c = list; *c && count < 8; count++) {
        const char *comma = strchr(c, ',');
        size_t len = comma ? (size_t)(comma - c) : strlen(c);
        memcpy(parts[count], c, MIN(len, sizeof(parts[0]) - 1));
        c += len + (comma ? 1 : 0);
    }
    int sel = -1;
    for (int k = 0; k < n && index < count; k++)
        if (!strcmp(parts[index], values[k]))
            sel = k;
    if (!ui_segmented(p->ui, ctl(r, width, 24), labels, n, &sel) || index >= 8)
        return;
    str_copy(kept_key, key, sizeof(kept_key));
    str_copy(kept_value, list, sizeof(kept_value));
    str_copy(parts[index], values[sel], sizeof(parts[0]));
    list[0] = 0;
    for (int k = 0; k < MAX(count, index + 1); k++) {
        if (k)
            str_append(list, ",", sizeof(list));
        str_append(list, parts[k][0] ? parts[k] : values[0], sizeof(list));
    }
    apply(key, list);
    static const char *const buttons[] = {"Revert", "Confirm"};
    ui_alert_timed(NULL, "Keep this display setting?",
                   "Without an answer the display goes back in 20 seconds.", ICON_WARNING, buttons, 2,
                   keep_pick, 20, 0);
}

#ifdef __x86_64__
/* Arrangement: a display other than the main one is dragged by its picture and, let go, sits against the
   nearest edge of another (setting displaypos), as in Windows */
static int drag_screen = -1, drag_x, drag_y, grab_x, grab_y;

static bool touching_free(struct rect at, const struct rect *rects, int n, int self)
{
    for (int k = 0; k < n; k++)
        if (k != self && !rect_empty(rect_intersect(at, rects[k])))
            return false;
    return true;
}

static void arrange_drop(int n, int self, int want_x, int want_y)
{
    struct rect rects[MAX_SCREENS];
    struct rect main = wm_screen_rect(0);
    for (int i = 0; i < n && i < MAX_SCREENS; i++) {
        rects[i] = wm_screen_rect(i);
        rects[i].x -= main.x, rects[i].y -= main.y;
    }
    int w = rects[self].w, h = rects[self].h, best = -1;
    long best_d = 0;
    struct rect pick = rects[self];
    for (int k = 0; k < n; k++) {
        if (k == self)
            continue;
        struct rect o = rects[k];
        int ys = CLAMP(want_y, o.y - h + 48, o.y + o.h - 48),
            xs = CLAMP(want_x, o.x - w + 48, o.x + o.w - 48);
        struct rect c[4] = {
            {o.x + o.w, ys, w, h}, {o.x - w, ys, w, h}, {xs, o.y - h, w, h}, {xs, o.y + o.h, w, h}};
        for (int j = 0; j < 4; j++) {
            for (int snap = 0; snap < 2; snap++) { /* edges in line when near */
                struct rect t = c[j];
                if (snap && j < 2 && ABS(t.y - o.y) < 80)
                    t.y = o.y;
                if (snap && j >= 2 && ABS(t.x - o.x) < 80)
                    t.x = o.x;
                if (!touching_free(t, rects, n, self))
                    continue;
                long dx = t.x - want_x, dy = t.y - want_y, d = dx * dx + dy * dy - (snap ? 2000 : 0);
                if (best < 0 || d < best_d)
                    best = k, best_d = d, pick = t;
            }
        }
    }
    if (best < 0)
        return;
    rects[self] = pick;
    char list[160] = "", one[32];
    for (int i = 1; i < n; i++) {
        ksnprintf(one, sizeof(one), "%s%d:%d:%d", list[0] ? "," : "", gui_display_hal(i) + 1, rects[i].x,
                  rects[i].y);
        str_append(list, one, sizeof(list));
    }
    gui_setting("displaypos", list);
}

static void arrange_drag(struct page *p, int n, struct rect bounds, int scale, int ox, int oy)
{
    struct gui_event *e = p->ui->e;
    if (!e || n < 2)
        return;
    if (e->type == EV_MOUSE_DOWN && drag_screen < 0)
        for (int i = 1; i < n; i++) {
            struct rect a = wm_screen_rect(i);
            struct rect r = {ox + (a.x - bounds.x) / scale + 2, oy + (a.y - bounds.y) / scale + 2,
                             a.w / scale - 4, a.h / scale - 4};
            if (rect_contains(r, e->x, e->y)) {
                drag_screen = i, drag_x = r.x, drag_y = r.y, grab_x = e->x - r.x, grab_y = e->y - r.y;
                e->handled = true;
            }
        }
    else if (e->type == EV_MOUSE_MOVE && drag_screen >= 0) {
        drag_x = e->x - grab_x, drag_y = e->y - grab_y;
        if (p->ui->win)
            wm_invalidate(p->ui->win);
    } else if (e->type == EV_MOUSE_UP && drag_screen >= 0) {
        int self = drag_screen;
        drag_screen = -1;
        if (self < n) {
            struct rect main = wm_screen_rect(0);
            arrange_drop(n, self, (drag_x - 2 - ox) * scale + bounds.x - main.x,
                         (drag_y - 2 - oy) * scale + bounds.y - main.y);
        }
        if (p->ui->win)
            wm_invalidate(p->ui->win);
    }
}
#endif

static void pane_displays(struct page *p)
{
    int n = wm_screen_count();
    section(p, "Brightness");
    int b = (int)number("brightness", 100);
    picture(p, "brightness", b >= 60 ? "30" : "100");
    if (slider(p, "Brightness", "Dims the picture when the screen has no control of its own", &b, 10, 100, NULL,
               NULL))
        apply_number("brightness", b);
    static const char *const nights[] = {"Off", "On", "Scheduled"};
    static const char *const night_values[] = {"off", "on", "auto"};
    choice(p, "Night Shift", "Warmer colors in the evening (21:00 to 7:00)", "nightshift", nights, night_values, 3,
           300);
    int warm = (int)number("nightwarmth", 50);
    picture(p, "nightwarmth", warm >= 50 ? "0" : "100");
    if (slider(p, "Color temperature", NULL, &warm, 0, 100, "Less Warm", "More Warm"))
        apply_number("nightwarmth", warm);
    end(p, NULL);
    section(p, NULL);
    struct rect g = custom(p, 176, "Arrangement");
    if (!p->measure) {
        struct rect bounds = wm_screen_rect(0);
        for (int i = 1; i < n; i++)
            bounds = rect_union(bounds, wm_screen_rect(i));
        int scale = MAX(1, MAX(bounds.w / (g.w - 80) + 1, bounds.h / 120 + 1));
        int ox = g.x + (g.w - bounds.w / scale) / 2, oy = g.y + 16 + (120 - bounds.h / scale) / 2;
#ifdef __x86_64__
        arrange_drag(p, n, bounds, scale, ox, oy);
#endif
        for (int i = 0; i < n && p->ui->c; i++) {
            struct rect a = wm_screen_rect(i);
            struct rect r = {ox + (a.x - bounds.x) / scale + 2, oy + (a.y - bounds.y) / scale + 2, a.w / scale - 4,
                             a.h / scale - 4};
#ifdef __x86_64__
            if (i == drag_screen)
                r.x = drag_x, r.y = drag_y;
#endif
            const struct canvas *wp = desktop_wallpaper(i);
            struct canvas shot;
            if (wp && canvas_alloc(&shot, MAX(r.w, 1), MAX(r.h, 1))) {
                gfx_scale(&shot, (struct rect){0, 0, r.w, r.h}, wp, 255);
                gfx_blit_round(p->ui->c, r, &shot, 5, false);
                canvas_free(&shot);
            } else {
                gfx_round(p->ui->c, r, 5, style.control);
            }
            gfx_round_frame(p->ui->c, r, 5, i == 0 ? style.accent : ALPHA(0, 60));
            gfx_fill(p->ui->c, (struct rect){r.x + 4, r.y + 3, r.w - 8, 3}, ALPHA(0xffffffffu, 210));
            char label[8];
            ksnprintf(label, sizeof(label), "%d", i + 1);
            gfx_text_box(p->ui->c, r, &font_title, label, RGB(255, 255, 255), ALIGN_CENTER);
        }
        if (p->ui->c)
            gfx_text_box(p->ui->c, (struct rect){g.x, g.y + 148, g.w, 18}, &font_small,
                         n > 1 ? "Drag the displays to arrange them; display 1 has the Dock"
                         : !strcmp(hal_screen_name(0), "UEFI framebuffer")
                             ? "The firmware lights only this monitor"
                             : "One display in use",
                         style.secondary, ALIGN_CENTER);
    }
    if (hal_screen_count() > 1) {
        static const char *const labels[] = {"Right", "Left", "Above", "Below", "Off"};
        static const char *const values[] = {"right", "left", "above", "below", "off"};
        kept_choice(p, hal_screen_count() > 2 ? "Other displays" : "Second display", NULL, "arrange", labels,
                    values, 5, 320);
#ifdef __x86_64__
        static const char *const mains[] = {"Display 1", "Display 2", "Display 3", "Display 4",
                                            "Display 5", "Display 6", "Display 7", "Display 8"};
        static const char *const main_values[] = {"1", "2", "3", "4", "5", "6", "7", "8"};
        kept_choice(p, "Main display", "Dock and menu bar", "maindisplay", mains, main_values,
                    MIN(hal_screen_count(), 8), 320);
#endif
    }
#ifdef __x86_64__
    char how[200];
    uint32_t ip = 0, mask;
    char addr[20] = "this computer";
    if (net_interface_addr(0, &ip, &mask))
        net_format_ip(ip, addr, sizeof(addr));
    ksnprintf(how, sizeof(how), "A tablet or another computer as a second screen: a VNC viewer to %s:5901%s",
              addr,
              remote_has_password() ? ", with the Sharing password"
                                    : ". Set a password in General > Sharing first");
    toggle_setting(p, "Virtual Display", how, "virtualdisplay");
#endif
    end(p, NULL);
    for (int i = 0; i < n; i++) {
        int hal = gui_display_hal(i);
        char title[64], res[32];
#ifdef __x86_64__
        char monitor[32];
        if (!hal_screen_monitor(hal, monitor, sizeof(monitor)))
            str_copy(monitor, hal_screen_name(hal), sizeof(monitor));
        ksnprintf(title, sizeof(title), "Display %d - %s", i + 1, monitor);
#else
        ksnprintf(title, sizeof(title), "Display %d - %s", i + 1, hal_screen_name(hal));
#endif
        section(p, title);
        struct rect a = wm_screen_rect(i);
        int factor = wm_screen_scale(i);
        ksnprintf(res, sizeof(res), "%d x %d", (a.w * factor + 50) / 100, (a.h * factor + 50) / 100);
        struct rect r = row(p, "Resolution", NULL, 0, 160);
        if (!p->measure) {
            struct rect b = ctl(r, 160, 24);
            bool hot = ui_hover(p->ui, b);
            if (p->ui->c) {
                ui_glass_face(p->ui->c, b, 0, hot, false);
                gfx_text_box(p->ui->c, (struct rect){b.x + 12, b.y, b.w - 36, b.h}, &font_sans, res, style.text,
                             ALIGN_LEFT);
                gfx_symbol(p->ui->c, b.x + b.w - 20, b.y + 4, SYM_DOWN, 16, style.secondary);
            }
            if (p->ui->e && p->ui->e->type == EV_MOUSE_DOWN && hot && i < 2) {
                p->ui->consumed = true;
                int count = hal_screen_modes(hal, menu_modes, 24);
                for (int k = 0; k < count; k++) {
                    ksnprintf(menu_labels[k], sizeof(menu_labels[k]), "%u x %u", menu_modes[k].width,
                              menu_modes[k].height);
                    menu_items[k] = (struct menu_item){menu_labels[k], 0, NULL};
                }
                menu_display = i;
                if (count)
                    ui_menu_items(p->ui->win, b.x, b.y + b.h + 2, menu_items, count, pick_mode);
            }
        }
#ifdef __x86_64__
        static const char *const scales[] = {"Auto", "100%", "125%", "150%", "175%", "200%"};
        static const char *const scale_values[] = {"auto", "100", "125", "150", "175", "200"};
        display_choice(p, "Scale", "uiscale", i, scales, scale_values, 6, 380);
#else
        static const char *const scales[] = {"Auto", "100%", "200%", "300%"};
        static const char *const scale_values[] = {"auto", "1", "2", "3"};
        display_choice(p, "Scale", "uiscale", i, scales, scale_values, 4, 280);
#endif
        static const char *const turns[] = {"Standard", "90°", "180°", "270°"};
        static const char *const turn_values[] = {"0", "90", "180", "270"};
        display_choice(p, "Rotation", "rotation", i, turns, turn_values, 4, 280);
        end(p, NULL);
    }
}

/* ---- Wallpaper */

static void make_thumbs(struct settings *s)
{
    if (!thumbs_ready())
        return;
    if (thumbs[0].px && thumbs_dark == style.dark && thumbs_look == look_current())
        return;
    for (int i = 0; i < WALLS; i++) {
        if (!thumbs[i].px && !canvas_alloc(&thumbs[i], THUMB_W, THUMB_H))
            continue;
        wallpaper_paint(&thumbs[i], i ? wall_values[i] : look_current()->wallpaper, style.dark);
    }
    thumbs_dark = style.dark;
    thumbs_look = look_current();
}

static void wallpaper_sections(struct page *p)
{
    struct settings *s = p->s;
    char value[PATH_MAX_LEN];
    current("wallpaper", value, sizeof(value));
    const char *shown = value;
    for (int i = 0; i < WALLS; i++)
        if (!strcmp(value, wall_values[i]))
            shown = wall_names[i];
    section(p, "Wallpaper");
    struct rect r = custom(p, 132, "Current wallpaper");
    if (!p->measure && p->ui->c) {
        const struct canvas *wp = desktop_wallpaper(0);
        struct rect big = {r.x + 16, r.y + 16, 160, 100};
        struct canvas shot;
        if (wp && canvas_alloc(&shot, big.w, big.h)) {
            gfx_scale(&shot, (struct rect){0, 0, big.w, big.h}, wp, 255);
            gfx_blit_round(p->ui->c, big, &shot, 8, false);
            canvas_free(&shot);
            gfx_round_frame(p->ui->c, big, 8, ALPHA(0, 30));
        }
        gfx_text_box(p->ui->c, (struct rect){big.x + big.w + 20, big.y + 26, r.w - 220, 24}, &font_title, shown,
                     style.text, ALIGN_LEFT);
        gfx_text_box(p->ui->c, (struct rect){big.x + big.w + 20, big.y + 54, r.w - 220, 18}, &font_sans,
                     style.dark ? "Dark variant" : "Light variant", style.secondary, ALIGN_LEFT);
    }
    end(p, NULL);
    section(p, "Dynamic Wallpapers");
    int cols = MAX(1, (p->w - 28 + 16) / (THUMB_W + 16));
    int rows = (WALLS + cols - 1) / cols;
    r = custom(p, rows * (THUMB_H + 34) + 18, "Dune Mist Night Sunset Waves Hills Aurora Synthwave Solid");
    if (!p->measure) {
        make_thumbs(s);
        int x0 = r.x + (r.w - cols * THUMB_W - (cols - 1) * 16) / 2;
        for (int i = 0; i < WALLS; i++) {
            struct rect t = {x0 + (i % cols) * (THUMB_W + 16), r.y + 16 + (i / cols) * (THUMB_H + 34), THUMB_W,
                             THUMB_H};
            bool sel = !strcmp(value, wall_values[i]);
            if (p->ui->c && thumbs && thumbs[i].px) {
                gfx_blit_round(p->ui->c, t, &thumbs[i], 8, false);
                gfx_round_frame(p->ui->c, t, 8, ALPHA(0, 30));
                if (sel)
                    gfx_round_frame(p->ui->c, rect_inset(t, -3), 11, style.accent);
                gfx_text_box(p->ui->c, (struct rect){t.x, t.y + t.h + 6, t.w, 18}, &font_sans, wall_names[i],
                             style.text, ALIGN_CENTER);
            }
            if (p->ui->e && p->ui->e->type == EV_MOUSE_DOWN && ui_hover(p->ui, t)) {
                p->ui->consumed = true;
                apply("wallpaper", wall_values[i]);
            }
        }
    }
    end(p, NULL);
    section(p, "From the Internet");
    if (button(p, "Photo of the day", "Bing's picture of the day, saved in ~/Pictures/Wallpapers", "Download"))
        wallpaper_fetch("bing");
    if (button(p, "Random photo", "A new photo from picsum.photos", "Download"))
        wallpaper_fetch("random");
    s->wallpaper_url.complete = COMPLETE_URL;
    s->wallpaper_file.complete = COMPLETE_OFF;
    bool fetch = field(p, "From a link", NULL, &s->wallpaper_url, "https://example.com/picture.jpg", 280);
    if (fetch && s->wallpaper_url.len)
        wallpaper_fetch(s->wallpaper_url.buf);
    end(p, NULL);
    section(p, "Your Picture");
    if (field(p, "Picture file", "PNG, JPEG, GIF or BMP", &s->wallpaper_file, "/home/Pictures/photo.jpg", 280) &&
        s->wallpaper_file.len)
        apply("wallpaper", s->wallpaper_file.buf);
    end(p, "In Photos, ... > Set as Wallpaper does the same for the picture you are looking at.");
}

/* ---- Lock Screen, Privacy, Users */

#ifdef __x86_64__
static bool listed(const char *list, const char *word)
{
    size_t n = strlen(word);
    for (const char *q = list; *q;) {
        const char *e = q;
        while (*e && *e != ',')
            e++;
        if ((size_t)(e - q) == n && !strncmp(q, word, n))
            return true;
        q = *e ? e + 1 : e;
    }
    return false;
}

/* what someone who has not signed in may do on the lock screen (the lockallow setting) */
static void lock_rights(struct page *p)
{
    static const char *const keys[] = {"control", "network", "connect", "dark",   "night", "focus",
                                       "display", "sound",   "media",   "layout", "power"};
    static const char *const titles[] = {"Control Center",
                                         "    Network",
                                         "    Connectivity",
                                         "    Dark Mode",
                                         "    Night Shift",
                                         "    Focus",
                                         "    Display",
                                         "    Sound",
                                         "    Now Playing",
                                         "Switch the keyboard layout",
                                         "Sleep, Restart and Shut Down"};
    char allow[192];
    current("lockallow", allow, sizeof(allow));
    section(p, "Without Signing In");
    for (int i = 0; i < (int)ARRAY_SIZE(keys); i++) {
        if (i >= 1 && i <= 8 && !listed(allow, "control"))
            continue; /* its tiles matter only while the Control Center may open */
        bool on = listed(allow, keys[i]);
        if (!toggle(p, titles[i], i == 0 ? "Opened from the lock screen by anyone at the computer" : NULL,
                    &on))
            continue;
        char out[192] = "";
        size_t n = 0;
        for (int k = 0; k < (int)ARRAY_SIZE(keys); k++)
            if (k == i ? on : listed(allow, keys[k]))
                n += (size_t)ksnprintf(out + n, sizeof(out) - n, "%s%s", n ? "," : "", keys[k]);
        apply("lockallow", n ? out : "none");
    }
    end(p, "What someone who has not signed in may do on the lock screen.");
}
#endif

static void pane_lock(struct page *p)
{
    struct settings *s = p->s;
    static const char *const labels[] = {"Never",      "After 1 minute",   "After 2 minutes", "After 5 minutes",
                                         "After 10 minutes", "After 15 minutes", "After 30 minutes", "After 1 hour"};
    static const char *const values[] = {"0", "1", "2", "5", "10", "15", "30", "60"};
    section(p, NULL);
    popup(p, "Lock the screen when idle", NULL, "locktime", labels, values, 8);
#ifdef __x86_64__
    if (!s->lock_message_read) {
        char msg[96];
        current("lockmessage", msg, sizeof(msg));
        ui_text_set(&s->lock_message, msg);
        s->lock_message_read = true;
    }
    if (field(p, "Message", "Shown under the clock; Enter saves it", &s->lock_message,
              "If found, please call…", 260))
        apply("lockmessage", s->lock_message.buf);
    if (button(p, "Widgets", "Move, resize, add and remove them as on the desktop", "Edit Widgets...")) {
        p->ui->win = NULL;
        gui_lock_edit();
    }
#endif
    end(p, NULL);
#ifdef __x86_64__
    lock_rights(p);
#endif
    const struct user *me = user_current();
    char value[USER_NAME_MAX + 4], title[96];
    current("autologin", value, sizeof(value));
    bool automatic = !strcmp(value, me->name);
    section(p, "When SynthOS Starts");
    ksnprintf(title, sizeof(title), "Log in automatically as %s", me->full);
    if (toggle(p, title, "Skip the login screen at boot", &automatic))
        apply("autologin", automatic ? me->name : "off");
    if (link(p, panes[P_USERS].sym, panes[P_USERS].color, "Password", me->has_password ? "Set" : "Not set"))
        go(s, P_USERS);
    end(p, NULL);
    section(p, NULL);
    if (button(p, "Lock the screen now", "Super+L does it too", "Lock Screen")) {
        p->ui->win = NULL;
        gui_lock();
    }
    end(p, NULL);
}

/* the batteries, Low Power Mode, and what the power button, the lid and sleep do */
static void pane_battery(struct page *p)
{
    struct battery_info b[2];
    int n = hal_batteries(b, 2), ac = hal_ac_online();
    char text[96];
    section(p, "Battery");
    for (int i = 0; i < n; i++) {
        if (b[i].minutes >= 0)
            ksnprintf(text, sizeof(text), "%d%%, %s, %d:%02d %s", b[i].percent,
                      b[i].charging ? "charging" : b[i].discharging ? "on battery" : "not charging",
                      b[i].minutes / 60, b[i].minutes % 60, b[i].charging ? "until full" : "remaining");
        else
            ksnprintf(text, sizeof(text), "%d%%, %s", b[i].percent,
                      b[i].charging ? "charging" : b[i].discharging ? "on battery" : "not charging");
        row(p, b[i].model[0] ? b[i].model : b[i].name, text, 0, 0);
        if (b[i].design) {
            ksnprintf(text, sizeof(text), "%u%% of its capacity when new",
                      (unsigned)((uint64_t)b[i].full * 100 / b[i].design));
            if (b[i].cycles)
                ksnprintf(text + strlen(text), sizeof(text) - strlen(text), ", %u charge cycles",
                          (unsigned)b[i].cycles);
            row(p, "Battery health", text, 0, 0);
        }
    }
    if (!n)
        row(p, "No battery", "This computer runs from the mains", 0, 0);
    if (ac >= 0)
        row(p, "Power source", ac ? "Power adapter" : "Battery", 0, 0);
    end(p, NULL);
    section(p, NULL);
    static const char *const lows[] = {"Never", "Always", "Only on Battery"};
    static const char *const low_values[] = {"off", "on", "battery"};
    choice(p, "Low Power Mode", "Fewer frames while things move and a dimmer screen", "lowpower", lows, low_values, 3,
           340);
    end(p, NULL);
    section(p, "Buttons and Lid");
    static const char *const buttons[] = {"Ask", "Shut down", "Sleep", "Do nothing"};
    static const char *const button_values[] = {"ask", "shutdown", "sleep", "nothing"};
    popup(p, "Power button", NULL, "powerbutton", buttons, button_values, 4);
    static const char *const lids[] = {"Lock and turn off the screen", "Sleep", "Do nothing"};
    static const char *const lid_values[] = {"lock", "sleep", "nothing"};
    popup(p, "Closing the lid", NULL, "lidclose", lids, lid_values, 3);
    end(p, NULL);
    section(p, NULL);
    char why[96];
    bool s3 = hal_can_suspend(why, sizeof(why));
    if (!s3)
        ksnprintf(text, sizeof(text), "Only the screen turns off: %s", why);
    if (button(p, "Sleep", s3 ? "Suspend to RAM (S3): wakes on a key, the power button or the lid" : text, "Sleep")) {
        p->ui->win = NULL;
        gui_sleep();
    }
    end(p, NULL);
}

#ifdef __x86_64__
static void vault_section(struct page *p);
#endif

static void pane_privacy(struct page *p)
{
    struct settings *s = p->s;
    header(p, SYM_HAND, panes[P_PRIVACY].color, "Privacy & Security",
           "HTTPS checks every server against trusted root certificates; sites keep cookies only until you turn "
           "the computer off.");
    char roots[32], cookies[32];
    ksnprintf(roots, sizeof(roots), "%d trusted", tls_roots_count());
    ksnprintf(cookies, sizeof(cookies), "%d stored", http_cookie_count());
    section(p, "Internet");
    struct rect r = row(p, "Root certificates", roots, 0, 90);
    if (!p->measure && ui_button(p->ui, ctl(r, 90, 26), "Reload")) {
        tls_roots_load();
        gui_notify("Certificates", "Reloaded /etc/certs and /home/certs.");
    }
    r = row(p, "Cookies", cookies, 0, 90);
    if (!p->measure && ui_button(p->ui, ctl(r, 90, 26), "Clear"))
        http_cookies_clear();
    end(p, "To trust another root, put its .pem file in /home/certs and press Reload.");
    section(p, "Security");
    if (link(p, panes[P_LOCK].sym, panes[P_LOCK].color, "Screen lock", number("locktime", 0) ? "When idle" : "Manual"))
        go(s, P_LOCK);
    if (link(p, panes[P_USERS].sym, panes[P_USERS].color, "Passwords", NULL))
        go(s, P_USERS);
    end(p, NULL);
#ifdef __x86_64__
    vault_section(p);
    static struct appperm list[64];
    int n = appperm_list(list, 64);
    section(p, "Network Access by Program");
    for (int i = 0; i < n; i++) {
        bool on = list[i].allow;
        if (toggle(p, list[i].program, on ? "May use the network" : "Blocked", &on))
            appperm_set(list[i].program, list[i].what, on);
    }
    if (!n)
        row(p, "No Windows program has used the network yet", NULL, 0, 0);
    end(p, "A program shows up here the first time it connects. Turn it off to block it.");
    section(p, "Transparency");
    if (button(p, "What the system did", "Settings it changed, rules it ran, programs that went online",
               "Show"))
        gui_terminal_run("activity");
    end(p, NULL);
#endif
}

static struct settings *dialog_settings(struct window *w)
{
    return wm_window_alive(w) ? w->data : NULL;
}

#ifdef __x86_64__
#define VAULT_MB 64

static void done_vault_unlock(struct window *w, const char *value)
{
    if (!dialog_settings(w) || !*value)
        return;
    int err = vault_open(value);
    if (err)
        gui_message("The vault stays locked", err == E_PERM ? "The password is wrong." : err_str(err));
    wm_invalidate(w);
}

static void done_vault_create(struct window *w, const char *value)
{
    if (!dialog_settings(w) || !*value)
        return;
    char recovery[48], text[256];
    int err = vault_make(VAULT_MB, value, recovery);
    if (err) {
        gui_message("The vault was not created", err == E_RANGE ? "The password needs at least 4 characters."
                                                 : err == E_NOSPC ? "There is not enough room in your home folder."
                                                                  : err_str(err));
    } else {
        ksnprintf(text, sizeof(text), "Write this recovery key down and keep it apart from the computer. It opens "
                  "the vault when the password is forgotten (vault unlock --recovery KEY):\n\n%s", recovery);
        gui_message("Vault created", text);
    }
    wm_invalidate(w);
}

/* the encrypted folder /home/Vault (kernel/fs/crypt.c) */
static void vault_section(struct page *p)
{
    section(p, "Vault");
    int state = vault_state();
    if (state < 0) {
        if (button(p, "Encrypted folder", "A 64 MB folder at /home/Vault that opens only with its password",
                   "Create..."))
            ui_prompt_secret(p->ui->win, "Create Vault", "Choose a password for the vault (at least 4 characters):",
                             done_vault_create);
    } else if (state == 0) {
        if (button(p, "Vault", "Locked: its files are encrypted", "Unlock..."))
            ui_prompt_secret(p->ui->win, "Unlock Vault", "The password of the vault:", done_vault_unlock);
    } else if (button(p, "Vault", "Unlocked at /home/Vault", "Lock")) {
        int err = vault_close();
        if (err)
            gui_message("The vault stays unlocked",
                        err == E_BUSY ? "A file in it is still open; close it first." : err_str(err));
    }
    end(p, "Files in the vault are encrypted with AES-256-XTS. Disks and partitions: crypt in the terminal.");
}
#endif

static void done_password(struct window *w, const char *value)
{
    struct settings *s = dialog_settings(w);
    if (!s || !s->pending_user[0])
        return;
    int err = user_set_password(s->pending_user, value);
    if (err)
        gui_message("The password could not be changed", err_str(err));
    else
        gui_notify("Password changed", *value ? "The new password is in effect." : "The password was removed.");
    s->pending_user[0] = 0;
    wm_invalidate(w);
}

static void done_new_user_password(struct window *w, const char *value)
{
    struct settings *s = dialog_settings(w);
    if (!s || !s->pending_user[0])
        return;
    int err = user_add(s->pending_user, s->pending_user, value, false);
    if (err)
        gui_message("The user could not be created",
                    err == E_EXIST ? "A user with this name already exists." : err == E_INVAL
                                                                                 ? "Use lowercase letters, digits, - and _."
                                                                                 : err_str(err));
    s->pending_user[0] = 0;
    wm_invalidate(w);
}

static void done_new_user(struct window *w, const char *value)
{
    struct settings *s = dialog_settings(w);
    if (!s || !*value)
        return;
    if (!user_name_valid(value)) {
        gui_message("Invalid user name", "Use lowercase letters, digits, - and _.");
        return;
    }
    str_copy(s->pending_user, value, sizeof(s->pending_user));
    ui_prompt_secret(w, "Password", "Choose a password for the new user (leave empty for none):",
                     done_new_user_password);
}

static void done_delete(struct window *w, const char *value)
{
    UNUSED(value);
    struct settings *s = dialog_settings(w);
    if (!s || !s->pending_user[0])
        return;
    int err = user_delete(s->pending_user);
    if (err)
        gui_message("The user could not be deleted", err == E_BUSY ? "You can't delete root or yourself." : err_str(err));
    s->pending_user[0] = 0;
    wm_invalidate(w);
}

static void avatar(struct canvas *c, int x, int y, int size, const char *name, bool me)
{
    uint32_t col = me ? style.accent : RGB(142, 142, 150);
    struct rect r = {x, y, size, size};
    gfx_round_gradient(c, r, size / 2, color_shade(col, 30), col);
    char initial[2] = {name[0] >= 'a' && name[0] <= 'z' ? (char)(name[0] - 32) : name[0], 0};
    gfx_text_box(c, r, size >= 36 ? &font_title : &font_bold, initial, RGB(255, 255, 255), ALIGN_CENTER);
}

static void pane_users(struct page *p)
{
    struct settings *s = p->s;
    const struct user *me = user_current();
    int n = users_count();
    section(p, NULL);
    for (int i = 0; i < n; i++) {
        const struct user *u = users_get(i);
        char name[96], sub[96];
        ksnprintf(name, sizeof(name), "%s%s", u->full, u == me ? "  (you)" : "");
        ksnprintf(sub, sizeof(sub), "%s  ·  %s  ·  %s", u->name, u->admin ? "Admin" : "Standard",
                  u->has_password ? "Password set" : "No password");
        struct rect r = row(p, NULL, NULL, 60, 0);
        if (p->query && (found(p->query, u->full) || found(p->query, u->name)))
            p->hits += p->measure;
        if (p->measure)
            continue;
        if (p->ui->c) {
            avatar(p->ui->c, r.x + 14, r.y + 10, 40, u->full, u == me);
            gfx_text_box(p->ui->c, (struct rect){r.x + 66, r.y + 12, r.w / 2, 18}, &font_bold, name, style.text,
                         ALIGN_LEFT);
            gfx_text_box(p->ui->c, (struct rect){r.x + 66, r.y + 32, r.w / 2, 16}, &font_small, sub, style.secondary,
                         ALIGN_LEFT);
        }
        bool may = me->admin || u == me;
        if (may && ui_button(p->ui, (struct rect){r.x + r.w - (i && u != me ? 222 : 142), r.y + 16, 128, 28},
                             "Password...")) {
            str_copy(s->pending_user, u->name, sizeof(s->pending_user));
            ui_prompt_secret(p->ui->win, "Change Password", "Enter a new password (leave empty to remove it):",
                             done_password);
        }
        if (me->admin && i && u != me && ui_button(p->ui, (struct rect){r.x + r.w - 86, r.y + 16, 72, 28}, "Delete")) {
            char msg[128];
            ksnprintf(msg, sizeof(msg), "Delete the user \"%s\"? The home folder %s is kept.", u->name, u->home);
            str_copy(s->pending_user, u->name, sizeof(s->pending_user));
            ui_confirm(p->ui->win, "Delete User", msg, done_delete);
        }
    }
    end(p, NULL);
    if (!me->admin)
        return;
    section(p, NULL);
    if (button(p, "Add a person who uses this computer", NULL, "Add User..."))
        ui_prompt(p->ui->win, "New User", "Short name for the new account (lowercase):", "", done_new_user);
    end(p, "Every user has their own /home folder, desktop, Dock and settings.");
}

/* ---- Devices: everything plugged in, each with its own page */

static const char *lang_summary(char *buf, size_t cap)
{
    int list[32], n = keymap_order(list, 32);
    buf[0] = 0;
    for (int i = 0; i < n; i++) {
        const char *title;
        keymap_layout_name(list[i], &title);
        if (i)
            str_append(buf, ", ", cap);
        str_append(buf, title, cap);
    }
    return buf;
}

static void pane_devices(struct page *p)
{
    struct settings *s = p->s;
    header(p, SYM_USB, panes[P_DEVICES].color, "Devices",
           "The keyboard, the mouse, sound, displays and what is plugged into USB.");
    section(p, "Input");
    char langs[96], speed[24];
    if (link(p, SYM_KEYBOARD, panes[P_KEYBOARD].color, "Keyboard", lang_summary(langs, sizeof(langs))))
        go(s, P_KEYBOARD);
    ksnprintf(speed, sizeof(speed), "Speed %ld of 10", number("mousespeed", 5));
    if (link(p, SYM_MOUSE, panes[P_MOUSE].color, "Mouse", speed))
        go(s, P_MOUSE);
    end(p, "PS/2 and USB keyboards and mice work the same.");
    section(p, "Sound");
    const char *dev = hal_audio_name();
    info(p, "Speakers and headphones", dev && *dev ? dev : "None found");
    bool recording = false, mic = hal_audio_record_present(&recording);
    info(p, "Microphone", !mic ? "None found (recording works with Intel HD Audio and USB microphones)"
                          : recording ? "In use now" : "Ready");
    if (link(p, panes[P_SOUND].sym, panes[P_SOUND].color, "Volume and alerts", "Sound & Notifications"))
        go(s, P_SOUND);
    end(p, "Sound plays through Intel HD Audio (Realtek and other codecs), AC'97 and USB audio; the microphone "
           "records through Intel HD Audio or USB.");
    section(p, "Displays");
    for (int i = 0; i < wm_screen_count(); i++) {
        struct rect a = wm_screen_rect(i);
        char size[32];
        ksnprintf(size, sizeof(size), "%d x %d", a.w, a.h);
        const char *name = hal_screen_name(gui_display_hal(i));
#ifdef __x86_64__
        char monitor[64], model[32];
        if (name && *name && hal_screen_monitor(gui_display_hal(i), model, sizeof(model))) {
            ksnprintf(monitor, sizeof(monitor), "%s on %s", model, name);
            name = monitor;
        }
#endif
        info(p, name && *name ? name : "Display", size);
    }
    if (link(p, panes[P_DISPLAYS].sym, panes[P_DISPLAYS].color, "Resolution, brightness, Night Shift", "Displays"))
        go(s, P_DISPLAYS);
    end(p, NULL);
    section(p, "USB");
    static struct usb_info usb[16];
    int n = hal_usb_devices(usb, (int)ARRAY_SIZE(usb));
    if (n <= 0)
        row(p, "Nothing is plugged into USB", NULL, 0, 0);
    for (int i = 0; i < n; i++) {
        char detail[48];
        ksnprintf(detail, sizeof(detail), "%s · %04x:%04x", usb[i].driver[0] ? usb[i].driver : "no driver",
                  usb[i].vendor, usb[i].product);
        info(p, usb[i].name[0] ? usb[i].name : "USB device", detail);
    }
    end(p, "Keyboards, mice and flash drives work over USB 1.1, 2.0 and 3.x.");
    section(p, NULL);
    if (link(p, panes[P_STORAGE].sym, panes[P_STORAGE].color, "Disks", "Storage"))
        go(s, P_STORAGE);
    end(p, NULL);
}

/* ---- Language & Region: the input languages in order (the first is primary) and the regional formats */

static void set_languages(const int *list, int n)
{
    char out[256] = "";
    for (int i = 0; i < n; i++) {
        if (i)
            str_append(out, ",", sizeof(out));
        str_append(out, keymap_layout_name(list[i], NULL), sizeof(out));
    }
    apply("keyboard", out);
    chrome_changed();
}

#ifdef __x86_64__
/* layouts of one language: the first is the usual one, the others are offered as its layouts, not as
 * languages */
static const char *const families[][5] = {{"us", "gb", "dvorak", "colemak", NULL}, {"ru", "ruphon", NULL}};
static const char *const family_labels[][4] = {{"US", "British", "Dvorak", "Colemak"},
                                               {"Standard", "Phonetic"}};

static int family_of(int layout, int *pos)
{
    const char *name = keymap_layout_name(layout, NULL);
    for (int f = 0; f < (int)ARRAY_SIZE(families); f++)
        for (int k = 0; families[f][k]; k++)
            if (!strcmp(families[f][k], name)) {
                *pos = k;
                return f;
            }
    return -1;
}

static int layout_index(const char *name)
{
    for (int i = 0; i < keymap_count(); i++)
        if (!strcmp(keymap_layout_name(i, NULL), name))
            return i;
    return -1;
}
#endif

static void pane_language(struct page *p)
{
    struct settings *s = p->s;
    int list[32], n = keymap_order(list, 32);
    section(p, "Preferred Languages");
    for (int i = 0; i < n; i++) {
        const char *title;
        keymap_layout_name(list[i], &title);
        struct rect r = row(p, NULL, NULL, 48, 0);
        if (p->query && (found(p->query, title) || found(p->query, keymap_native(list[i]))))
            p->hits += p->measure;
        if (p->measure)
            continue;
        if (p->ui->c) {
            struct rect badge = {r.x + 12, r.y + 12, 30, 24};
            gfx_round(p->ui->c, badge, 6, i ? style.control : style.accent);
            gfx_text_box(p->ui->c, badge, &font_bold, keymap_short(list[i]), i ? style.text : RGB(255, 255, 255),
                         ALIGN_CENTER);
            gfx_text_box(p->ui->c, (struct rect){r.x + 54, r.y + 6, r.w - 200, 18}, &font_sans, keymap_native(list[i]),
                         style.text, ALIGN_LEFT);
            gfx_text_box(p->ui->c, (struct rect){r.x + 54, r.y + 25, r.w - 200, 16}, &font_small,
                         i ? title : "Primary", style.secondary, ALIGN_LEFT);
            if (list[i] == keymap_active() && n > 1)
                gfx_text_box(p->ui->c, (struct rect){r.x + r.w - 300, r.y, 120, r.h}, &font_small, "Typing now",
                             style.accent, ALIGN_RIGHT);
        }
        struct rect up = ctl(r, 26, 26);
        up.x -= 64;
#ifdef __x86_64__
        int pos, fam = family_of(list[i], &pos);
        if (fam >= 0) { /* the layout of this language: a click moves to the next one */
            char label[48];
            ksnprintf(label, sizeof(label), "Layout: %s", family_labels[fam][pos]);
            struct rect lb = {up.x - 160, up.y, 150, 26};
            if (ui_button(p->ui, lb, label)) {
                int next = families[fam][pos + 1] ? pos + 1 : 0, idx = layout_index(families[fam][next]);
                bool taken = false;
                for (int k = 0; k < n; k++)
                    taken |= list[k] == idx;
                if (idx >= 0 && !taken) {
                    list[i] = idx;
                    set_languages(list, n);
                    return;
                }
            }
        }
#endif
        if (i && ui_symbol_button(p->ui, up, SYM_UP, false)) {
            int t = list[i - 1];
            list[i - 1] = list[i];
            list[i] = t;
            set_languages(list, n);
            return;
        }
        struct rect down = up;
        down.x += 32;
        if (i + 1 < n && ui_symbol_button(p->ui, down, SYM_DOWN, false)) {
            int t = list[i + 1];
            list[i + 1] = list[i];
            list[i] = t;
            set_languages(list, n);
            return;
        }
        if (n > 1 && ui_symbol_button(p->ui, ctl(r, 26, 26), SYM_MINUS, false)) {
            memmove(&list[i], &list[i + 1], (size_t)(n - i - 1) * sizeof(list[0]));
            set_languages(list, n - 1);
            return;
        }
    }
    end(p, "You type in the first language after you log in; Super+Space or the letters in the menu bar move "
           "to the "
           "next one. The arrows change the order; Layout picks another keyboard layout for the language.");
    section(p, "Add a Language");
    field(p, "Search", NULL, &s->lang_filter, "Language", 220);
    int shown = 0;
    for (int i = 0; i < keymap_count(); i++) {
        const char *title, *name = keymap_layout_name(i, &title);
        const char *native = keymap_native(i);
        if (keymap_enabled(i) || (s->lang_filter.len && !found(s->lang_filter.buf, title) &&
                                  !found(s->lang_filter.buf, native) && str_casecmp(s->lang_filter.buf, name)))
            continue;
#ifdef __x86_64__
        int pos, fam = family_of(i, &pos);
        bool family_in = false;
        for (int k = 0; fam >= 0 && families[fam][k]; k++)
            family_in |= keymap_enabled(layout_index(families[fam][k]));
        if (!s->lang_filter.len && fam >= 0 && (pos || family_in))
            continue; /* another layout of a language: chosen in the list above, or found by searching */
#endif
        shown++;
        char label[64];
        ksnprintf(label, sizeof(label), strcmp(title, native) ? "%s  (%s)" : "%s", title, native);
        if (button(p, label, NULL, "Add") && n < 32) {
            list[n++] = i;
            set_languages(list, n);
            ui_text_set(&s->lang_filter, "");
            return;
        }
    }
    if (!shown)
        row(p, "No other language matches", NULL, 0, 0);
    end(p, "SynthOS itself speaks English; these languages are for typing. Each one comes with its usual keyboard "
           "layout.");
    section(p, "Region");
    popup(p, "Time zone", NULL, "timezone", zone_labels, zone_values, (int)ARRAY_SIZE(zone_values));
    toggle_setting(p, "24-hour time", NULL, "clock24");
    static const char *const sets[] = {"437 Western", "866 Cyrillic"};
    static const char *const set_values[] = {"437", "866"};
    choice(p, "Text console characters", "The screen before the desktop starts", "codepage", sets, set_values, 2, 240);
    end(p, NULL);
}

/* ---- Keyboard, Mouse, Terminal */

static void pane_keyboard(struct page *p)
{
    section(p, "Shortcuts");
    static const char *const key_sets[] = {"Both", "Windows", "macOS"};
    static const char *const key_values[] = {"both", "windows", "mac"};
    choice(p, "System shortcuts", "Windows: Win+E, Win+D, Alt+Tab, Alt+F4. macOS: Cmd+Q, Cmd+Space, Cmd+Tab "
           "(Cmd is the Windows key)", "shortcuts", key_sets, key_values, 3, 300);
#ifdef __x86_64__
    static const char *const menus[] = {"Start menu", "Launchpad"};
    static const char *const menu_values[] = {"start", "launchpad"};
    choice(p, "Windows key opens",
           "Start menu: search, apps on pages, recent files and the Assistant. Launchpad: all "
           "apps on the whole screen",
           "winmenu", menus, menu_values, 2, 300);
#endif
    end(p, NULL);
    section(p, NULL);
    int rate = (int)number("keyrate", 30);
    if (slider(p, "Key repeat rate", NULL, &rate, 2, 30, "Slow", "Fast")) {
        char buf[8];
        ksnprintf(buf, sizeof(buf), "%d", rate);
        apply("keyrate", buf);
    }
    static const int delays[] = {1000, 750, 500, 250};
    long d = number("keydelay", 500);
    int pos = 0;
    for (int i = 0; i < 4; i++)
        if (d <= delays[i])
            pos = i;
    if (slider(p, "Delay until repeat", NULL, &pos, 0, 3, "Long", "Short")) {
        char buf[8];
        ksnprintf(buf, sizeof(buf), "%d", delays[pos]);
        apply("keydelay", buf);
    }
    end(p, NULL);
    section(p, "Input Languages");
    char langs[96];
    if (link(p, panes[P_LANGUAGE].sym, panes[P_LANGUAGE].color, "Languages and layouts",
             lang_summary(langs, sizeof(langs))))
        go(p->s, P_LANGUAGE);
    end(p, "Super+Space or the letters in the menu bar switch between layouts.");
    section(p, "Text Input");
    static const char *const sets[] = {"437 Western", "866 Cyrillic"};
    static const char *const set_values[] = {"437", "866"};
    choice(p, "Character set", "Of the text console and the Terminal", "codepage", sets, set_values, 2, 240);
    toggle_setting(p, "Suggest from history", "Accept with the Right arrow", "suggest");
    end(p, NULL);
    section(p, "Keyboard Shortcuts");
    static const char *const keys[][2] = {
        {"Search and open apps", "Ctrl+Space"},
        {"Switch the keyboard layout", "Super+Space"},
        {"Switch windows", "Alt+Tab, Super+Tab"},
        {"Mission Control", "F3, Ctrl+Up"},
        {"Show the desktop", "Super+D"},
        {"Tile the window", "Super+arrows"},
        {"Close the window", "Super+W"},
        {"Minimize the window", "Super+M"},
        {"Quit the app", "Super+Q"},
        {"Open Files", "Super+E"},
        {"Lock the screen", "Super+L"},
        {"Open System Settings", "Super+,"},
        {"Copy, paste", "Ctrl+C, Ctrl+V"},
    };
    for (size_t i = 0; i < ARRAY_SIZE(keys); i++)
        info(p, keys[i][0], keys[i][1]);
    end(p, "Super is the Windows key (Command on a Mac keyboard).");
}

static void pane_mouse(struct page *p)
{
    section(p, NULL);
    int v = (int)number("mousespeed", 5);
    if (slider(p, "Tracking speed", NULL, &v, 1, 10, "Slow", "Fast")) {
        char buf[8];
        ksnprintf(buf, sizeof(buf), "%d", v);
        apply("mousespeed", buf);
    }
    static const int clicks[] = {900, 750, 620, 520, 440, 370, 310, 260, 200};
    long ms = number("doubleclick", 400);
    int pos = 0;
    for (int i = 0; i < 9; i++)
        if (ms <= clicks[i])
            pos = i;
    if (slider(p, "Double-click speed", NULL, &pos, 0, 8, "Slow", "Fast")) {
        char buf[8];
        ksnprintf(buf, sizeof(buf), "%d", clicks[pos]);
        apply("doubleclick", buf);
    }
    v = (int)number("scrollspeed", 1);
    if (slider(p, "Scrolling speed", NULL, &v, 1, 5, "Slow", "Fast")) {
        char buf[8];
        ksnprintf(buf, sizeof(buf), "%d", v);
        apply("scrollspeed", buf);
    }
    end(p, NULL);
    section(p, NULL);
    toggle_setting(p, "Natural scrolling", "Content moves the way the wheel turns", "naturalscroll");
    static const char *const sides[] = {"Left", "Right"};
    static const char *const side_values[] = {"left", "right"};
    choice(p, "Primary mouse button", "Right suits the left hand", "mouseprimary", sides, side_values, 2, 180);
    end(p, NULL);
}

static void draw_theme(struct canvas *c, struct rect row, int index, bool sel, void *ctx)
{
    struct settings *s = ctx;
    struct theme t;
    if (theme_find(s->themes[index], &t) == 0) {
        for (int i = 0; i < 8; i++)
            gfx_fill(c, (struct rect){row.x + 20 + i * 12, row.y + 8, 12, row.h - 16}, 0xff000000u | t.palette[i + 8]);
        gfx_round_frame(c, (struct rect){row.x + 19, row.y + 7, 98, row.h - 14}, 3, ALPHA(0, 50));
    }
    gfx_text_box(c, (struct rect){row.x + 130, row.y, row.w - 140, row.h}, &font_sans, s->themes[index], ui_row_text(sel),
                 ALIGN_LEFT);
}

static void pane_terminal(struct page *p)
{
    struct settings *s = p->s;
    section(p, "Color Theme");
    struct rect r = custom(p, 6 * 32 + 12, "Color theme");
    if (!p->measure) {
        s->theme_list.row_h = 32;
        int res = ui_list(p->ui, (struct rect){r.x + 2, r.y + 6, r.w - 4, 6 * 32}, &s->theme_list, draw_theme, s);
        if ((res == LIST_SELECT || res == LIST_ACTIVATE) && s->theme_list.selected >= 0)
            apply("theme", s->themes[s->theme_list.selected]);
    }
    end(p, "Themes are files in /etc/themes and /home/themes.");
    section(p, NULL);
    static const char *const shapes[] = {"Block", "Underline", "Bar"};
    static const char *const shape_values[] = {"block", "underline", "bar"};
    choice(p, "Cursor", NULL, "cursor", shapes, shape_values, 3, 240);
    toggle_setting(p, "Status bar", "Path, theme, memory and clock at the bottom", "termstatus");
    toggle_setting(p, "Syntax highlighting while typing", NULL, "highlight");
    toggle_setting(p, "Show the logo at startup", NULL, "banner");
    end(p, NULL);
}

static void pane_screenshot(struct page *p)
{
    header(p, SYM_SCREENSHOT, panes[P_SCREENSHOT].color, "Screenshot",
           "Capture the whole screen, a window or an area, then crop it and mark it up.");
    section(p, "Shortcuts");
    info(p, "Whole screen", "Super+Shift+3, Super+Print Screen");
    info(p, "An area", "Super+Shift+4, Super+Shift+S");
    info(p, "Screenshot bar", "Print Screen, Super+Shift+5");
    end(p, NULL);
    section(p, "Options");
    static const char *const places[] = {"Desktop", "Pictures"};
    static const char *const place_values[] = {"desktop", "pictures"};
    choice(p, "Save to", NULL, "shotfolder", places, place_values, 2, 200);
    static const char *const timers[] = {"None", "5 s", "10 s"};
    static const char *const timer_values[] = {"0", "5", "10"};
    choice(p, "Timer", NULL, "shotdelay", timers, timer_values, 3, 200);
    toggle_setting(p, "Show floating thumbnail", "A click on it opens the editor: crop and mark up", "shotthumb");
    toggle_setting(p, "Open the editor after each screenshot", NULL, "shotedit");
    toggle_setting(p, "Copy to the clipboard too", "Paste the picture right away", "shotcopy");
    end(p, NULL);
}

/* Settings → AI: the master switch, then every part (aiconf.c) */
static void pane_ai(struct page *p)
{
    header(p, SYM_SPARKLE, panes[P_AI].color, "AI",
           "The assistant, its voice and Tab completion run on this computer: nothing you say or type leaves it.");
    section(p, NULL);
    toggle_setting(p, "Use AI", "Off: no assistant icon or shortcut, no Hey Synth, no Tab completion", "ai");
    end(p, NULL);
    if (!gui_ai.on)
        return;
    section(p, "Model");
    static const char *const models[] = {"By memory", "MiniCPM5 2B", "Qwen2.5 0.5B"};
    static const char *const model_values[] = {"auto", "main", "small"};
    popup(p, "Language model", "Downloaded the first time it is needed", "aimodel", models, model_values, 3);
    static const char *const speeds[] = {"Fast", "Exact"};
    static const char *const speed_values[] = {"fast", "exact"};
    choice(p, "Arithmetic", "Fast: 8-bit integer products", "aispeed", speeds, speed_values, 2, 160);
    end(p, NULL);
    section(p, "Asking");
    static const char *const inputs[] = {"Smart", "Voice", "Text", "Voice and text"};
    static const char *const input_values[] = {"smart", "voice", "text", "both"};
    popup(p, "Ask by", "Smart: by voice when the microphone hears anything, else by typing", "aiinput", inputs,
          input_values, 4);
    toggle_setting(p, "Listen for \"Hey Synth\"", "The microphone waits for the phrase, then for the question", "aiwake");
    toggle_setting(p, "Let me interrupt", "Talking over the answer pauses it; going on stops it", "aibarge");
    end(p, NULL);
    section(p, "Answers");
    static const char *const answers[] = {"Subtitles", "Voice only", "Small chat"};
    static const char *const answer_values[] = {"subtitles", "voice", "chat"};
    popup(p, "Show answers as", NULL, "aianswer", answers, answer_values, 3);
    toggle_setting(p, "Say answers aloud", "Answers to spoken questions (the voice is an 860 MB download)", "aispeak");
    static const char *const voices[] = {"Ryan", "Aiden", "Eric", "Dylan", "Serena", "Vivian", "Uncle Fu", "Ono Anna",
                                         "Sohee"};
    static const char *const voice_values[] = {"ryan",   "aiden",  "eric",     "dylan",   "serena",
                                               "vivian", "uncle_fu", "ono_anna", "sohee"};
    popup(p, "Voice", NULL, "aivoice", voices, voice_values, 9);
    static const char *const styles[] = {"Friendly", "Brief", "Detailed"};
    static const char *const style_values[] = {"friendly", "brief", "detailed"};
    choice(p, "Style", NULL, "aistyle", styles, style_values, 3, 240);
    end(p, NULL);
    section(p, "Tab completion");
    static const char *const kinds[] = {"Text", "Code", "Web addresses", "Postal addresses"};
    static const char *const kind_keys[] = {"text", "code", "url", "address"};
    static const char *const kind_desc[] = {"In every text field", "In Notepad, for program files",
                                            "In the Obscura address bar", "From your address book"};
    for (int i = 0; i < 4; i++) {
        bool on = gui_ai.complete & (1u << i);
        if (toggle(p, kinds[i], kind_desc[i], &on)) {
            unsigned mask = on ? gui_ai.complete | (1u << i) : gui_ai.complete & ~(1u << i);
            char list[48] = "";
            for (int k = 0; k < 4; k++)
                if (mask & (1u << k)) {
                    if (list[0])
                        str_append(list, ",", sizeof(list));
                    str_append(list, kind_keys[k], sizeof(list));
                }
            apply("aicomplete", list[0] ? list : "off");
        }
    }
    end(p, NULL);
    section(p, "Permissions");
    static const char *const allows[] = {"Nothing", "Look around", "Anything"};
    static const char *const allow_values[] = {"ask", "look", "all"};
    popup(p, "Without asking, it may do", "Look around: read files and settings, see the screen and the web", "aiallow",
          allows, allow_values, 3);
    end(p, "Anything that changes something waits for your Allow unless this says Anything.");
}

/* the built-in browsers and every browser an installer registered (Firefox, Brave, Opera, ...) */
#define MAX_BROWSERS 16
static const char *browser_labels[MAX_BROWSERS], *browser_values[MAX_BROWSERS];
static int browser_count;
#if CONFIG_WIN32
static char browser_names[MAX_BROWSERS][64], browser_keys[MAX_BROWSERS][64];
#endif

#if CONFIG_WIN32
static void add_browser(const struct winshell_browser *b, void *ctx)
{
    UNUSED(ctx);
    if (browser_count >= MAX_BROWSERS || gui_builtin_app_for_program(b->program))
        return;
    str_copy(browser_names[browser_count], b->name, sizeof(browser_names[0]));
    str_copy(browser_keys[browser_count], b->key, sizeof(browser_keys[0]));
    browser_labels[browser_count] = browser_names[browser_count];
    browser_values[browser_count] = browser_keys[browser_count];
    browser_count++;
}
#endif

static void browser_popup(struct page *p)
{
    browser_count = 0;
    if (gui_app_find("Obscura")) {
        browser_labels[browser_count] = "Obscura";
        browser_values[browser_count++] = "obscura";
    }
    browser_labels[browser_count] = "Chromium";
    browser_values[browser_count++] = "chromium";
    browser_labels[browser_count] = "Google Chrome";
    browser_values[browser_count++] = "chrome";
#if CONFIG_WIN32
    winshell_browsers(add_browser, NULL);
#endif
    popup(p, "Default web browser", NULL, "browser", browser_labels, browser_values, browser_count);
}

/* ---- Apps */

static const struct gui_app *login_apps[24];

static void login_pick(struct window *owner, int index)
{
    autostart_add(login_apps[index]->name);
    if (wm_window_alive(owner))
        wm_invalidate(owner);
}

#ifdef __x86_64__
static bool login_skip(const struct gui_app *app, void *ctx)
{
    UNUSED(ctx);
    if (!strcmp(app->name, "System Settings"))
        return true;
    char items[AUTOSTART_MAX][AUTOSTART_LEN];
    int n = autostart_items(items, AUTOSTART_MAX);
    for (int i = 0; i < n; i++)
        if (!str_casecmp(items[i], app->name))
            return true;
    return false;
}

static void login_chosen(void *ctx, const struct gui_app *app)
{
    autostart_add(app->name);
    if (wm_window_alive(ctx))
        wm_invalidate(ctx);
}
#endif

static void login_file(void *ctx, const char *path)
{
    if (!path)
        return;
    autostart_add(path);
    if (wm_window_alive(ctx))
        wm_invalidate(ctx);
}

/* What opens after login: apps from a menu, files from the open panel; no typing. */
static void login_items(struct page *p)
{
    static char (*items)[AUTOSTART_LEN]; /* from the heap: the 32-bit kernel's image has no room */
    if (!items && !(items = kmalloc(sizeof(*items) * AUTOSTART_MAX)))
        return;
    int n = autostart_items(items, AUTOSTART_MAX);
    section(p, "Open at Login");
    if (!n)
        row(p, "Nothing opens at login", NULL, 0, 0);
    for (int i = 0; i < n; i++) {
        const struct gui_app *app = gui_app_find(items[i]);
        bool is_app = app && !str_casecmp(app->name, items[i]);
        const char *name = items[i][0] == '!' ? items[i] + 1 : items[i];
        struct rect r = row(p, NULL, NULL, 44, 0);
        if (p->query && found(p->query, name))
            p->hits += p->measure;
        if (p->measure)
            continue;
        if (p->ui->c) {
            gfx_icon(p->ui->c, r.x + 12, r.y + 8, is_app ? app->icon : items[i][0] == '!' ? ICON_TERMINAL : ICON_FILE,
                     28);
            gfx_text_box(p->ui->c, (struct rect){r.x + 50, r.y, r.w - 110, r.h}, &font_sans, name, style.text,
                         ALIGN_LEFT);
        }
        if (ui_symbol_button(p->ui, ctl(r, 26, 26), SYM_MINUS, false))
            autostart_remove(i);
    }
    struct rect r = row(p, NULL, NULL, 48, 0);
    if (!p->measure && n < AUTOSTART_MAX) {
        struct rect a = {r.x + 14, r.y + 10, 110, 28}, f = {a.x + a.w + 10, a.y, 110, 28};
        if (ui_button(p->ui, a, "Add App...")) {
#ifdef __x86_64__
            if (gui_choose_app(p->ui->win, "Open at Login", "Choose an app to open when you log in.",
                               login_skip, login_chosen, p->ui->win))
                goto chosen;
#endif
            int count = 0;
            GUI_APPS_FOREACH(app) {
                if (count == (int)ARRAY_SIZE(login_apps))
                    break;
                bool listed = false;
                for (int i = 0; i < n; i++)
                    listed = listed || !str_casecmp(items[i], app->name);
                if (listed || !strcmp(app->name, "System Settings"))
                    continue;
                login_apps[count] = app;
                popup_items[count] = (struct menu_item){app->name, 0, NULL};
                count++;
            }
            if (count)
                ui_menu_items(p->ui->win, a.x, a.y + a.h + 2, popup_items, count, login_pick);
        }
#ifdef __x86_64__
    chosen:
#endif
        if (ui_button(p->ui, f, "Add File...")) {
            struct gui_picker o = {.title = "Open at Login", .dir = "/home", .button = "Add"};
            gui_file_picker(p->ui->win, &o, login_file, p->ui->win);
        }
    }
    end(p, "These open one after another a moment after you log in.");
}

#if CONFIG_WIN32
static void program_row(const struct winshell_program *prog, void *ctx)
{
    struct page *p = ctx;
    char desc[128];
    ksnprintf(desc, sizeof(desc), "%s%s%s", prog->version, prog->version[0] && prog->publisher[0] ? " - " : "",
              prog->publisher);
    if (button(p, prog->name, desc[0] ? desc : NULL, "Uninstall") && prog->uninstall[0] &&
        !gui_start_command(prog->uninstall))
        gui_message("Cannot uninstall", "The program's uninstaller is missing.");
}
#endif

static void pane_apps(struct page *p)
{
    struct settings *s = p->s;
    header(p, SYM_APPS, panes[P_APPS].color, "Apps",
           "What opens your files and links, what starts when you log in, the settings of each app and the Windows "
           "programs you installed.");
    section(p, "Default Apps");
    browser_popup(p);
    static const char *const text_apps[] = {"Notepad", "Viewer"};
    static const char *const image_apps[] = {"Photos", "Viewer"};
    static const char *const music_apps[] = {"Music", "Viewer"};
    static const char *const video_apps[] = {"Video", "Viewer"};
    popup(p, "Text files", ".txt, .md, .c, .json, .ini and more", "opentext", text_apps, text_apps, 2);
    popup(p, "Pictures", "PNG, JPEG, GIF and BMP", "openimage", image_apps, image_apps, 2);
    popup(p, "Sound files", "WAV", "openmusic", music_apps, music_apps, 2);
    popup(p, "Videos", "AVI", "openvideo", video_apps, video_apps, 2);
    end(p, "Links from every app open in the default browser; a double-click on a file opens it in the app picked here.");
    login_items(p);
    section(p, "App Settings");
    char theme[32];
    current("theme", theme, sizeof(theme));
    if (link(p, panes[P_TERMINAL].sym, panes[P_TERMINAL].color, "Terminal", theme))
        go(s, P_TERMINAL);
    if (link(p, panes[P_SCREENSHOT].sym, panes[P_SCREENSHOT].color, "Screenshot", NULL))
        go(s, P_SCREENSHOT);
    if (link(p, panes[P_DATETIME].sym, panes[P_DATETIME].color, "Clock", "Date & Time"))
        go(s, P_DATETIME);
    end(p, NULL);
    struct bundle_info bi;
    const char *chromium = vfs_exists("/home/apps/chromium/chrome.exe") ? "Installed"
                           : bundle_info(&bi)                             ? "Unpacks after login"
                                                                          : "Not in this image";
    section(p, "Browsers");
    if (gui_app_find("Obscura"))
        info(p, "Obscura", vfs_exists("/home/apps/obscura/obscura.exe") ? "Installed"
                           : gui_bundle_has(gui_app_find("Obscura"))     ? "Unpacks after login"
                                                                        : "Engine from the App Store");
    info(p, "Chromium", chromium);
    info(p, "Google Chrome", vfs_exists("/home/apps/chrome/chrome.exe") ? "Installed" : "Not installed");
    toggle_setting(p, "Download Google Chrome by itself", "On an image without Chromium, after the first login",
                   "chromeauto");
    end(p, NULL);
#if CONFIG_WIN32
    section(p, "Installed Programs");
    winshell_programs(program_row, p);
    end(p, "Programs installed with their own installers, as in Apps & features on Windows.");
#endif
    section(p, "For Developers");
    toggle_setting(p, "Run programs without windows", "Their output goes to the Terminal (headless)", "w32headless");
    toggle_setting(p, "Log Windows API calls", "Every call goes to the kernel log", "w32trace");
    end(p, "Ctrl+T while a Windows program runs lists its processes and threads.");
}

/* ---- the window */

static void load_themes(struct settings *s);

static int search_hits(struct ui *ui, struct settings *s, int pane, int w)
{
    static int h[SECTIONS], r[SECTIONS];
    struct ui quiet = *ui;
    quiet.c = NULL;
    quiet.e = NULL;
    struct page m = {&quiet, s, 0, 0, w, true, s->search.buf, 0, 0, 0, 0, h, r, NULL, NULL};
    panes[pane].fn(&m);
    return m.hits + (found(s->search.buf, panes[pane].name) ? 1 : 0);
}

static bool side_item(struct ui *ui, struct rect r, int pane, bool selected)
{
    bool hot = ui_hover(ui, r);
    if (ui->c) {
        if (selected || hot)
            ui_glass(ui->c, r, MIN(10, r.h / 2), selected ? style.accent : 0, selected ? 0 : 8);
        ui_settings_icon(ui->c, r.x + 6, r.y + 4, 20, panes[pane].sym, panes[pane].color);
        gfx_text_box(ui->c, (struct rect){r.x + 34, r.y, r.w - 38, r.h}, &font_sans, panes[pane].name,
                     selected ? RGB(255, 255, 255) : style.text, ALIGN_LEFT);
    }
    if (ui->e && ui->e->type == EV_MOUSE_DOWN && hot) {
        ui->consumed = true;
        return true;
    }
    return false;
}

static void sidebar(struct ui *ui, struct settings *s, int H, int w)
{
    if (ui_search(ui, (struct rect){18, 44, SIDEBAR_W - 30, 28}, &s->search, "Search")) {
        int best = -1, most = 0;
        for (int i = 0; i < P_COUNT; i++) {
            int hits = search_hits(ui, s, i, w);
            if (hits > most)
                best = i, most = hits;
        }
        if (best >= 0)
            go(s, best);
    }
    struct rect list = {0, 82, SIDEBAR_W, H - 90};
    if (ui->e && ui->e->type == EV_WHEEL && rect_contains(list, ui->e->x, ui->e->y)) {
        s->side_scroll = MAX(0, s->side_scroll + ui->e->wheel * 30);
        ui->changed = true;
        ui->consumed = true;
    }
    struct canvas *saved = ui->c, clipped;
    if (ui->c) {
        clipped = *ui->c;
        clipped.clip = rect_intersect(ui->c->clip, list);
        ui->c = &clipped;
    }
    int y = 86 - s->side_scroll;
    if (s->search.len) {
        ui_label(ui, (struct rect){24, y, SIDEBAR_W - 40, 18}, "Results", &font_small, style.secondary, ALIGN_LEFT);
        y += 24;
        int shown = 0;
        for (int i = 0; i < P_COUNT; i++) {
            if (!search_hits(ui, s, i, w))
                continue;
            if (side_item(ui, (struct rect){14, y, SIDEBAR_W - 26, SIDE_ROW}, i, s->pane == i))
                go(s, i);
            y += SIDE_ROW + 2;
            shown++;
        }
        if (!shown)
            ui_label(ui, (struct rect){24, y, SIDEBAR_W - 40, 20}, "No Results", &font_sans, style.secondary,
                     ALIGN_LEFT);
    } else {
        const struct user *me = user_current();
        struct rect card = {14, y, SIDEBAR_W - 26, 50};
        if (ui->c) {
            if (s->pane == P_USERS)
                gfx_round(ui->c, card, 8, style.dark ? ALPHA(0xffffffffu, 30) : ALPHA(0, 20));
            avatar(ui->c, card.x + 6, card.y + 7, 36, me->full, true);
            gfx_text_box(ui->c, (struct rect){card.x + 52, card.y + 8, card.w - 56, 18}, &font_bold, me->full,
                         style.text, ALIGN_LEFT);
            gfx_text_box(ui->c, (struct rect){card.x + 52, card.y + 26, card.w - 56, 16}, &font_small,
                         "SynthOS Account", style.secondary, ALIGN_LEFT);
        }
        if (ui->e && ui->e->type == EV_MOUSE_DOWN && ui_hover(ui, card)) {
            ui->consumed = true;
            go(s, P_USERS);
        }
        y += 58;
        int group = 0;
        int shown = panes[s->pane].parent >= 0 ? panes[s->pane].parent : s->pane;
        for (int i = 0; i < P_COUNT; i++) {
            if (panes[i].parent >= 0)
                continue;
            if (panes[i].group != group) {
                group = panes[i].group;
                y += 8;
            }
            if (side_item(ui, (struct rect){14, y, SIDEBAR_W - 26, SIDE_ROW}, i, shown == i))
                go(s, i);
            y += SIDE_ROW + 1;
        }
    }
    int content = y + s->side_scroll - 86;
    s->side_scroll = CLAMP(s->side_scroll, 0, MAX(0, content - list.h + 12));
    if (ui->win && saved)
        ui->c = saved;
}

static void toolbar(struct ui *ui, struct settings *s, int cx, int W)
{
    struct rect back = {cx + 14, (TOOLBAR_HEIGHT - 28) / 2, 28, 28}, fwd = {cx + 46, back.y, 28, 28};
    bool can_back = s->back_n > 0 || panes[s->pane].parent >= 0, can_fwd = s->forward_n > 0;
    if (ui->c) { /* two drops of glass */
        ui_glass(ui->c, back, 14, 0, can_back && ui_hover(ui, back) ? 12 : 0);
        ui_glass(ui->c, fwd, 14, 0, can_fwd && ui_hover(ui, fwd) ? 12 : 0);
        gfx_symbol(ui->c, back.x + 6, back.y + 6, SYM_LEFT, 16, can_back ? style.text : style.tertiary);
        gfx_symbol(ui->c, fwd.x + 6, fwd.y + 6, SYM_RIGHT, 16, can_fwd ? style.text : style.tertiary);
    }
    if (ui->e && ui->e->type == EV_MOUSE_DOWN) {
        if (ui_hover(ui, back) && can_back) {
            ui->consumed = true;
            int to = s->back_n ? s->back[--s->back_n] : panes[s->pane].parent;
            if (s->forward_n < HISTORY)
                s->forward[s->forward_n++] = s->pane;
            s->pane = to;
            s->scroll = 0;
            app_state_set_number("settings", "pane", to);
        } else if (ui_hover(ui, fwd) && can_fwd) {
            ui->consumed = true;
            if (s->back_n < HISTORY)
                s->back[s->back_n++] = s->pane;
            s->pane = s->forward[--s->forward_n];
            s->scroll = 0;
            app_state_set_number("settings", "pane", s->pane);
        }
    }
    ui_label(ui, (struct rect){cx + 82, 0, W - cx - 100, TOOLBAR_HEIGHT}, panes[s->pane].name, &font_bold, style.text,
             ALIGN_LEFT);
}

static void frame(struct ui *ui, void *data)
{
    struct settings *s = data;
    struct window *w = ui->win;
    int W = w->surface.w, H = w->surface.h;
    int cx = SIDEBAR_W + 1, wdt = MIN(W - cx - 56, 660), x = cx + (W - cx - wdt) / 2;
    if (ui->c) {
        gfx_clear(ui->c, (struct rect){SIDEBAR_W, 0, W - SIDEBAR_W, H}, style.window);
        ui_sidebar_panel(ui, SIDEBAR_W, H, style.window);
    }
    sidebar(ui, s, H, wdt);
    if (!ui->win)
        return;
    toolbar(ui, s, cx, W);
    uint32_t tick = previews() && is_on("animations") ? 100 : s->pane == P_NETWORK ? 1000 : 0;
    if (ui->win->timer_ms != tick)
        wm_set_timer(ui->win, tick);
    struct rect content = {cx, TOOLBAR_HEIGHT, W - cx, H - TOOLBAR_HEIGHT};
    if (ui->e && ui->e->type == EV_WHEEL && rect_contains(content, ui->e->x, ui->e->y)) {
        s->scroll += ui->e->wheel * 40;
        ui->changed = true;
    }
    const char *query = s->search.len ? s->search.buf : NULL;
    struct ui quiet = *ui;
    quiet.c = NULL;
    quiet.e = NULL;
    struct page m = {&quiet, s, x, 0, wdt, true, query, 0, 0, 0, 0, s->sec_h, s->sec_rows, NULL, NULL};
    hero(&m, s->pane);
    panes[s->pane].fn(&m);
    s->height = m.y;
    s->scroll = CLAMP(s->scroll, 0, MAX(0, s->height + 16 - content.h));
    struct canvas *saved = ui->c, clipped;
    if (ui->c) {
        clipped = *ui->c;
        clipped.clip = rect_intersect(ui->c->clip, content);
        ui->c = &clipped;
    }
    struct gui_event *event = ui->e;
    if (event && (event->type == EV_MOUSE_DOWN || event->type == EV_WHEEL) && !rect_contains(content, event->x, event->y))
        ui->e = NULL;
    struct page p = {ui, s, x, TOOLBAR_HEIGHT + 6 - s->scroll, wdt, false, query, 0, 0, 0, 0, s->sec_h, s->sec_rows,
                     NULL, NULL};
    if (ui->c) {
        s->anim_n = 0;
        s->hero = (struct rect){0, 0, 0, 0};
        s->content = content;
    }
    hero(&p, s->pane);
    panes[s->pane].fn(&p);
    ui->e = event;
    if (ui->win && saved)
        ui->c = saved;
}

static void paint(struct window *w, struct canvas *c)
{
    struct settings *s = w->data;
    ui_run(w, &s->st, c, NULL, frame, s);
}

static void event(struct window *w, struct gui_event *e)
{
    struct settings *s = w->data;
    if (e->type == EV_TIMER && previews()) { /* the network pane still refreshes once a second */
        uint64_t now = hal_ticks_ms();
        if (s->pane != P_NETWORK || now - s->last_full < 1000) {
            animate(w, s);
            return;
        }
        s->last_full = now;
    }
    ui_run(w, &s->st, NULL, e, frame, s);
}

static void destroy(struct window *w)
{
    struct settings *s = w->data;
    if (instance == w)
        instance = NULL;
    kfree(s);
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void add_theme(struct settings *s, const char *name)
{
    for (int i = 0; i < s->theme_count; i++)
        if (!strcmp(s->themes[i], name))
            return;
    if (s->theme_count < (int)ARRAY_SIZE(s->themes))
        str_copy(s->themes[s->theme_count++], name, sizeof(s->themes[0]));
}

static void scan_themes(struct settings *s, const char *dir)
{
    struct vdir d;
    if (vfs_opendir(dir, &d) != 0)
        return;
    struct vfs_dirent ent;
    while (vfs_readdir(&d, &ent) == 0) {
        const char *ext = path_ext(ent.name);
        if (ext && !strcmp(ext, ".theme")) {
            char name[24];
            size_t n = MIN((size_t)(ext - ent.name), sizeof(name) - 1);
            memcpy(name, ent.name, n);
            name[n] = 0;
            add_theme(s, name);
        }
    }
    vfs_closedir(&d);
}

static void load_themes(struct settings *s)
{
    s->theme_count = 0;
    for (size_t i = 0; i < theme_builtin_count(); i++)
        add_theme(s, theme_builtin(i)->name);
    scan_themes(s, "/etc/themes");
    scan_themes(s, "/home/themes");
    s->theme_list.count = s->theme_count;
    s->theme_list.selected = -1;
    for (int i = 0; i < s->theme_count; i++)
        if (!strcmp(s->themes[i], theme_current()->name))
            s->theme_list.selected = i;
}

/* For Spotlight: every pane's name and the key that opens it. */
void settings_foreach_pane(void (*fn)(const char *name, const char *key, void *ctx), void *ctx)
{
    for (int i = 0; i < P_COUNT; i++)
        fn(panes[i].name, panes[i].key, ctx);
}

static void select_pane(struct settings *s, const char *arg)
{
    if (!arg)
        return;
    arg = path_basename(arg);
    for (int i = 0; i < P_COUNT; i++)
        if (!str_casecmp(arg, panes[i].key) || !str_casecmp(arg, panes[i].name))
            go(s, i);
    static const struct {
        const char *key;
        int pane;
    } moved[] = {{"windows", P_APPS},     {"login", P_APPS},       {"focus", P_SOUND},     {"notifications", P_SOUND},
                 {"control", P_DOCK},     {"wallpaper", P_APPEARANCE}, {"input", P_LANGUAGE}, {"region", P_LANGUAGE}};
    for (size_t i = 0; i < ARRAY_SIZE(moved); i++)
        if (!str_casecmp(arg, moved[i].key))
            go(s, moved[i].pane);
}

static void launch(const char *arg)
{
    if (instance && wm_window_alive(instance)) {
        select_pane(instance->data, arg);
        wm_show(instance);
        wm_invalidate(instance);
        return;
    }
    struct settings *s = kzalloc(sizeof(*s));
    if (!s)
        return;
    load_themes(s);
    s->pane = (int)CLAMP(app_state_number("settings", "pane", P_APPEARANCE), 0, P_COUNT - 1);
    select_pane(s, arg);
    s->back_n = 0;
    char wp[PATH_MAX_LEN];
    current("wallpaper", wp, sizeof(wp));
    if (strchr(wp, '/'))
        ui_text_set(&s->wallpaper_file, wp);
    struct rect a = wm_screen_rect(0);
    int w = CLAMP(a.w - 120, 700, 920), h = CLAMP(a.h - 130, 460, 680);
    instance = wm_open("System Settings", ICON_SETTINGS, w, h, &ops, s,
                       WIN_RESIZABLE | WIN_FULLSIZE | WIN_GLASS | WIN_NOTITLE);
    if (!instance) {
        kfree(s);
        return;
    }
    instance->toolbar_h = TOOLBAR_HEIGHT;
    instance->min_w = 680;
    instance->min_h = 440;
}

static const struct gui_app settings_app = {"System Settings", "Appearance, wallpaper, users, displays and more",
                                            ICON_SETTINGS, launch, NULL, NULL};
GUI_APP(settings_app);
