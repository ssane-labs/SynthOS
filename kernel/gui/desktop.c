#include <synth/command.h>
#include <synth/config.h>
#include <synth/console.h>
#include <synth/error.h>
#include <synth/exec.h>
#include <synth/fbcon.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/input.h>
#include <synth/keys.h>
#include <synth/lnk.h>
#include <synth/log.h>
#include <synth/module.h>
#include <synth/net.h>
#include <synth/ntk.h>
#include <synth/path.h>
#include <synth/picture.h>
#include <synth/power.h>
#include <synth/recovery.h>
#include <synth/rules.h>
#include <synth/shell.h>
#include <synth/store.h>
#include <synth/string.h>
#include <synth/theme.h>
#include <synth/time.h>
#include <synth/timeline.h>
#include <synth/users.h>
#include <synth/versions.h>
#include <synth/vfs.h>
#include <synth/winpath.h>
#include <synth/winshell.h>

#include "image.h"
#include "internal.h"

SYNTH_TABLE_DECLARE(synth_gui_apps, struct gui_app);

#define CELL_W 100
#define CELL_H 96
#define MAX_ICONS 24
#define NOTE_W 340
#define NOTE_H 72
#define SETTINGS_FILE "/home/.synth.conf"

struct gui_style style;

static struct canvas wallpapers[MAX_SCREENS];
static bool active, do_not_disturb;
static int quit_action = -1;
static struct shell *session;
static char wallpaper_setting[PATH_MAX_LEN] = "auto";
static char appearance_setting[10] = "auto";
static char accent_setting[12] = "auto";
static char glass_setting[10] = "liquid";
static bool high_contrast; /* Accessibility: black, white and yellow, nothing see-through */
static bool autostart = true;
static int last_minute = -1;
static uint64_t last_scan;
static bool autostart_pending, restore_pending;
#ifdef __x86_64__
static void board_sync(void);
#endif

struct desktop_icon {
    char label[64];
    char path[PATH_MAX_LEN];
    enum icon_id icon;
    bool volume;
    int col, row;
    bool selected;
};

static struct volume *known_volumes; /* 8, on the heap: the kernel image has little room */
static int known_count = -1;

static struct desktop_icon *icons; /* MAX_ICONS of them, from the heap: the 32-bit kernel image is full */
static int icon_count;
static int drag_icon = -1, drag_x, drag_y, hover_icon = -1;
static bool banding;
static int band_x0, band_y0, band_x1, band_y1;
static struct spring icon_lift[MAX_ICONS];
static uint64_t icon_tick;
static bool icon_dragging;
static int lock_minutes;
static uint64_t last_input;
static int want_w[MAX_SCREENS], want_h[MAX_SCREENS];
#ifdef __x86_64__
static int main_hal; /* which display is the main one, setting maindisplay */
#endif
static char arrange[8] = "right";
#ifdef __x86_64__
/* setting displaypos: where each display was dragged to in Settings, by display, from the main one's corner
 */
static int pos_x[MAX_SCREENS], pos_y[MAX_SCREENS];
static bool pos_set[MAX_SCREENS];
#endif
static int display_hal[MAX_SCREENS];
static int display_count;

static void scan_desktop(void);
struct desktop_icon;
static void layout_lookup(const char *path, int *col, int *row);
static bool place_icons(struct desktop_icon *list, int n);
static void drop_target(int *tc, int *tr);
static const struct image *program_icon(const char *path);

int gui_display_hal(int screen)
{
    return screen >= 0 && screen < display_count ? display_hal[screen] : -1;
}

static int open_displays(struct framebuffer *fbs, struct rect *origins)
{
    int available = MIN(hal_screen_count(), MAX_SCREENS);
    int n = 0;
#ifdef __x86_64__
    /* the main display (Dock, menu bar) comes first; with one display in use only it is lit */
    int first = main_hal < available ? main_hal : 0;
    if (hal_screen_open(first, want_w[first], want_h[first], &fbs[n]))
        display_hal[n++] = first;
    for (int i = 0; i < available; i++)
        if (i != first && strcmp(arrange, "off") && hal_screen_open(i, want_w[i], want_h[i], &fbs[n]))
            display_hal[n++] = i;
        else if (i != first)
            hal_screen_close(i);
#else
    if (!strcmp(arrange, "off"))
        available = MIN(available, 1);
    for (int i = 0; i < available; i++)
        if (hal_screen_open(i, want_w[i], want_h[i], &fbs[n]))
            display_hal[n++] = i;
#endif
    for (int i = available; i < hal_screen_count(); i++)
        hal_screen_close(i);
    display_count = n;
    int w0, h0;
    wm_display_size(&fbs[0], 0, &w0, &h0, NULL, NULL);
    origins[0] = (struct rect){0, 0, w0, h0};
    int right = w0, bottom = h0, left = 0, top = 0;
    for (int i = 1; i < n; i++) {
        int w, h;
        wm_display_size(&fbs[i], i, &w, &h, NULL, NULL);
#ifdef __x86_64__
        int hal = display_hal[i];
        if (pos_set[hal]) { /* where it was dragged to in Settings, unless that now overlaps another */
            struct rect at = {pos_x[hal], pos_y[hal], w, h};
            bool free = true;
            for (int k = 0; k < i && free; k++)
                free = rect_empty(rect_intersect(at, origins[k]));
            if (free) {
                origins[i] = at;
                right = MAX(right, at.x + w);
                bottom = MAX(bottom, at.y + h);
                left = MIN(left, at.x);
                top = MIN(top, at.y);
                continue;
            }
        }
#endif
        if (!strcmp(arrange, "left")) {
            left -= w;
            origins[i] = (struct rect){left, 0, w, h};
        } else if (!strcmp(arrange, "above")) {
            top -= h;
            origins[i] = (struct rect){0, top, w, h};
        } else if (!strcmp(arrange, "below")) {
            origins[i] = (struct rect){0, bottom, w, h};
            bottom += h;
        } else {
            origins[i] = (struct rect){right, 0, w, h};
            right += w;
        }
    }
    int min_x = 0, min_y = 0;
    for (int i = 0; i < n; i++) {
        min_x = MIN(min_x, origins[i].x);
        min_y = MIN(min_y, origins[i].y);
    }
    for (int i = 0; i < n; i++) {
        origins[i].x -= min_x;
        origins[i].y -= min_y;
    }
    return n;
}

void gui_displays_changed(void)
{
    struct framebuffer fbs[MAX_SCREENS];
    struct rect origins[MAX_SCREENS];
    int n = open_displays(fbs, origins);
    if (!n)
        return;
    chrome_stop();
    wm_reconfigure(fbs, origins, n);
    gui_wallpaper_refresh();
    chrome_start();
    icon_count = -1;
    scan_desktop();
}

void desktop_dir(char *out, size_t cap)
{
    path_join(user_home(), "Desktop", out, cap);
}

const struct canvas *desktop_wallpaper(int screen)
{
    return screen >= 0 && screen < MAX_SCREENS && wallpapers[screen].px ? &wallpapers[screen] : NULL;
}

static const struct {
    const char *name;
    uint32_t light, dark;
} accents[] = {
    {"blue", RGB(0, 122, 255), RGB(10, 132, 255)},       {"purple", RGB(149, 61, 150), RGB(191, 90, 242)},
    {"pink", RGB(247, 79, 158), RGB(255, 55, 140)},      {"red", RGB(224, 56, 62), RGB(255, 69, 58)},
    {"orange", RGB(247, 130, 27), RGB(255, 159, 10)},    {"yellow", RGB(230, 168, 0), RGB(255, 204, 0)},
    {"green", RGB(98, 186, 70), RGB(48, 209, 88)},       {"graphite", RGB(140, 140, 140), RGB(152, 152, 157)},
};

/* Every part of the desktop changes settings through here, so a change made anywhere is kept and shows up
   everywhere else. */
int gui_setting(const char *name, const char *value)
{
    int err = setting_apply(shell_current(), name, value);
    if (!err) {
        settings_save(SETTINGS_FILE);
        chrome_changed();
    }
    return err;
}

void gui_setting_get(const char *name, char *buf, size_t cap)
{
    const struct setting *st = setting_find(name);
    buf[0] = 0;
    if (st && st->get)
        st->get(buf, cap);
}

bool gui_setting_on(const char *name)
{
    char v[16];
    gui_setting_get(name, v, sizeof(v));
    return !strcmp(v, "on");
}

long gui_setting_number(const char *name, long fallback)
{
    char v[24];
    gui_setting_get(name, v, sizeof(v));
    long n;
    return str_parse_long(v, &n) ? n : fallback;
}

bool gui_active(void)
{
    return active;
}

static uint32_t palette_color(int index)
{
    return 0xff000000u | theme_current()->palette[index & 15];
}

static void refresh_all(void);

static bool want_dark(void)
{
    if (!strcmp(appearance_setting, "dark"))
        return true;
    if (!strcmp(appearance_setting, "light"))
        return false;
    if (!strcmp(appearance_setting, "schedule")) { /* dark from 19:00 to 7:00 local time */
        struct rtc_time t;
        time_local(&t);
        return t.hour >= 19 || t.hour < 7;
    }
    return look_current()->dark;
}

void gui_style_refresh(void)
{
    const struct gui_look *look = look_current();
    bool dark = want_dark();
    uint32_t t = look->tint;
    style.dark = dark;
    style.tint = t;
    style.glass = !strcmp(glass_setting, "solid") ? GLASS_SOLID : !strcmp(glass_setting, "frosted") ? GLASS_FROSTED
                                                                                                      : GLASS_LIQUID;
    uint32_t accent = look->accent;
    for (size_t i = 0; i < ARRAY_SIZE(accents); i++)
        if (!strcmp(accent_setting, accents[i].name))
            accent = dark ? accents[i].dark : accents[i].light;
    for (int i = 0; i < 16; i++)
        style.palette[i] = palette_color(i);
    style.accent = accent;
    style.accent_text = color_luma(accent) > 186 ? RGB(30, 24, 20) : RGB(255, 255, 255);
    style.error = dark ? RGB(255, 92, 84) : RGB(232, 64, 56);
    style.ok = dark ? RGB(72, 214, 120) : RGB(48, 176, 86);
    style.warning = dark ? RGB(255, 176, 60) : RGB(232, 140, 20);
    if (dark) {
        style.window = color_mix(RGB(26, 26, 30), t, 18);
        style.content = color_mix(RGB(18, 18, 22), t, 12);
        style.sidebar = ALPHA(color_mix(RGB(34, 34, 40), t, 40), 196);
        style.titlebar = color_mix(RGB(30, 30, 35), t, 22);
        style.titlebar_inactive = color_mix(RGB(24, 24, 28), t, 14);
        style.separator = ALPHA(0xffffffffu, 26);
        style.text = color_mix(RGB(242, 240, 246), t, 10);
        style.secondary = color_mix(RGB(150, 150, 158), t, 34);
        style.tertiary = color_mix(RGB(98, 98, 106), t, 34);
        style.selection_inactive = color_mix(RGB(60, 60, 66), t, 40);
        style.hover = ALPHA(0xffffffffu, 18);
        style.control = color_mix(RGB(64, 64, 70), t, 30);
        style.control_pressed = color_mix(RGB(88, 88, 94), t, 30);
        style.control_border = ALPHA(0, 90);
        style.field = color_mix(RGB(16, 16, 20), t, 10);
        style.field_border = ALPHA(0xffffffffu, 34);
        style.zebra = color_mix(RGB(24, 24, 28), t, 12);
        style.group = color_mix(RGB(32, 32, 37), t, 20);
        style.menu = color_mix(RGB(36, 36, 42), t, 30);
    } else {
        style.window = color_mix(RGB(246, 246, 248), t, 14);
        style.content = color_mix(RGB(255, 255, 255), t, 6);
        style.sidebar = ALPHA(color_mix(RGB(238, 238, 242), t, 36), 200);
        style.titlebar = color_mix(RGB(242, 242, 245), t, 18);
        style.titlebar_inactive = color_mix(RGB(248, 248, 250), t, 10);
        style.separator = ALPHA(color_mix(RGB(0, 0, 0), t, 60), 26);
        style.text = color_mix(RGB(28, 28, 32), t, 46);
        style.secondary = color_mix(RGB(118, 118, 126), t, 50);
        style.tertiary = color_mix(RGB(176, 176, 182), t, 40);
        style.selection_inactive = color_mix(RGB(220, 220, 224), t, 30);
        style.hover = ALPHA(color_mix(RGB(0, 0, 0), t, 80), 16);
        style.control = color_mix(RGB(255, 255, 255), t, 8);
        style.control_pressed = color_mix(RGB(226, 226, 230), t, 30);
        style.control_border = ALPHA(0, 40);
        style.field = color_mix(RGB(255, 255, 255), t, 4);
        style.field_border = ALPHA(0, 44);
        style.zebra = color_mix(RGB(246, 246, 247), t, 10);
        style.group = color_mix(RGB(255, 255, 255), t, 6);
        style.menu = color_mix(RGB(248, 248, 250), t, 12);
    }
    style.selection = accent;
    style.desktop = style.window;
    style.panel = style.window;
    style.border = style.separator;
    style.muted = style.secondary;
    style.button = style.control;
    style.button_hover = style.control_pressed;
    style.accent2 = color_mix(accent, dark ? 0xff000000u : 0xffffffffu, 60);
    if (high_contrast) { /* as Windows' Contrast themes: every line and letter stands out, colour is not needed */
        uint32_t black = RGB(0, 0, 0), white = RGB(255, 255, 255), yellow = RGB(255, 230, 0);
        style.dark = true;
        style.glass = GLASS_SOLID;
        style.window = style.content = style.sidebar = style.titlebar = style.titlebar_inactive = black;
        style.field = style.zebra = style.group = style.menu = style.desktop = style.panel = black;
        style.control = style.button = RGB(0, 0, 0);
        style.control_pressed = style.button_hover = RGB(60, 60, 0);
        style.text = style.secondary = style.muted = white;
        style.tertiary = RGB(200, 200, 200);
        style.separator = style.border = style.control_border = style.field_border = white;
        style.hover = ALPHA(yellow, 60);
        style.accent = style.selection = style.accent2 = yellow;
        style.accent_text = black;
        style.selection_inactive = RGB(90, 90, 90);
        style.error = RGB(255, 96, 96);
        style.ok = RGB(64, 255, 128);
        style.warning = yellow;
    }
    const char *console = theme_current()->name;
    if (!strcmp(console, "mirage") || !strcmp(console, "mirage-light")) {
        const char *want = dark ? "mirage" : "mirage-light";
        if (strcmp(console, want))
            theme_load(want);
    }
}

void gui_wallpaper_refresh(void)
{
    for (int i = 0; i < wm_screen_count(); i++) {
        struct rect a = wm_screen_rect(i);
        if (wallpapers[i].px && (wallpapers[i].w != a.w || wallpapers[i].h != a.h))
            canvas_free(&wallpapers[i]);
        if (!wallpapers[i].px && !canvas_alloc(&wallpapers[i], a.w, a.h))
            continue;
        if (high_contrast) {
            gfx_clear(&wallpapers[i], (struct rect){0, 0, a.w, a.h}, RGB(0, 0, 0));
            continue;
        }
        wallpaper_paint(&wallpapers[i], strcmp(wallpaper_setting, "auto") ? wallpaper_setting : look_current()->wallpaper,
                        style.dark);
    }
    wm_damage_all();
}

static void free_wallpapers(void)
{
    for (int i = 0; i < MAX_SCREENS; i++)
        canvas_free(&wallpapers[i]);
}

static enum icon_id icon_for(const char *name, bool dir)
{
    if (dir)
        return ICON_FOLDER;
    const char *ext = path_ext(name);
    if (!ext)
        return ICON_FILE;
    if (picture_is_image(name))
        return ICON_IMAGE;
    if (!str_casecmp(ext, ".exe") || !str_casecmp(ext, ".lnk"))
        return ICON_APP;
    if (!str_casecmp(ext, ".dll"))
        return ICON_DLL;
    if (!str_casecmp(ext, ".com"))
        return ICON_DOS;
    if (!str_casecmp(ext, ".sx"))
        return ICON_SX;
    if (!str_casecmp(ext, ".sh") || !str_casecmp(ext, ".bat"))
        return ICON_SCRIPT;
    return ICON_TEXT;
}

