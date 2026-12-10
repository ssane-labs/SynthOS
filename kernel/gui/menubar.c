#include <synth/config.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/keys.h>
#include <synth/net.h>
#include <synth/power.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/time.h>

#include "internal.h"

#define MAX_TITLES 12
#define PAD 10

struct title {
    struct rect r;
    const char *label;
    int kind;
};

enum title_kind {
    T_LOGO,
    T_APP,
    T_CUSTOM,
    T_WINDOW,
    T_HELP,
};

enum status_part {
    S_CONTROL,
    S_LANG,
    S_SEARCH,
    S_CLOCK,
    S_SOUND,
    S_NETWORK,
    S_DISPLAY,
    S_FOCUS,
    S_ASSIST,
    S_BATTERY,
    S_STICKY,
    S_COUNT,
};

/* Sticky Keys: the modifiers held for the next key, as words for the menu bar; false when none */
static bool sticky_text(char *out, size_t cap)
{
    int st = hal_sticky_keys(-1), held = (st | st >> 4) & 0xf;
    out[0] = 0;
    static const char *const names[] = {"Shift", "Ctrl", "Alt"};
    for (int i = 0; i < 3; i++)
        if (held & (1 << i)) {
            if (out[0])
                str_append(out, " ", cap);
            str_append(out, names[i], cap);
            if (st >> 4 & (1 << i))
                str_append(out, " (locked)", cap);
        }
    return out[0] != 0;
}

/* the desktop's tick: Sticky Keys turned on or off (Shift five times), or a modifier held or let go */
void menubar_sticky_tick(void)
{
    static int last;
    int now = hal_sticky_keys(-1);
    if (now == last)
        return;
    if ((now ^ last) & 0x100)
        gui_notify("Sticky Keys", now & 0x100 ? "On: Shift, Ctrl and Alt pressed alone hold for the next key"
                                              : "Off");
    last = now;
    chrome_changed();
}

/* The modules that may sit in the menu bar besides Control Center and the clock, as in macOS's Control Center
   settings. Focus also shows by itself while Do Not Disturb is on. */
static const char *const extra_names[] = {"sound", "network", "display", "focus", "search"};
static unsigned extras = 1u << 0 | 1u << 1 | 1u << 4;

static bool extra(int i)
{
    return extras & 1u << i;
}

/* the battery: "85%" and a gauge, while the machine has one */
static bool battery_text(char *buf, size_t cap)
{
    bool charging;
    int minutes, pct = power_battery_percent(&charging, &minutes);
    if (pct < 0)
        return false;
    ksnprintf(buf, cap, "%d%%", pct);
    return true;
}

static void draw_battery(struct canvas *c, int x, int ty, uint32_t ink)
{
    bool charging;
    int minutes, pct = power_battery_percent(&charging, &minutes);
    char text[8];
    ksnprintf(text, sizeof(text), "%d%%", pct);
    int tw = gfx_text_width(&font_sans, text);
    gfx_text_box(c, (struct rect){x + 4, ty, tw + 4, MENUBAR_HEIGHT}, &font_sans, text, ink, ALIGN_LEFT);
    int bx = x + tw + 12, by = ty + (MENUBAR_HEIGHT - 12) / 2;
    gfx_round_frame(c, (struct rect){bx, by, 23, 12}, 3, (ink & 0xffffff) | 0xa0000000u);
    gfx_fill(c, (struct rect){bx + 23, by + 4, 2, 4}, (ink & 0xffffff) | 0xa0000000u);
    uint32_t fill = charging ? RGB(52, 199, 89) : pct <= 10 ? RGB(255, 59, 48) : power_low() ? RGB(255, 204, 0) : ink;
    int fw = MAX(2, 19 * CLAMP(pct, 0, 100) / 100);
    gfx_round(c, (struct rect){bx + 2, by + 2, fw, 8}, 2, fill);
}

static struct glass bars[MAX_SCREENS];
static struct title titles[MAX_TITLES];
static int title_count;
static struct rect status[S_COUNT];
static int open_title = -1, hover_title = -1;
static struct window *open_menu, *menu_target;
static char app_name[64];
static bool started;

static void clock_text(char *buf, size_t cap)
{
    int left = focus_minutes_left();
    int n = left ? ksnprintf(buf, cap, "Focus %d min  ", left) : 0;
    gui_clock_text(buf + n, cap - (size_t)n, true);
}

