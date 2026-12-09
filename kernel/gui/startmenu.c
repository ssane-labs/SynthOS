#include <synth/error.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/timeline.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "internal.h"

/* The Windows key's menu: it flows out of the menu bar over the blurred screen. A search field on top; the
   apps on pages one turns with the wheel, the arrows or the dots; on the right the files opened last, the
   Assistant, Settings and the power button. The "winmenu" setting chooses it or the full-screen Launchpad.
   64-bit only, as drawer.c. */
#ifdef __x86_64__

#define MENU_W 760
#define MENU_H 470
#define COLS 5
#define ROWS 3
#define PER_PAGE (COLS * ROWS)
#define CELL_W 92
#define CELL_H 104
#define ICON 56
#define SIDE_W 232
#define RECENTS 5
#define SLIDE_MS 320

struct menu {
    struct ui_text filter;
    const struct gui_app *apps[96];
    int count, page, from_page, hover;
    uint64_t slid;
    char recent_name[RECENTS][64], recent_path[RECENTS][PATH_MAX_LEN];
    int recents;
};

static struct drawer *menu_drawer;
static bool use_launchpad;

static bool has_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (!str_ncasecmp(hay, needle, n))
            return true;
    return !n;
}

static void collect(const struct gui_app *app, void *ctx)
{
    struct menu *m = ctx;
    if (m->count >= (int)ARRAY_SIZE(m->apps) || !has_ci(app->name, m->filter.buf))
        return;
    /* the tools come after the other apps, unless they are searched for */
    bool tool = !m->filter.len && gui_app_is_utility(app);
    int i = m->count++;
    while (i > 0 && (!m->filter.len && gui_app_is_utility(m->apps[i - 1]) != tool
                         ? !tool
                         : str_casecmp(m->apps[i - 1]->name, app->name) > 0)) {
        m->apps[i] = m->apps[i - 1];
        i--;
    }
    m->apps[i] = app;
}

static void refill(struct menu *m)
{
    m->count = 0;
    gui_app_foreach(collect, m);
    m->page = m->from_page = 0;
    m->hover = -1;
}

/* the files opened or saved last, newest first, from the timeline */
static void load_recents(struct menu *m)
{
    char *data;
    size_t len;
    if (vfs_read_all(TIMELINE_FILE, &data, &len) != 0)
        return;
    for (size_t end = len; end > 0 && m->recents < RECENTS;) {
        size_t start = end - 1;
        while (start > 0 && data[start - 1] != '\n')
            start--;
        char line[PATH_MAX_LEN + 128];
        str_copy(line, data + start, MIN(end - start + 1, sizeof(line)));
        end = start;
        char *f[4] = {line, NULL, NULL, NULL};
        for (int i = 1; i < 4; i++) {
            char *tab = strchr(f[i - 1], '\t');
            if (!tab)
                break;
            *tab = 0;
            f[i] = tab + 1;
        }
        if (!f[3] || (f[1][0] != 'f' && f[1][0] != 's'))
            continue;
        char *nl = strchr(f[3], '\n');
        if (nl)
            *nl = 0;
        bool seen = false;
        for (int i = 0; i < m->recents; i++)
            seen |= !strcmp(m->recent_path[i], f[3]);
        if (seen || !vfs_exists(f[3]))
            continue;
        str_copy(m->recent_name[m->recents], f[2], sizeof(m->recent_name[0]));
        str_copy(m->recent_path[m->recents], f[3], sizeof(m->recent_path[0]));
        m->recents++;
    }
    kfree(data);
}

static int pages(const struct menu *m)
{
    return MAX(1, (m->count + PER_PAGE - 1) / PER_PAGE);
}

/* ---- layout, in the panel's rectangle ---- */

static struct rect search_rect(struct rect r)
{
    return (struct rect){r.x + 24, r.y + 20, r.w - SIDE_W - 48, 34};
}

static struct rect grid_rect(struct rect r)
{
    return (struct rect){r.x + 24, r.y + 70, COLS * CELL_W, ROWS * CELL_H};
}

