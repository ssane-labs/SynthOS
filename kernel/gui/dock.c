#include <synth/trash.h>
#include <synth/config.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/path.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "internal.h"

#define MAX_ITEMS 28
#define PAD 8
#define GAP 6
#define BOTTOM 6
#define TOOLTIP_H 30
#define SEPARATOR_W 13
#define RAIL_X 10
#define RAIL_W0 64
#define RAIL_W1 212
#define RAIL_ROW 50
#define CORNER_ICON 44
#define CORNER_PAD 15
#define CORNER_GAP 12
#define CORNER_ROW_MAX 7
#define GRID_COLS 4
#define GRID_CELL 86
#define GRID_MAX 24
#define FILLET 22

enum item_kind {
    DI_APP,
    DI_LAUNCHPAD,
    DI_SEPARATOR,
    DI_WINDOW,
    DI_TRASH,
    DI_SYSTEM,
    DI_FILE,
    DI_GAP,
};

#define MAX_PINS 20

struct item {
    enum item_kind kind;
    const struct gui_app *app;
    struct window *win;
    int size, x;
    struct rect r;
    bool running;
    int pin;
    const char *path;
};

static const char *const pinned[] = {"Launchpad", "Files", "Chromium", "Terminal"};

/* What sits in the Dock is the user's: each look keeps its own list in ~/.dock ("dune Files|Browser|/home/a.txt"),
   app names or file paths, rearranged by dragging icons around, onto the Dock from the desktop or off it. */
static char (*pins)[PATH_MAX_LEN]; /* MAX_PINS, on the heap: the kernel image has little room */
static int pin_count, pins_look = -1;

static struct {
    bool armed, active, from_dock;
    int from_pin, gap;
    char entry[PATH_MAX_LEN];
    int x, y, sx, sy;
    struct spring pop, poof;
    int poof_x, poof_y;
    char poof_entry[PATH_MAX_LEN];
} dnd = {.from_pin = -1, .gap = -1};

static struct spring ox[MAX_ITEMS], oy[MAX_ITEMS];

static struct item items[MAX_ITEMS];
static int count;
static struct spring lift[MAX_ITEMS], appear[MAX_ITEMS], dock_w;
static const struct gui_app *grid[GRID_MAX];
static struct rect grid_r[GRID_MAX];
static int grid_count, grid_hover = -1, grid_pressed = -1;
static int base_size = 52;
static bool magnify = false;
static bool autohide, dock_off;
static struct spring slide;
static int hover_x = -1, hover_item = -1, pressed_item = -1;
static bool revealed, over;
static int mag_x = -1;
static struct spring grow, hl, hl_alpha;
static uint64_t last_tick;
static const struct gui_app *bounce_app;
static uint64_t bounce_start;
static int bounce_done;
static struct glass glass;
static struct rect dock_rect, zone;
/* The Assistant's room: the Dock's glass grows up (and out, when the Dock is narrower) to hold it, the icons
   staying at the bottom under a line. body is the glass with it; dock_rect stays the row of icons. It eases
   to its size without springing. */
#ifdef __x86_64__
static struct rect body;
static int ext_w, ext_h, ext_tw, ext_th;
static bool frost; /* the screen around the Dock blurred while the Assistant is open (setting "dockfrost") */
#endif
static bool started;
static enum dock_kind kind;
/* Sleep: after docksleep seconds untouched the Dock fades to gray (and dims in dark mode) until the pointer comes
   back; the panel itself fades out and only the icons stay. Halo: every icon casts its own color into the glass
   under it. */
static int sleep_after = 60;
static bool halo = false;
/* More effects of the Dock (Settings -> Desktop & Dock -> Dock Effects): a light on the glass that follows the
   pointer, and how strong the effects are (percent). */
static bool spot = false;
static int fx_strength = 100;
static uint64_t last_use;
static struct spring doze;

struct corner_shape {
    int x, y, w, h, radius, fillet, bottom;
};

static struct corner_shape corner;

static int max_size(void)
{
    return magnify ? base_size * 3 / 2 : base_size;
}

static void dock_path(char *out, size_t cap)
{
    path_join(user_home(), ".dock", out, cap);
}

static bool pins_alloc(void)
{
    return pins || (pins = kzalloc(sizeof(*pins) * MAX_PINS));
}

static void pins_default(enum dock_kind k)
{
    pin_count = 0;
    if (!pins_alloc())
        return;
    UNUSED(k);
    for (size_t i = 0; i < ARRAY_SIZE(pinned) && pin_count < MAX_PINS; i++) {
        const struct gui_app *web = !strcmp(pinned[i], "Chromium") ? gui_default_browser() : NULL;
        str_copy(pins[pin_count++], web ? web->name : pinned[i], PATH_MAX_LEN);
    }
}

static void pins_parse(const char *p, size_t len)
{
    pin_count = 0;
    if (!pins_alloc())
        return;
    const char *end = p + len;
    while (p < end && pin_count < MAX_PINS) {
        const char *bar = memchr(p, '|', (size_t)(end - p));
        size_t n = bar ? (size_t)(bar - p) : (size_t)(end - p);
        if (n && n < PATH_MAX_LEN) {
            memcpy(pins[pin_count], p, n);
            pins[pin_count++][n] = 0;
        }
        p += n + 1;
    }
}

static void pins_load(void)
{
    const struct gui_look *l = look_current();
    pins_look = (int)(l - look_get(0));
    pins_default(l->dock);
    char path[PATH_MAX_LEN], *data;
    size_t size;
    dock_path(path, sizeof(path));
    if (vfs_read_all(path, &data, &size) != 0)
        return;
    size_t name = strlen(l->name);
    for (char *p = data, *end = data + size; p < end;) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t n = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (n > name && !strncmp(p, l->name, name) && p[name] == ' ')
            pins_parse(p + name + 1, n - name - 1);
        p += n + 1;
    }
    kfree(data);
}

static void pins_ready(void)
{
    if (pins_look != (int)(look_current() - look_get(0)))
        pins_load();
}

static void pins_save(void)
{
    char path[PATH_MAX_LEN], *old = NULL;
    size_t old_size = 0, cap = MAX_PINS * PATH_MAX_LEN + 64;
    dock_path(path, sizeof(path));
    vfs_read_all(path, &old, &old_size);
    char *buf = kmalloc(cap + old_size);
    if (!buf) {
        kfree(old);
        return;
    }
    const char *name = look_current()->name;
    size_t n = 0, len = strlen(name);
    for (char *p = old, *end = old + old_size; old && p < end;) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t k = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (k && !(k > len && !strncmp(p, name, len) && p[len] == ' ')) {
            memcpy(buf + n, p, k);
            n += k;
            buf[n++] = '\n';
        }
        p += k + 1;
    }
    n += (size_t)ksnprintf(buf + n, cap + old_size - n, "%s ", name);
    for (int i = 0; i < pin_count; i++)
        n += (size_t)ksnprintf(buf + n, cap + old_size - n, "%s%s", i ? "|" : "", pins[i]);
    buf[n++] = '\n';
    vfs_write_all(path, buf, n);
    kfree(buf);
    kfree(old);
}

static int pin_find(const char *entry)
{
    for (int i = 0; i < pin_count; i++)
        if (!strcmp(pins[i], entry))
            return i;
    return -1;
}

static void pin_remove(int i)
{
    if (i < 0 || i >= pin_count)
        return;
    memmove(pins[i], pins[i + 1], PATH_MAX_LEN * (size_t)(pin_count - i - 1));
    pin_count--;
}

static void pin_insert(int at, const char *entry)
{
    if (pin_count >= MAX_PINS || !pins_alloc())
        return;
    at = CLAMP(at, 0, pin_count);
    memmove(pins[at + 1], pins[at], PATH_MAX_LEN * (size_t)(pin_count - at));
    str_copy(pins[at], entry, PATH_MAX_LEN);
    pin_count++;
}

static bool is_pinned(const struct gui_app *app)
{
    return pin_find(app->name) >= 0;
}

static void add_running(const struct gui_app *app, void *ctx)
{
    UNUSED(ctx);
    if (count < MAX_ITEMS - 4 && !is_pinned(app) && wm_app_window_count(app) > 0)
        items[count++] = (struct item){.kind = DI_APP, .app = app, .running = true, .pin = -1};
}

static void add_grid(const struct gui_app *app, void *ctx)
{
    UNUSED(ctx);
    /* App Installer only opens .msix files: it has nothing to show on its own */
    if (grid_count < GRID_MAX && app->launch && strcmp(app->name, "Launchpad") &&
        strcmp(app->name, "App Installer"))
        grid[grid_count++] = app;
}

static void add_pin(int p)
{
    const char *name = pins[p];
    if (!strcmp(name, "Launchpad")) {
        items[count++] = (struct item){.kind = DI_LAUNCHPAD, .pin = p};
        return;
    }
    if (name[0] == '/') {
        items[count++] = (struct item){.kind = DI_FILE, .pin = p, .path = name};
        return;
    }
    const struct gui_app *app = gui_app_find(name);
    if (app && !strcmp(app->name, name))
        items[count++] = (struct item){.kind = DI_APP, .app = app, .running = wm_app_window_count(app) > 0, .pin = p};
}