static struct rect islands[3];
static int island_key;

static bool islanded(void)
{
    return look_current()->status == STATUS_ISLANDS;
}

static struct rect bar_rect(int screen)
{
    struct rect s = wm_screen_rect(screen);
    return (struct rect){s.x, s.y, s.w, islanded() ? ISLANDS_HEIGHT : MENUBAR_HEIGHT};
}

/* Islands: instead of a bar across the screen, three floating capsules of glass — the menus on the left, the clock
   in the middle and the status on the right. */
static void layout_islands(void)
{
    int x0 = titles[0].r.x - 6, x1 = titles[title_count - 1].r.x + titles[title_count - 1].r.w + 6;
    int ty = titles[0].r.y;
    islands[0] = (struct rect){x0, ty, x1 - x0, MENUBAR_HEIGHT};
    islands[1] = rect_inset(status[S_CLOCK], 0);
    int left = INT32_MAX, right = 0;
    for (int i = 0; i < S_COUNT; i++)
        if (i != S_CLOCK && status[i].w) {
            left = MIN(left, status[i].x);
            right = MAX(right, status[i].x + status[i].w);
        }
    islands[2] = left < right ? (struct rect){left - 6, ty, right - left + 12, MENUBAR_HEIGHT} : (struct rect){0, 0, 0, 0};
    island_key = 0;
    for (int i = 0; i < 3; i++)
        island_key = island_key * 31 + islands[i].x * 7 + islands[i].w;
}

static int island_cover(int x, int y, const void *ctx)
{
    int dx = *(const int *)ctx;
    for (int i = 0; i < 3; i++) {
        struct rect r = islands[i];
        r.x += i == 0 ? 0 : dx;
        if (rect_contains(r, x, y))
            return gfx_corner_coverage(r, r.h / 2, x, y);
    }
    return 0;
}

static void layout(void)
{
    struct window *f = wm_focused();
    while (f && (f->flags & WIN_DIALOG) && f->owner)
        f = f->owner;
    menu_target = f;
    const char *name = f && f->app ? f->app->name : "Files";
    str_copy(app_name, name, sizeof(app_name));
    struct rect bar = bar_rect(0);
    bool isl = islanded();
    int x = bar.x + (isl ? 16 : 8), ty = bar.y + (isl ? 6 : 0);
    title_count = 0;
    titles[title_count++] = (struct title){{x, ty, 34, MENUBAR_HEIGHT}, NULL, T_LOGO};
    x += 34;
    int w = gfx_text_width(&font_bold, app_name) + 2 * PAD;
    titles[title_count++] = (struct title){{x, ty, w, MENUBAR_HEIGHT}, app_name, T_APP};
    x += w;
    if (f && f->menus) {
        for (int i = 0; i < f->menu_count && title_count < MAX_TITLES - 2; i++) {
            w = gfx_text_width(&font_sans, f->menus[i].title) + 2 * PAD;
            titles[title_count++] = (struct title){{x, ty, w, MENUBAR_HEIGHT}, f->menus[i].title, T_CUSTOM + i * 16};
            x += w;
        }
    }
    static const char *const fixed[2] = {"Window", "Help"};
    for (int i = 0; i < 2; i++) {
        bool own = false;
        for (int k = 0; f && f->menus && k < f->menu_count && !own; k++)
            own = !str_casecmp(f->menus[k].title, fixed[i]);
        if (own)
            continue;
        w = gfx_text_width(&font_sans, fixed[i]) + 2 * PAD;
        titles[title_count++] = (struct title){{x, ty, w, MENUBAR_HEIGHT}, fixed[i], i ? T_HELP : T_WINDOW};
        x += w;
    }
    char clock[48];
    clock_text(clock, sizeof(clock));
    int right = bar.x + bar.w - (isl ? 16 : 10);
    w = gfx_text_width(isl ? &font_bold : &font_sans, clock) + 2 * PAD + (isl ? 8 : 0);
    if (isl) {
        status[S_CLOCK] = (struct rect){bar.x + (bar.w - w) / 2, ty, w, MENUBAR_HEIGHT};
    } else {
        status[S_CLOCK] = (struct rect){right - w, ty, w, MENUBAR_HEIGHT};
        right -= w;
    }
    status[S_CONTROL] = (struct rect){right - 32, ty, 32, MENUBAR_HEIGHT};
    right -= 32;
    w = extra(4) ? 32 : 0;
    status[S_SEARCH] = (struct rect){right - w, ty, w, MENUBAR_HEIGHT};
    right -= w;
    w = gui_ai.on && gui_module_shown("assistant_fp") ? 30 : 0;
    status[S_ASSIST] = (struct rect){right - w, ty, w, MENUBAR_HEIGHT};
    right -= w;
    w = keymap_multi() ? gfx_text_width(&font_sans, keymap_label()) + 14 : 0;
    status[S_LANG] = (struct rect){right - w, ty, w, MENUBAR_HEIGHT};
    right -= w;
    char held[48];
    w = sticky_text(held, sizeof(held)) ? gfx_text_width(&font_bold, held) + 18 : 0;
    status[S_STICKY] = (struct rect){right - w, ty, w, MENUBAR_HEIGHT};
    right -= w;
    char pct[8];
    w = battery_text(pct, sizeof(pct)) ? gfx_text_width(&font_sans, pct) + 42 : 0;
    status[S_BATTERY] = (struct rect){right - w, ty, w, MENUBAR_HEIGHT};
    right -= w;
    static const int order[] = {S_FOCUS, S_SOUND, S_NETWORK, S_DISPLAY};
    static const int bit[] = {3, 0, 1, 2};
    for (int i = 0; i < 4; i++) {
        bool on = extra(bit[i]) || (order[i] == S_FOCUS && gui_setting_on("dnd"));
        w = on ? 30 : 0;
        status[order[i]] = (struct rect){right - w, ty, w, MENUBAR_HEIGHT};
        right -= w;
    }
    if (isl)
        layout_islands();
}