/* A desktop shortcut to a built-in app is a small "Name.app" file holding the app's name. */
static const struct gui_app *app_shortcut(const char *path)
{
    const char *ext = path_ext(path);
    char *data;
    size_t size;
    if (!ext || str_casecmp(ext, ".app") || vfs_read_all(path, &data, &size) != 0)
        return NULL;
    char name[64];
    str_copy(name, data, MIN(size + 1, sizeof(name)));
    kfree(data);
    const struct gui_app *app = gui_app_find(str_trim(name));
    return app && !strcmp(app->name, str_trim(name)) ? app : NULL;
}

void gui_draw_file_icon(struct canvas *c, const char *path, struct rect r, int alpha)
{
    const struct gui_app *app = app_shortcut(path);
    const struct image *img = app ? NULL : program_icon(path);
    if (app && app->picture && app->picture->px)
        gfx_scale(c, rect_inset(r, r.w / 16), app->picture, alpha);
    else if (img)
        gfx_scale(c, rect_inset(r, r.w / 16), &(struct canvas){img->px, img->w, img->h, img->w, {0, 0, img->w, img->h}},
                  alpha);
    else
        gfx_icon_alpha(c, r.x, r.y, app ? app->icon : icon_for(path_basename(path), vfs_is_dir(path)), r.w, alpha);
}

void gui_file_label(const char *path, char *out, size_t cap)
{
    str_copy(out, path_basename(path), cap);
    const char *ext = path_ext(out);
    if (ext && (!str_casecmp(ext, ".lnk") || !str_casecmp(ext, ".app")))
        out[strlen(out) - 4] = 0;
}

static int cell_w(void);
static struct rect icon_area(void);
static int icon_cols(void);
static int icon_rows(void);
static bool nearest_slot(const struct desktop_icon *list, int n, int col, int row, int except, int *oc,
                         int *orow);
static void layout_save(void);

/* An app dragged off the Dock: its shortcut lands in the cell under the pointer (or the nearest free one). */
void gui_make_app_shortcut_at(const char *name, int x, int y)
{
    char dir[PATH_MAX_LEN], file[96], path[PATH_MAX_LEN];
    desktop_dir(dir, sizeof(dir));
    vfs_mkdirs(dir);
    ksnprintf(file, sizeof(file), "%s.app", name);
    path_join(dir, file, path, sizeof(path));
    if (!vfs_exists(path))
        vfs_write_all(path, name, strlen(name));
    scan_desktop();
    if (x < 0)
        return;
    for (int i = 0; i < icon_count; i++) {
        if (strcmp(icons[i].path, path))
            continue;
        struct rect a = icon_area();
        int col = CLAMP((a.x + a.w - x) / cell_w(), 0, icon_cols() - 1),
            row = CLAMP((y - a.y) / CELL_H, 0, icon_rows() - 1);
        int c, r;
        if (nearest_slot(icons, icon_count, col, row, i, &c, &r)) {
            icons[i].col = c;
            icons[i].row = r;
            layout_save();
            wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
        }
        return;
    }
}

void gui_make_app_shortcut(const char *name)
{
    gui_make_app_shortcut_at(name, -1, -1);
}

/* Like Finder's "Show these items on the desktop": the system disk and the other drives can each be hidden. */
static bool show_system_disk, show_drives;

static void scan_desktop(void)
{
    if (!icons && !(icons = kzalloc(sizeof(*icons) * MAX_ICONS)))
        return;
    struct desktop_icon fresh[MAX_ICONS];
    char dir[PATH_MAX_LEN];
    desktop_dir(dir, sizeof(dir));
    int n = 0;
    if (show_system_disk) {
        memset(&fresh[n], 0, sizeof(fresh[n]));
        str_copy(fresh[n].label, "SynthOS HD", sizeof(fresh[n].label));
        str_copy(fresh[n].path, "/", sizeof(fresh[n].path));
        fresh[n++].icon = ICON_COMPUTER;
    }
    struct volume volumes[8];
    int volume_count = vfs_volumes(volumes, (int)ARRAY_SIZE(volumes));
    for (int i = 0; i < volume_count && n < MAX_ICONS && show_drives; i++, n++) {
        memset(&fresh[n], 0, sizeof(fresh[n]));
        str_copy(fresh[n].label, volumes[i].label, sizeof(fresh[n].label));
        str_copy(fresh[n].path, volumes[i].path, sizeof(fresh[n].path));
        fresh[n].icon = ICON_USB;
        fresh[n].volume = true;
    }
    if (known_count >= 0) {
        for (int i = 0; i < volume_count; i++) {
            bool seen = false;
            for (int k = 0; k < known_count; k++)
                seen |= !strcmp(volumes[i].path, known_volumes[k].path);
            if (!seen)
                gui_notify(volumes[i].label, "The drive is connected and ready to use.");
        }
    }
    if (known_volumes || (known_volumes = kmalloc(sizeof(volumes)))) {
        memcpy(known_volumes, volumes, sizeof(volumes[0]) * (size_t)volume_count);
        known_count = volume_count;
    }
    struct vdir d;
    if (vfs_opendir(dir, &d) == 0) {
        struct vfs_dirent ent;
        while (n < MAX_ICONS && vfs_readdir(&d, &ent) == 0) {
            if (ent.name[0] == '.')
                continue;
            memset(&fresh[n], 0, sizeof(fresh[n]));
            str_copy(fresh[n].label, ent.name, sizeof(fresh[n].label));
            if (str_ends(fresh[n].label, ".lnk") || str_ends(fresh[n].label, ".LNK") || str_ends(fresh[n].label, ".app"))
                fresh[n].label[strlen(fresh[n].label) - 4] = 0;
            path_join(dir, ent.name, fresh[n].path, sizeof(fresh[n].path));
            const struct gui_app *app = app_shortcut(fresh[n].path);
            fresh[n].icon = app ? app->icon : icon_for(ent.name, ent.type == VN_DIR);
            n++;
        }
        vfs_closedir(&d);
    }
    for (int i = 0; i < n; i++) {
        fresh[i].col = fresh[i].row = -1;
        for (int k = 0; k < icon_count; k++)
            if (!strcmp(icons[k].path, fresh[i].path)) {
                fresh[i].col = icons[k].col;
                fresh[i].row = icons[k].row;
                fresh[i].selected = icons[k].selected;
            }
        if (fresh[i].col < 0)
            layout_lookup(fresh[i].path, &fresh[i].col, &fresh[i].row);
    }
    bool moved = place_icons(fresh, n);
    if (!moved && n == icon_count && !memcmp(fresh, icons, sizeof(fresh[0]) * (size_t)n))
        return;
    memcpy(icons, fresh, sizeof(fresh[0]) * (size_t)n);
    icon_count = n;
    wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
}

/* ---- the desktop grid: every icon keeps its cell (~/.desktop-layout); new ones take the first free cell from
   the top right corner, column by column, and none sits under a widget. */

static struct rect icon_area(void)
{
    struct rect s = wm_work_area(0);
    int top = MAX(s.y + 10, status_bottom() + 10);
    return (struct rect){s.x + 12, top, s.w - 24, s.y + s.h - top - 6};
}

static int icon_cols(void)
{
    return MAX(1, icon_area().w / CELL_W);
}

static int icon_rows(void)
{
    return MAX(1, icon_area().h / CELL_H);
}

/* the columns share the whole width, so the last one reaches the left edge (a narrow strip was left there) */
static int cell_w(void)
{
    return icon_area().w / icon_cols();
}

static struct rect slot_rect(int col, int row)
{
    struct rect a = icon_area();
    int cw = cell_w();
    return (struct rect){a.x + a.w - (col + 1) * cw + (cw - CELL_W) / 2, a.y + row * CELL_H, CELL_W,
                         CELL_H - 6};
}

static struct rect icon_cell(int i)
{
    return slot_rect(MAX(icons[i].col, 0), MAX(icons[i].row, 0));
}

static bool slot_free(const struct desktop_icon *list, int n, int col, int row, int except)
{
    if (col < 0 || row < 0 || col >= icon_cols() || row >= icon_rows())
        return false;
    for (int i = 0; i < n; i++)
        if (i != except && list[i].col == col && list[i].row == row)
            return false;
    struct rect busy[16], r = slot_rect(col, row);
    int b = widgets_obstacles(busy, 16);
    for (int k = 0; k < b; k++)
        if (!rect_empty(rect_intersect(rect_inset(r, 4), busy[k])))
            return false;
    return true;
}

static bool nearest_slot(const struct desktop_icon *list, int n, int col, int row, int except, int *oc, int *orow)
{
    int best = -1;
    for (int c = 0; c < icon_cols(); c++)
        for (int r = 0; r < icon_rows(); r++)
            if (slot_free(list, n, c, r, except)) {
                int d = (c - col) * (c - col) + (r - row) * (r - row);
                if (best < 0 || d < best)
                    best = d, *oc = c, *orow = r;
            }
    return best >= 0;
}

static bool first_slot(const struct desktop_icon *list, int n, int except, int *oc, int *orow)
{
    for (int c = 0; c < icon_cols(); c++)
        for (int r = 0; r < icon_rows(); r++)
            if (slot_free(list, n, c, r, except)) {
                *oc = c;
                *orow = r;
                return true;
            }
    return false;
}

/* Gives a cell to icons without one and moves icons a widget now covers; true when any moved. */
static bool place_icons(struct desktop_icon *list, int n)
{
    bool moved = false;
    for (int i = 0; i < n; i++) {
        if (list[i].col >= 0 && slot_free(list, n, list[i].col, list[i].row, i))
            continue;
        int c = 0, r = 0;
        bool had = list[i].col >= 0;
        list[i].col = list[i].row = -1;
        if (had ? nearest_slot(list, n, list[i].col, list[i].row, i, &c, &r) : first_slot(list, n, i, &c, &r)) {
            list[i].col = c;
            list[i].row = r;
        } else {
            list[i].col = list[i].row = 0;
        }
        moved = true;
    }
    return moved;
}

#define LAYOUT_MAX 64

static struct {
    char path[PATH_MAX_LEN];
    int col, row;
} *layout;
static int layout_count = -1;

static bool layout_alloc(void)
{
    if (!layout)
        layout = kmalloc(sizeof(*layout) * LAYOUT_MAX);
    return layout != NULL;
}

static void layout_file(char *out, size_t cap)
{
    path_join(user_home(), ".desktop-layout", out, cap);
}

static void layout_load(void)
{
    layout_count = 0;
    char path[PATH_MAX_LEN], *data;
    size_t size;
    layout_file(path, sizeof(path));
    if (!layout_alloc() || vfs_read_all(path, &data, &size) != 0)
        return;
    for (char *p = data, *end = data + size; p < end && layout_count < LAYOUT_MAX;) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        char *le = nl ? nl : end;
        char line[PATH_MAX_LEN + 24];
        size_t n = MIN((size_t)(le - p), sizeof(line) - 1);
        memcpy(line, p, n);
        line[n] = 0;
        char *a = line, *b = strchr(a, ' '), *c = b ? strchr(b + 1, ' ') : NULL;
        if (b && c) {
            *b = *c = 0;
            long col, row;
            if (str_parse_long(a, &col) && str_parse_long(b + 1, &row)) {
                str_copy(layout[layout_count].path, c + 1, sizeof(layout[0].path));
                layout[layout_count].col = (int)col;
                layout[layout_count++].row = (int)row;
            }
        }
        p = le + 1;
    }
    kfree(data);
}

static void layout_lookup(const char *path, int *col, int *row)
{
    if (layout_count < 0)
        layout_load();
    for (int i = 0; i < layout_count; i++)
        if (!strcmp(layout[i].path, path)) {
            *col = layout[i].col;
            *row = layout[i].row;
            return;
        }
}

static void layout_save(void)
{
    size_t cap = (size_t)icon_count * (PATH_MAX_LEN + 24) + 16, n = 0;
    char *buf = kmalloc(cap), path[PATH_MAX_LEN];
    if (!buf)
        return;
    layout_count = 0;
    for (int i = 0; i < icon_count; i++) {
        n += (size_t)ksnprintf(buf + n, cap - n, "%d %d %s\n", icons[i].col, icons[i].row, icons[i].path);
        if (layout_count < LAYOUT_MAX && layout_alloc()) {
            str_copy(layout[layout_count].path, icons[i].path, sizeof(layout[0].path));
            layout[layout_count].col = icons[i].col;
            layout[layout_count++].row = icons[i].row;
        }
    }
    layout_file(path, sizeof(path));
    vfs_write_all(path, buf, n);
    kfree(buf);
}

static int selected_count(void)
{
    int n = 0;
    for (int i = 0; i < icon_count; i++)
        n += icons[i].selected;
    return n;
}

static void select_only(int hit)
{
    for (int i = 0; i < icon_count; i++)
        icons[i].selected = i == hit;
    wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
}

static struct rect band_rect(void)
{
    return (struct rect){MIN(band_x0, band_x1), MIN(band_y0, band_y1), ABS(band_x1 - band_x0), ABS(band_y1 - band_y0)};
}

static void icon_label(struct canvas *c, struct rect cell, const char *label, bool selected)
{
    int w = MIN(gfx_text_width(&font_bold, label) + 10, cell.w);
    struct rect r = {cell.x + (cell.w - w) / 2, cell.y + 70, w, 18};
    if (selected)
        gfx_round(c, r, 5, style.accent);
    else
        gfx_text_box(c, (struct rect){r.x + 1, r.y + 1, r.w, r.h}, &font_bold, label, ALPHA(0, 150), ALIGN_CENTER);
    gfx_text_box(c, r, &font_bold, label, RGB(255, 255, 255), ALIGN_CENTER);
}

void desktop_paint(struct canvas *c, int screen, struct rect area)
{
    if (screen < MAX_SCREENS && wallpapers[screen].px) {
        struct rect s = wm_screen_rect(screen);
        gfx_blit(c, s.x, s.y, &wallpapers[screen], (struct rect){0, 0, wallpapers[screen].w, wallpapers[screen].h});
    } else {
        gfx_fill(c, area, style.window);
    }
    if (screen != 0)
        return;
#ifdef __x86_64__
    if (desktop_board_shown()) /* the board covers them */
        return;
#endif
    widgets_paint(c, area);
    int dx = 0, dy = 0, tc = 0, tr = 0;
    bool moving = drag_icon >= 0 && icon_dragging;
    if (moving) {
        dx = mouse_x - drag_x;
        dy = mouse_y - drag_y;
        drop_target(&tc, &tr);
        for (int i = 0; i < icon_count; i++)
            if (icons[i].selected) {
                struct rect t = slot_rect(icons[i].col + tc, icons[i].row + tr);
                if (icons[i].col + tc >= 0 && icons[i].row + tr >= 0)
                    gfx_round(c, (struct rect){t.x + 10, t.y - 4, t.w - 20, t.h + 2}, 12, ALPHA(0xffffffffu, 34));
            }
    }
    for (int i = 0; i < icon_count; i++) {
        struct rect cell = icon_cell(i);
        bool ghost = moving && icons[i].selected;
        if (ghost && !(selected_count() == 1 && dock_dragging()))
            cell = (struct rect){cell.x + dx, cell.y + dy, cell.w, cell.h};
        else if (ghost)
            continue;
        if (rect_empty(rect_intersect(rect_inset(cell, -4), c->clip)))
            continue;
        if (icons[i].selected && !ghost)
            gfx_round(c, (struct rect){cell.x + 14, cell.y - 2, cell.w - 28, 70}, 10, ALPHA(0xffffffffu, 46));
        const struct image *img = program_icon(icons[i].path);
        int lift = i < MAX_ICONS ? CLAMP(icon_lift[i].pos, -200, 1200) : 0;
        int grow = lift * 8 / 1024, rise = lift * 5 / 1024, alpha = ghost ? 190 : 255;
        if (img)
            gfx_scale(c, (struct rect){cell.x + (cell.w - 56 - grow) / 2, cell.y + 6 - rise - grow / 2, 56 + grow, 56 + grow},
                      &(struct canvas){img->px, img->w, img->h, img->w, {0, 0, img->w, img->h}}, alpha);
        else
            gfx_icon_alpha(c, cell.x + (cell.w - 64 - grow) / 2, cell.y + 2 - rise - grow / 2, icons[i].icon, 64 + grow,
                           alpha);
        icon_label(c, cell, icons[i].label, icons[i].selected && !ghost);
    }
    if (banding) {
        struct rect b = band_rect();
        gfx_round(c, b, 4, ALPHA(style.accent, 50));
        gfx_round_frame(c, b, 4, ALPHA(style.accent, 200));
    }
}

/* Windows programs and shortcuts to them show the program's own icon. */
#define PROGRAM_ICONS 16