static void build(void)
{
    count = 0;
    pins_ready();
    if (kind != DOCK_CENTER)
        items[count++] = (struct item){.kind = DI_SYSTEM, .pin = -1};
    int slot = 0;
    for (int p = 0; p < pin_count && count < MAX_ITEMS - 6; p++) {
        if (dnd.active && dnd.from_dock && dnd.from_pin == p)
            continue;
        if (dnd.active && dnd.gap == slot)
            items[count++] = (struct item){.kind = DI_GAP, .pin = -1};
        add_pin(p);
        slot++;
    }
    if (dnd.active && dnd.gap >= slot)
        items[count++] = (struct item){.kind = DI_GAP, .pin = -1};
    int pinned_end = count;
    gui_app_foreach(add_running, NULL);
    struct window *list[32];
    int n = wm_window_list(list, 32);
    for (int i = 0; i < n && count < MAX_ITEMS - 4; i++) {
        bool seen = !list[i]->app;
        for (int k = 0; k < count && !seen; k++)
            seen = items[k].kind == DI_APP && items[k].app == list[i]->app;
        if (!seen)
            items[count++] = (struct item){.kind = DI_APP, .app = list[i]->app, .running = true, .pin = -1};
    }
    for (int k = pinned_end; k < count; k++)
        items[k].running = true;
    for (int k = 0; k < count; k++)
        if (items[k].kind == DI_APP && !items[k].running)
            items[k].running = wm_app_window_count(items[k].app) > 0;
    items[count++] = (struct item){.kind = DI_SEPARATOR, .pin = -1};
    for (int i = 0; i < n && count < MAX_ITEMS - 1; i++)
        if ((list[i]->flags & WIN_MINIMIZED) && list[i]->thumb.px)
            items[count++] = (struct item){.kind = DI_WINDOW, .win = list[i], .pin = -1};
    items[count++] = (struct item){.kind = DI_TRASH, .pin = -1};
    grid_count = 0;
    gui_app_foreach(add_grid, NULL);
}

static bool visible_now(void)
{
    return !dock_off && (kind != DOCK_CENTER || !autohide || revealed);
}

int dock_reserved(void)
{
    if (dock_off || (!started && look_current()->dock != DOCK_CENTER))
        return 0;
    if ((started ? kind : look_current()->dock) != DOCK_CENTER)
        return 0;
    return autohide ? 0 : base_size + 2 * PAD + BOTTOM + 4;
}

/* where the Dock is drawn, empty when there is none to see (drawer.c hangs panels from it) */
struct rect dock_bounds(void)
{
    return started && !dock_off && !dock_hidden() ? dock_rect : (struct rect){0, 0, 0, 0};
}

/* The corner Dock keeps no strip of the screen for itself, but new windows still try not to open under it. */
struct rect dock_obstacle(void)
{
    return started && !dock_off && kind == DOCK_CORNER ? dock_rect : (struct rect){0, 0, 0, 0};
}

int dock_rail_reserved(void)
{
    return !dock_off && look_current()->dock == DOCK_RAIL ? RAIL_X + RAIL_W0 + 8 : 0;
}

int shell_left_reserved(void)
{
    return dock_rail_reserved();
}

bool dock_hidden(void)
{
    return !visible_now();
}

static int item_width(const struct item *it)
{
    return it->kind == DI_SEPARATOR ? SEPARATOR_W : it->size;
}

/* An opening app hops like a ball: up fast, slowing at the top, down under gravity, again until its window is open
   (at most BOUNCES times). */
#define BOUNCE_MS 620
#define BOUNCES 3

static int bounce_height(void)
{
    return kind == DOCK_CORNER ? CORNER_ICON / 2 : base_size * 9 / 16;
}

static int bounce_offset(const struct item *it)
{
    if (!bounce_app || it->kind != DI_APP || it->app != bounce_app)
        return 0;
    uint64_t t = hal_ticks_ms() - bounce_start;
    if (t >= (uint64_t)BOUNCE_MS * BOUNCES)
        return 0;
    int p = (int)(t % BOUNCE_MS) * 1024 / BOUNCE_MS;
    return bounce_height() * 4 * p / 1024 * (1024 - p) / 1024;
}

static int appear_of(int i)
{
    return appear[i].target ? CLAMP(appear[i].pos, 0, 1024) : 1024;
}

static void layout_center(void)
{
    struct rect s = wm_screen_rect(0);
    int base_total = 0;
    for (int i = 0; i < count; i++)
        base_total += (items[i].kind == DI_SEPARATOR ? SEPARATOR_W : base_size) + (i ? GAP : 0);
    int x0 = s.x + (s.w - base_total - 2 * PAD) / 2 + PAD;
    int big = max_size(), mag = grow.pos / 4;
    for (int i = 0, x = x0; i < count; i++) {
        int w = items[i].kind == DI_SEPARATOR ? SEPARATOR_W : base_size;
        int center = x + w / 2;
        int size = base_size;
        if (mag > 0 && mag_x >= 0 && items[i].kind != DI_SEPARATOR && big > base_size) {
            int d = (mag_x > center ? mag_x - center : center - mag_x) * 256 / (base_size * 5 / 2);
            if (d < 256)
                size = base_size + (big - base_size) * (65536 - d * d) / 65536 * CLAMP(mag, -64, 320) / 256;
        }
        items[i].size = MAX(size, base_size / 2);
        x += w + GAP;
    }
    int total = 0;
    for (int i = 0; i < count; i++)
        total += (item_width(&items[i]) + (i ? GAP : 0)) * appear_of(i) / 1024;
    dock_w.target = total + 2 * PAD;
    if (dock_w.pos <= 0)
        spring_set(&dock_w, total + 2 * PAD);
    int width = spring_busy(&dock_w) ? dock_w.pos : total + 2 * PAD;
    int x = s.x + (s.w - width) / 2;
    int h = base_size + 2 * PAD;
    int shown = s.y + s.h - BOTTOM - h, hidden = s.y + s.h + 2;
    int y = hidden + (shown - hidden) * CLAMP(slide.pos, 0, 1024) / 1024;
    dock_rect = (struct rect){x, y, width, h};
#ifdef __x86_64__
    body = dock_rect;
    if (ext_h > 0) {
        int bw = MAX(width, ext_w);
        body = (struct rect){s.x + (s.w - bw) / 2, y - ext_h, bw, h + ext_h};
    }
#endif
    x = s.x + (s.w - total - 2 * PAD) / 2 + PAD;
    for (int i = 0; i < count; i++) {
        int a = appear_of(i);
        if (i)
            x += GAP * a / 1024;
        int size = items[i].size * a / 1024, slot = item_width(&items[i]) * a / 1024;
        items[i].x = x;
        int bottom = dock_rect.y + PAD + base_size - bounce_offset(&items[i]);
        items[i].r = (struct rect){x + (slot - size) / 2, bottom - size, size, size};
        if (items[i].kind == DI_SEPARATOR)
            items[i].r.w = slot;
        x += slot;
    }
    int extra = MAX(big - base_size, bounce_height()) + TOOLTIP_H + 14;
    zone = (struct rect){dock_rect.x - 60, dock_rect.y - extra, dock_rect.w + 120, dock_rect.h + extra + BOTTOM};
#ifdef __x86_64__
    if (ext_h > 0)
        zone = rect_union(zone, rect_inset(body, -72));
#endif
}

static void layout_rail(void)
{
    struct rect s = wm_screen_rect(0);
    int width = lerp_i(RAIL_W0, RAIL_W1, CLAMP(grow.pos, -100, 1124));
    int top = menubar_height();
    dock_rect = (struct rect){s.x + RAIL_X, s.y + top + 10, width, s.h - top - 20};
    int y = dock_rect.y + 10;
    int trash_y = dock_rect.y + dock_rect.h - RAIL_ROW - 6;
    for (int i = 0; i < count; i++) {
        struct item *it = &items[i];
        if (it->kind == DI_SEPARATOR) {
            it->r = (struct rect){dock_rect.x + 12, y + 4, width - 24, 1};
            y += 10;
            continue;
        }
        int ry = it->kind == DI_TRASH ? trash_y : y;
        int size = 34;
        int bx = dock_rect.x + 15 + bounce_offset(it) / 2;
        it->size = size;
        it->r = (struct rect){bx + (34 - size) / 2, ry + (RAIL_ROW - size) / 2, size, size};
        if (it->kind != DI_TRASH)
            y += RAIL_ROW;
        if (y > trash_y - RAIL_ROW && i < count - 2) {
            for (int k = i + 1; k < count - 1; k++)
                items[k].r = (struct rect){0, 0, 0, 0};
            items[count - 1].size = 34;
            items[count - 1].r = (struct rect){dock_rect.x + 15, trash_y + (RAIL_ROW - 34) / 2, 34, 34};
            break;
        }
    }
    zone = (struct rect){dock_rect.x - 40, dock_rect.y - 40, RAIL_W1 + 100, dock_rect.h + 80};
}

static int corner_row_count(void)
{
    int n = 0;
    for (int i = 0; i < count && n < CORNER_ROW_MAX + 2; i++)
        if (items[i].kind != DI_SEPARATOR)
            n++;
    return n;
}

/* Signed distance (1/16 px) to the corner panel's edge and the outward normal (1/256); the screen sides are not
   edges, the two fillets curve the other way. */
static int corner_sdf(int x, int y, const void *ctx, int *nx, int *ny)
{
    const struct corner_shape *k = ctx;
    int l = k->x, r = k->x + k->w, t = k->y, b = k->bottom, f = k->fillet;
    int px = x * 16 + 8, py = y * 16 + 8;
    if (x >= l && x < r && y >= t && y < b) {
        int cx = (r - k->radius) * 16, cy = (t + k->radius) * 16;
        if (px >= cx && py < cy) {
            int vx = px - cx, vy = py - cy, len = MAX(gfx_dist16(vx, vy), 1);
            *nx = vx * 256 / len;
            *ny = vy * 256 / len;
            return k->radius * 16 - len;
        }
        int dr = r * 16 - px, dt = py - t * 16;
        *nx = dr < dt ? 256 : 0;
        *ny = dr < dt ? 0 : -256;
        return MIN(dr, dt);
    }
    int fx, fy;
    if (x >= l && x < l + f && y >= t - f && y < t) {
        fx = (l + f) * 16;
        fy = (t - f) * 16;
    } else if (x >= r && x < r + f && y >= b - f && y < b) {
        fx = (r + f) * 16;
        fy = (b - f) * 16;
    } else {
        *nx = *ny = 0;
        return -256;
    }
    int vx = fx - px, vy = fy - py, len = MAX(gfx_dist16(vx, vy), 1);
    *nx = vx * 256 / len;
    *ny = vy * 256 / len;
    return len - f * 16;
}