static struct rect cell_rect(struct rect r, int slot)
{
    struct rect g = grid_rect(r);
    int gap = (r.w - SIDE_W - 48 - COLS * CELL_W) / 2;
    return (struct rect){g.x + gap + (slot % COLS) * CELL_W, g.y + (slot / COLS) * CELL_H, CELL_W, CELL_H};
}

static struct rect dot_rect(struct rect r, const struct menu *m, int i)
{
    int n = pages(m), w = n * 18;
    int x = r.x + 24 + (r.w - SIDE_W - 48 - w) / 2;
    return (struct rect){x + i * 18, r.y + r.h - 34, 18, 18};
}

static struct rect side_rect(struct rect r)
{
    return (struct rect){r.x + r.w - SIDE_W - 14, r.y + 14, SIDE_W, r.h - 28};
}

static struct rect recent_rect(struct rect r, int i)
{
    struct rect s = side_rect(r);
    return (struct rect){s.x + 8, s.y + 40 + i * 36, s.w - 16, 34};
}

enum { HIT_AI = 200, HIT_SETTINGS, HIT_POWER, HIT_RECENT = 300, HIT_DOT = 400 };

static struct rect button_rect(struct rect r, int which)
{
    struct rect s = side_rect(r);
    if (which == HIT_AI)
        return (struct rect){s.x + 8, s.y + s.h - 104, s.w - 16, 40};
    int w = (s.w - 24) / 2;
    return (struct rect){s.x + 8 + (which == HIT_POWER ? w + 8 : 0), s.y + s.h - 54, w, 40};
}

static int hit(struct menu *m, struct rect r, int x, int y)
{
    for (int i = 0; i < PER_PAGE; i++) {
        int at = m->page * PER_PAGE + i;
        if (at < m->count && rect_contains(cell_rect(r, i), x, y))
            return at;
    }
    for (int i = 0; i < m->recents; i++)
        if (rect_contains(recent_rect(r, i), x, y))
            return HIT_RECENT + i;
    for (int which = HIT_AI; which <= HIT_POWER; which++)
        if ((which != HIT_AI || assistant()) && rect_contains(button_rect(r, which), x, y))
            return which;
    for (int i = 0; i < pages(m) && pages(m) > 1; i++)
        if (rect_contains(dot_rect(r, m, i), x, y))
            return HIT_DOT + i;
    return -1;
}

/* ---- painting ---- */

static void draw_app(struct canvas *c, struct rect cell, const struct gui_app *app, bool hot)
{
    uint32_t ink = style.dark ? 0xffffffffu : RGB(28, 28, 30) | 0xff000000u;
    if (hot)
        gfx_round(c, rect_inset(cell, 2), 16, style.dark ? ALPHA(0xffffffffu, 30) : ALPHA(0, 18));
    int x = cell.x + (cell.w - ICON) / 2, y = cell.y + 10;
    if (app->picture && app->picture->px)
        gfx_scale(c, (struct rect){x, y, ICON, ICON}, app->picture, 255);
    else
        gfx_icon(c, x, y, app->icon, ICON);
    gfx_text_box(c, (struct rect){cell.x + 4, y + ICON + 8, cell.w - 8, 18}, &font_small, app->name, ink,
                 ALIGN_CENTER);
}