static struct program_icon {
    char path[PATH_MAX_LEN];
    struct image img;
} *program_icons; /* PROGRAM_ICONS of them, on the heap: the kernel image has little room */
static int program_icon_next;

static const struct image *program_icon(const char *path)
{
    const char *ext = path_ext(path);
    if (!ext || (str_casecmp(ext, ".exe") && str_casecmp(ext, ".lnk")))
        return NULL;
    if (!program_icons && !(program_icons = kzalloc(sizeof(*program_icons) * PROGRAM_ICONS)))
        return NULL;
    for (int i = 0; i < PROGRAM_ICONS; i++)
        if (!strcmp(program_icons[i].path, path))
            return program_icons[i].img.px ? &program_icons[i].img : NULL;
    struct program_icon *p = &program_icons[program_icon_next++ % PROGRAM_ICONS];
    image_free(&p->img);
    str_copy(p->path, path, sizeof(p->path));
    char target[PATH_MAX_LEN];
    str_copy(target, path, sizeof(target));
    struct lnk *l = str_casecmp(ext, ".lnk") ? NULL : kmalloc(sizeof(*l));
    if (l && (lnk_read(path, l) != 0 || winpath_to_vfs("/", l->icon[0] ? l->icon : l->target, target, sizeof(target))))
        target[0] = 0;
    kfree(l);
    if (!target[0] || !image_load_exe_icon(target, 64, &p->img))
        p->img = (struct image){0};
    return p->img.px ? &p->img : NULL;
}

static void desktop_pick(struct window *owner, int index);
static void volume_pick(struct window *owner, int index);

/* A desktop icon dragged onto the Dock is pinned there (an app shortcut moves into the Dock). */
static void icon_entry(int i, char *out, size_t cap)
{
    const struct gui_app *app = app_shortcut(icons[i].path);
    str_copy(out, app ? app->name : icons[i].path, cap);
}

void desktop_icon_hover(int x, int y)
{
    int hit = -1;
    for (int i = 0; y >= 0 && i < icon_count; i++)
        if (rect_contains(icon_cell(i), x, y))
            hit = i;
    hover_icon = hit;
}

bool desktop_animate(void)
{
    uint64_t now = hal_ticks_ms();
    int dt = icon_tick ? (int)MIN(now - icon_tick, 64u) : 16;
    icon_tick = now;
    bool busy = false;
    for (int i = 0; i < icon_count && i < MAX_ICONS; i++)
        if (spring_step(&icon_lift[i], 520, 20, dt)) {
            busy = true;
            wm_damage_z(rect_inset(icon_cell(i), -6), Z_DESKTOP);
        }
    return busy;
}

/* How many cells the dragged icons move: where the one under the pointer would land, as an offset. */
static void drop_target(int *tc, int *tr)
{
    struct rect a = icon_area(), cell = icon_cell(drag_icon);
    int x = cell.x + mouse_x - drag_x + CELL_W / 2, y = cell.y + mouse_y - drag_y + CELL_H / 2;
    int col = (a.x + a.w - x) / cell_w(), row = (y - a.y) / CELL_H;
    *tc = CLAMP(col, 0, icon_cols() - 1) - icons[drag_icon].col;
    *tr = CLAMP(row, 0, icon_rows() - 1) - icons[drag_icon].row;
}

static void band_select(void)
{
    struct rect b = band_rect();
    bool add = hal_key_modifiers() & (KEY_MOD_CTRL | KEY_MOD_SHIFT | KEY_MOD_SUPER);
    for (int i = 0; i < icon_count; i++) {
        struct rect cell = icon_cell(i);
        bool in = !rect_empty(rect_intersect(b, (struct rect){cell.x + 14, cell.y, cell.w - 28, cell.h}));
        if (in)
            icons[i].selected = true;
        else if (!add)
            icons[i].selected = false;
    }
}

bool desktop_icon_drag(int x, int y)
{
    if (banding) {
        struct rect old = band_rect();
        band_x1 = x;
        band_y1 = y;
        band_select();
        wm_damage_z(rect_inset(rect_union(old, band_rect()), -4), Z_DESKTOP);
        wm_damage_z(icon_area(), Z_DESKTOP);
        return true;
    }
    if (drag_icon < 0 || drag_icon >= icon_count)
        return false;
    int dx = x - drag_x, dy = y - drag_y;
    if (!icon_dragging && dx * dx + dy * dy <= 64)
        return true;
    icon_dragging = true;
    const struct desktop_icon *it = &icons[drag_icon];
    if (selected_count() == 1 && !it->volume && strcmp(it->path, "/")) {
        char entry[PATH_MAX_LEN];
        icon_entry(drag_icon, entry, sizeof(entry));
        dock_drag_move(entry, x, y);
    }
    /* over a window the icons can be dropped into it: their ghost shows above the windows */
    wm_file_drag(x, y, wm_window_at(x, y) && !dock_dragging() ? selected_count() : 0, it->icon);
    wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
    return true;
}

/* the paths of the selected desktop icons, one a line (disks and the computer stay out) */
static char *selected_paths(void)
{
    size_t cap = 1;
    for (int i = 0; i < icon_count; i++)
        if (icons[i].selected)
            cap += strlen(icons[i].path) + 1;
    char *out = kzalloc(cap);
    for (int i = 0; out && i < icon_count; i++)
        if (icons[i].selected && !icons[i].volume && strcmp(icons[i].path, "/")) {
            str_append(out, icons[i].path, cap);
            str_append(out, "\n", cap);
        }
    return out;
}

/* Files dropped on a window: the window takes them if it can (its drop handler, Windows programs that accept files),
   otherwise its app opens each one it has a format for. */
static bool extension_listed(const char *list, const char *ext);

bool wm_file_drop(int x, int y, const char *paths)
{
    wm_file_drag(0, 0, 0, ICON_FILE);
    struct window *w = wm_window_at(x, y);
    if (!w || !paths || !*paths)
        return false;
    struct rect cr = wm_client_rect(w);
    if (w->drop) {
        wm_focus(w);
        w->drop(w, x - cr.x, y - cr.y, paths);
        return true;
    }
    const struct gui_app *app = w->app;
    if (!app || !app->launch || !app->extensions)
        return false;
    bool any = false;
    char path[PATH_MAX_LEN];
    for (const char *p = paths; *p;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        str_copy(path, p, MIN(n + 1, sizeof(path)));
        if (path[0] && extension_listed(app->extensions, path_ext(path))) {
            gui_app_launch(app, path);
            any = true;
        }
        p += n + (nl ? 1 : 0);
    }
    return any;
}

/* The selected icons go to the cells the drag points at; a taken cell sends an icon to the nearest free one. */
static void drop_icons(void)
{
    int tc, tr;
    drop_target(&tc, &tr);
    if (!tc && !tr)
        return;
    struct desktop_icon moved[MAX_ICONS];
    memcpy(moved, icons, sizeof(icons[0]) * (size_t)icon_count);
    for (int i = 0; i < icon_count; i++)
        if (moved[i].selected)
            moved[i].col = moved[i].row = -2;
    for (int i = 0; i < icon_count; i++) {
        if (!icons[i].selected)
            continue;
        int c = icons[i].col + tc, r = icons[i].row + tr;
        if (!slot_free(moved, icon_count, c, r, i) && !nearest_slot(moved, icon_count, c, r, i, &c, &r)) {
            c = icons[i].col;
            r = icons[i].row;
        }
        moved[i].col = c;
        moved[i].row = r;
    }
    memcpy(icons, moved, sizeof(icons[0]) * (size_t)icon_count);
    layout_save();
}

static void file_pick(struct window *owner, int index);
static void item_pick(struct window *owner, int index);

void desktop_mouse(int x, int y, unsigned button, bool down, int clicks)
{
    if (!down && banding) {
        banding = false;
        wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
        return;
    }
    if (!down && drag_icon >= 0) {
        int i = drag_icon;
        bool was = icon_dragging;
        icon_dragging = false;
        wm_file_drag(0, 0, 0, ICON_FILE);
        if (was && !dock_dragging() && wm_window_at(x, y)) {
            char *paths = selected_paths();
            wm_file_drop(x, y, paths);
            kfree(paths);
            drag_icon = -1;
            wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
            return;
        }
        if (was) {
            bool single = selected_count() == 1;
            if (single && dock_dragging() && dock_drag_drop(x, y)) {
                if (i < icon_count && app_shortcut(icons[i].path)) {
                    vfs_unlink(icons[i].path);
                    scan_desktop();
                }
            } else {
                drop_icons();
            }
            drag_icon = -1;
            wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
            return;
        }
        drag_icon = -1;
    }
    if (widgets_mouse(x, y, button, down, clicks) || !down)
        return;
    int hit = -1;
    for (int i = 0; i < icon_count; i++)
        if (rect_contains(icon_cell(i), x, y))
            hit = i;
    bool toggle = hal_key_modifiers() & (KEY_MOD_CTRL | KEY_MOD_SHIFT | KEY_MOD_SUPER);
    if (hit >= 0 && toggle && button == BUTTON_LEFT) {
        icons[hit].selected = !icons[hit].selected;
        wm_damage_z(icon_cell(hit), Z_DESKTOP);
        return;
    }
    if (hit >= 0 && !icons[hit].selected)
        select_only(hit);
    if (hit >= 0 && button == BUTTON_LEFT && clicks >= 2) {
#ifdef __x86_64__
        wm_launch_from(icon_cell(hit));
#endif
        gui_open_file(icons[hit].path);
    } else if (hit >= 0 && button == BUTTON_LEFT) {
        drag_icon = hit;
        drag_x = x;
        drag_y = y;
    } else if (hit < 0 && button == BUTTON_LEFT) {
        if (!toggle)
            select_only(-1);
        banding = true;
        band_x0 = band_x1 = x;
        band_y0 = band_y1 = y;
    }
    if (button == BUTTON_RIGHT && hit >= 0 && icons[hit].volume) {
        static const char *const items[] = {"Open", "", "Eject", "Hide Drives from Desktop"};
        ui_menu(NULL, x, y, items, ARRAY_SIZE(items), volume_pick);
    } else if (button == BUTTON_RIGHT && hit >= 0 && !strcmp(icons[hit].path, "/")) {
        static const char *const items[] = {"Open", "", "Hide from Desktop"};
        ui_menu(NULL, x, y, items, ARRAY_SIZE(items), file_pick);
    } else if (button == BUTTON_RIGHT && hit >= 0) {
        static const char *const items[] = {"Open", "", "Rename…", "", "Move to Trash"};
        ui_menu(NULL, x, y, items, ARRAY_SIZE(items), item_pick);
    } else if (button == BUTTON_RIGHT) {
        static const char *const items[] = {"New Folder", "Open Desktop in Files", "", "Clean Up", "Sort by Name",
                                            "", "Change Wallpaper…", "Edit Widgets…", "Open Terminal"};
        ui_menu(NULL, x, y, items, ARRAY_SIZE(items), desktop_pick);
    }
}

static char rename_from[PATH_MAX_LEN];

static void rename_done(struct window *owner, const char *value)
{
    UNUSED(owner);
    if (!rename_from[0] || !value || !*value || strchr(value, '/'))
        return;
    char dir[PATH_MAX_LEN], to[PATH_MAX_LEN];
    str_copy(dir, rename_from, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (!slash)
        return;
    *slash = 0;
    path_join(dir[0] ? dir : "/", value, to, sizeof(to));
    if (strcmp(to, rename_from) && !vfs_exists(to) && vfs_rename(rename_from, to) == 0)
        scan_desktop();
    rename_from[0] = 0;
}

/* a file or folder on the desktop: Open, Rename… (the one under the pointer), Move to Trash (all selected) */
static void item_pick(struct window *owner, int index)
{
    if (index == 4) {
        file_pick(owner, 2);
        return;
    }
    if (index != 2) {
        file_pick(owner, 0);
        return;
    }
    for (int i = 0; i < icon_count; i++)
        if (icons[i].selected && !icons[i].volume) {
            str_copy(rename_from, icons[i].path, sizeof(rename_from));
            ui_prompt(NULL, "Rename", "Enter a new name:", path_basename(icons[i].path), rename_done);
            return;
        }
}

static void file_pick(struct window *owner, int index)
{
    UNUSED(owner);
    for (int i = 0; i < icon_count; i++) {
        if (!icons[i].selected)
            continue;
        if (index == 0) {
            gui_open_file(icons[i].path);
        } else if (index == 2 && !strcmp(icons[i].path, "/")) {
            gui_setting("desktopdisk", "off");
            return;
        } else if (index == 2 && !icons[i].volume) {
            char to[PATH_MAX_LEN];
            vfs_mkdirs("/home/.Trash");
            path_join("/home/.Trash", path_basename(icons[i].path), to, sizeof(to));
            vfs_rename(icons[i].path, to);
        }
    }
    scan_desktop();
}

/* Clean Up puts every icon back in order from the corner; Sort by Name does it alphabetically. */
static void arrange_icons(bool by_name)
{
    int order[MAX_ICONS];
    for (int i = 0; i < icon_count; i++)
        order[i] = i;
    for (int i = 1; by_name && i < icon_count; i++)
        for (int k = i; k > 1 && str_casecmp(icons[order[k]].label, icons[order[k - 1]].label) < 0; k--) {
            int t = order[k];
            order[k] = order[k - 1];
            order[k - 1] = t;
        }
    for (int i = 0; i < icon_count; i++)
        icons[i].col = icons[i].row = -2;
    for (int k = 0; k < icon_count; k++) {
        int i = order[k], c = 0, r = 0;
        if (first_slot(icons, icon_count, i, &c, &r)) {
            icons[i].col = c;
            icons[i].row = r;
        }
    }
    layout_save();
    wm_damage_z(wm_screen_rect(0), Z_DESKTOP);
}

bool gui_eject(const char *path)
{
    char label[48] = "";
    for (int i = 0; i < known_count; i++)
        if (!strcmp(known_volumes[i].path, path))
            str_copy(label, known_volumes[i].label, sizeof(label));
    int err = vfs_eject(path);
    if (err) {
        gui_notify("Eject failed", err_str(err));
        return false;
    }
    gui_notify(label[0] ? label : "Drive", "Ejected. You can now remove the drive safely.");
    scan_desktop();
    return true;
}

static void volume_pick(struct window *owner, int index)
{
    UNUSED(owner);
    int v = -1;
    for (int i = 0; i < icon_count; i++)
        if (icons[i].selected && icons[i].volume)
            v = i;
    if (v < 0)
        return;
    char path[PATH_MAX_LEN];
    str_copy(path, icons[v].path, sizeof(path));
    if (index == 0)
        gui_open_file(path);
    else if (index == 2)
        gui_eject(path);
    else if (index == 3)
        gui_setting("desktopdrives", "off");
}

static void desktop_pick(struct window *owner, int index)
{
    UNUSED(owner);
    char dir[PATH_MAX_LEN];
    desktop_dir(dir, sizeof(dir));
    if (index == 0) {
        char path[PATH_MAX_LEN];
        for (int i = 0; i < 100; i++) {
            if (i)
                ksnprintf(path, sizeof(path), "%s/untitled folder %d", dir, i + 1);
            else
                ksnprintf(path, sizeof(path), "%s/untitled folder", dir);
            if (!vfs_exists(path)) {
                vfs_mkdir(path);
                break;
            }
        }
        scan_desktop();
    } else if (index == 1) {
        gui_open_file(dir);
    } else if (index == 3 || index == 4) {
        arrange_icons(index == 4);
    } else if (index == 6) {
        const struct gui_app *settings = gui_app_find("System Settings");
        gui_app_launch(settings, "wallpaper");
    } else if (index == 7) {
        widgets_edit(true);
    } else if (index == 8) {
        gui_terminal_show();
    }
}

static bool word_prefix(const char *name, const char *prefix)
{
    size_t n = strlen(prefix);
    for (const char *w = name; *w; w++)
        if ((w == name || w[-1] == ' ') && str_ncasecmp(w, prefix, n) == 0)
            return true;
    return false;
}

const struct gui_app *gui_app_find(const char *name)
{
    if (!name || !*name)
        return NULL;
    GUI_APPS_FOREACH(app)
        if (str_casecmp(app->name, name) == 0)
            return app;
    const struct gui_app *installed = installed_find(name);
    if (installed)
        return installed;
    GUI_APPS_FOREACH(app)
        if (word_prefix(app->name, name))
            return app;
    return NULL;
}

/* Tools seldom opened: Launchpad keeps them in its Utilities folder (as macOS does) and the Start menu after
   the other apps (as Windows keeps its Tools); search finds them as before */
bool gui_app_is_utility(const struct gui_app *app)
{
#ifdef __x86_64__
    static const char *const names[] = {
        "Local Share",     "Migration Assistant",
        "Disk Utility",    "System Information",
        "Console",         "Device Manager",
        "Network Utility", "Task Scheduler",
        "System Restore",  "Backups",
        "Keyboard",        "App Installer",
        "Fonts",           "System Monitor",
        "Screenshot",      "Network Drives",
        "3D Test",
    };
    for (size_t i = 0; app && i < ARRAY_SIZE(names); i++)
        if (!strcmp(app->name, names[i]))
            return true;
#else
    UNUSED(app);
#endif
    return false;
}

const struct gui_app *gui_app_nth(int index)
{
    SYNTH_TABLE_FOREACH(synth_gui_apps, struct gui_app, app)
        if (!index--)
            return app;
    return gui_module_app(index);
}

bool gui_app_builtin(const struct gui_app *app)
{
    SYNTH_TABLE_FOREACH(synth_gui_apps, struct gui_app, it)
        if (it == app)
            return true;
    return gui_module_owns(app);
}

void gui_app_foreach(void (*fn)(const struct gui_app *app, void *ctx), void *ctx)
{
    GUI_APPS_FOREACH(app)
        fn(app, ctx);
    installed_foreach(fn, ctx);
}

const struct gui_app *gui_app_for_program(const char *path)
{
    const struct gui_app *app = gui_builtin_app_for_program(path);
    return app ? app : installed_for_program(path);
}

#if CONFIG_WIN32
static bool open_shortcut(const char *file);
#endif

void gui_app_launch(const struct gui_app *app, const char *arg)
{
#if CONFIG_WIN32
    const char *lnk = installed_shortcut(app);
    if (lnk) {
        open_shortcut(lnk);
        return;
    }
#endif
    if (!app || !app->launch)
        return;
    if (focus_blocks(app->name)) {
        char text[96];
        ksnprintf(text, sizeof(text), "%s opens when the focus session ends (%d min).", app->name, focus_minutes_left());
        gui_notify("Focus session", text);
        return;
    }
    if (arg && arg[0] == '/' && !vfs_is_dir(arg))
        timeline_add('f', path_basename(arg), arg);
    else
        timeline_add('a', app->name, app->name);
    rules_event("open", app->name);
    wm_set_app(app);
    app->launch(arg);
    wm_set_app(NULL);
    session_launched(app, arg);
}

static bool extension_listed(const char *list, const char *ext)
{
    if (!list || !ext)
        return false;
    size_t n = strlen(ext);
    for (const char *p = list; *p;) {
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && str_ncasecmp(p, ext, n) == 0)
            return true;
        if (!end)
            break;
        p = end + 1;
    }
    return false;
}