static int corner_cover(int x, int y, const void *ctx)
{
    int nx, ny;
    return gfx_cover(corner_sdf(x, y, ctx, &nx, &ny));
}

static bool corner_span(int y, const void *ctx, int *x0, int *x1)
{
    const struct corner_shape *k = ctx;
    if (y < k->y || y >= k->bottom - 1)
        return false;
    *x0 = k->x;
    *x1 = y >= k->y + k->radius ? k->x + k->w - 1 : k->x + k->w - k->radius;
    return true;
}

static void layout_corner(void)
{
    struct rect s = wm_screen_rect(0);
    int n = corner_row_count();
    int row_w = 2 * CORNER_PAD + n * CORNER_ICON + (n - 1) * CORNER_GAP;
    int rows = (grid_count + GRID_COLS - 1) / GRID_COLS;
    int grid_h = rows * GRID_CELL + 44;
    int g = CLAMP(grow.pos, 0, 1100);
    int ph = CORNER_ICON + 2 * CORNER_PAD + grid_h * g / 1024;
    int pw = MAX(row_w, lerp_i(row_w, GRID_COLS * GRID_CELL + 2 * CORNER_PAD, MIN(g, 1024)));
    corner = (struct corner_shape){s.x, s.y + s.h - ph, pw, ph, PANEL_RADIUS, FILLET, s.y + s.h};
    dock_rect = (struct rect){s.x, s.y + s.h - ph - FILLET, pw + FILLET, ph + FILLET};
    int x = s.x + CORNER_PAD, y = s.y + s.h - CORNER_PAD - CORNER_ICON, shown = 0;
    for (int i = 0; i < count; i++) {
        struct item *it = &items[i];
        if (it->kind == DI_SEPARATOR || shown >= n) {
            it->r = (struct rect){0, 0, 0, 0};
            continue;
        }
        it->size = CORNER_ICON;
        it->r = (struct rect){x, y - bounce_offset(it), it->size, it->size};
        x += CORNER_ICON + CORNER_GAP;
        shown++;
    }
    int gx = s.x + CORNER_PAD + (pw - 2 * CORNER_PAD - GRID_COLS * GRID_CELL) / 2;
    int gy = s.y + s.h - ph + 40;
    for (int i = 0; i < grid_count; i++)
        grid_r[i] = (struct rect){gx + (i % GRID_COLS) * GRID_CELL, gy + (i / GRID_COLS) * GRID_CELL, GRID_CELL, GRID_CELL};
    int full_h = CORNER_ICON + 2 * CORNER_PAD + grid_h + FILLET;
    zone = (struct rect){s.x, s.y + s.h - full_h - TOOLTIP_H - 30, GRID_COLS * GRID_CELL + 2 * CORNER_PAD + FILLET + 80,
                         full_h + TOOLTIP_H + 30};
}

static const char *item_label(const struct item *it);

static struct rect tip_rect(int i)
{
    const char *label = i >= 0 && i < count ? item_label(&items[i]) : NULL;
    if (!label)
        return (struct rect){0, 0, 0, 0};
    struct rect r = items[i].r;
    int w = gfx_text_width(&font_sans, label) + 22;
    bool beside = kind == DOCK_RAIL;
    struct rect tip = beside ? (struct rect){r.x + r.w + 12, r.y + r.h / 2 - 12, w, 24}
                             : (struct rect){r.x + r.w / 2 - w / 2, r.y - TOOLTIP_H, w, 24};
    return rect_inset(tip, -14);
}

static struct rect item_extent(int i)
{
    return rect_empty(items[i].r) ? items[i].r : rect_inset(items[i].r, -26);
}

static struct rect body_of(void)
{
#ifdef __x86_64__
    return ext_h > 0 ? body : dock_rect;
#else
    return dock_rect;
#endif
}

#ifdef __x86_64__
void dock_extend(int w, int h)
{
    if (kind != DOCK_CENTER)
        w = h = 0;
    ext_tw = MAX(w, 0);
    ext_th = MAX(h, 0);
    wm_damage_z(zone, Z_DOCK);
}

/* the room above the icons, where the Assistant's window sits (empty while there is none) */
struct rect dock_extension(void)
{
    if (ext_h <= 0 || kind != DOCK_CENTER)
        return (struct rect){0, 0, 0, 0};
    return (struct rect){body.x, body.y, body.w, ext_h};
}
#endif

/* Redraw only what moved: the panel when its shape changes, otherwise the icons and tooltip that did. */
static void damage_changes(struct rect old_zone)
{
    static struct rect body_was, items_was[MAX_ITEMS], tip_was;
    static int count_was = -1, grid_hover_was = -1, hl_was, hl_alpha_was;
    struct rect body = rect_inset(kind == DOCK_CENTER ? body_of() : dock_rect, -36);
    struct rect tip = tip_rect(hover_item);
    bool full = count != count_was || memcmp(&body, &body_was, sizeof(body)) || kind == DOCK_CENTER;
    if (!full && kind == DOCK_RAIL && (hl.pos != hl_was || hl_alpha.pos != hl_alpha_was))
        full = true;
    if (full) {
        struct rect r = rect_union(body, body_was);
        for (int i = 0; i < count; i++)
            r = rect_union(r, item_extent(i));
        for (int i = 0; i < count_was; i++)
            r = rect_union(r, items_was[i]);
        r = rect_union(r, rect_union(tip, tip_was));
        if (kind == DOCK_CENTER || count_was < 0)
            r = rect_union(r, rect_union(old_zone, zone));
        wm_damage_z(r, Z_DOCK);
    } else {
        for (int i = 0; i < count; i++) {
            struct rect now = item_extent(i);
            if (memcmp(&now, &items_was[i], sizeof(now)))
                wm_damage_z(rect_union(now, items_was[i]), Z_DOCK);
        }
        if (memcmp(&tip, &tip_was, sizeof(tip))) {
            wm_damage_z(tip_was, Z_DOCK);
            wm_damage_z(tip, Z_DOCK);
        }
        if (grid_hover != grid_hover_was) {
            if (grid_hover_was >= 0 && grid_hover_was < grid_count)
                wm_damage_z(grid_r[grid_hover_was], Z_DOCK);
            if (grid_hover >= 0 && grid_hover < grid_count)
                wm_damage_z(grid_r[grid_hover], Z_DOCK);
        }
    }
    body_was = body;
    for (int i = 0; i < count; i++)
        items_was[i] = item_extent(i);
    count_was = count;
    tip_was = tip;
    grid_hover_was = grid_hover;
    hl_was = hl.pos;
    hl_alpha_was = hl_alpha.pos;
}

static void layout(void)
{
    struct rect old = zone;
    switch (kind) {
    case DOCK_RAIL: layout_rail(); break;
    case DOCK_CORNER: layout_corner(); break;
    default: layout_center(); break;
    }
    for (int i = 0; i < count; i++)
        if (!rect_empty(items[i].r)) {
            items[i].r.x += ox[i].pos;
            items[i].r.y += oy[i].pos;
        }
    glass_set_frame(&glass, kind == DOCK_CENTER ? body_of() : dock_rect);
    damage_changes(old);
}

static bool trash_full(void)
{
    struct vdir d;
    bool full = false;
    if (vfs_opendir(TRASH_DIR, &d) == 0) {
        struct vfs_dirent ent;
        while (!full && vfs_readdir(&d, &ent) == 0)
            full = ent.name[0] != '.';
        vfs_closedir(&d);
    }
    return full;
}

static enum icon_id item_icon(const struct item *it)
{
    switch (it->kind) {
    case DI_APP: return it->app->icon;
    case DI_LAUNCHPAD: return ICON_LAUNCHPAD;
    case DI_TRASH: return trash_full() ? ICON_TRASH_FULL : ICON_TRASH;
    case DI_SYSTEM: return ICON_LOGO;
    default: return ICON_APP;
    }
}

static const char *item_label(const struct item *it)
{
    switch (it->kind) {
    case DI_APP: return it->app->name;
    case DI_LAUNCHPAD: return kind == DOCK_CENTER ? "Launchpad" : "Apps";
    case DI_TRASH: return "Trash";
    case DI_WINDOW: return it->win->title;
    case DI_SYSTEM: return "SynthOS";
    case DI_FILE: {
        static char label[64];
        gui_file_label(it->path, label, sizeof(label));
        return label;
    }
    default: return NULL;
    }
}

struct rect dock_window_rect(struct window *w)
{
    if (!started)
        return (struct rect){0, 0, 0, 0};
    for (int i = 0; i < count; i++)
        if (items[i].kind == DI_WINDOW && items[i].win == w)
            return items[i].r;
    return (struct rect){0, 0, 0, 0};
}

static bool show_dots = true, bounce = true;

void dock_bounce(const struct gui_app *app)
{
    if (!bounce)
        return;
    bounce_app = app;
    bounce_start = hal_ticks_ms();
    bounce_done = 0;
}

/* Dragging icons: a Dock icon picked up leaves a gap that follows the pointer, the others glide aside; dropped off
   the Dock it goes up in a puff (and an app lands on the desktop as a shortcut). Desktop icons come in the same way. */

static bool inside(int x, int y);
static void draw_icon(struct canvas *c, const struct item *it, struct rect r, int alpha);

static int drag_size(void)
{
    return kind == DOCK_CORNER ? CORNER_ICON + 8 : kind == DOCK_RAIL ? 44 : base_size + 8;
}

static struct rect drag_rect(void)
{
    int sz = drag_size() * (900 + CLAMP(dnd.pop.pos, 0, 1300) / 4) / 1024;
    return (struct rect){dnd.x - sz / 2, dnd.y - sz / 2, sz, sz};
}