static void damage_bars(void)
{
    for (int i = 0; i < wm_screen_count(); i++)
        wm_damage_z(bar_rect(i), Z_MENUBAR);
}

void menubar_paint(struct canvas *c, int screen)
{
    if (!started)
        return;
    panel_paint(c, screen);
    if (!menubar_height())
        return;
    struct rect bar = bar_rect(screen);
    if (rect_empty(rect_intersect(bar, c->clip)))
        return;
    uint32_t ink = style.text;
    uint32_t solid = wm_top_color(screen);
    int ty = bar.y + (islanded() ? 6 : 0);
    int dx = bar.x + bar.w - (bar_rect(0).x + bar_rect(0).w);
    if (solid) {
        gfx_fill(c, bar, solid);
        ink = color_luma(solid) < 140 ? RGB(250, 250, 252) : RGB(24, 24, 28);
    } else if (islanded()) {
        struct glass_look look;
        glass_look_for(&look, GLASS_MENUBAR, MENUBAR_HEIGHT / 2);
        look.shape = island_cover;
        look.shape_ctx = &dx;
        look.shape_key = island_key + dx;
        if (look.solid || style.glass == GLASS_SOLID) {
            for (int i = 0; i < 3; i++)
                if (islands[i].w) {
                    struct rect r = islands[i];
                    r.x += i ? dx : 0;
                    gfx_round(c, r, r.h / 2, style.menu | 0xff000000u);
                }
        } else {
            glass_draw(c, &bars[screen], &look);
        }
        for (int i = 0; i < 3; i++)
            if (islands[i].w) {
                struct rect r = islands[i];
                r.x += i ? dx : 0;
                gfx_round_frame(c, r, r.h / 2, style.dark ? ALPHA(0xffffffffu, 26) : ALPHA(0xffffffffu, 120));
                if (gui_glass_effect() == GLASS_FX_HALO)
                    glass_halo_edge(c, r, r.h / 2, 255);
            }
    } else if (style.glass == GLASS_LIQUID) {
        static uint32_t inks[MAX_SCREENS];
        struct rect probe = rect_intersect(bar, c->clip);
        if (probe.w >= bar.w / 2 || !inks[screen]) {
            unsigned sum = 0, n = 0;
            for (int y = probe.y; y < probe.y + probe.h; y += 4)
                for (int x = probe.x; x < probe.x + probe.w; x += 12) {
                    uint32_t p = c->px[y * c->stride + x];
                    sum += ((p >> 16 & 0xff) * 77 + (p >> 8 & 0xff) * 151 + (p & 0xff) * 28) >> 8;
                    n++;
                }
            inks[screen] = n && sum / n < 120 ? RGB(250, 250, 252) : RGB(24, 24, 28);
        }
        ink = inks[screen];
        bool light_ink = ink == RGB(250, 250, 252);
        gfx_gradient(c, bar, light_ink ? ALPHA(0, 40) : ALPHA(0xffffffffu, 70), ALPHA(0xffffffffu, 0));
    } else {
        struct glass_look look;
        glass_look_for(&look, GLASS_MENUBAR, 0);
        glass_draw(c, &bars[screen], &look);
        gfx_fill(c, (struct rect){bar.x, bar.y + bar.h - 1, bar.w, 1}, style.dark ? ALPHA(0, 120) : ALPHA(0, 22));
    }
    struct rect area = bar;
    for (int i = 0; i < title_count; i++) {
        struct rect r = titles[i].r;
        r.x += bar.x - bar_rect(0).x;
        if (i == open_title && screen == 0)
            gfx_round(c, (struct rect){r.x, r.y + 2, r.w, r.h - 4}, (r.h - 4) / 2,
                      ink == RGB(250, 250, 252) ? ALPHA(0xffffffffu, 60) : ALPHA(0, 30));
        if (titles[i].kind == T_LOGO)
            gfx_symbol(c, r.x + (r.w - 16) / 2, r.y + 4, SYM_LOGO, 16, ink);
        else
            gfx_text_box(c, r, titles[i].kind == T_APP ? &font_bold : &font_sans, titles[i].label, ink, ALIGN_CENTER);
    }
    (void)area;
    char clock[48];
    clock_text(clock, sizeof(clock));
    struct rect clock_r = {status[S_CLOCK].x + dx, status[S_CLOCK].y, status[S_CLOCK].w, status[S_CLOCK].h};
    gfx_text_box(c, clock_r, islanded() ? &font_bold : &font_sans, clock, ink, ALIGN_CENTER);
    if (status[S_SEARCH].w)
        gfx_symbol(c, status[S_SEARCH].x + dx + 8, ty + 4, SYM_SEARCH, 16, ink);
    if (status[S_ASSIST].w)
        gfx_symbol(c, status[S_ASSIST].x + dx + 7, ty + 4, SYM_SPARKLE, 16, ink);
    gfx_symbol(c, status[S_CONTROL].x + dx + 8, ty + 4, SYM_CONTROL, 16, ink);
    uint32_t soft = (ink & 0xffffff) | 0x80000000u;
    if (status[S_SOUND].w) {
        bool silent = gui_setting_on("mute") || !gui_setting_number("volume", 100);
        gfx_symbol(c, status[S_SOUND].x + dx + 7, ty + 4, silent ? SYM_MUTE : SYM_VOLUME, 16, ink);
    }
    if (status[S_NETWORK].w) {
        bool online = net_enabled() && net_interface_count() && net_interface(0)->configured;
        gfx_symbol(c, status[S_NETWORK].x + dx + 7, ty + 4, net_enabled() ? SYM_WIFI : SYM_WIFI_OFF, 16,
                   online || !net_enabled() ? ink : soft);
    }
    if (status[S_DISPLAY].w)
        gfx_symbol(c, status[S_DISPLAY].x + dx + 7, ty + 4, SYM_SUN, 16, ink);
    if (status[S_FOCUS].w)
        gfx_symbol(c, status[S_FOCUS].x + dx + 7, ty + 4, SYM_MOON, 16, gui_setting_on("dnd") ? ink : soft);
    if (status[S_LANG].w)
        gfx_text_box(c, (struct rect){status[S_LANG].x + dx, ty, status[S_LANG].w, MENUBAR_HEIGHT}, &font_sans,
                     keymap_label(), ink, ALIGN_CENTER);
    if (status[S_BATTERY].w)
        draw_battery(c, status[S_BATTERY].x + dx, ty, ink);
    char held[48];
    if (status[S_STICKY].w && sticky_text(held, sizeof(held))) {
        struct rect r = {status[S_STICKY].x + dx + 2, ty + 3, status[S_STICKY].w - 4, MENUBAR_HEIGHT - 6};
        gfx_round(c, r, r.h / 2, ALPHA(style.accent, 200));
        gfx_text_box(c, r, &font_bold, held, RGB(255, 255, 255), ALIGN_CENTER);
    }
}