#if CONFIG_WIN32
static int split_command_line(char *s, char **argv, int max)
{
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t')
            s++;
        if (!*s)
            break;
        char *out = s;
        argv[n++] = out;
        bool quoted = false;
        for (; *s && (quoted || (*s != ' ' && *s != '\t')); s++) {
            if (*s == '\\' && s[1] == '"')
                *out++ = *++s;
            else if (*s == '"')
                quoted = !quoted;
            else
                *out++ = *s;
        }
        if (*s)
            s++;
        *out = 0;
    }
    return n;
}

static bool start_program(const char *path, char *args, const char *dir)
{
    char *argv[32] = {(char *)path};
    int argc = 1 + (args ? split_command_line(args, argv + 1, (int)ARRAY_SIZE(argv) - 1) : 0);
    char cwd[PATH_MAX_LEN];
    if (dir && dir[0])
        str_copy(cwd, dir, sizeof(cwd));
    else
        path_dirname(path, cwd, sizeof(cwd));
    int rc = session ? w32_start(session, path, argc, argv, cwd) : E_BUSY;
    if (rc)
        klog("desktop: %s did not start (%d)", path, rc);
    return rc == 0;
}

/* a program the desktop talks to through its standard input and output (a browser engine) */
int gui_link_start(const char *path, int argc, char **argv, struct w32_link **out)
{
    char cwd[PATH_MAX_LEN];
    path_dirname(path, cwd, sizeof(cwd));
    return session ? w32_link_start(session, path, argc, argv, cwd, out) : E_BUSY;
}

bool gui_start_program(const char *path, const char *args)
{
    char copy[512];
    str_copy(copy, args ? args : "", sizeof(copy));
    if (!vfs_exists(path) && !str_casecmp(path_basename(path), "msiexec.exe")) {
        char *argv[32] = {(char *)path};
        int argc = 1 + split_command_line(copy, argv + 1, (int)ARRAY_SIZE(argv) - 1);
        gui_notify("Windows Installer", msiexec_main(NULL, argc, argv) == 0 ? "Done." : "The package failed.");
        return true;
    }
    return start_program(path, args ? copy : NULL, NULL);
}

/* a Windows command line, as the registry keeps them: "C:\Program Files\X\x.exe" -url "%1" */
bool gui_start_command(const char *cmdline)
{
    char program[PATH_MAX_LEN];
    const char *args;
    return winshell_split(cmdline, program, sizeof(program), &args) && gui_start_program(program, args);
}

static bool open_shortcut(const char *file)
{
    struct lnk *l = kmalloc(sizeof(*l));
    char path[PATH_MAX_LEN], dir[PATH_MAX_LEN] = "";
    bool ok = l && lnk_read(file, l) == 0 && winpath_to_vfs("/", l->target, path, sizeof(path)) == 0;
    if (ok && l->dir[0] && winpath_to_vfs("/", l->dir, dir, sizeof(dir)) != 0)
        dir[0] = 0;
    if (ok && !vfs_exists(path)) {
        gui_message("Cannot open the shortcut", "The program it points to is no longer installed.");
    } else if (ok) {
        if (!start_program(path, l->args, dir))
            gui_open_file(path);
    } else {
        gui_message("Cannot open the shortcut", "The file is not a valid Windows shortcut.");
    }
    kfree(l);
    return true;
}
#else
bool gui_start_program(const char *path, const char *args)
{
    UNUSED(path);
    UNUSED(args);
    return false;
}

bool gui_start_command(const char *cmdline)
{
    UNUSED(cmdline);
    return false;
}
#endif

/* the default browser: a built-in one, or one an installer registered (its key under StartMenuInternet) */
#ifdef __x86_64__
static char builtin_browser[16] = "obscura";
#else
static char builtin_browser[16] = "chromium";
#endif

static const struct gui_app *builtin_browser_app(void)
{
    const struct gui_app *app = !strcmp(builtin_browser, "chrome")    ? gui_app_find("Chrome")
                                : !strcmp(builtin_browser, "obscura") ? gui_app_find("Obscura")
                                                                      : NULL;
    return app ? app : gui_app_find("Chromium");
}
static char browser_key[64];

#if CONFIG_WIN32
static void browser_refresh(void)
{
    char key[64];
    if (winshell_default_browser(key, sizeof(key)))
        str_copy(browser_key, key, sizeof(browser_key));
    else if (browser_key[0] && !winshell_browser(browser_key, &(struct winshell_browser){0}))
        browser_key[0] = 0;
}
#endif

const struct gui_app *gui_default_browser(void)
{
#if CONFIG_WIN32
    browser_refresh();
    struct winshell_browser b;
    if (browser_key[0] && winshell_browser(browser_key, &b)) {
        const struct gui_app *app = gui_app_for_program(b.program);
        if (app)
            return app;
    }
#endif
    return builtin_browser_app();
}

static bool open_in_browser(const char *target)
{
#if CONFIG_WIN32
    browser_refresh();
    char line[1024];
    if (browser_key[0] && winshell_browser_command(browser_key, target, line, sizeof(line)) && gui_start_command(line))
        return true;
#endif
    const struct gui_app *web = builtin_browser_app();
    if (!web)
        return false;
    gui_app_launch(web, target);
    return true;
}

/* a link: web pages in the default browser, ms-settings: in System Settings, other schemes in the program
   registered for them */
bool gui_open_url(const char *url)
{
    if (!str_ncasecmp(url, "ms-settings:", 12)) {
        gui_app_launch(gui_app_find("System Settings"), "apps");
        return true;
    }
    if (!str_ncasecmp(url, "http:", 5) || !str_ncasecmp(url, "https:", 6) || !str_ncasecmp(url, "file:", 5))
        return open_in_browser(url);
#if CONFIG_WIN32
    char line[1024];
    if (winshell_command("open", url, NULL, line, sizeof(line)) && gui_start_command(line))
        return true;
#endif
    gui_message("Cannot open the link", "No app is set up for this kind of link.");
    return false;
}

/* Windows programs ask for files and links to be opened while they run; the desktop does it between frames */
#define OPEN_QUEUE 4
static char (*open_queue)[512]; /* from the heap: the 32-bit kernel's image has no room */
static int open_count;

#if CONFIG_WIN32
static void queue_open(const char *target)
{
    if (!open_queue && !(open_queue = kmalloc(sizeof(*open_queue) * OPEN_QUEUE)))
        return;
    if (open_count < OPEN_QUEUE)
        str_copy(open_queue[open_count++], target, sizeof(open_queue[0]));
}
#endif

static void open_queued(void)
{
    char target[512];
    while (open_count > 0) {
        str_copy(target, open_queue[0], sizeof(target));
        memmove(open_queue[0], open_queue[1], (size_t)--open_count * sizeof(open_queue[0]));
        if (target[0] == '/')
            gui_open_file(target);
        else
            gui_open_url(target);
    }
}

/* Default apps: a kind of file is the list of extensions its built-in app knows; it opens in the app picked for it
   (System Settings > Apps), the built-in one while nothing else is picked. */
static struct {
    const char *setting, *owner;
    char app[48];
} open_kinds[] = {{"opentext", "Notepad", ""}, {"openimage", "Photos", ""}, {"openmusic", "Music", ""},
                  {"openvideo", "Video", ""}};

static const struct gui_app *picked_app(const char *ext)
{
    for (size_t i = 0; i < ARRAY_SIZE(open_kinds); i++) {
        const struct gui_app *owner = gui_app_find(open_kinds[i].owner);
        if (open_kinds[i].app[0] && owner && extension_listed(owner->extensions, ext))
            return gui_app_find(open_kinds[i].app);
    }
    return NULL;
}

static void get_open(int i, char *buf, size_t cap)
{
    str_copy(buf, open_kinds[i].app[0] ? open_kinds[i].app : open_kinds[i].owner, cap);
}

static int set_open(int i, const char *value)
{
    const struct gui_app *app = strcmp(value, "default") ? gui_app_find(value) : NULL;
    if (strcmp(value, "default") && !app)
        return E_INVAL;
    str_copy(open_kinds[i].app, app && strcmp(app->name, open_kinds[i].owner) ? app->name : "",
             sizeof(open_kinds[i].app));
    return 0;
}