static void damage_drag(void)
{
    static struct rect was, poof_was;
    struct rect now = dnd.active ? rect_inset(drag_rect(), -16) : (struct rect){0, 0, 0, 0};
    int pr = 20 + CLAMP(dnd.poof.pos, 0, 1024) * 50 / 1024;
    struct rect poof = dnd.poof.pos > 0 && dnd.poof.pos < 1024 ? (struct rect){dnd.poof_x - pr - 4, dnd.poof_y - pr - 4,
                                                                                2 * pr + 8, 2 * pr + 8}
                                                                : (struct rect){0, 0, 0, 0};
    wm_damage_z(was, Z_CURSOR);
    wm_damage_z(now, Z_CURSOR);
    wm_damage_z(poof_was, Z_CURSOR);
    wm_damage_z(poof, Z_CURSOR);
    was = now;
    poof_was = poof;
}

static bool same_item(const struct item *a, const struct item *b)
{
    if (a->kind != b->kind)
        return false;
    switch (a->kind) {
    case DI_APP: return a->app == b->app;
    case DI_FILE: return !strcmp(a->path, b->path);
    case DI_WINDOW: return a->win == b->win;
    case DI_GAP: return true;
    default: return true;
    }
}

/* Rebuilds the Dock; icons that moved start from where they were and glide to their new places. */
static void rebuild_glide(void)
{
    struct item old[MAX_ITEMS];
    int old_count = count;
    char old_paths[MAX_ITEMS][PATH_MAX_LEN];
    memcpy(old, items, sizeof(items[0]) * (size_t)count);
    for (int i = 0; i < count; i++)
        if (items[i].kind == DI_FILE) {
            str_copy(old_paths[i], items[i].path, PATH_MAX_LEN);
            old[i].path = old_paths[i];
        }
    build();
    for (int i = 0; i < MAX_ITEMS; i++) {
        spring_set(&ox[i], 0);
        spring_set(&oy[i], 0);
    }
    for (int i = 0; i < count; i++) {
        bool known = old_count == 0;
        for (int k = 0; k < old_count && !known; k++)
            known = same_item(&old[k], &items[i]);
        spring_set(&appear[i], known || kind != DOCK_CENTER || !wm_animations() ? 1024 : 0);
        appear[i].target = 1024;
    }
    layout();
    for (int i = 0; i < count; i++) {
        if (rect_empty(items[i].r))
            continue;
        for (int k = 0; k < old_count; k++)
            if (same_item(&old[k], &items[i]) && !rect_empty(old[k].r)) {
                spring_set(&ox[i], old[k].r.x - items[i].r.x);
                spring_set(&oy[i], old[k].r.y - items[i].r.y);
                ox[i].target = oy[i].target = 0;
                break;
            }
    }
    layout();
    if (hover_item >= count)
        hover_item = -1;
}

/* Where among the pinned icons (the dragged one left out) a drop at (x, y) would go, or -1 off the Dock. */
static int drop_slot(int x, int y)
{
    if (!inside(x, y) && !rect_contains(rect_inset(dock_rect, -24), x, y))
        return -1;
    int slot = 0;
    for (int i = 0; i < count; i++) {
        const struct item *it = &items[i];
        if ((it->pin < 0 && it->kind != DI_GAP) || rect_empty(it->r))
            continue;
        int c = kind == DOCK_RAIL ? it->r.y + it->r.h / 2 : it->r.x + it->r.w / 2;
        if ((kind == DOCK_RAIL ? y : x) > c)
            slot++;
        if (it->kind == DI_GAP && (kind == DOCK_RAIL ? y : x) > c)
            slot--;
    }
    return slot;
}

static void drag_update(int x, int y)
{
    dnd.x = x;
    dnd.y = y;
    int slot = drop_slot(x, y);
    if (slot != dnd.gap) {
        dnd.gap = slot;
        rebuild_glide();
    }
    damage_drag();
}

static void drag_begin(const char *entry, int from_pin, bool from_dock, int x, int y)
{
    str_copy(dnd.entry, entry, sizeof(dnd.entry));
    dnd.active = true;
    dnd.armed = false;
    dnd.from_dock = from_dock;
    dnd.from_pin = from_pin;
    dnd.gap = -2;
    spring_set(&dnd.pop, 0);
    dnd.pop.target = 1024;
    grow.target = 0;
    pressed_item = -1;
    hover_item = -1;
    drag_update(x, y);
}

static bool drag_finish(int x, int y)
{
    int slot = drop_slot(x, y);
    bool landed = slot >= 0;
    if (dnd.from_dock && dnd.from_pin >= 0)
        pin_remove(dnd.from_pin);
    if (landed) {
        int already = pin_find(dnd.entry);
        if (already >= 0) {
            pin_remove(already);
            if (already < slot)
                slot--;
        }
        pin_insert(slot, dnd.entry);
    } else if (dnd.from_dock && dnd.from_pin >= 0) {
        dnd.poof_x = x;
        dnd.poof_y = y;
        str_copy(dnd.poof_entry, dnd.entry, sizeof(dnd.poof_entry));
        spring_set(&dnd.poof, 1);
        dnd.poof.target = 1024;
        if (dnd.entry[0] != '/' && strcmp(dnd.entry, "Launchpad") && chrome_hit(x, y) == false &&
            !wm_window_at(x, y))
            gui_make_app_shortcut_at(dnd.entry, x, y);
    }
    if (landed || (dnd.from_dock && dnd.from_pin >= 0))
        pins_save();
    dnd.active = false;
    dnd.gap = -1;
    damage_drag();
    rebuild_glide();
    return landed;
}

void dock_drag_move(const char *entry, int x, int y)
{
    if (!started)
        return;
    if (!dnd.active)
        drag_begin(entry, -1, false, x, y);
    else
        drag_update(x, y);
}

bool dock_drag_drop(int x, int y)
{
    if (!started || !dnd.active)
        return false;
    return drag_finish(x, y);
}

bool dock_dragging(void)
{
    return started && dnd.active;
}

void dock_paint_drag(struct canvas *c)
{
    if (!started)
        return;
    if (dnd.poof.pos > 0 && dnd.poof.pos < 1000) {
        int t = CLAMP(dnd.poof.pos, 0, 1024), r = 20 + t * 50 / 1024, a = 200 - t * 200 / 1024;
        for (int k = 0; k < 6; k++) {
            int dx = (k % 3 - 1) * r * 2 / 3, dy = (k / 3 * 2 - 1) * r / 2;
            gfx_circle(c, dnd.poof_x + dx, dnd.poof_y + dy, MAX(2, r / 3 - t * r / 4096), ALPHA(0xffffffffu, a));
        }
    }
    if (!dnd.active)
        return;
    struct rect r = drag_rect();
    struct item it = {.kind = DI_FILE, .path = dnd.entry};
    const struct gui_app *app = dnd.entry[0] == '/' ? NULL : gui_app_find(dnd.entry);
    if (!strcmp(dnd.entry, "Launchpad"))
        it = (struct item){.kind = DI_LAUNCHPAD};
    else if (app && !strcmp(app->name, dnd.entry))
        it = (struct item){.kind = DI_APP, .app = app};
    gfx_drop_shadow(c, r, r.w / 4, 6, 50, 2);
    draw_icon(c, &it, r, 235);
    bool adding = dnd.gap >= 0 && !dnd.from_dock, removing = dnd.gap < 0 && dnd.from_dock;
    if (adding || removing) {
        int bx = r.x + r.w - 4, by = r.y + 4;
        gfx_circle(c, bx, by, 10, adding ? style.ok : style.error);
        gfx_symbol(c, bx - 7, by - 7, adding ? SYM_PLUS : SYM_MINUS, 14, RGB(255, 255, 255));
    }
}

bool dock_animate(void)
{
    if (!started)
        return false;
    uint64_t now = hal_ticks_ms();
    int dt = last_tick ? (int)MIN(now - last_tick, 64u) : 16;
    last_tick = now;
    bool busy = false;
    int k = kind == DOCK_CENTER ? 420 : 260, d = kind == DOCK_CENTER ? 34 : 24;
    busy |= spring_step(&grow, k, d, dt);
    slide.target = visible_now() ? 1024 : 0;
    busy |= spring_step(&slide, 260, 32, dt);
    busy |= spring_step(&hl, 520, 40, dt);
    busy |= spring_step(&hl_alpha, 400, 40, dt);
    for (int i = 0; i < count; i++) {
        lift[i].target = i == pressed_item ? 1024 : 0;
        if (spring_step(&lift[i], 900, 0, dt))
            wm_damage_z(rect_inset(items[i].r, -4), Z_DOCK);
        busy |= spring_step(&ox[i], 300, 26, dt);
        busy |= spring_step(&oy[i], 300, 26, dt);
        busy |= spring_step(&appear[i], 260, 30, dt);
    }
    busy |= spring_step(&dock_w, 300, 32, dt);
#ifdef __x86_64__
    if (ext_h != ext_th || ext_w != ext_tw) { /* eased, no spring: a quarter of the way each 16 ms */
        int sw = MAX(dock_rect.w, 1);
        if (!ext_h && ext_th)
            ext_w = sw; /* it grows out of the Dock as it is */
        int dh = (ext_th - ext_h) * MIN(dt, 48) / 64, dw = (MAX(ext_tw, sw) - ext_w) * MIN(dt, 48) / 64;
        ext_h = ABS(ext_th - ext_h) < 3 ? ext_th : ext_h + dh;
        ext_w = ABS(MAX(ext_tw, sw) - ext_w) < 3 ? MAX(ext_tw, sw) : ext_w + dw;
        if (!ext_th && !ext_h)
            ext_w = ext_tw = 0;
        wm_damage_z(rect_union(zone, rect_inset(body, -72)), Z_DOCK); /* with the frost around it */
        busy = true;
    }
    if (ext_th)
        last_use = now;
#endif
    if (!last_use || over || dnd.active || pressed_item >= 0 || bounce_app || grow.target)
        last_use = now;
    doze.target = sleep_after && now - last_use > (uint64_t)sleep_after * 1000 ? 1024 : 0;
    if (spring_step(&doze, doze.target ? 30 : 600, doze.target ? 11 : 50, dt)) {
        wm_damage_z(zone, Z_DOCK);
        busy = true;
    }
    if (spring_step(&dnd.pop, 500, 22, dt) | spring_step(&dnd.poof, 200, 30, dt))
        damage_drag();
    if (bounce_app) {
        int n = (int)((now - bounce_start) / BOUNCE_MS);
        if (n > bounce_done) {
            bounce_done = n;
            if (n >= BOUNCES || wm_app_window(bounce_app))
                bounce_app = NULL;
        }
        busy = true;
    }
    dock_peek_tick();
    if (busy)
        layout();
    return busy;
}