/* the battery's menu: its state, Low Power Mode, and the Battery settings */
static char battery_lines[2][64];
static struct menu_item battery_items[5];

static void pick_battery(struct window *owner, int index)
{
    UNUSED(owner);
    if (index == 3) {
        setting_apply(NULL, "lowpower", power_low() ? "off" : "on");
        display_tick();
    } else if (index == 4) {
        gui_app_launch(gui_app_find("System Settings"), "battery");
    }
    chrome_changed();
}

static void battery_menu(int x, int y)
{
    bool charging;
    int minutes, pct = power_battery_percent(&charging, &minutes);
    int ac = hal_ac_online();
    if (minutes >= 0)
        ksnprintf(battery_lines[0], sizeof(battery_lines[0]), "%d%%, %d:%02d %s", pct, minutes / 60, minutes % 60,
                  charging ? "until full" : "remaining");
    else
        ksnprintf(battery_lines[0], sizeof(battery_lines[0]), "%d%%%s", pct, charging ? ", charging" : "");
    ksnprintf(battery_lines[1], sizeof(battery_lines[1]), "Power Source: %s",
              ac == 1 ? "Power Adapter" : ac == 0 ? "Battery" : "unknown");
    battery_items[0] = (struct menu_item){battery_lines[0], MENU_HEADER, NULL};
    battery_items[1] = (struct menu_item){battery_lines[1], MENU_HEADER, NULL};
    battery_items[2] = (struct menu_item){"", 0, NULL};
    battery_items[3] = (struct menu_item){power_low() ? "Turn Off Low Power Mode" : "Turn On Low Power Mode", 0, NULL};
    battery_items[4] = (struct menu_item){"Battery Settings…", 0, NULL};
    wm_close_popups();
    ui_menu_items(NULL, x, y, battery_items, ARRAY_SIZE(battery_items), pick_battery);
}