#define OPEN_SETTING(n, i, name, help)                                                                             \
    static void get_##n(char *buf, size_t cap) { get_open(i, buf, cap); }                                          \
    static int set_##n(struct shell *sh, const char *value)                                                        \
    {                                                                                                              \
        UNUSED(sh);                                                                                                \
        return set_open(i, value);                                                                                 \
    }                                                                                                              \
    static const struct setting s_##n = {name, "default|<app>", help, get_##n, set_##n};                          \
    SETTING(s_##n)

OPEN_SETTING(opentext, 0, "opentext", "the app that opens text files");
OPEN_SETTING(openimage, 1, "openimage", "the app that opens pictures");
OPEN_SETTING(openmusic, 2, "openmusic", "the app that opens sound files");
OPEN_SETTING(openvideo, 3, "openvideo", "the app that opens videos");

bool gui_open_file(const char *path)
{
    if (vfs_is_dir(path)) {
        gui_app_launch(gui_app_find("Files"), path);
        return true;
    }
    const struct gui_app *shortcut = app_shortcut(path);
    if (shortcut) {
        gui_app_launch(shortcut, NULL);
        return true;
    }
    const char *ext = path_ext(path);
    if (extension_listed(".html;.htm;.xhtml;.url", ext) && open_in_browser(path))
        return true;
    const struct gui_app *picked = picked_app(ext);
    if (picked) {
        gui_app_launch(picked, path);
        return true;
    }
    GUI_APPS_FOREACH(app)
        if (extension_listed(app->extensions, ext)) {
            gui_app_launch(app, path);
            return true;
        }
    for (int audio = 0; audio < 2; audio++)
        if (ext && module_handles(path, audio)) {
            const struct gui_app *app = picked_app(audio ? ".wav" : ".png");
            gui_app_launch(app ? app : gui_app_find(audio ? "Music" : "Photos"), path);
            return true;
        }
#if CONFIG_WIN32
    if (ext && !str_casecmp(ext, ".lnk"))
        return open_shortcut(path);
    if (ext && !str_casecmp(ext, ".exe") && start_program(path, NULL, NULL))
        return true;
    /* what an installed program registered itself for opens in it, as on Windows */
    char line[768];
    if (winshell_command("open", path, NULL, line, sizeof(line)) && gui_start_command(line))
        return true;
#endif
    if (exec_is_executable_name(path)) {
        char line[PATH_MAX_LEN + 8];
        ksnprintf(line, sizeof(line), "'%s'", path);
        gui_terminal_run(line);
        return true;
    }
    gui_app_launch(gui_app_find(viewer_is_binary(path) ? "Viewer" : "Notepad"), path);
    return true;
}


const char *gui_user(void)
{
    return user_current()->name;
}

static void close_app_window(struct window *w, void *ctx)
{
    UNUSED(ctx);
    if (wm_window_alive(w) && !(w->flags & (WIN_KEEP | WIN_POPUP | WIN_OVERLAY)))
        wm_destroy(w);
}

void gui_session_login(const char *name)
{
    user_switch(session, name);
    rules_event("login", name);
    look_user_changed();
    gui_look_changed();
    widgets_user_changed();
    icon_count = -1;
    scan_desktop();
    chrome_changed();
    terminal_retitle();
    last_input = hal_ticks_ms();
    if (session && session->idle)
        gui_terminal_run("clear");
    store_restore_modules();
    autostart_pending = restore_pending = true;
    chrome_auto_arm();
    chromium_auto_arm();
}

void gui_terminal_show(void)
{
    struct window *t = terminal_window();
    if (t)
        wm_show(t);
}

void gui_terminal_run(const char *command)
{
    gui_terminal_show();
    if (!session || !session->idle) {
        gui_message("Terminal is busy", "A program is still running in the terminal. Wait for it to finish or "
                                        "press Ctrl+C there.");
        return;
    }
    input_inject(KEY_CTRL('u'));
    for (const char *p = command; *p; p++)
        input_inject((uint8_t)*p);
    input_inject(KEY_ENTER);
}

void gui_quit(int action)
{
    if (!session)
        return;
    if (action == QUIT_LOGOUT) {
        wm_close_popups();
        wm_foreach(close_app_window, NULL);
        user_logout();
        gui_login();
        return;
    }
    if (!session->idle) {
        gui_message("Cannot leave yet", "A program is still running in the terminal.");
        gui_terminal_show();
        return;
    }
    quit_action = action;
    session->ctl = CTL_EXIT;
    input_inject(KEY_EOF);
}

/* Notification banners stand in a column at the top right, the oldest on top, under the menu bar and under any
   card of that corner (progress, the installer's pill). When one closes the ones below move up; when the column is
   full the next ones wait their turn, and each is shown for its full time once it is on the screen. */
#define NOTE_GAP 10
#define NOTE_SHOW_MS 6000
#define NOTES_SHOWN 16
#define NOTES_WAITING 16

struct note {
    char title[64];
    char text[160];
    uint64_t until;
    int icon;
    bool keep; /* taken back into the queue: the window goes, the note stays */
};

static struct window *notes_shown[NOTES_SHOWN]; /* top to bottom */
static int notes_shown_n;
static struct note *notes_waiting[NOTES_WAITING]; /* oldest first */
static int notes_waiting_n;

static void note_paint(struct window *w, struct canvas *c)
{
    struct note *n = w->data;
    gfx_clear(c, (struct rect){0, 0, c->w, c->h}, 0);
    gfx_icon(c, 12, (c->h - 40) / 2, (enum icon_id)n->icon, 40);
    gfx_text_box(c, (struct rect){58, 12, c->w - 70, 18}, &font_bold, n->title, style.text, ALIGN_LEFT);
    ui_wrap_text(c, (struct rect){58, 32, c->w - 70, c->h - 36}, &font_sans, n->text, style.text);
}

static void note_event(struct window *w, struct gui_event *e)
{
    struct note *n = w->data;
    if (e->type == EV_MOUSE_DOWN) {
        e->handled = true;
        wm_destroy(w);
    } else if (e->type == EV_TIMER && hal_ticks_ms() >= n->until) {
        wm_destroy(w);
    }
}

static void note_destroy(struct window *w)
{
    struct note *n = w->data;
    for (int i = 0; i < notes_shown_n; i++)
        if (notes_shown[i] == w) {
            memmove(notes_shown + i, notes_shown + i + 1, sizeof(notes_shown[0]) * (size_t)(notes_shown_n - i - 1));
            notes_shown_n--;
            break;
        }
    if (!n->keep)
        kfree(n);
}

static const struct window_ops note_ops = {note_paint, note_event, NULL, note_destroy};

static bool note_column(struct rect s, struct rect f)
{
    return f.x + f.w > s.x + s.w - NOTE_W - 12 && f.x < s.x + s.w && f.y < s.y + s.h / 2;
}

struct notes_top {
    struct rect screen;
    int y;
};

static void corner_card(struct window *w, void *ctx)
{
    struct notes_top *t = ctx;
    if ((w->flags & WIN_CORNER) && !(w->flags & WIN_HIDDEN) && note_column(t->screen, w->frame))
        t->y = MAX(t->y, w->frame.y + w->frame.h + NOTE_GAP);
}

/* The first line of the column: under the menu bar (or the status pill) and the cards of the corner. */
static int notes_top(struct rect s)
{
    struct notes_top t = {s, status_bottom() + NOTE_GAP};
    wm_foreach(corner_card, &t);
    return t.y;
}

static bool note_show(struct note *n, int y)
{
    struct rect s = wm_screen_rect(0);
    struct window *w = wm_popup(s.x + s.w - NOTE_W - 12, y, NOTE_W, NOTE_H, &note_ops, n, NULL);
    if (!w)
        return false;
    n->keep = false;
    n->until = hal_ticks_ms() + NOTE_SHOW_MS;
    w->radius = 18;
    w->flags |= WIN_PASSIVE;
    wm_set_timer(w, 250);
    notes_shown[notes_shown_n++] = w;
    return true;
}

/* Puts the banners where they belong: `now` moves them at once, otherwise a part of the way (a short slide, one
   step per pass of the desktop loop). */
static void notes_layout(bool now)
{
    if (!active)
        return;
    struct rect s = wm_screen_rect(0);
    int y = notes_top(s), bottom = s.y + s.h - 12;
    for (int i = 0; i < notes_shown_n; i++) {
        struct window *w = notes_shown[i];
        /* a card that came to the corner pushed the column down: a banner that no longer fits waits again (the
           first one always stays) */
        if (i > 0 && y + NOTE_H > bottom && notes_waiting_n < NOTES_WAITING) {
            struct note *n = w->data;
            n->keep = true;
            memmove(notes_waiting + 1, notes_waiting, sizeof(notes_waiting[0]) * (size_t)notes_waiting_n);
            notes_waiting[0] = n;
            notes_waiting_n++;
            wm_destroy(w); /* takes it off notes_shown */
            i--;
            continue;
        }
        int at = w->frame.y;
        if (at != y) {
            int d = y - at, step = now ? d : d / 3;
            if (!step)
                step = d > 0 ? 1 : -1;
            wm_move(w, w->frame.x, at + step);
        }
        y += NOTE_H + NOTE_GAP;
    }
    while (notes_waiting_n && notes_shown_n < NOTES_SHOWN && (notes_shown_n == 0 || y + NOTE_H <= bottom)) {
        struct note *n = notes_waiting[0];
        memmove(notes_waiting, notes_waiting + 1, sizeof(notes_waiting[0]) * (size_t)(notes_waiting_n - 1));
        notes_waiting_n--;
        if (!note_show(n, y)) {
            kfree(n);
            continue;
        }
        y += NOTE_H + NOTE_GAP;
    }
}

void gui_notify(const char *title, const char *text)
{
    if (!active)
        return;
    if (*text)
        notify_record(title, text);
    if (do_not_disturb)
        return;
    if (gui_narrator_on && gui_narrator_hooks)
        gui_narrator_hooks->notify(title, text);
    /* the same news again only keeps its banner longer */
    for (int i = 0; i < notes_shown_n; i++) {
        struct note *o = notes_shown[i]->data;
        if (!strcmp(o->title, title) && !strncmp(o->text, text, sizeof(o->text) - 1)) {
            o->until = hal_ticks_ms() + NOTE_SHOW_MS;
            return;
        }
    }
    for (int i = 0; i < notes_waiting_n; i++)
        if (!strcmp(notes_waiting[i]->title, title) && !strncmp(notes_waiting[i]->text, text, sizeof(notes_waiting[i]->text) - 1))
            return;
    struct note *n = kzalloc(sizeof(*n));
    if (!n)
        return;
    str_copy(n->title, title, sizeof(n->title));
    str_copy(n->text, text, sizeof(n->text));
    n->icon = notify_icon_for(title);
    /* a full queue drops its oldest: it is in Notification Center all the same */
    if (notes_waiting_n == NOTES_WAITING) {
        kfree(notes_waiting[0]);
        memmove(notes_waiting, notes_waiting + 1, sizeof(notes_waiting[0]) * (NOTES_WAITING - 1));
        notes_waiting_n--;
    }
    notes_waiting[notes_waiting_n++] = n;
    notes_layout(true);
}

/* A card came to the top right corner or left it. */
void notify_relayout(void)
{
    notes_layout(true);
}

void notify_tick(void)
{
    notes_layout(false);
}

/* For `notify -list`: where the banners stand, top to bottom. */
static void notes_report(struct shell *sh)
{
    for (int i = 0; i < notes_shown_n; i++) {
        struct note *n = notes_shown[i]->data;
        struct rect f = notes_shown[i]->frame;
        sh_printf(sh, "banner %d: y=%d h=%d %s\n", i + 1, f.y, f.h, n->title);
    }
    sh_printf(sh, "banners: %d shown, %d waiting\n", notes_shown_n, notes_waiting_n);
}

static bool desktop_shown;

void desktop_show_toggle(void)
{
    desktop_shown = !desktop_shown;
    wm_peek_desktop(desktop_shown);
}

/* Super+arrows tile the focused window the way Windows does: Left/Right take a half, Up from a half takes the
   quarter above, Up otherwise fills the screen, Down undoes one step at a time. */
static void snap_key(struct window *f, int base)
{
    if (!f)
        return;
#ifdef __x86_64__
    /* with Shift, Left and Right send the window to the display on that side, as in Windows */
    if ((hal_key_modifiers() & KEY_MOD_SHIFT) && (base == KEY_LEFT || base == KEY_RIGHT) &&
        wm_screen_count() > 1) {
        wm_move_to_next_screen(f, base == KEY_RIGHT ? 1 : -1);
        return;
    }
#endif
    enum snap_zone z = wm_snapped(f);
    switch (base) {
    case KEY_LEFT: wm_snap(f, z == SNAP_RIGHT ? SNAP_RESTORE : z == SNAP_TOP_RIGHT ? SNAP_TOP_LEFT
                              : z == SNAP_BOTTOM_RIGHT ? SNAP_BOTTOM_LEFT : SNAP_LEFT); break;
    case KEY_RIGHT: wm_snap(f, z == SNAP_LEFT ? SNAP_RESTORE : z == SNAP_TOP_LEFT ? SNAP_TOP_RIGHT
                               : z == SNAP_BOTTOM_LEFT ? SNAP_BOTTOM_RIGHT : SNAP_RIGHT); break;
    case KEY_UP: wm_snap(f, z == SNAP_LEFT ? SNAP_TOP_LEFT : z == SNAP_RIGHT ? SNAP_TOP_RIGHT
                            : z == SNAP_BOTTOM_LEFT ? SNAP_LEFT : z == SNAP_BOTTOM_RIGHT ? SNAP_RIGHT : SNAP_FILL); break;
    default:
        if (z == SNAP_LEFT || z == SNAP_RIGHT)
            wm_snap(f, z == SNAP_LEFT ? SNAP_BOTTOM_LEFT : SNAP_BOTTOM_RIGHT);
        else if (z == SNAP_TOP_LEFT || z == SNAP_TOP_RIGHT)
            wm_snap(f, z == SNAP_TOP_LEFT ? SNAP_LEFT : SNAP_RIGHT);
        else if (z != SNAP_NONE)
            wm_snap(f, SNAP_RESTORE);
        else
            wm_minimize(f);
        break;
    }
}

/* The terminal is there from the start (the shell runs in it) but stays out of sight until it is asked for:
   its Dock icon, Launchpad, or Ctrl+Alt+T. */
static bool terminal_at_start;

/* Which system shortcuts the desktop knows: those of Windows (Win+E, Win+D, Alt+Tab, Alt+F4...), those of macOS
   (Cmd+Q, Cmd+W, Cmd+Space, Cmd+Tab, Cmd+Shift+3...), where the Command key is the Windows key, or both together. */
enum { KEYS_BOTH, KEYS_WINDOWS, KEYS_MAC };
static int key_set = KEYS_BOTH;

static void narrator_toggle(void);
static void zoom_step(int step);

bool gui_keys_windows(void)
{
    return key_set == KEYS_WINDOWS;
}

static bool windows_keys(void)
{
    return key_set != KEYS_MAC;
}

static bool mac_keys(void)
{
    return key_set != KEYS_WINDOWS;
}

/* Win+key in the Windows set */
static bool win_key(int key)
{
    int base = KEY_BASE(key);
    int lower = base >= 'A' && base <= 'Z' ? base + 32 : base;
    struct rect s = wm_screen_rect(0);
    switch (lower) {
    case 'e': gui_app_launch(gui_app_find("Files"), NULL); return true;
    case 'd': desktop_show_toggle(); return true;
    case 'l': gui_lock(); return true;
    case 'r': spotlight_toggle(); return true;
    case 'i': gui_app_launch(gui_app_find("System Settings"), NULL); return true;
    case 'a': control_center_toggle(s.x + s.w - 8); return true;
    case 'n': notification_center_toggle(); return true;
    case 'v': gui_clipboard_history_show(); return true;
    case 'h': assistant_dictate(); return true;
    case 'c': assistant_toggle(); return true;
    case 'm': desktop_show_toggle(); return true;
    case 's':
        if (key & KEY_MOD_SHIFT) {
            screenshot_start(SHOT_REGION);
            return true;
        }
        return false;
    case KEY_TAB: mission_toggle(); return true;
    }
    return false;
}

static void cmd_key(int key)
{
    struct window *f = wm_focused();
    int base = KEY_BASE(key);
    int mods = key & KEY_MOD_MASK & ~KEY_MOD_SUPER;
    if ((base == KEY_ENTER && (mods & KEY_MOD_CTRL)) || base == KEY_F5) { /* Ctrl+Win+Enter (Narrator), Cmd+F5 */
        narrator_toggle();
        return;
    }
    /* Zoom: Win+Plus / Win+Minus / Win+Esc as Windows' Magnifier; Option+Cmd+= / - / 8 as on a Mac */
    bool zoom_keys = windows_keys() || (mods & KEY_MOD_ALT);
    if (zoom_keys && (base == '=' || base == '+')) {
        zoom_step(100);
        return;
    }
    if (zoom_keys && (base == '-' || base == '_')) {
        zoom_step(-100);
        return;
    }
    if ((base == KEY_ESC && wm_zoom() > 100) || ((mods & KEY_MOD_ALT) && base == '8')) {
        zoom_step(wm_zoom() > 100 ? 0 : 100);
        return;
    }
    if (key_set == KEYS_WINDOWS) {
        if (base == KEY_LEFT || base == KEY_RIGHT || base == KEY_UP || base == KEY_DOWN) {
            if (mods & KEY_MOD_CTRL)
                wm_space_switch(wm_space_current() + (base == KEY_RIGHT ? 1 : -1));
            else
                snap_key(f, base);
            return;
        }
        if (base == KEY_PRINT) {
            screenshot_start(SHOT_SCREEN);
            return;
        }
        win_key(key);
        return;
    }
    if (key_set == KEYS_MAC && (base == 'e' || base == 'E' || base == 'd' || base == 'D')) {
        wm_key(KEY_CTRL(base) | (mods & KEY_MOD_SHIFT));
        return;
    }
    if (base == 'q' || base == 'Q') {
        if (f && f->app) {
            for (struct window *w = wm_app_window(f->app); w; w = wm_app_window(f->app)) {
                wm_close(w);
                if (wm_window_alive(w))
                    break;
            }
        } else if (f) {
            wm_close(f);
        }
        return;
    }
    if (base == 'w' || base == 'W') {
        if (f)
            wm_close(f);
        return;
    }
    if ((base == 'f' || base == 'F') && (mods & KEY_MOD_CTRL)) {
        if (f)
            wm_toggle_fullscreen(f);
        return;
    }
    if (base == 'm' || base == 'M') {
        if (f)
            wm_minimize(f);
        return;
    }
    if (base == ' ') {
        spotlight_toggle();
        return;
    }
    if (base == KEY_TAB) {
        switcher_next(KEY_MOD_SUPER, hal_key_modifiers() & KEY_MOD_SHIFT);
        return;
    }
    if (base == '#' || base == KEY_PRINT) {
        screenshot_start(SHOT_SCREEN);
        return;
    }
    if (base == '$' || base == 'S') {
        screenshot_start(SHOT_REGION);
        return;
    }
    if (base == '%') {
        screenshot_start(SHOT_PANEL);
        return;
    }
    if (base == 'T') { /* Super+Shift+T: the text in an area, as PowerToys' Text Extractor */
        screenshot_start(SHOT_TEXT);
        return;
    }
    if ((key & KEY_MOD_CTRL) && (base == KEY_LEFT || base == KEY_RIGHT)) {
        wm_space_switch(wm_space_current() + (base == KEY_RIGHT ? 1 : -1));
        return;
    }
    if (base == KEY_CTRL('d') || base == KEY_CTRL('D')) {
        int s = wm_space_add();
        if (s >= 0)
            wm_space_switch(s);
        return;
    }
    if ((key & KEY_MOD_CTRL) && base == KEY_F4) {
        wm_space_remove(wm_space_current());
        return;
    }
    if (base == KEY_LEFT || base == KEY_RIGHT || base == KEY_UP || base == KEY_DOWN) {
        snap_key(f, base);
        return;
    }
    if (base == 'd' || base == 'D') {
        desktop_show_toggle();
        return;
    }
    if (base == 'e' || base == 'E') {
        gui_app_launch(gui_app_find("Files"), NULL);
        return;
    }
    if (base == ',') {
        gui_app_launch(gui_app_find("System Settings"), NULL);
        return;
    }
    if (base == 'l' || base == 'L') {
        gui_lock();
        return;
    }
    if (base == 'V' || (base == 'v' && (mods & KEY_MOD_SHIFT))) {
        gui_clipboard_history_show();
        return;
    }
    if (key_set == KEYS_BOTH && base == 'h') { /* Win+H: dictation, as on Windows */
        assistant_dictate();
        return;
    }
    if ((base >= 'a' && base <= 'z') || (base >= 'A' && base <= 'Z')) {
        wm_key(KEY_CTRL(base) | (mods & KEY_MOD_SHIFT));
        return;
    }
    wm_key(base | mods);
}

/* the power and sleep buttons and the lid (ACPI), as the "powerbutton" and "lidclose" settings say */
#ifdef __x86_64__ /* the 32-bit kernel has no room below 3.5 MiB for these keys */
/* the volume and brightness plate: a small drop out of the middle of the menu bar, gone after a moment, the
   bar frosting over around it */
static struct drawer *hud;
static enum symbol_id hud_symbol;
static int hud_level;

static void hud_paint(struct drawer *d, struct canvas *c, struct rect r)
{
    UNUSED(d);
    uint32_t ink = style.dark ? 0xffffffffu : RGB(28, 28, 30) | 0xff000000u;
    gfx_symbol(c, r.x + 18, r.y + (r.h - 22) / 2, hud_symbol, 22, ink);
    struct rect track = {r.x + 52, r.y + r.h / 2 - 3, r.w - 72, 6};
    gfx_round(c, track, 3, style.dark ? ALPHA(0xffffffffu, 50) : ALPHA(0, 34));
    gfx_round(c, (struct rect){track.x, track.y, track.w * hud_level / 100, track.h}, 3, ink);
}

static void hud_closed(struct drawer *d)
{
    if (hud == d)
        hud = NULL;
}

static void hud_show(enum symbol_id sym, int level)
{
    hud_symbol = sym;
    hud_level = CLAMP(level, 0, 100);
    if (hud && !drawer_closing(hud)) {
        drawer_poke(hud);
        return;
    }
    struct drawer_spec spec = {.from = DRAWER_MENUBAR,
                               .w = 250,
                               .h = 50,
                               .linger_ms = 1500,
                               .paint = hud_paint,
                               .closed = hud_closed};
    hud = drawer_open(&spec);
}

static void volume_key(int key)
{
    char level[8];
    int v = (int)gui_setting_number("volume", 100);
    if (key == KEY_MUTE) {
        gui_setting("mute", gui_setting_on("mute") ? "off" : "on");
    } else {
        v = CLAMP(v + (key == KEY_VOLUME_UP ? 6 : -6), 0, 100);
        ksnprintf(level, sizeof(level), "%d", v);
        gui_setting("volume", level);
        if (key == KEY_VOLUME_UP && gui_setting_on("mute"))
            gui_setting("mute", "off");
    }
    bool silent = gui_setting_on("mute") || !v;
    hud_show(silent ? SYM_MUTE : SYM_VOLUME, silent ? 0 : v);
}

/* Ctrl+Alt+Del: the Windows security screen, that still answers when an application hangs. It flows out of
   the menu bar over the blurred screen: the big actions as tiles on the left, the rest as lines on the right.
 */
static struct drawer *security;
static int security_hover = -1;

static const struct {
    const char *label;
    enum symbol_id sym;
} security_items[] = {
    {"Lock", SYM_LOCK},       {"Sign Out", SYM_USER},   {"Task Manager", SYM_CHIP}, {"Settings", SYM_GEAR},
    {"Restart", SYM_RESTART}, {"Shut Down", SYM_POWER}, {"Cancel", SYM_CLOSE},
};

static struct rect security_item(struct rect r, int i)
{
    if (i < 4) {
        struct rect block = {r.x + 18, r.y + 18, 300, r.h - 36};
        int tw = (block.w - 30) / 2, th = (block.h - 30) / 2;
        return (struct rect){block.x + 10 + (i % 2) * (tw + 10), block.y + 10 + (i / 2) * (th + 10), tw, th};
    }
    int x = r.x + 336, lh = (r.h - 36) / 3;
    return (struct rect){x, r.y + 18 + (i - 4) * lh, r.x + r.w - 18 - x, lh};
}

static void security_paint(struct drawer *d, struct canvas *c, struct rect r)
{
    UNUSED(d);
    uint32_t ink = style.dark ? 0xffffffffu : RGB(28, 28, 30) | 0xff000000u;
    uint32_t well = style.dark ? ALPHA(0xffffffffu, 16) : ALPHA(0, 12);
    uint32_t hot = style.dark ? ALPHA(0xffffffffu, 40) : ALPHA(0, 26);
    gfx_round(c, (struct rect){r.x + 18, r.y + 18, 300, r.h - 36}, 22, well);
    for (int i = 0; i < (int)ARRAY_SIZE(security_items); i++) {
        struct rect b = security_item(r, i);
        if (i < 4) {
            gfx_round(c, b, 16, i == security_hover ? hot : well);
            gfx_symbol(c, b.x + (b.w - 30) / 2, b.y + b.h / 2 - 26, security_items[i].sym, 30, ink);
            gfx_text_box(c, (struct rect){b.x, b.y + b.h / 2 + 12, b.w, 20}, &font_sans,
                         security_items[i].label, ink, ALIGN_CENTER);
        } else {
            if (i == security_hover)
                gfx_round(c, rect_inset(b, 4), 14, hot);
            gfx_symbol(c, b.x + 16, b.y + (b.h - 20) / 2, security_items[i].sym, 20, ink);
            gfx_text_box(c, (struct rect){b.x + 48, b.y, b.w - 52, b.h}, &font_bold, security_items[i].label,
                         ink, ALIGN_LEFT);
        }
    }
}

static void security_event(struct drawer *d, struct gui_event *e, struct rect r)
{
    int at = -1;
    for (int i = 0; i < (int)ARRAY_SIZE(security_items); i++)
        if (rect_contains(security_item(r, i), e->x, e->y))
            at = i;
    if (e->type == EV_MOUSE_MOVE && at != security_hover) {
        security_hover = at;
        wm_invalidate(drawer_window(d));
    }
    if (e->type != EV_MOUSE_DOWN || at < 0)
        return;
    drawer_close(d);
    switch (at) {
    case 0:
        gui_lock();
        break;
    case 1:
        gui_quit(QUIT_LOGOUT);
        break;
    case 2:
        gui_app_launch(gui_app_find("System Monitor"), "windows");
        break;
    case 3:
        gui_app_launch(gui_app_find("System Settings"), NULL);
        break;
    case 4:
        gui_quit(QUIT_REBOOT);
        break;
    case 5:
        gui_quit(QUIT_POWEROFF);
        break;
    }
}

static void security_closed(struct drawer *d)
{
    if (security == d)
        security = NULL;
}

static void security_screen(void)
{
    if (security) {
        drawer_close(security);
        return;
    }
    wm_close_popups();
    security_hover = -1;
    struct drawer_spec spec = {.from = DRAWER_MENUBAR,
                               .w = 600,
                               .h = 260,
                               .modal = true,
                               .paint = security_paint,
                               .event = security_event,
                               .closed = security_closed};
    security = drawer_open(&spec);
}
#endif

static bool power_key(int key)
{
#ifdef __x86_64__
    if (KEY_BASE(key) == KEY_DELETE && (key & KEY_MOD_CTRL) && (key & KEY_MOD_ALT)) {
        if (!gui_locked())
            security_screen();
        return true;
    }
#endif
    switch (key) {
#ifdef __x86_64__
    case KEY_LANG_SWITCH:
        if (windows_keys() && keymap_multi()) {
            keymap_next();
            chrome_changed();
        }
        return true;
    case KEY_VOLUME_UP:
    case KEY_VOLUME_DOWN:
    case KEY_MUTE:
        volume_key(key);
        return true;
    case KEY_PLAY_PAUSE:
        media_toggle();
        return true;
    case KEY_NEXT_TRACK:
        media_next();
        return true;
    case KEY_PREV_TRACK:
        media_prev();
        return true;
#endif
    case KEY_POWER:
        if (power_button_action() == POWER_SHUTDOWN)
            gui_quit(QUIT_POWEROFF);
        else if (power_button_action() == POWER_ASK)
            shell_power_menu(false);
        else if (power_button_action() == POWER_SLEEP)
            gui_sleep();
        return true;
    case KEY_SLEEP:
        gui_sleep();
        return true;
    case KEY_LID_CLOSE:
        if (power_lid_action() == LID_SLEEP) {
            gui_sleep();
        } else if (power_lid_action() == LID_LOCK) {
            if (user_current()->has_password && !gui_locked())
                gui_lock();
            display_screen(false);
        }
        return true;
    case KEY_LID_OPEN:
        display_screen(true);
        last_input = hal_ticks_ms();
        return true;
    case KEY_SWIPE_LEFT: /* the fingers go left: the space to the right comes in, as on macOS */
    case KEY_SWIPE_RIGHT:
        if (!gui_locked())
            wm_space_switch(wm_space_current() + (key == KEY_SWIPE_LEFT ? 1 : -1));
        return true;
    case KEY_SWIPE_UP:
        if (!gui_locked())
            mission_toggle();
        return true;
    case KEY_SWIPE_DOWN:
        if (!gui_locked())
            launchpad_toggle();
        return true;
    case KEY_BRIGHTNESS_UP:
    case KEY_BRIGHTNESS_DOWN: { /* sixteen steps, as on a Mac */
        char level[8];
        int v = display_brightness() + (key == KEY_BRIGHTNESS_UP ? 6 : -6);
        ksnprintf(level, sizeof(level), "%d", CLAMP(v, 10, 100));
        gui_setting("brightness", level);
#ifdef __x86_64__
        hud_show(SYM_SUN, CLAMP(v, 10, 100));
#endif
        return true;
    }
    default:
        return false;
    }
}

static void handle_key(int key)
{
    if (power_key(key))
        return;
    if (KEY_BASE(key) == ' ' && (key & KEY_MOD_SUPER) &&
        ((key & KEY_MOD_SHIFT) || (hal_key_modifiers() & KEY_MOD_SHIFT))) { /* the Assistant, in every key set */
        assistant_toggle();
        return;
    }
    if (key == (' ' | KEY_MOD_SUPER) && keymap_multi()) {
        keymap_next();
        chrome_changed();
        return;
    }
    key = keymap_translate(key);
    if (!key)
        return;
    int base = KEY_BASE(key);
    if (gui_locked()) {
        struct window *lock = wm_top_popup();
        if (lock && lock->ops && lock->ops->event) {
            struct gui_event e = {.type = EV_KEY, .key = key};
            lock->ops->event(lock, &e);
        }
        return;
    }
    if (key == KEY_SUPER || key == (KEY_ESC | KEY_MOD_CTRL)) {
#ifdef __x86_64__
        start_menu_toggle();
#else
        launchpad_toggle();
#endif
        return;
    }
    if (key == (' ' | KEY_MOD_CTRL) || key == KEY_CTRL(' ')) {
        spotlight_toggle();
        return;
    }
    if ((key & KEY_MOD_ALT) && (key & KEY_MOD_CTRL || base < 0x20) && (base == 't' || base == 'T' || base == KEY_CTRL('t'))) {
        gui_terminal_show();
        return;
    }
    if (windows_keys() && base == KEY_ESC && (key & KEY_MOD_CTRL) && (key & KEY_MOD_SHIFT)) {
        gui_app_launch(gui_app_find("System Monitor"), NULL);
        return;
    }
    if (mac_keys() && base == KEY_ESC && (key & KEY_MOD_SUPER) && (key & KEY_MOD_ALT)) {
        gui_app_launch(gui_app_find("System Monitor"), "windows");
        return;
    }
    if (key == (KEY_TAB | KEY_MOD_ALT) && !windows_keys())
        return;
    if (key == (KEY_TAB | KEY_MOD_ALT)) {
        switcher_next(KEY_MOD_ALT, hal_key_modifiers() & KEY_MOD_SHIFT);
        return;
    }
    if (base == KEY_PRINT && (key & KEY_MOD_ALT) && (key & KEY_MOD_SHIFT)) { /* Left Alt+Shift+PrtScn */
        gui_setting("highcontrast", high_contrast ? "off" : "on");
        return;
    }
    if (base == KEY_PRINT && !(key & KEY_MOD_SUPER)) {
        screenshot_start(SHOT_PANEL);
        return;
    }
    if (key == KEY_F3 || key == (KEY_UP | KEY_MOD_CTRL)) {
        mission_toggle();
        return;
    }
    if (key == (KEY_F4 | KEY_MOD_ALT) && windows_keys()) {
        struct window *f = wm_focused();
        if (f)
            wm_close(f);
        return;
    }
    if (key == KEY_F11 && wm_focused()) {
        wm_toggle_fullscreen(wm_focused());
        return;
    }
    struct window *popup = wm_top_popup();
    if (popup && popup->ops && popup->ops->event) {
        struct gui_event e = {.type = EV_KEY, .key = key};
        popup->ops->event(popup, &e);
        return;
    }
    if ((key & KEY_MOD_SUPER) && base != KEY_SUPER) {
        cmd_key(key);
        return;
    }
    wm_key(key);
}

static bool pumping;

#define DRAG_FRAME_MS 8

/* A shell on the debug serial port beside the desktop, for machines tested without a keyboard or a screen (QEMU):
   on when a drive mounted at the start has a file named synthos-serial-shell at its root, as putting it there needs
   the hands on the machine that its serial port does. Each byte is echoed; each line runs between two turns of the
   desktop, and after it the prompt "serial> " says the next can come. Only in the 64-bit kernel: the 32-bit one has
   no room to spare below 3.5 MiB. */
#ifdef __x86_64__
static struct shell *serial_sh;
static char serial_line[1024];
static size_t serial_len;

static long serial_write(struct stream *st, const void *buf, size_t n)
{
    UNUSED(st);
    const char *c = buf;
    for (size_t i = 0; i < n; i++)
        hal_debug_write(c[i] == '\n' ? "\r\n" : &c[i], c[i] == '\n' ? 2 : 1);
    return (long)n;
}

static long serial_read(struct stream *st, void *buf, size_t n)
{
    UNUSED(st), UNUSED(buf), UNUSED(n);
    return 0;
}

static const struct stream_ops serial_ops = {serial_read, serial_write, NULL};
static struct stream serial_stream = {&serial_ops, NULL, STREAM_STATIC};

static void serial_shell_start(void)
{
    static const char *const drives[] = {"/mnt/hdb", "/mnt/hdc", "/mnt/hdd", "/mnt/usb0", "/mnt/usb1"};
    if (serial_sh)
        return;
    for (size_t i = 0; i < ARRAY_SIZE(drives); i++) {
        char path[64];
        ksnprintf(path, sizeof(path), "%s/synthos-serial-shell", drives[i]);
        if (!vfs_exists(path))
            continue;
        if (!(serial_sh = shell_create()))
            return;
        serial_sh->in = &serial_stream, serial_sh->out = &serial_stream, serial_sh->err = &serial_stream;
        klog("desktop: a shell on the serial port (%s)", path);
        stream_puts(&serial_stream, "\nserial> ");
        return;
    }
}

static void serial_shell_poll(void)
{
    static bool running; /* a line can turn the desktop's loop itself (a program starting): no line inside a line */
    if (!serial_sh || running)
        return;
    for (int i = 0; i < 256; i++) {
        int c = hal_debug_getc();
        if (c < 0)
            return;
        if (c == '\r' || c == '\n') {
            if (!serial_len)
                continue;
            serial_line[serial_len] = 0;
            serial_len = 0;
            stream_puts(&serial_stream, "\n");
            running = true;
            shell_exec(serial_sh, serial_line);
            running = false;
            stream_puts(&serial_stream, "\nserial> ");
            return;
        }
        if (serial_len + 1 < sizeof(serial_line)) { /* echoed: a sender can wait for it before the next byte */
            serial_line[serial_len++] = (char)c;
            char e = (char)c;
            hal_debug_write(&e, 1);
        }
    }
}
#else
static void serial_shell_start(void)
{
}

static void serial_shell_poll(void)
{
}
#endif

static bool in_jobs;

#ifdef __x86_64__
bool gui_quitting(void)
{
    return quit_action >= 0 || !active;
}
#endif

static void pump_turn(void *arg)
{
    int timeout_ms = *(int *)arg;
    pumping = true;
    input_pump_mark();
    serial_shell_poll();
    bool busy = false;
    for (int i = 0; i < 64; i++) {
        int key = hal_key_read(0);
        if (key == KEY_NONE)
            break;
        if (gui_narrator_on && gui_narrator_hooks)
            gui_narrator_hooks->key(key);
        handle_key(key);
        busy = true;
    }
    struct pointer_event ev;
    for (int i = 0; i < 64 && hal_pointer_read(&ev); i++) {
        wm_pointer(&ev);
        busy = true;
    }
    uint64_t now = hal_ticks_ms();
    /* the network keeps going while nothing waits for it: DHCP retries, ARP answers, a lease renewed, TCP
       acknowledged and retransmitted for downloads running in the background */
    static uint64_t net_at;
    if (now - net_at >= 20) {
        net_at = now;
        net_poll();
    }
#ifdef __x86_64__
    ntk_service(); /* timers of Windows kernel drivers */
#endif
    if (busy)
        last_input = now;
    else if (lock_minutes && now - last_input > (uint64_t)lock_minutes * 60000 && !gui_locked() &&
             user_current()->has_password) {
        gui_lock();
        last_input = now;
    }
    wm_timers();
    struct rtc_time t;
    time_local(&t);
    int tick = gui_clock_seconds() ? t.minute * 60 + t.second : t.minute;
    if (tick != last_minute) {
        last_minute = tick;
        chrome_changed();
        display_tick();
        focus_tick();
        if (!strcmp(appearance_setting, "schedule") && want_dark() != style.dark)
            refresh_all();
        static int rule_minute = -1;
        if (t.minute != rule_minute) {
            char hm[10];
            ksnprintf(hm, sizeof(hm), "%02u:%02u %u", t.hour, t.minute,
                      (unsigned)(((time_now() + (uint32_t)(time_zone() * 60)) / 86400 + 4) % 7));
            if (rule_minute >= 0)
                rules_event("at", hm);
            rule_minute = t.minute;
        }
    }
    if (now - last_scan > 2000) {
        last_scan = now;
        scan_desktop();
    }
    {
        char text[128];
        enum power_note note = power_battery_check(text, sizeof(text));
        if (note == NOTE_LOW || note == NOTE_CRITICAL)
            gui_notify(note == NOTE_LOW ? "Low Battery" : "Battery Almost Empty", text);
        else if (note == NOTE_SHUTDOWN)
            gui_quit(QUIT_POWEROFF);
        if (note != NOTE_NONE)
            chrome_changed();
    }
    terminal_flush();
    screenshot_tick();
    notify_tick();
    menubar_sticky_tick();
    hotcorner_tick();
    static uint64_t last_frame;
    bool paced = wm_dragging();
    if (!paced || hal_ticks_ms() - last_frame >= DRAG_FRAME_MS) {
        last_frame = hal_ticks_ms();
        wm_render();
    }
    recovery_boot_ok();
    pumping = false;
    /* a turn given from inside long work only draws and lets programs run; the next job waits until that work ends */
    if (input_yielding) {
#if CONFIG_WIN32
        w32_background();
#endif
        return;
    }
#ifdef __x86_64__
    board_sync();
#endif
    if (autostart_pending && session && session->idle && !gui_locked()) {
        autostart_pending = false;
        autostart_run();
    }
    if (restore_pending && !gui_locked()) {
        restore_pending = false;
        session_restore();
    }
    if (!in_jobs) {
        in_jobs = true;
        wallpaper_fetch_run();
        sysupdate_run();
        store_run();
        chrome_install_run();
        chromium_run();
        gui_module_tick();
        rules_run_pending();
        session_tick();
        in_jobs = false;
    }
    open_queued();
    /* While something moves, frames start on a steady 60 Hz clock whatever drawing one took (30 Hz in Low
       Power Mode): the clock counts thirds of a millisecond so 16.67 ms periods do not drift into a 16/17 ms
       judder, and a late frame is drawn at once without pulling the ones after it off the beat. Otherwise
       wait up to 8 ms. */
    static uint64_t due3;
    uint64_t done = hal_ticks_ms();
    int nap = wm_timer_wait(timeout_ms > 0 ? MIN(timeout_ms, 8) : 8);
    if (wm_animating()) {
        uint64_t now3 = done * 3;
        due3 += power_low() ? 100 : 50;
        if (due3 < now3 || due3 > now3 + 100)
            due3 = now3;
        nap = (int)((due3 - now3 + 2) / 3);
    }
    if (paced) {
        nap = (int)CLAMP((int64_t)last_frame + DRAG_FRAME_MS - (int64_t)done, 0, DRAG_FRAME_MS);
        busy = false;
    }
#if CONFIG_WIN32
    if (timeout_ms != 0)
        w32_background();
    if (!busy && timeout_ms != 0 && nap > 0)
        w32_host_sleep((uint32_t)nap);
#else
    if (!busy && timeout_ms != 0 && nap > 0)
        hal_sleep_ms((uint32_t)nap);
#endif
}

/* The whole turn runs guarded: a freeze or a CPU fault in the desktop's own code (not in one window's, which
   only closes that window) unwinds back here and the desktop carries on; a third time within two minutes it
   restarts. */
static void pump(int timeout_ms)
{
    if (pumping)
        return;
#ifndef __x86_64__ /* the 32-bit kernel has no room below 3.5 MiB for this */
    pump_turn(&timeout_ms);
#else
    int r = hal_guard(pump_turn, &timeout_ms);
    if (!r)
        return;
    static uint64_t first;
    static int count;
    uint64_t now = hal_ticks_ms();
    if (!count || now - first > 120000) {
        first = now;
        count = 0;
    }
    if (++count >= 3)
        panic("the desktop stopped responding three times (%s)",
              r == HAL_GUARD_HUNG ? "frozen" : "CPU fault");
    pumping = in_jobs = false;
    wm_recover();
    gui_notify("SynthOS recovered", r == HAL_GUARD_HUNG ? "The desktop stopped responding and was restarted."
                                                        : "A part of the desktop failed and was restarted.");
#endif
}

static void copy_samples(const char *dir, const char *ext)
{
    struct vdir d;
    if (vfs_opendir("/system/samples", &d) != 0)
        return;
    struct vfs_dirent ent;
    while (vfs_readdir(&d, &ent) == 0) {
        if (str_casecmp(path_ext(ent.name), ext))
            continue;
        char from[PATH_MAX_LEN], to[PATH_MAX_LEN], *data;
        size_t size;
        path_join("/system/samples", ent.name, from, sizeof(from));
        path_join(dir, ent.name, to, sizeof(to));
        if (vfs_read_all(from, &data, &size) == 0) {
            vfs_write_all(to, data, size);
            kfree(data);
        }
    }
    vfs_closedir(&d);
}

static void prepare_home(void)
{
    static const char *const dirs[] = {"Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos"};
    bool ready = versions_ready;
    versions_ready = false;
    for (size_t i = 0; i < ARRAY_SIZE(dirs); i++) {
        char path[PATH_MAX_LEN];
        path_join(user_home(), dirs[i], path, sizeof(path));
        if (vfs_exists(path))
            continue;
        vfs_mkdirs(path);
        if (!strcmp(dirs[i], "Pictures"))
            copy_samples(path, ".jpg");
        else if (!strcmp(dirs[i], "Documents"))
            for (int k = 0; k < 4; k++)
                copy_samples(path, (const char *const[]){".pdf", ".docx", ".xlsx", ".pptx"}[k]);
        else if (!strcmp(dirs[i], "Videos"))
            copy_samples(path, ".avi");
    }
    versions_ready = ready;
}

int gui_run(struct shell *sh)
{
    if (active)
        return sh_error(sh, "desktop", "the desktop is already running");
    struct framebuffer fbs[MAX_SCREENS];
    struct rect origins[MAX_SCREENS];
    int screens = hal_screen_count() ? open_displays(fbs, origins) : 0;
    if (!screens)
        return sh_error(sh, "desktop", "no graphics mode available on this display");
    if (!wm_start(fbs, origins, screens)) {
        hal_graphics_leave();
        return sh_error(sh, "desktop", "not enough memory for the desktop");
    }
    struct display *text_display = con_display();
    active = true;
    session = sh;
    quit_action = -1;
    last_minute = -1;
    icon_count = 0;
    layout_count = -1;
    prepare_home();
    gui_style_refresh();
    gui_wallpaper_refresh();
    chrome_start();
    widgets_start();
    scan_desktop();
    wm_set_app(gui_app_find("Terminal"));
    struct window *term = terminal_open(!terminal_at_start);
    wm_set_app(NULL);
    if (!term) {
        chrome_stop();
        active = false;
        wm_stop();
        free_wallpapers();
        hal_graphics_leave();
        con_init(text_display);
        return sh_error(sh, "desktop", "cannot open the terminal window");
    }
    input_set_pump(pump);
#if CONFIG_WIN32
    winshell_set_open_hook(queue_open);
#endif
    last_input = hal_ticks_ms();
    if (gui_setup_needed()) {
        gui_setup();
    } else if (!user_logged_in()) {
        gui_login();
    } else {
        store_restore_modules();
        autostart_pending = restore_pending = true;
        chrome_auto_arm();
        chromium_auto_arm();
    }
    con_reset();
    serial_shell_start();

    shell_repl(sh);

    sh->ctl = CTL_NONE;
    input_set_pump(NULL);
#if CONFIG_WIN32
    winshell_set_open_hook(NULL);
#endif
    media_stop();
    widgets_stop();
    chrome_stop();
    terminal_close();
    wm_stop();
    free_wallpapers();
    active = false;
    session = NULL;
    hal_graphics_leave();
    con_init(text_display);
    if (quit_action == QUIT_REBOOT)
        hal_reboot();
    if (quit_action == QUIT_POWEROFF)
        hal_poweroff();
    return 0;
}

#ifdef __x86_64__
/* Desktop: Classic (icons and widgets) or Board, a desktop without edges to put notes, drawings, pictures and
   files on (the board module); it starts once someone is logged in and goes with the session */
static bool board_mode;
static const struct board_service *board_svc;

static void board_sync(void)
{
    if (!board_mode && !board_svc)
        return;
    if (!board_svc && !(board_svc = module_service("board")))
        return;
    bool on = board_svc->active();
    if (board_mode && !on && user_current() && !gui_locked())
        board_svc->start();
    else if (!board_mode && on)
        board_svc->stop();
}

bool desktop_board_shown(void)
{
    return board_svc && board_svc->active();
}

static void get_desktopmode(char *buf, size_t cap)
{
    str_copy(buf, board_mode ? "board" : "classic", cap);
}

static int set_desktopmode(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "board") && strcmp(value, "classic"))
        return E_INVAL;
    board_mode = !strcmp(value, "board");
    return 0;
}