static void draw_icon(struct canvas *c, const struct item *it, struct rect r, int alpha)
{
    if (it->kind == DI_WINDOW) {
        struct canvas *t = &it->win->thumb;
        int tw = r.w, th = r.w * t->h / MAX(t->w, 1);
        if (th > r.h) {
            th = r.h;
            tw = r.h * t->w / MAX(t->h, 1);
        }
        struct rect dst = {r.x + (r.w - tw) / 2, r.y + (r.h - th) / 2, tw, th};
        gfx_drop_shadow(c, dst, 4, 6, 70, 2);
        gfx_scale(c, dst, t, alpha);
        gfx_icon(c, r.x + r.w - 18, r.y + r.h - 18, it->win->icon, 18);
    } else if (it->kind == DI_FILE) {
        gui_draw_file_icon(c, it->path, r, alpha);
    } else if (it->kind == DI_GAP) {
        return;
    } else if (it->kind == DI_APP && it->app->picture && it->app->picture->px) {
        gfx_scale(c, (struct rect){r.x + r.w / 16, r.y + r.w / 16, r.w - r.w / 8, r.h - r.w / 8}, it->app->picture, alpha);
    } else {
        gfx_icon_alpha(c, r.x, r.y, item_icon(it), r.w, alpha);
    }
    int progress = it->kind == DI_APP ? gui_app_progress(it->app) : -1;
    if (progress >= 0) {
        struct rect bar = {r.x + r.w / 8, r.y + r.h - 8, r.w * 3 / 4, 5};
        gfx_round(c, bar, 2, ALPHA(0xff000000u, 110));
        gfx_round(c, (struct rect){bar.x, bar.y, MAX(bar.w * MIN(progress, 1024) / 1024, 5), bar.h}, 2,
                  RGB(255, 255, 255));
    }
}

void dock_redraw(void)
{
    if (started)
        wm_damage_z(zone, Z_DOCK);
}

static uint32_t ink(void)
{
    return style.dark ? RGB(244, 242, 248) : color_mix(RGB(30, 26, 24), style.tint | 0xff000000u, 60);
}

static void tooltip(struct canvas *c, struct rect r, const char *label, bool beside)
{
    int w = gfx_text_width(&font_sans, label) + 22;
    struct rect tip = beside ? (struct rect){r.x + r.w + 12, r.y + r.h / 2 - 12, w, 24}
                             : (struct rect){r.x + r.w / 2 - w / 2, r.y - TOOLTIP_H, w, 24};
    gfx_round(c, tip, 12, style.dark ? RGBA(46, 44, 54, 235) : RGBA(252, 252, 254, 235));
    gfx_round_frame(c, tip, 12, style.dark ? ALPHA(0xffffffffu, 30) : ALPHA(0, 22));
    gfx_text_box(c, tip, &font_sans, label, style.text, ALIGN_CENTER);
}

static void running_dot(struct canvas *c, struct rect r)
{
    uint32_t col = style.dark ? RGB(240, 240, 246) : RGB(40, 34, 30);
    switch (kind) {
    case DOCK_RAIL:
        gfx_round(c, (struct rect){dock_rect.x + 4, r.y + r.h / 2 - 7, 3, 14}, 1, style.accent);
        break;
    default:
        gfx_circle(c, r.x + r.w / 2, (kind == DOCK_CENTER ? dock_rect.y + dock_rect.h : r.y + r.h + 9) - 4, 2, col);
        break;
    }
}

static void draw_icon_dozing(struct canvas *c, const struct item *it, struct rect r, int alpha, int k);

static void paint_items(struct canvas *c)
{
    int awake = 1024 - CLAMP(doze.pos, 0, 1024);
    for (int i = 0; i < count; i++) {
        struct item *it = &items[i];
        if (it->kind == DI_SEPARATOR) {
            if (kind == DOCK_CENTER)
                gfx_fill(c, (struct rect){it->x + SEPARATOR_W / 2, dock_rect.y + 10, 1, dock_rect.h - 20},
                         ALPHA(style.dark ? 0xffffffffu : 0xff000000u, (style.dark ? 60 : 50) * awake / 1024));
            else if (kind == DOCK_RAIL && it->r.w)
                gfx_fill(c, it->r, style.dark ? ALPHA(0xffffffffu, 40) : ALPHA(0, 34));
            continue;
        }
        struct rect r = it->r;
        if (rect_empty(r) || rect_empty(rect_intersect(rect_inset(r, -12), c->clip)))
            continue;
        /* A pressed icon sinks a little and comes back when it is let go. */
        int alpha = 255 - CLAMP(lift[i].pos, 0, 1024) * 60 / 1024;
        r = rect_inset(r, CLAMP(lift[i].pos, 0, 1024) * r.w / 1024 / 14);
        if (kind == DOCK_CENTER)
            draw_icon_dozing(c, it, r, alpha, 1024 - awake);
        else
            draw_icon(c, it, r, alpha);
        if (it->running && show_dots)
            running_dot(c, r);
        if (kind == DOCK_RAIL) {
            int a = CLAMP((grow.pos - 300) * 255 / 600, 0, 255);
            const char *label = item_label(it);
            if (a > 0 && label) {
                struct rect lr = {dock_rect.x + 62 + (255 - a) / 16, r.y + r.h / 2 - 9, dock_rect.w - 72, 18};
                struct canvas clip = *c;
                clip.clip = rect_intersect(c->clip, rect_inset(dock_rect, 2));
                gfx_text_box(&clip, lr, i == hover_item ? &font_bold : &font_sans, label, ALPHA(ink(), a), ALIGN_LEFT);
            }
        }
    }
}

static uint32_t tone_of(const uint32_t *px, int w, int h, int stride)
{
    uint32_t r = 0, g = 0, b = 0, n = 0;
    for (int y = h / 8; y < h - h / 8; y += 3)
        for (int x = w / 8; x < w - w / 8; x += 3) {
            uint32_t p = px[y * stride + x], a = p >> 24;
            int pr = (int)(p >> 16 & 255), pg = (int)(p >> 8 & 255), pb = (int)(p & 255);
            int mx = MAX(pr, MAX(pg, pb)), mn = MIN(pr, MIN(pg, pb));
            uint32_t wgt = a * (uint32_t)(16 + mx - mn) >> 8;
            r += (uint32_t)pr * wgt;
            g += (uint32_t)pg * wgt;
            b += (uint32_t)pb * wgt;
            n += wgt;
        }
    if (!n)
        return RGB(200, 200, 210);
    int cr = (int)(r / n), cg = (int)(g / n), cb = (int)(b / n);
    int luma = (cr * 77 + cg * 151 + cb * 28) >> 8;
    cr = CLAMP(luma + (cr - luma) * 3 / 2, 0, 255);
    cg = CLAMP(luma + (cg - luma) * 3 / 2, 0, 255);
    cb = CLAMP(luma + (cb - luma) * 3 / 2, 0, 255);
    return RGB(cr, cg, cb);
}

static uint32_t item_tone(const struct item *it)
{
    static uint32_t tones[2][ICON_COUNT];
    if (it->kind == DI_APP && it->app->picture && it->app->picture->px) {
        const struct canvas *pc = it->app->picture;
        return tone_of(pc->px, pc->w, pc->h, pc->stride);
    }
    if (it->kind == DI_WINDOW || it->kind == DI_FILE || it->kind == DI_GAP)
        return 0;
    enum icon_id id = item_icon(it);
    if ((unsigned)id >= ICON_COUNT)
        return 0;
    uint32_t *tone = &tones[style.dark][id];
    if (!*tone) {
        const uint32_t *px = gfx_icon_pixels(id);
        *tone = px ? tone_of(px, 96, 96, 96) : RGB(200, 200, 210);
    }
    return *tone;
}

static int dock_cover(struct rect r, int radius, int x, int y)
{
    return gfx_corner_coverage(r, radius, x, y);
}