static void menu_paint(struct drawer *d, struct canvas *c, struct rect r)
{
    struct menu *m = drawer_data(d);
    uint32_t ink = style.dark ? 0xffffffffu : RGB(28, 28, 30) | 0xff000000u;
    uint32_t dim = style.dark ? ALPHA(0xffffffffu, 150) : ALPHA(0, 130);
    uint32_t well = style.dark ? ALPHA(0xffffffffu, 18) : ALPHA(0, 12);
    /* the search field */
    struct rect f = search_rect(r);
    gfx_round(c, f, 17, well);
    gfx_symbol(c, f.x + 12, f.y + 9, SYM_SEARCH, 16, dim);
    gfx_text_box(c, (struct rect){f.x + 38, f.y, f.w - 48, f.h}, &font_sans, "Spotlight Search", dim,
                 ALIGN_LEFT);
    /* the apps: the page slides in from the side it is turned to */
    struct rect g = grid_rect(r);
    struct canvas grid = *c;
    grid.clip = rect_intersect(c->clip, (struct rect){r.x + 12, g.y - 4, r.w - SIDE_W - 36, g.h + 8});
    int k = ease_out(anim_progress(m->slid, SLIDE_MS));
    int span = r.w - SIDE_W - 24, dir = m->page > m->from_page ? 1 : -1;
    for (int pass = 0; pass < 2; pass++) {
        int page = pass ? m->page : m->from_page;
        if (!pass && (k >= 1024 || page == m->page))
            continue;
        int shift = pass ? dir * span * (1024 - k) / 1024 : -dir * span * k / 1024;
        for (int i = 0; i < PER_PAGE; i++) {
            int at = page * PER_PAGE + i;
            if (at >= m->count)
                break;
            struct rect cell = cell_rect(r, i);
            cell.x += shift;
            draw_app(&grid, cell, m->apps[at], at == m->hover && pass);
        }
    }
    if (!m->count)
        gfx_text_box(c, g, &font_sans, "No apps found", dim, ALIGN_CENTER);
    for (int i = 0; i < pages(m) && pages(m) > 1; i++) {
        struct rect dot = dot_rect(r, m, i);
        gfx_round(c, (struct rect){dot.x + 5, dot.y + 5, 8, 8}, 4, i == m->page ? ink : dim & 0x60ffffffu);
    }
    /* the side: recent files, the Assistant, Settings, the power button */
    struct rect s = side_rect(r);
    gfx_round(c, s, 20, well);
    gfx_text_box(c, (struct rect){s.x + 16, s.y + 10, s.w - 32, 22}, &font_bold, "Recent", ink, ALIGN_LEFT);
    if (!m->recents)
        gfx_text_box(c, (struct rect){s.x + 16, s.y + 40, s.w - 32, 22}, &font_small,
                     "Files you open show here", dim, ALIGN_LEFT);
    for (int i = 0; i < m->recents; i++) {
        struct rect row = recent_rect(r, i);
        if (m->hover == HIT_RECENT + i)
            gfx_round(c, row, 10, style.dark ? ALPHA(0xffffffffu, 30) : ALPHA(0, 18));
        gfx_symbol(c, row.x + 8, row.y + 9, SYM_DOC, 16, dim);
        gfx_text_box(c, (struct rect){row.x + 32, row.y, row.w - 40, row.h}, &font_sans, m->recent_name[i],
                     ink, ALIGN_LEFT);
    }
    static const char *const labels[] = {"Ask AI", "Settings", "Power"};
    static const enum symbol_id syms[] = {SYM_SPARKLE, SYM_GEAR, SYM_POWER};
    for (int which = HIT_AI; which <= HIT_POWER; which++) {
        if (which == HIT_AI && !assistant())
            continue;
        struct rect b = button_rect(r, which);
        gfx_round(c, b, 12, m->hover == which ? (style.dark ? ALPHA(0xffffffffu, 44) : ALPHA(0, 30)) : well);
        gfx_symbol(c, b.x + 12, b.y + 12, syms[which - HIT_AI], 16, ink);
        gfx_text_box(c, (struct rect){b.x + 36, b.y, b.w - 40, b.h}, &font_sans, labels[which - HIT_AI], ink,
                     ALIGN_LEFT);
    }
}

/* ---- input ---- */

static void turn(struct drawer *d, struct menu *m, int page)
{
    page = CLAMP(page, 0, pages(m) - 1);
    if (page == m->page)
        return;
    m->from_page = m->page;
    m->page = page;
    m->slid = hal_ticks_ms();
    wm_invalidate(drawer_window(d));
}