static const struct setting s_desktopmode = {"desktopmode", "classic|board",
                                             "the desktop: icons and widgets, or an endless board",
                                             get_desktopmode, set_desktopmode};
SETTING(s_desktopmode);
#endif

static void get_wallpaper(char *buf, size_t cap)
{
    str_copy(buf, wallpaper_setting, cap);
}

static int set_wallpaper(struct shell *sh, const char *value)
{
    UNUSED(sh);
    str_copy(wallpaper_setting, value, sizeof(wallpaper_setting));
    if (active)
        gui_wallpaper_refresh();
    return 0;
}

void gui_wallpaper_use(const char *path)
{
    set_wallpaper(NULL, path);
}

static const struct setting s_wallpaper = {"wallpaper", "auto|mono|halo|sunrise|earthset|aurora|milkyway|dunes|glacier|saturn|solid|<picture file>",
                                           "desktop background", get_wallpaper, set_wallpaper};
SETTING(s_wallpaper);

static void invalidate_one(struct window *w, void *ctx)
{
    UNUSED(ctx);
    wm_invalidate(w);
}

static void refresh_all(void)
{
    if (!active)
        return;
    wm_crossfade();
    gui_style_refresh();
    gui_wallpaper_refresh();
    wm_foreach(invalidate_one, NULL);
    chrome_changed();
}