/* Light poured into the glass under an icon: an oval pool rising from the bottom edge, added to what is there. */
static void halo_pool(struct canvas *c, struct rect d, int radius, int cx, int rx, int ry, uint32_t tone, int strength)
{
    int cy = d.y + d.h + ry / 3;
    struct rect box = rect_intersect(rect_intersect((struct rect){cx - rx, cy - ry, 2 * rx, ry}, d), c->clip);
    int tr = (int)(tone >> 16 & 255), tg = (int)(tone >> 8 & 255), tb = (int)(tone & 255);
    for (int y = box.y; y < box.y + box.h; y++) {
        uint32_t *row = c->px + y * c->stride;
        int dy = (cy - y) * 1024 / ry;
        for (int x = box.x; x < box.x + box.w; x++) {
            int dx = (x - cx) * 1024 / rx;
            int q = 1024 - (dx * dx + dy * dy) / 1024;
            if (q <= 0)
                continue;
            int a = (int)((int64_t)q * q / 1024 * q / 1024 * strength / 1024);
            int cov = dock_cover(d, radius, x, y);
            if (cov < 256)
                a = a * cov / 256;
            if (a <= 0)
                continue;
            uint32_t p = row[x];
            int r = (int)(p >> 16 & 255), g = (int)(p >> 8 & 255), b = (int)(p & 255);
            r += (255 - r) * tr / 255 * a / 255;
            g += (255 - g) * tg / 255 * a / 255;
            b += (255 - b) * tb / 255 * a / 255;
            row[x] = (p & 0xff000000u) | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
}

static void paint_halo(struct canvas *c, int radius, int awake)
{
    struct rect d = dock_rect;
    for (int i = 0; i < count; i++) {
        const struct item *it = &items[i];
        if (it->kind == DI_SEPARATOR || rect_empty(it->r))
            continue;
        uint32_t tone = item_tone(it);
        if (!tone)
            continue;
        int strength = (style.dark ? 200 : 150) + (i == hover_item ? 220 : 0);
        halo_pool(c, d, radius, it->r.x + it->r.w / 2, it->r.w + 4, d.h * 6 / 5, tone, strength * awake / 1024);
    }
}

/* A round light of one color, inside the glass. */
static void glow_disc(struct canvas *c, struct rect d, int radius, int cx, int cy, int rr, uint32_t tone, int strength)
{
    struct rect box = rect_intersect(rect_intersect((struct rect){cx - rr, cy - rr, 2 * rr, 2 * rr}, d), c->clip);
    int tr = (int)(tone >> 16 & 255), tg = (int)(tone >> 8 & 255), tb = (int)(tone & 255);
    for (int y = box.y; y < box.y + box.h; y++) {
        uint32_t *row = c->px + y * c->stride;
        int dy = (y - cy) * 1024 / rr;
        for (int x = box.x; x < box.x + box.w; x++) {
            int dx = (x - cx) * 1024 / rr;
            int q = 1024 - (dx * dx + dy * dy) / 1024;
            if (q <= 0)
                continue;
            int a = (int)((int64_t)q * q / 1024 * strength / 1024);
            int cov = dock_cover(d, radius, x, y);
            if (cov < 256)
                a = a * cov / 256;
            if (a <= 0)
                continue;
            a = MIN(a, 255);
            uint32_t p = row[x];
            int r = (int)(p >> 16 & 255), g = (int)(p >> 8 & 255), b = (int)(p & 255);
            r += (tr - r) * a / 255;
            g += (tg - g) * a / 255;
            b += (tb - b) * a / 255;
            row[x] = (p & 0xff000000u) | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
}

static void paint_spot(struct canvas *c, int radius, int awake)
{
    if (hover_x < 0 || !over)
        return;
    struct rect d = dock_rect;
    int strength = (style.dark ? 150 : 210) * fx_strength / 100 * awake / 1024;
    glow_disc(c, d, radius, hover_x, d.y + d.h / 2, d.h * 3 / 2, 0xffffffu, strength);
}

/* Asleep: the panel itself fades away and only the icons stay, drained to gray (and dimmed in dark mode). An icon is
   drawn on its own transparent sheet first, so only its pixels lose their color, not the wallpaper around them. */
#define SHEET 160
static uint32_t *sheet;

static void draw_icon_dozing(struct canvas *c, const struct item *it, struct rect r, int alpha, int k)
{
    if (!sheet)
        sheet = kmalloc(SHEET * SHEET * 4);
    if (k <= 0 || !sheet || r.w > SHEET || r.h > SHEET || it->kind == DI_GAP) {
        draw_icon(c, it, r, alpha);
        return;
    }
    memset(sheet, 0, (size_t)SHEET * (size_t)r.h * 4);
    struct canvas t = canvas_make(sheet, SHEET, r.h);
    t.px = sheet - (r.x + r.y * SHEET);
    t.clip = r;
    draw_icon(&t, it, r, 255);
    int dim = style.dark ? 1024 - k * 42 / 100 : 1024 - k * 8 / 100;
    int fade = 1024 - k * (style.dark ? 12 : 18) / 100;
    for (int i = 0; i < SHEET * r.h; i++) {
        uint32_t p = sheet[i], a = p >> 24;
        if (!a)
            continue;
        int cr = (int)(p >> 16 & 255), cg = (int)(p >> 8 & 255), cb = (int)(p & 255);
        int luma = (cr * 77 + cg * 151 + cb * 28) >> 8;
        cr = (cr + (luma - cr) * k / 1024) * dim / 1024;
        cg = (cg + (luma - cg) * k / 1024) * dim / 1024;
        cb = (cb + (luma - cb) * k / 1024) * dim / 1024;
        sheet[i] = (a * (uint32_t)fade / 1024) << 24 | (uint32_t)cr << 16 | (uint32_t)cg << 8 | (uint32_t)cb;
    }
    struct canvas src = canvas_make(sheet, SHEET, r.h);
    gfx_blit_alpha(c, r.x, r.y, &src, (struct rect){0, 0, r.w, r.h}, alpha);
}

#ifdef __x86_64__
/* The screen around the grown Dock frosted, fading out over `spread` pixels: what it looked like is kept,
   the frosted glass drawn over it, and the two mixed by the distance from the Dock. */
static void frost_around(struct canvas *c, struct rect b, int radius, int spread)
{
    if (spread < 4)
        return;
    struct rect o = rect_intersect(rect_inset(b, -spread), c->clip);
    if (rect_empty(o))
        return;
    uint32_t *keep = kmalloc((size_t)o.w * (size_t)o.h * 4);
    if (!keep)
        return;
    for (int y = 0; y < o.h; y++)
        memcpy(keep + y * o.w, c->px + (o.y + y) * c->stride + o.x, (size_t)o.w * 4);
    struct glass_look soft;
    glass_look_for(&soft, GLASS_PANEL, radius + spread);
    soft.liquid = false;
    soft.solid = false;
    soft.tint = style.dark ? ALPHA(0, 40) : ALPHA(0xffffffffu, 30);
    soft.rim = 0;
    soft.outline = 0;
    soft.halo = false;
    soft.saturation = 120;
    soft.brightness = 0;
    soft.blur = 8;
    glass_canvas(c, rect_inset(b, -spread), &soft);
    for (int y = 0; y < o.h; y++) {
        uint32_t *row = c->px + (o.y + y) * c->stride + o.x, *was = keep + y * o.w;
        int py = o.y + y, dy = MAX(MAX(b.y + radius - py, py - (b.y + b.h - 1 - radius)), 0);
        for (int x = 0; x < o.w; x++) {
            int px = o.x + x, dx = MAX(MAX(b.x + radius - px, px - (b.x + b.w - 1 - radius)), 0);
            int d = gfx_dist16(dx * 16, dy * 16) / 16 - radius; /* outside the rounded Dock */
            if (d <= 0)
                continue;
            int w = d >= spread ? 0 : (spread - d) * 256 / spread;
            row[x] = color_mix(was[x] | 0xff000000u, row[x] | 0xff000000u, w);
        }
    }
    kfree(keep);
}
#endif

static void paint_center(struct canvas *c)
{
    struct glass_look look;
    int radius = dock_rect.h * 2 / 5;
    int awake = 1024 - CLAMP(doze.pos, 0, 1024);
    glass_look_for(&look, GLASS_DOCK, radius);
#ifdef __x86_64__
    if (ext_h > 0) {
        int k = ext_th ? MIN(1024, ext_h * 1024 / MAX(ext_th, 1)) : ext_h * 1024 / MAX(ext_h + 40, 1);
        if (frost)
            frost_around(c, body, radius, 64 * k / 1024);
        unsigned a = look.tint >> 24;
        look.tint = (look.tint & 0xffffffu) | MIN(255u, a + (unsigned)(80 * k / 1024)) << 24;
    }
#endif
    glass_draw_alpha(c, &glass, &look, awake * 255 / 1024);
#ifdef __x86_64__
    if (ext_h > 8) { /* the line between the Assistant and the icons */
        int ly = body.y + ext_h;
        gfx_fill(c, (struct rect){body.x + radius, ly, body.w - 2 * radius, 1},
                 style.dark ? ALPHA(0xffffffffu, 46) : ALPHA(0, 34));
    }
    if (ext_h > 0) { /* a clear edge all round while the Assistant is open */
        int k = ext_th ? MIN(1024, ext_h * 1024 / MAX(ext_th, 1)) : 1024;
        gfx_round_frame(c, rect_inset(body, -1), radius + 1, ALPHA(0, (unsigned)(70 * k / 1024)));
        gfx_round_frame(c, body, radius, ALPHA(0xffffffffu, (unsigned)(200 * k / 1024)));
    }
#endif
    if (halo && awake > 0)
        paint_halo(c, radius, awake * fx_strength / 100);
    if (spot && awake > 0)
        paint_spot(c, radius, awake);
    paint_items(c);
    if (hover_item >= 0 && hover_item < count && pressed_item < 0) {
        const char *label = item_label(&items[hover_item]);
        if (label)
            tooltip(c, items[hover_item].r, label, false);
    }
}

static void paint_rail(struct canvas *c)
{
    struct glass_look look;
    glass_look_for(&look, GLASS_PANEL, PANEL_RADIUS);
    glass_draw(c, &glass, &look);
    if (style.glass != GLASS_LIQUID)
        gfx_round_frame(c, dock_rect, PANEL_RADIUS, style.dark ? ALPHA(0xffffffffu, 22) : ALPHA(0xffffffffu, 90));
    if (hl_alpha.pos > 8) {
        struct rect pill = {dock_rect.x + 8, hl.pos, dock_rect.w - 16, RAIL_ROW - 6};
        gfx_round(c, pill, 14, ALPHA(style.dark ? 0xffffffffu : 0xff000000u, CLAMP(hl_alpha.pos, 0, 1024) * 24 / 1024));
    }
    paint_items(c);
    if (hover_item >= 0 && grow.pos < 300 && pressed_item < 0) {
        const char *label = item_label(&items[hover_item]);
        if (label)
            tooltip(c, items[hover_item].r, label, true);
    }
}

static void paint_corner(struct canvas *c)
{
    struct glass_look look;
    glass_look_for(&look, GLASS_PANEL, 0);
    look.shape = corner_cover;
    look.shape_span = corner_span;
    look.shape_sdf = corner_sdf;
    look.shape_ctx = &corner;
    look.shape_key = corner.w * 4096 + corner.h;
    glass_draw(c, &glass, &look);
    int g = CLAMP(grow.pos, 0, 1024);
    if (g > 40) {
        int a = CLAMP((g - 200) * 255 / 700, 0, 255);
        struct rect head = {corner.x + CORNER_PAD + 4, corner.y + 12, 200, 20};
        gfx_text_box(c, head, &font_bold, "All apps", ALPHA(ink(), a), ALIGN_LEFT);
        for (int i = 0; i < grid_count; i++) {
            struct rect cell = grid_r[i];
            int stagger = CLAMP((g - 250 - i * 22) * 255 / 400, 0, 255);
            if (!stagger || cell.y < corner.y + 30)
                continue;
            int size = 40 + stagger * 4 / 255;
            int dy = (255 - stagger) / 12;
            if (i == grid_hover)
                gfx_round(c, rect_inset(cell, 4), 16, ALPHA(style.dark ? 0xffffffffu : 0xff000000u, 22 * stagger / 255));
            struct rect ir = {cell.x + (cell.w - size) / 2, cell.y + 10 + dy, size, size};
            if (grid[i]->picture && grid[i]->picture->px)
                gfx_scale(c, ir, grid[i]->picture, stagger);
            else
                gfx_icon_alpha(c, ir.x, ir.y, grid[i]->icon, size, grid_pressed == i ? stagger * 2 / 3 : stagger);
            gfx_text_box(c, (struct rect){cell.x + 2, cell.y + 58 + dy, cell.w - 4, 16}, &font_small, grid[i]->name,
                         ALPHA(ink(), stagger), ALIGN_CENTER);
        }
        gfx_fill(c, (struct rect){corner.x + CORNER_PAD, corner.y + corner.h - CORNER_ICON - 2 * CORNER_PAD + 4,
                                  corner.w - 2 * CORNER_PAD, 1},
                 ALPHA(style.dark ? 0xffffffffu : 0xff000000u, 30 * a / 255));
    }
    paint_items(c);
    if (hover_item >= 0 && pressed_item < 0 && g < 200) {
        const char *label = item_label(&items[hover_item]);
        if (label)
            tooltip(c, items[hover_item].r, label, false);
    }
}

void dock_paint(struct canvas *c, int screen)
{
    if (!started || screen != 0 || (dock_off && !spring_busy(&slide)) || rect_empty(rect_intersect(zone, c->clip)))
        return;
    switch (kind) {
    case DOCK_RAIL: paint_rail(c); break;
    case DOCK_CORNER: paint_corner(c); break;
    default: paint_center(c); break;
    }
}

static int item_at(int x, int y)
{
    for (int i = 0; i < count; i++) {
        if (items[i].kind == DI_SEPARATOR || items[i].kind == DI_GAP || rect_empty(items[i].r))
            continue;
        struct rect r = items[i].r;
        if (kind == DOCK_CENTER)
            r = (struct rect){r.x - GAP / 2, MIN(r.y, dock_rect.y), r.w + GAP,
                              dock_rect.y + dock_rect.h - MIN(r.y, dock_rect.y)};
        else if (kind == DOCK_RAIL)
            r = (struct rect){dock_rect.x, r.y - (RAIL_ROW - r.h) / 2, dock_rect.w, RAIL_ROW};
        else
            r = rect_inset(r, -CORNER_GAP / 2);
        if (rect_contains(r, x, y))
            return i;
    }
    return -1;
}

static int grid_at(int x, int y)
{
    if (kind != DOCK_CORNER || grow.pos < 600)
        return -1;
    for (int i = 0; i < grid_count; i++)
        if (rect_contains(grid_r[i], x, y) && grid_r[i].y > corner.y + 30)
            return i;
    return -1;
}

static bool inside(int x, int y)
{
    switch (kind) {
    case DOCK_CORNER: return corner_cover(x, y, &corner) > 0;
    default: return rect_contains(dock_rect, x, y);
    }
}

bool dock_hit(int x, int y)
{
    if (!started || dock_off)
        return false;
    if (!visible_now()) {
        struct rect s = wm_screen_rect(0);
        return autohide && y >= s.y + s.h - 2 && wm_screen_at(x, y) == 0;
    }
    return inside(x, y) || item_at(x, y) >= 0;
}

void dock_empty_trash(void)
{
    /* the directory is read again after each removal, so deleting never skips an entry */
    for (int left = 4096; left > 0; left--) {
        struct vdir d;
        struct vfs_dirent ent;
        if (vfs_opendir(TRASH_DIR, &d) != 0)
            break;
        int r = vfs_readdir(&d, &ent);
        vfs_closedir(&d);
        char path[PATH_MAX_LEN];
        if (r != 0 || path_join(TRASH_DIR, ent.name, path, sizeof(path)) != 0 || vfs_remove_tree(path) != 0)
            break;
    }
    dock_changed();
}

static int menu_item;
static struct menu_item menu_buf[8];

static void activate(int i);

static void pick(struct window *owner, int index)
{
    UNUSED(owner);
    if (menu_item < 0 || menu_item >= count || index < 0 || index >= 8)
        return;
    struct item *it = &items[menu_item];
    if (it->kind == DI_TRASH) {
        if (index == 0)
            gui_open_file(TRASH_DIR);
        else
            dock_empty_trash();
        return;
    }
    const char *label = menu_buf[index].label;
    if (!strcmp(label, "Open") || !strcmp(label, "New Window")) {
        if (it->kind == DI_APP)
            gui_app_launch(it->app, NULL);
        else
            activate(menu_item);
    } else if (!strcmp(label, "Show All Windows")) {
        wm_focus_app(it->app);
    } else if (!strcmp(label, "Quit")) {
        for (struct window *w = wm_app_window(it->app); w; w = wm_app_window(it->app)) {
            wm_close(w);
            if (wm_window_alive(w))
                break;
        }
    } else if (!strcmp(label, "Remove from Dock")) {
        pin_remove(it->pin);
        pins_save();
        rebuild_glide();
    } else if (!strcmp(label, "Keep in Dock") && it->kind == DI_APP) {
        pin_insert(pin_count, it->app->name);
        pins_save();
        rebuild_glide();
    }
}

static void activate(int i)
{
    struct item *it = &items[i];
#ifdef __x86_64__
    wm_launch_from(it->r);
#endif
    switch (it->kind) {
    case DI_APP:
        if (wm_app_window_count(it->app) > 0) {
            wm_focus_app(it->app);
        } else {
            dock_bounce(it->app);
            gui_app_launch(it->app, NULL);
        }
        break;
    case DI_LAUNCHPAD:
        if (kind == DOCK_CORNER)
            grow.target = grow.target > 0 ? 0 : 1024;
        else
            launchpad_toggle();
        break;
    case DI_SYSTEM: shell_system_menu(it->r.x + it->r.w + 8, it->r.y); break;
    case DI_WINDOW:
        if (wm_window_alive(it->win))
            wm_show(it->win);
        break;
    case DI_TRASH:
        vfs_mkdirs(TRASH_DIR);
        gui_open_file(TRASH_DIR);
        break;
    case DI_FILE: gui_open_file(it->path); break;
    default: break;
    }
}

static void context_menu(int i, int x, int y)
{
    menu_item = i;
    int above = kind == DOCK_RAIL ? 0 : 1;
    int mx = kind == DOCK_RAIL ? items[i].r.x + items[i].r.w + 12 : x;
    const struct item *it = &items[i];
    int n = 0;
    if (it->kind == DI_TRASH) {
        menu_buf[n++] = (struct menu_item){"Open", 0, NULL};
        menu_buf[n++] = (struct menu_item){"Empty Trash", 0, NULL};
    } else if (it->kind == DI_APP || it->kind == DI_FILE || it->kind == DI_LAUNCHPAD) {
        bool running = it->kind == DI_APP && wm_app_window_count(it->app) > 0;
        if (running) {
            menu_buf[n++] = (struct menu_item){"New Window", 0, NULL};
            menu_buf[n++] = (struct menu_item){"Show All Windows", 0, NULL};
            menu_buf[n++] = (struct menu_item){"Quit", 0, NULL};
        } else {
            menu_buf[n++] = (struct menu_item){"Open", 0, NULL};
        }
        menu_buf[n++] = (struct menu_item){"", 0, NULL};
        menu_buf[n++] = (struct menu_item){it->pin >= 0 ? "Remove from Dock" : "Keep in Dock", 0, NULL};
    } else {
        return;
    }
    ui_menu_items(NULL, mx, above ? y - 14 - 30 * n : y, menu_buf, n, pick);
}

void dock_mouse(int x, int y, unsigned button, bool down, int clicks)
{
    UNUSED(clicks);
    int i = item_at(x, y), g = grid_at(x, y);
    if (down) {
        dock_peek_cancel();
        pressed_item = button == BUTTON_LEFT ? i : -1;
        grid_pressed = button == BUTTON_LEFT ? g : -1;
        dnd.armed = pressed_item >= 0 && (items[i].pin >= 0 || items[i].kind == DI_APP);
        dnd.sx = x;
        dnd.sy = y;
        wm_damage_z(zone, Z_DOCK);
        if (button == BUTTON_RIGHT && i >= 0)
            context_menu(i, x, y);
        return;
    }
    dnd.armed = false;
    if (dnd.active) {
        drag_finish(x, y);
        return;
    }
    int pressed = pressed_item, gp = grid_pressed;
    pressed_item = grid_pressed = -1;
    wm_damage_z(zone, Z_DOCK);
    if (pressed >= 0 && pressed == i) {
        activate(i);
    } else if (gp >= 0 && gp == g) {
        const struct gui_app *app = grid[g];
        if (wm_app_window_count(app) > 0)
            wm_focus_app(app);
        else
            gui_app_launch(app, NULL);
        grow.target = 0;
    }
}

void dock_hover(int x, int y)
{
    if (!started)
        return;
    if (dnd.active) {
        if (dnd.from_dock && y >= 0)
            drag_update(x, y);
        return;
    }
    if (dnd.armed && y >= 0 && pressed_item >= 0 && pressed_item < count) {
        int dx = x - dnd.sx, dy = y - dnd.sy;
        if (dx * dx + dy * dy > 64) {
            const struct item *it = &items[pressed_item];
            const char *entry = it->kind == DI_APP ? it->app->name : it->kind == DI_FILE ? it->path : "Launchpad";
            char copy[PATH_MAX_LEN];
            str_copy(copy, entry, sizeof(copy));
            drag_begin(copy, it->pin, true, x, y);
            return;
        }
    }
    struct rect s = wm_screen_rect(0);
    bool now_over = y >= 0 && wm_screen_at(x, y) == 0 && (inside(x, y) || item_at(x, y) >= 0);
    if (kind == DOCK_CENTER)
        now_over = y >= 0 && wm_screen_at(x, y) == 0 && rect_contains(zone, x, y) &&
                   y >= dock_rect.y - (max_size() - base_size);
    if (autohide && kind == DOCK_CENTER) {
        bool want = revealed ? (y >= 0 && y >= dock_rect.y - (max_size() - base_size) - 10) : (y >= s.y + s.h - 2);
        if (want != revealed) {
            revealed = want;
            layout();
        }
    }
    int item = now_over ? item_at(x, y) : -1;
    int gi = now_over ? grid_at(x, y) : -1;
    /* Nothing grows just because the pointer passes by: the corner launcher opens with a click on Apps and folds
       away when the pointer leaves it, the rail shows names as tooltips. */
    if (now_over != over) {
        over = now_over;
        if (kind == DOCK_CENTER || (!over && kind == DOCK_CORNER))
            grow.target = over ? 1024 : 0;
    }
    if (kind == DOCK_RAIL && item >= 0) {
        int ty = items[item].r.y - (RAIL_ROW - items[item].r.h) / 2 + 3;
        spring_set(&hl, ty);
        hl_alpha.target = 1024;
    } else {
        hl_alpha.target = 0;
    }
    bool app_open = item >= 0 && items[item].kind == DI_APP && items[item].running;
    dock_peek_hover(app_open ? items[item].app : NULL, item >= 0 ? items[item].r : (struct rect){0, 0, 0, 0},
                    kind == DOCK_RAIL);
    int nx = now_over ? x : -1;
    if (nx == hover_x && item == hover_item && gi == grid_hover)
        return;
    hover_x = nx;
    hover_item = item;
    grid_hover = gi;
    if (nx >= 0)
        mag_x = nx;
    layout();
}

void dock_changed(void)
{
    if (!started)
        return;
    build();
    if (hover_item >= count)
        hover_item = -1;
    layout();
}

void dock_start(void)
{
    glass = (struct glass){0};
    glass.z = Z_DOCK;
    kind = look_current()->dock;
    pins_look = -1;
    dnd.active = dnd.armed = false;
    hover_x = hover_item = pressed_item = grid_hover = grid_pressed = -1;
    spring_set(&grow, kind == DOCK_CORNER ? -900 : 0);
    spring_set(&slide, dock_off || (kind == DOCK_CENTER && autohide) ? 0 : 1024);
    grow.target = 0;
    spring_set(&hl, 0);
    spring_set(&hl_alpha, 0);
    for (int i = 0; i < MAX_ITEMS; i++)
        spring_set(&lift[i], 0);
    over = false;
    last_tick = 0;
    mag_x = -1;
    bounce_app = NULL;
    revealed = false;
    started = true;
    last_use = 0;
    spring_set(&doze, 0);
    build();
    layout();
    glass.frame = dock_rect;
    glass_register(&glass);
}

void dock_stop(void)
{
    if (!started)
        return;
    started = false;
    glass_unregister(&glass);
    wm_damage_z(zone, Z_DOCK);
}

static void get_apps(char *buf, size_t cap)
{
    pins_ready();
    size_t n = 0;
    buf[0] = 0;
    for (int i = 0; i < pin_count && n + 2 < cap; i++)
        n += (size_t)ksnprintf(buf + n, cap - n, "%s%s", i ? "|" : "", pins[i]);
}

static int set_apps(struct shell *sh, const char *value)
{
    UNUSED(sh);
    pins_ready();
    if (!strcmp(value, "default"))
        pins_default(look_current()->dock);
    else
        pins_parse(value, strlen(value));
    pins_save();
    if (started)
        rebuild_glide();
    return 0;
}

static void get_size(char *buf, size_t cap)
{
    str_copy(buf, base_size <= 40 ? "small" : base_size >= 64 ? "large" : "medium", cap);
}

static int set_size(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (!strcmp(value, "small"))
        base_size = 40;
    else if (!strcmp(value, "medium"))
        base_size = 52;
    else if (!strcmp(value, "large"))
        base_size = 64;
    else
        return E_INVAL;
    dock_changed();
    if (gui_active())
        wm_damage_all();
    return 0;
}

static const struct setting s_docksize = {"docksize", "small|medium|large", "size of the dock icons", get_size,
                                          set_size};
SETTING(s_docksize);

static void get_magnify(char *buf, size_t cap)
{
    str_copy(buf, magnify ? "on" : "off", cap);
}

static int set_magnify(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    magnify = !strcmp(value, "on");
    dock_changed();
    return 0;
}

static const struct setting s_magnify = {"magnify", "on|off", "enlarge dock icons under the pointer", get_magnify,
                                         set_magnify};
SETTING(s_magnify);

static void get_hide(char *buf, size_t cap)
{
    str_copy(buf, autohide ? "on" : "off", cap);
}

static void set_mode(bool hide, bool off)
{
    autohide = hide;
    dock_off = off;
    revealed = false;
    dock_changed();
    if (gui_active()) {
        wm_reflow();
        wm_damage_all();
    }
}

static int set_hide(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    set_mode(!strcmp(value, "on"), dock_off);
    return 0;
}

static void get_mode(char *buf, size_t cap)
{
    str_copy(buf, dock_off ? "off" : autohide ? "autohide" : "show", cap);
}

static int set_dock_mode(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (!strcmp(value, "show"))
        set_mode(false, false);
    else if (!strcmp(value, "autohide"))
        set_mode(true, false);
    else if (!strcmp(value, "off"))
        set_mode(autohide, true);
    else
        return E_INVAL;
    return 0;
}

static const struct setting s_dockhide = {"dockhide", "on|off", "hide the dock until the pointer reaches the bottom",
                                          get_hide, set_hide};
static const struct setting s_dockmode = {"dockmode", "show|autohide|off",
                                          "the Dock always shown, sliding away until the pointer reaches the bottom, "
                                          "or turned off",
                                          get_mode, set_dock_mode};
SETTING(s_dockhide);
SETTING(s_dockmode);

static void get_dots(char *buf, size_t cap)
{
    setting_flag_get(show_dots, buf, cap);
}

static int set_dots(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int err = setting_flag(value, &show_dots);
    if (gui_active())
        dock_redraw();
    return err;
}

static void get_bounce(char *buf, size_t cap)
{
    setting_flag_get(bounce, buf, cap);
}

static int set_bounce(struct shell *sh, const char *value)
{
    UNUSED(sh);
    return setting_flag(value, &bounce);
}

static const struct setting s_dots = {"dockdots", "on|off", "show a dot under apps that are open", get_dots, set_dots};
static const struct setting s_bounce = {"dockbounce", "on|off", "an app hops in the Dock while it opens", get_bounce,
                                        set_bounce};
SETTING(s_dots);
SETTING(s_bounce);

#ifdef __x86_64__
static void get_frost(char *buf, size_t cap)
{
    setting_flag_get(frost, buf, cap);
}

static int set_frost(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int err = setting_flag(value, &frost);
    if (gui_active())
        dock_redraw();
    return err;
}

static const struct setting s_frost = {"dockfrost", "on|off",
                                       "blur the screen around the Dock while the Assistant is open",
                                       get_frost, set_frost};
SETTING(s_frost);
#endif

static void get_sleep(char *buf, size_t cap)
{
    ksnprintf(buf, cap, "%d", sleep_after);
}

static int set_sleep(struct shell *sh, const char *value)
{
    UNUSED(sh);
    long v;
    if (!str_parse_long(value, &v) || v < 0 || v > 3600)
        return E_INVAL;
    sleep_after = (int)v;
    last_use = hal_ticks_ms();
    return 0;
}

static void get_halo(char *buf, size_t cap)
{
    setting_flag_get(halo, buf, cap);
}

static int set_halo(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int e = setting_flag(value, &halo);
    dock_redraw();
    return e;
}

static const struct setting s_sleep = {"docksleep", "0..3600", "seconds without use before the Dock fades to gray (0: never)",
                                       get_sleep, set_sleep};
static const struct setting s_halo = {"dockhalo", "on|off", "icons light the Dock glass in their colors", get_halo,
                                      set_halo};
SETTING(s_sleep);
SETTING(s_halo);

static void get_spot(char *buf, size_t cap)
{
    setting_flag_get(spot, buf, cap);
}

static int set_spot(struct shell *sh, const char *value)
{
    UNUSED(sh);
    int e = setting_flag(value, &spot);
    dock_redraw();
    return e;
}

static void get_fx(char *buf, size_t cap)
{
    str_copy(buf, fx_strength <= 60 ? "subtle" : fx_strength >= 160 ? "vivid" : "normal", cap);
}

static int set_fx(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (!strcmp(value, "subtle"))
        fx_strength = 60;
    else if (!strcmp(value, "normal"))
        fx_strength = 100;
    else if (!strcmp(value, "vivid"))
        fx_strength = 160;
    else
        return E_INVAL;
    dock_redraw();
    return 0;
}

static const struct setting s_spot = {"dockspot", "on|off", "a light on the Dock glass follows the pointer", get_spot,
                                      set_spot};
static const struct setting s_fx = {"dockfx", "subtle|normal|vivid", "how strong the Dock's light effects are",
                                    get_fx, set_fx};
SETTING(s_spot);
SETTING(s_fx);

static const struct setting s_dockapps = {"dockapps", "default|<app or /path>|...",
                                          "what the Dock of the current look holds, in order", get_apps, set_apps};
SETTING(s_dockapps);