static const struct menu_item logo_items[] = {
    {"About SynthOS", 0, NULL},     {"", 0, NULL},           {"System Settings…", 0, "⌘,"},
    {"Force Quit…", 0, NULL},       {"", 0, NULL},           {"Restart…", 0, NULL},
    {"Shut Down…", 0, NULL},        {"", 0, NULL},           {"Lock Screen", 0, "⌘L"},
    {"Log Out…", 0, NULL},          {"Leave to Text Mode", 0, NULL},
};

static void about_box(void)
{
    gui_message("SynthOS " SYNTH_VERSION,
                "\"" SYNTH_CODENAME "\" - an operating system written from scratch: own boot loaders, kernel, "
                "drivers, file systems, shell and desktop.");
}

static void confirm_quit(struct window *owner, const char *value);
static int pending_quit;
static void pick_logo(struct window *owner, int index);

void shell_system_menu(int x, int y)
{
    wm_close_popups();
    ui_menu_items(NULL, x, y, logo_items, ARRAY_SIZE(logo_items), pick_logo);
}

static void ask_quit(int action, const char *title, const char *text)
{
    pending_quit = action;
    ui_confirm(NULL, title, text, confirm_quit);
}

static void confirm_quit(struct window *owner, const char *value)
{
    UNUSED(owner);
    UNUSED(value);
    gui_quit(pending_quit);
}

void shell_power_menu(bool restart)
{
    if (restart)
        ask_quit(QUIT_REBOOT, "Restart", "Are you sure you want to restart your computer now?");
    else
        ask_quit(QUIT_POWEROFF, "Shut Down", "Are you sure you want to shut down your computer now?");
}

static void pick_logo(struct window *owner, int index)
{
    UNUSED(owner);
    switch (index) {
    case 0: about_box(); break;
    case 2: gui_app_launch(gui_app_find("System Settings"), NULL); break;
    case 3: gui_app_launch(gui_app_find("System Monitor"), "windows"); break;
    case 5: ask_quit(QUIT_REBOOT, "Restart", "Are you sure you want to restart your computer now?"); break;
    case 6: ask_quit(QUIT_POWEROFF, "Shut Down", "Are you sure you want to shut down your computer now?"); break;
    case 8: gui_lock(); break;
    case 9: ask_quit(QUIT_LOGOUT, "Log Out", "Are you sure you want to quit all applications and log out now?"); break;
    case 10: gui_quit(QUIT_TEXT); break;
    }
}