void gui_desktop_changed(void)
{
    if (!active)
        return;
    icon_count = -1;
    scan_desktop();
    wm_damage_all();
}

void gui_look_changed(void)
{
    if (!active)
        return;
    wm_crossfade();
    chrome_stop();
    widgets_stop();
    gui_style_refresh();
    chrome_start();
    widgets_start();
    gui_wallpaper_refresh();
    wm_foreach(invalidate_one, NULL);
    wm_reflow();
    icon_count = -1;
    scan_desktop();
    chrome_changed();
}

static void get_appearance(char *buf, size_t cap)
{
    str_copy(buf, appearance_setting, cap);
}

static int set_appearance(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "light") && strcmp(value, "dark") && strcmp(value, "auto") && strcmp(value, "schedule"))
        return E_INVAL;
    str_copy(appearance_setting, value, sizeof(appearance_setting));
    refresh_all();
    return 0;
}

static const struct setting s_appearance = {"appearance", "auto|light|dark|schedule",
                                            "light or dark mode (auto follows the look, schedule is dark 19:00-7:00)",
                                            get_appearance, set_appearance};
SETTING(s_appearance);

static void get_accent(char *buf, size_t cap)
{
    str_copy(buf, accent_setting, cap);
}

static int set_accent(struct shell *sh, const char *value)
{
    UNUSED(sh);
    bool known = !strcmp(value, "auto");
    for (size_t i = 0; i < ARRAY_SIZE(accents); i++)
        known |= !strcmp(value, accents[i].name);
    if (!known)
        return E_INVAL;
    str_copy(accent_setting, value, sizeof(accent_setting));
    refresh_all();
    return 0;
}

static const struct setting s_accent = {"accent", "auto|blue|purple|pink|red|orange|yellow|green|graphite",
                                        "desktop accent color", get_accent, set_accent};
SETTING(s_accent);

static void get_glass(char *buf, size_t cap)
{
    str_copy(buf, glass_setting, cap);
}

static int set_glass(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "liquid") && strcmp(value, "frosted") && strcmp(value, "solid"))
        return E_INVAL;
    str_copy(glass_setting, value, sizeof(glass_setting));
    refresh_all();
    return 0;
}

static void get_contrast(char *buf, size_t cap)
{
    str_copy(buf, high_contrast ? "on" : "off", cap);
}

static int set_contrast(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    high_contrast = !strcmp(value, "on");
    refresh_all();
    return 0;
}

static const struct setting s_contrast = {"highcontrast", "on|off",
                                          "black, white and yellow everywhere, nothing see-through (Alt+Shift+PrtScn)",
                                          get_contrast, set_contrast};
SETTING(s_contrast);

static const struct setting s_glass = {"glass", "liquid|frosted|solid", "transparency of menus, dock and sidebars",
                                       get_glass, set_glass};
SETTING(s_glass);

static int glass_strength = 70;

int gui_glass_strength(void)
{
    return glass_strength;
}

static void get_strength(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%d", glass_strength);
}

static int set_strength(struct shell *sh, const char *value)
{
    UNUSED(sh);
    long v;
    if (!str_parse_long(value, &v) || v < 0 || v > 100)
        return E_INVAL;
    if (glass_strength != (int)v) {
        glass_strength = (int)v;
        if (active) {
            glass_invalidate_all();
            wm_foreach(invalidate_one, NULL);
            wm_damage_all();
        }
    }
    return 0;
}

static const struct setting s_strength = {"glassstrength", "0..100",
                                          "how strongly Liquid Glass bends and shows what is behind (70 normal)",
                                          get_strength, set_strength};
SETTING(s_strength);

static const char *const glass_effects[] = {"regular", "clear", "tinted", "smoky", "prism", "halo"};
/* no lit rim along the glass unless it is asked for (Settings > Appearance > Edge highlight) */
static int glass_effect = GLASS_FX_REGULAR, glass_edge = 0, glass_frost = 50;

int gui_glass_effect(void)
{
    return glass_effect;
}

#ifdef __x86_64__
static bool glass_frame = false; /* a clear line round every glass surface (setting "glassframe") */

bool gui_glass_frame(void)
{
    return glass_frame;
}
#endif

int gui_glass_edge(void)
{
    return glass_edge;
}

int gui_glass_frost(void)
{
    return glass_frost;
}

static void glass_changed(void)
{
    if (!active)
        return;
    glass_invalidate_all();
    wm_foreach(invalidate_one, NULL);
    wm_damage_all();
}

static void get_effect(char *buf, size_t cap)
{
    str_copy(buf, glass_effects[glass_effect], cap);
}

static int set_effect(struct shell *sh, const char *value)
{
    UNUSED(sh);
    for (int i = 0; i < (int)ARRAY_SIZE(glass_effects); i++)
        if (!strcmp(value, glass_effects[i])) {
            if (glass_effect != i) {
                glass_effect = i;
                glass_changed();
            }
            return 0;
        }
    return E_INVAL;
}

static const struct setting s_effect = {"glasseffect", "regular|clear|tinted|smoky|prism|halo",
                                        "the kind of glass: clear, tinted with the accent, smoky, prism edges, or the halo of colors",
                                        get_effect, set_effect};
SETTING(s_effect);

static int set_percent(const char *value, int *out)
{
    long v;
    if (!str_parse_long(value, &v) || v < 0 || v > 100)
        return E_INVAL;
    if (*out != (int)v) {
        *out = (int)v;
        glass_changed();
    }
    return 0;
}

static void get_edge(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%d", glass_edge);
}

static int set_edge(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return set_percent(value, &glass_edge);
}

static const struct setting s_edge = {
    "glassedge", "0..100", "brightness of the glass edges (0 none, 50 normal)", get_edge, set_edge};
SETTING(s_edge);

#ifdef __x86_64__
static void get_frame(char *buf, size_t cap)
{
    setting_flag_get(glass_frame, buf, cap);
}

static int set_frame(struct shell *sh, const char *value)
{
    UNUSED(sh);
    bool was = glass_frame;
    int err = setting_flag(value, &glass_frame);
    if (!err && was != glass_frame)
        glass_changed();
    return err;
}

static const struct setting s_frame = {"glassframe", "on|off", "a clear line round every glass surface",
                                       get_frame, set_frame};
SETTING(s_frame);
#endif

static void get_frost(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%d", glass_frost);
}