static void pick(struct drawer *d, struct menu *m, int at)
{
    if (at >= HIT_DOT) {
        turn(d, m, at - HIT_DOT);
        return;
    }
    drawer_close(d);
    if (at >= 0 && at < m->count)
        gui_app_launch(m->apps[at], NULL);
    else if (at >= HIT_RECENT && at < HIT_RECENT + m->recents)
        gui_open_file(m->recent_path[at - HIT_RECENT]);
    else if (at == HIT_AI)
        assistant_toggle();
    else if (at == HIT_SETTINGS)
        gui_app_launch(gui_app_find("System Settings"), NULL);
    else if (at == HIT_POWER)
        shell_power_menu(false);
}

static void menu_event(struct drawer *d, struct gui_event *e, struct rect r)
{
    struct menu *m = drawer_data(d);
    if (e->type == EV_MOUSE_MOVE) {
        int at = hit(m, r, e->x, e->y);
        if (at != m->hover) {
            m->hover = at;
            wm_invalidate(drawer_window(d));
        }
    } else if (e->type == EV_MOUSE_DOWN) {
        if (rect_contains(search_rect(r), e->x, e->y)) {
            drawer_close(d);
            spotlight_search("");
            return;
        }
        int at = hit(m, r, e->x, e->y);
        if (at >= 0)
            pick(d, m, at);
    } else if (e->type == EV_WHEEL && e->wheel) {
        if (anim_progress(m->slid, SLIDE_MS) >= 1024)
            turn(d, m, m->page + (e->wheel > 0 ? 1 : -1));
    } else if (e->type == EV_KEY) {
        int base = KEY_BASE(e->key);
        if (e->key == KEY_SUPER) {
            drawer_close(d);
        } else if (base == KEY_ENTER || e->key == '\r') {
            if (m->count)
                pick(d, m, m->page * PER_PAGE);
        } else if (base == KEY_RIGHT || base == KEY_PGDN) {
            turn(d, m, m->page + 1);
        } else if (base == KEY_LEFT || base == KEY_PGUP) {
            turn(d, m, m->page - 1);
        } else if (ui_text_edit(&m->filter, e->key) && m->filter.len) {
            /* typing searches with Spotlight itself, the one search of the system */
            char q[sizeof(m->filter.buf)];
            str_copy(q, m->filter.buf, sizeof(q));
            ui_text_set(&m->filter, "");
            drawer_close(d);
            spotlight_search(q);
        }
    }
}

static bool menu_tick(struct drawer *d)
{
    struct menu *m = drawer_data(d);
    return m->slid && hal_ticks_ms() - m->slid < SLIDE_MS + 20;
}

static void menu_closed(struct drawer *d)
{
    kfree(drawer_data(d));
    if (menu_drawer == d)
        menu_drawer = NULL;
}

void start_menu_toggle(void)
{
    if (use_launchpad) {
        launchpad_toggle();
        return;
    }
    if (menu_drawer) {
        drawer_close(menu_drawer);
        return;
    }
    wm_close_popups();
    struct menu *m = kzalloc(sizeof(*m));
    if (!m)
        return;
    refill(m);
    load_recents(m);
    struct rect s = wm_screen_rect(0);
    struct drawer_spec spec = {.from = DRAWER_MENUBAR,
                               .w = MIN(MENU_W, s.w - 40),
                               .h = MENU_H,
                               .modal = true,
                               .paint = menu_paint,
                               .event = menu_event,
                               .tick = menu_tick,
                               .closed = menu_closed,
                               .data = m};
    menu_drawer = drawer_open(&spec);
    if (!menu_drawer)
        kfree(m);
}

static void get_winmenu(char *buf, size_t cap)
{
    str_copy(buf, use_launchpad ? "launchpad" : "start", cap);
}

static int set_winmenu(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "start") && strcmp(value, "launchpad"))
        return E_INVAL;
    use_launchpad = !strcmp(value, "launchpad");
    return 0;
}

static const struct setting s_winmenu = {
    "winmenu", "start|launchpad",
    "the Windows key opens the menu with search and recent files (start) or "
    "all apps on the whole screen (launchpad)",
    get_winmenu, set_winmenu};
SETTING(s_winmenu);

#endif