static struct menu_item app_items[9];
static char app_labels[3][80];

static void pick_app(struct window *owner, int index)
{
    UNUSED(owner);
    struct window *f = menu_target && wm_window_alive(menu_target) ? menu_target : NULL;
    const struct gui_app *app = f ? f->app : NULL;
    if (index == 0)
        gui_message(app_name, app && app->description ? app->description : "SynthOS desktop");
    else if (index == 2)
        gui_app_launch(gui_app_find("System Settings"), NULL);
    else if (index == 4 && f) {
        for (struct window *w = app ? wm_app_window(app) : f; w && !(w->flags & WIN_MINIMIZED);
             w = app ? wm_app_window(app) : NULL) {
            wm_minimize(w);
            if (!app)
                break;
        }
    } else if (index == 5)
        wm_bring_all();
    else if (index == 7 && f) {
        if (app)
            for (struct window *w = wm_app_window(app); w; w = wm_app_window(app)) {
                wm_close(w);
                if (wm_window_alive(w))
                    break;
            }
        else
            wm_close(f);
    }
}

static struct menu_item window_items[16];
static struct window *window_targets[16];
static char window_labels[16][72];

static void pick_window(struct window *owner, int index)
{
    UNUSED(owner);
    struct window *f = menu_target && wm_window_alive(menu_target) ? menu_target : NULL;
    if (index == 0 && f)
        wm_minimize(f);
    else if (index == 1 && f)
        wm_toggle_maximize(f);
    else if (index == 2 && f)
        wm_toggle_fullscreen(f);
    else if (index == 3 && f)
        wm_set_pinned(f, !(f->flags & WIN_PINNED));
    else if (index == 5)
        wm_bring_all();
    else if (index >= 7 && window_targets[index] && wm_window_alive(window_targets[index]))
        wm_show(window_targets[index]);
}

static const struct menu_item help_items[] = {
    {"SynthOS Help", 0, NULL},
    {"Keyboard Shortcuts", 0, NULL},
};

static void pick_help(struct window *owner, int index)
{
    UNUSED(owner);
    const struct gui_app *help = gui_app_find("Help");
    if (index == 0 && help)
        gui_app_launch(help, NULL);
    else if (index == 0)
        gui_app_launch(gui_app_find("Notepad"), "/docs/desktop.txt");
    else
        gui_message(
            "Keyboard Shortcuts",
            "Windows and apps:\n"
            "- Win: Launchpad\n- Win+Space or Ctrl+Space: Spotlight\n- Win+Tab or Alt+Tab: next window\n"
            "- Win+Q: quit the app\n- Win+W: close the window\n- Win+M: minimize\n- Win+L: lock the screen\n"
            "\n"
            "Editing:\n"
            "- Win+C, V, X, S, O, N, Z work like Ctrl in every app");
}

static int custom_index;

static void pick_custom(struct window *owner, int index)
{
    UNUSED(owner);
    struct window *f = menu_target && wm_window_alive(menu_target) ? menu_target : NULL;
    if (!f || !f->menus || custom_index >= f->menu_count || index >= f->menus[custom_index].count)
        return;
    int key = f->menus[custom_index].items[index].key;
    if (key > 0) {
        wm_focus(f);
        wm_key(key);
    }
}