static int set_frost(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return set_percent(value, &glass_frost);
}

static const struct setting s_frost = {"glassfrost", "0..100", "how much the glass blurs what is behind (50 normal)",
                                       get_frost, set_frost};
SETTING(s_frost);

static void get_autostart(char *buf, size_t cap)
{
    str_copy(buf, autostart ? "on" : "off", cap);
}

static int set_autostart(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    autostart = strcmp(value, "on") == 0;
    return 0;
}

static const struct setting s_autostart = {"desktop", "on|off", "start the graphical desktop at boot",
                                           get_autostart, set_autostart};
SETTING(s_autostart);

static void get_resolution(int i, char *buf, size_t cap)
{
    if (want_w[i])
        ksnprintf(buf, cap, "%dx%d", want_w[i], want_h[i]);
    else
        str_copy(buf, "auto", cap);
}

static int set_resolution(int i, const char *value)
{
    if (!strcmp(value, "auto")) {
        want_w[i] = want_h[i] = 0;
    } else {
        const char *x = strchr(value, 'x');
        long w, h;
        char wbuf[8];
        if (!x || x - value >= (long)sizeof(wbuf))
            return E_INVAL;
        memcpy(wbuf, value, (size_t)(x - value));
        wbuf[x - value] = 0;
        if (!str_parse_long(wbuf, &w) || !str_parse_long(x + 1, &h) || w < 320 || h < 200 || w > 4096 || h > 4096)
            return E_INVAL;
        want_w[i] = (int)w;
        want_h[i] = (int)h;
    }
    if (active)
        gui_displays_changed();
    return 0;
}

static void get_res1(char *buf, size_t cap)
{
    get_resolution(0, buf, cap);
}

static int set_res1(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return set_resolution(0, value);
}

static void get_res2(char *buf, size_t cap)
{
    get_resolution(1, buf, cap);
}

static int set_res2(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return set_resolution(1, value);
}

static const struct setting s_res1 = {"resolution", "auto|<width>x<height>", "resolution of the main display",
                                      get_res1, set_res1};
SETTING(s_res1);
static const struct setting s_res2 = {"resolution2", "auto|<width>x<height>", "resolution of the second display",
                                      get_res2, set_res2};
SETTING(s_res2);

static void get_arrange(char *buf, size_t cap)
{
    str_copy(buf, arrange, cap);
}

static int set_arrange(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "right") && strcmp(value, "left") && strcmp(value, "above") && strcmp(value, "below") &&
        strcmp(value, "off"))
        return E_INVAL;
    str_copy(arrange, value, sizeof(arrange));
    if (active)
        gui_displays_changed();
    return 0;
}

static const struct setting s_arrange = {"arrange", "right|left|above|below|off",
                                         "where the second display is, or off to use one display", get_arrange,
                                         set_arrange};
SETTING(s_arrange);

#ifdef __x86_64__
static void get_main(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%d", main_hal + 1);
}

static int set_main(struct shell *sh, const char *value)
{
    UNUSED(sh);
    long n;
    if (!str_parse_long(value, &n) || n < 1 || n > MAX_SCREENS)
        return E_INVAL;
    main_hal = (int)n - 1;
    if (active)
        gui_displays_changed();
    return 0;
}

static void get_pos(char *buf, size_t cap)
{
    buf[0] = 0;
    for (int i = 0; i < MAX_SCREENS; i++)
        if (pos_set[i]) {
            char one[32];
            ksnprintf(one, sizeof(one), "%s%d:%d:%d", buf[0] ? "," : "", i + 1, pos_x[i], pos_y[i]);
            str_append(buf, one, cap);
        }
}

/* "display:x:y,…" (display from 1, x and y in points from the main display's top left), or empty */
static int set_pos(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int x[MAX_SCREENS] = {0}, y[MAX_SCREENS] = {0};
    bool set[MAX_SCREENS] = {0};
    const char *p = value;
    while (*p) {
        const char *end;
        long d = str_to_long(p, &end, 10), vx, vy;
        if (end == p || *end != ':' || d < 1 || d > MAX_SCREENS)
            return E_INVAL;
        p = end + 1;
        vx = str_to_long(p, &end, 10);
        if (end == p || *end != ':' || vx < -32000 || vx > 32000)
            return E_INVAL;
        p = end + 1;
        vy = str_to_long(p, &end, 10);
        if (end == p || (*end && *end != ',') || vy < -32000 || vy > 32000)
            return E_INVAL;
        p = *end ? end + 1 : end;
        x[d - 1] = (int)vx, y[d - 1] = (int)vy, set[d - 1] = true;
    }
    memcpy(pos_x, x, sizeof(x));
    memcpy(pos_y, y, sizeof(y));
    memcpy(pos_set, set, sizeof(set));
    if (active)
        gui_displays_changed();
    return 0;
}

static const struct setting s_pos = {
    "displaypos", "display:x:y,…", "where each other display sits next to the main one (Settings > Displays)",
    get_pos, set_pos};
SETTING(s_pos);

static const struct setting s_main = {"maindisplay", "1|2|…", "which monitor has the Dock and the menu bar",
                                      get_main, set_main};
SETTING(s_main);
#endif

#ifdef __x86_64__
/* The Virtual Display: one more screen, of memory only, that a VNC viewer on another computer or a tablet
   shows (port 5901 with the Remote Management password); the desktop extends onto it as onto a monitor */
static bool virtual_on;

int gui_virtual_screen(void)
{
    for (int i = 0; virtual_on && i < display_count; i++)
        if (hal_screen_virtual(display_hal[i]))
            return i;
    return -1;
}

static void get_virtual(char *buf, size_t cap)
{
    setting_flag_get(virtual_on, buf, cap);
}

static int set_virtual(struct shell *sh, const char *value)
{
    UNUSED(sh);
    bool on;
    int err = setting_flag(value, &on);
    if (err || on == virtual_on)
        return err;
    virtual_on = on;
    hal_virtual_display(on);
    if (active)
        gui_displays_changed();
    return 0;
}

static const struct setting s_virtual = {
    "virtualdisplay", "on|off",
    "a second screen shown on another computer or tablet with a VNC viewer "
    "(port 5901, the Remote Management password)",
    get_virtual, set_virtual};
SETTING(s_virtual);
#endif

static void get_locktime(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%d", lock_minutes);
}

static int set_locktime(struct shell *sh, const char *value)
{
    UNUSED(sh);
    long v;
    if (!str_parse_long(value, &v) || v < 0 || v > 1440)
        return E_INVAL;
    lock_minutes = (int)v;
    return 0;
}

static void get_browser(char *buf, size_t cap)
{
#if CONFIG_WIN32
    browser_refresh();
#endif
    str_copy(buf, browser_key[0] ? browser_key : builtin_browser, cap);
}

/* a registered browser becomes the user's choice for web links and pages in the registry, where programs (and the
   browser itself) look */
static int set_browser(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (!strcmp(value, "chromium") || !strcmp(value, "chrome") ||
        (!strcmp(value, "obscura") && gui_app_find("Obscura"))) {
        str_copy(builtin_browser, value, sizeof(builtin_browser));
#if CONFIG_WIN32
        if (browser_key[0])
            winshell_set_default_browser(NULL);
#endif
        browser_key[0] = 0;
        return 0;
    }
#if CONFIG_WIN32
    struct winshell_browser b;
    if (winshell_browser(value, &b) && winshell_set_default_browser(b.key)) {
        str_copy(browser_key, b.key, sizeof(browser_key));
        return 0;
    }
#endif
    return E_INVAL;
}

static const struct setting s_browser = {"browser", "obscura|chromium|chrome|<installed browser>",
                                         "the web browser that opens pages and links", get_browser, set_browser};
SETTING(s_browser);

/* the screen reader: the narrator module reads what this says and is told of keys and notifications */
bool gui_narrator_on;
const struct narrator_hooks *gui_narrator_hooks;

static void get_narrator(char *buf, size_t cap)
{
    setting_flag_get(gui_narrator_on, buf, cap);
}

static int set_narrator(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return setting_flag(value, &gui_narrator_on);
}

static const struct setting s_narrator = {"narrator", "on|off",
                                          "a voice reads the focused window and control, what is typed and "
                                          "notifications (Ctrl+Win+Enter)",
                                          get_narrator, set_narrator};
SETTING(s_narrator);

static void narrator_toggle(void)
{
    gui_setting("narrator", gui_narrator_on ? "off" : "on");
}

static void get_zoom(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%d", wm_zoom());
}

static int set_zoom(struct shell *sh, const char *value)
{
    UNUSED(sh);
    long v;
    if (!strcmp(value, "off"))
        v = 100;
    else if (!str_parse_long(value, &v) || v < 100 || v > 1600)
        return E_INVAL;
    wm_set_zoom((int)v);
    return 0;
}

static const struct setting s_zoom = {"zoom", "100..1600|off",
                                      "the screen made bigger around the pointer, in percent (Win+Plus, Win+Minus, "
                                      "Win+Esc)",
                                      get_zoom, set_zoom};
SETTING(s_zoom);

/* Win+Plus and Win+Minus: a step of 100 percent, Win+Esc back to 100 */
static void zoom_step(int step)
{
    char v[12];
    int z = step ? CLAMP(wm_zoom() + step, 100, 1600) : 100;
    ksnprintf(v, sizeof(v), "%d", z);
    gui_setting("zoom", v);
}

static void get_dnd(char *buf, size_t cap)
{
    setting_flag_get(do_not_disturb, buf, cap);
}

static int set_dnd(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return setting_flag(value, &do_not_disturb);
}

static void get_desktopdisk(char *buf, size_t cap)
{
    setting_flag_get(show_system_disk, buf, cap);
}

static int set_desktopdisk(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int err = setting_flag(value, &show_system_disk);
    if (!err && gui_active())
        scan_desktop();
    return err;
}

static void get_desktopdrives(char *buf, size_t cap)
{
    setting_flag_get(show_drives, buf, cap);
}

static int set_desktopdrives(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int err = setting_flag(value, &show_drives);
    if (!err && gui_active())
        scan_desktop();
    return err;
}

static void get_termstart(char *buf, size_t cap)
{
    setting_flag_get(terminal_at_start, buf, cap);
}

static int set_termstart(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return setting_flag(value, &terminal_at_start);
}

static const char *const key_sets[] = {"both", "windows", "mac"};

static void get_shortcuts(char *buf, size_t cap)
{
    str_copy(buf, key_sets[key_set], cap);
}

static int set_shortcuts(struct shell *sh, const char *value)
{
    UNUSED(sh);
    for (int i = 0; i < (int)ARRAY_SIZE(key_sets); i++)
        if (!strcmp(value, key_sets[i])) {
            key_set = i;
            return 0;
        }
    return E_INVAL;
}

static const struct setting s_shortcuts = {"shortcuts", "both|windows|mac",
                                           "system shortcuts of Windows (Win+E, Alt+Tab...), macOS (Cmd+Q, Cmd+Space...) or both",
                                           get_shortcuts, set_shortcuts};
SETTING(s_shortcuts);

static const struct setting s_termstart = {"termstart", "on|off", "open the Terminal window when the desktop starts",
                                           get_termstart, set_termstart};
SETTING(s_termstart);

static const struct setting s_desktopdisk = {"desktopdisk", "on|off", "show SynthOS HD on the desktop",
                                             get_desktopdisk, set_desktopdisk};
SETTING(s_desktopdisk);
static const struct setting s_desktopdrives = {"desktopdrives", "on|off",
                                               "show other disks and USB drives on the desktop", get_desktopdrives,
                                               set_desktopdrives};
SETTING(s_desktopdrives);

static const struct setting s_dnd = {"dnd", "on|off", "Do Not Disturb: no notification banners", get_dnd, set_dnd};
SETTING(s_dnd);

static const struct setting s_locktime = {"locktime", "<minutes>|0", "lock the desktop after this many idle minutes",
                                          get_locktime, set_locktime};
SETTING(s_locktime);

bool gui_autostart(void)
{
    return autostart;
}

COMMAND(desktop, "startx,gui", "system", "desktop", "start the graphical desktop")
{
    UNUSED(argc);
    UNUSED(argv);
    return gui_run(sh);
}

static void list_app(const struct gui_app *app, void *ctx)
{
    struct shell *sh = ctx;
    sh_role(sh, ROLE_ACCENT);
    sh_printf(sh, "  %-16s", app->name);
    sh_role(sh, ROLE_MUTED);
    sh_printf(sh, " %s\n", app->description);
    sh_role(sh, ROLE_TEXT);
}

COMMAND(launch, "xopen,open", "system", "launch [app|file] [file|program arguments...]",
        "start a desktop app, open a file in one or start a Windows program with arguments")
{
    if (argc < 2) {
        gui_app_foreach(list_app, sh);
        return 0;
    }
    if (!active)
        return sh_error(sh, "launch", "the desktop is not running (start it with 'desktop')");
    char path[PATH_MAX_LEN];
    const struct gui_app *app = gui_app_find(argv[1]);
    if (app) {
        if (argc > 2 && strstr(argv[2], "://"))
            str_copy(path, argv[2], sizeof(path));
        else if (argc > 2 && sh_resolve(sh, argv[2], path, sizeof(path)) != 0)
            return sh_error(sh, "launch", "bad path: %s", argv[2]);
        gui_app_launch(app, argc > 2 ? path : NULL);
        return 0;
    }
    bool exists = sh_resolve(sh, argv[1], path, sizeof(path)) == 0 && vfs_exists(path);
    if (!exists && strchr(argv[1], ':'))
        return gui_open_url(argv[1]) ? 0 : 1;
    if (!exists)
        return sh_error(sh, "launch", "no such app or file: %s", argv[1]);
    size_t n = strlen(path);
    if (argc > 2 && n > 4 && !str_casecmp(path + n - 4, ".exe")) {
        char args[512] = "";
        for (int i = 2; i < argc; i++) {
            if (i > 2)
                str_append(args, " ", sizeof(args));
            str_append(args, argv[i], sizeof(args));
        }
        return gui_start_program(path, args) ? 0 : sh_error(sh, "launch", "%s did not start", argv[1]);
    }
    return gui_open_file(path) ? 0 : sh_error(sh, "launch", "nothing can open %s", argv[1]);
}

static void bench_app(struct shell *sh, const struct gui_app *app)
{
    struct window *before = wm_focused();
    uint64_t t0 = hal_ticks_ms();
    gui_app_launch(app, NULL);
    uint64_t t1 = hal_ticks_ms();
    struct window *w = wm_focused();
    if (!w || w == before || wm_app_window(app) != w)
        return;
    wm_render();
    uint64_t t2 = hal_ticks_ms();
    int frames = 0;
    do {
        wm_animate_ghosts();
        wm_render();
        frames++;
    } while (w->anim_hold && hal_ticks_ms() - t0 < 3000);
    uint64_t t3 = hal_ticks_ms();
    sh_printf(sh, "  %-14s start %4u ms, first frame %4u ms, shown %4u ms (%d frames)\n", app->name,
              (unsigned)(t1 - t0), (unsigned)(t2 - t0), (unsigned)(t3 - t0), frames);
    klog("appbench: %s start %u first %u shown %u", app->name, (unsigned)(t1 - t0), (unsigned)(t2 - t0),
         (unsigned)(t3 - t0));
    wm_destroy(w);
    wm_damage_all();
    wm_render();
}

COMMAND(appbench, NULL, "dev", "appbench [app...]", "time how long built-in apps take to open")
{
    if (!active)
        return sh_error(sh, "appbench", "the desktop is not running");
    if (argc > 1) {
        for (int i = 1; i < argc; i++) {
            const struct gui_app *app = gui_app_find(argv[i]);
            if (!app)
                return sh_error(sh, "appbench", "no such app: %s", argv[i]);
            bench_app(sh, app);
        }
        return 0;
    }
    GUI_APPS_FOREACH(app)
        if (app->launch && !wm_app_window(app)
#if CONFIG_WIN32
            && !installed_shortcut(app)
#endif
        )
            bench_app(sh, app);
    return 0;
}

COMMAND(notify, NULL, "system", "notify <title> [text] | notify -list", "show a desktop notification (-list: where the banners are)")
{
    if (argc < 2)
        return sh_error(sh, "notify", "usage: notify <title> [text] | notify -list");
    if (!active)
        return sh_error(sh, "notify", "the desktop is not running");
    if (!strcmp(argv[1], "-list")) {
        notes_report(sh);
        return 0;
    }
    gui_notify(argv[1], argc > 2 ? argv[2] : "");
    return 0;
}