static void open_title_menu(int i)
{
    wm_close_popups();
    open_menu = NULL;
    open_title = i;
    struct rect r = titles[i].r;
    int x = r.x, y = r.y + MENUBAR_HEIGHT + (islanded() ? 6 : 2);
    switch (titles[i].kind) {
    case T_LOGO:
        open_menu = ui_menu_items(NULL, x, y, logo_items, ARRAY_SIZE(logo_items), pick_logo);
        break;
    case T_APP: {
        ksnprintf(app_labels[0], sizeof(app_labels[0]), "About %s", app_name);
        ksnprintf(app_labels[1], sizeof(app_labels[1]), "Hide %s", app_name);
        ksnprintf(app_labels[2], sizeof(app_labels[2]), "Quit %s", app_name);
        struct menu_item items[] = {{app_labels[0], 0, NULL}, {"", 0, NULL}, {"Settings…", 0, "⌘,"}, {"", 0, NULL},
                                    {app_labels[1], 0, "⌘H"}, {"Show All", 0, NULL}, {"", 0, NULL},
                                    {app_labels[2], 0, "⌘Q"}};
        memcpy(app_items, items, sizeof(items));
        open_menu = ui_menu_items(NULL, x, y, app_items, ARRAY_SIZE(items), pick_app);
        break;
    }
    case T_WINDOW: {
        int n = 0;
        window_items[n++] = (struct menu_item){"Minimize", menu_target ? 0 : -1, "⌘M"};
        window_items[n++] = (struct menu_item){"Zoom", menu_target ? 0 : -1, NULL};
        bool full = menu_target && (menu_target->flags & WIN_FULLSCREEN);
        window_items[n++] = (struct menu_item){full ? "Exit Full Screen" : "Enter Full Screen",
                                               menu_target && (menu_target->flags & (WIN_RESIZABLE | WIN_FULLSCREEN))
                                                   ? 0 : -1, "F11"};
        bool pinned = menu_target && (menu_target->flags & WIN_PINNED);
        window_items[n++] = (struct menu_item){pinned ? "Stop Keeping on Top" : "Keep on Top", menu_target ? 0 : -1,
                                               NULL};
        window_items[n++] = (struct menu_item){"", 0, NULL};
        window_items[n++] = (struct menu_item){"Bring All to Front", 0, NULL};
        window_items[n++] = (struct menu_item){"", 0, NULL};
        struct window *list[16];
        int count = wm_window_list(list, 11);
        for (int k = 0; k < count && n < 16; k++, n++) {
            ksnprintf(window_labels[n], sizeof(window_labels[n]), "%s%s", list[k] == menu_target ? "✓ " : "    ",
                      list[k]->title);
            window_targets[n] = list[k];
            window_items[n] = (struct menu_item){window_labels[n], 0, NULL};
        }
        if (!count)
            n--;
        open_menu = ui_menu_items(NULL, x, y, window_items, n, pick_window);
        break;
    }
    case T_HELP:
        open_menu = ui_menu_items(NULL, x, y, help_items, ARRAY_SIZE(help_items), pick_help);
        break;
    default:
        if (menu_target && menu_target->menus) {
            custom_index = (titles[i].kind - T_CUSTOM) / 16;
            const struct app_menu *m = &menu_target->menus[custom_index];
            open_menu = ui_menu_items(NULL, x, y, m->items, m->count, pick_custom);
        }
        break;
    }
    if (open_menu)
        wm_set_anchor(open_menu, (struct rect){r.x, r.y + 4, r.w, MENUBAR_HEIGHT - 8});
    damage_bars();
}

void menubar_open_app_menu(void)
{
    layout();
    open_title_menu(0);
}

static int title_at(int x, int y)
{
    for (int i = 0; i < title_count; i++)
        if (rect_contains(titles[i].r, x, y))
            return i;
    return -1;
}

static bool menu_open(void)
{
    if (open_menu && !wm_window_alive(open_menu)) {
        open_menu = NULL;
        open_title = -1;
        damage_bars();
    }
    return open_menu != NULL;
}

static bool in_bar(int x, int y)
{
    if (!menubar_height())
        return false;
    for (int i = 0; i < wm_screen_count(); i++)
        if (rect_contains(bar_rect(i), x, y))
            return true;
    return false;
}

bool chrome_hit(int x, int y)
{
    if (!started)
        return false;
    if (wm_fullscreen_front())
        return wm_fullscreen_menu() && in_bar(x, y);
    if (in_bar(x, y) || panel_hit(x, y))
        return true;
    return dock_hit(x, y);
}

static bool panel_drag;

void chrome_mouse(int x, int y, unsigned button, bool down, int clicks)
{
    if (down)
        panel_drag = panel_hit(x, y);
    if (panel_drag) {
        panel_mouse(x, y, button, down);
        return;
    }
    if (!in_bar(x, y) || (!down && dock_dragging())) {
        if (down)
            wm_close_popups();
        dock_mouse(x, y, button, down, clicks);
        return;
    }
    if (!down)
        return;
    struct rect main = bar_rect(0);
    int mx = x - wm_screen_rect(wm_screen_at(x, y)).x + main.x;
    int t = title_at(mx, y - wm_screen_rect(wm_screen_at(x, y)).y + main.y);
    if (t >= 0) {
        if (menu_open() && open_title == t) {
            wm_close_popups();
            open_menu = NULL;
            open_title = -1;
            damage_bars();
        } else {
            open_title_menu(t);
        }
        return;
    }
    wm_close_popups();
    open_menu = NULL;
    open_title = -1;
    struct rect s = wm_screen_rect(wm_screen_at(x, y));
    int dx = s.x + s.w - (main.x + main.w);
    int part = -1;
    for (int i = 0; i < S_COUNT; i++)
        if (status[i].w && rect_contains((struct rect){status[i].x + dx, s.y, status[i].w, MENUBAR_HEIGHT}, x, y))
            part = i;
    int top = s.y + MENUBAR_HEIGHT + 6, right = part >= 0 ? status[part].x + dx + status[part].w : 0;
    switch (part) {
    case S_SEARCH: spotlight_toggle(); break;
    case S_ASSIST: assistant_toggle(); break;
    case S_LANG:
        keymap_next();
        chrome_changed();
        break;
    case S_CONTROL: control_module_toggle(CONTROL_FULL, right, top); break;
    case S_SOUND: control_module_toggle(CONTROL_SOUND, right, top); break;
    case S_NETWORK: control_module_toggle(CONTROL_NETWORK, right, top); break;
    case S_DISPLAY: control_module_toggle(CONTROL_DISPLAY, right, top); break;
    case S_FOCUS: control_module_toggle(CONTROL_FOCUS, right, top); break;
    case S_CLOCK: notification_center_toggle(); break;
    case S_BATTERY: battery_menu(status[S_BATTERY].x + dx, top); break;
    }
    damage_bars();
}

void chrome_hover(int x, int y)
{
    if (!started)
        return;
    dock_hover(x, y);
    panel_hover(x, y);
    if (y < 0 || !in_bar(x, y))
        return;
    struct rect s = wm_screen_rect(wm_screen_at(x, y));
    int t = title_at(x - s.x + bar_rect(0).x, y - s.y);
    if (t != hover_title)
        hover_title = t;
    if (t >= 0 && menu_open() && t != open_title)
        open_title_menu(t);
}

void chrome_changed(void)
{
    if (!started)
        return;
    menu_open();
    layout();
    damage_bars();
    dock_changed();
    panel_changed();
}

void chrome_start(void)
{
    for (int i = 0; i < wm_screen_count() && i < MAX_SCREENS; i++) {
        bars[i] = (struct glass){0};
        bars[i].frame = bar_rect(i);
        bars[i].z = Z_MENUBAR;
        if (menubar_height())
            glass_register(&bars[i]);
    }
    open_menu = NULL;
    open_title = hover_title = -1;
    started = true;
    layout();
    dock_start();
    panel_start();
}

void chrome_stop(void)
{
    if (!started)
        return;
    started = false;
    for (int i = 0; i < MAX_SCREENS; i++)
        glass_unregister(&bars[i]);
    dock_stop();
    panel_stop();
    damage_bars();
}

static void get_extras(char *buf, size_t cap)
{
    buf[0] = 0;
    for (size_t i = 0; i < ARRAY_SIZE(extra_names); i++)
        if (extra((int)i)) {
            if (buf[0])
                str_append(buf, ",", cap);
            str_append(buf, extra_names[i], cap);
        }
    if (!buf[0])
        str_copy(buf, "none", cap);
}

static int set_extras(struct shell *sh, const char *value)
{
    UNUSED(sh);
    unsigned mask = 0;
    const char *p = value;
    while (*p && strcmp(value, "none")) {
        const char *e = p;
        while (*e && *e != ',')
            e++;
        size_t i = 0;
        while (i < ARRAY_SIZE(extra_names) &&
               (strlen(extra_names[i]) != (size_t)(e - p) || strncmp(extra_names[i], p, (size_t)(e - p))))
            i++;
        if (i == ARRAY_SIZE(extra_names))
            return E_INVAL;
        mask |= 1u << i;
        p = *e ? e + 1 : e;
    }
    extras = mask;
    chrome_changed();
    return 0;
}

static const struct setting s_extras = {"menuextras", "sound,network,display,focus,search|none",
                                        "modules shown in the menu bar", get_extras, set_extras};
SETTING(s_extras);
