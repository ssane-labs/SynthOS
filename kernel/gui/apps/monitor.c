#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vfs.h>

#include "../internal.h"

#define SAMPLES 90
#define TAB_COUNT 3

struct monitor {
    struct ui_state st;
    int tab;
    uint32_t used[SAMPLES];
    int count;
    struct ui_list tasks;
    struct window *task_list[32];
    int task_count;
    char log[4096];
};

static void sample(struct monitor *m)
{
    struct heap_stats hs;
    heap_get_stats(&hs);
    if (m->count == SAMPLES) {
        memmove(m->used, m->used + 1, sizeof(m->used[0]) * (SAMPLES - 1));
        m->count--;
    }
    m->used[m->count++] = (uint32_t)hs.used;
}

static void bar(struct canvas *c, struct rect r, uint32_t permille, uint32_t color)
{
    gfx_round(c, r, r.h / 2, style.dark ? RGB(70, 70, 74) : RGB(226, 226, 230));
    gfx_round(c, (struct rect){r.x, r.y, MAX(r.h, (int)(r.w * (int)MIN(permille, 1000u) / 1000)), r.h}, r.h / 2, color);
}

static void draw_graph(struct canvas *c, struct rect r, struct monitor *m, uint64_t total)
{
    gfx_round(c, r, 10, style.group);
    gfx_round_frame(c, r, 10, style.separator);
    for (int i = 1; i < 4; i++)
        gfx_fill(c, (struct rect){r.x, r.y + r.h * i / 4, r.w, 1}, ALPHA(style.border, 120));
    uint64_t top = total / 16;
    for (int i = 0; i < m->count; i++)
        top = MAX(top, (uint64_t)m->used[i] * 4 / 3);
    top = MIN(MAX(top, 1), total ? total : top);
    char size[16];
    fmt_size(size, sizeof(size), top);
    gfx_text_box(c, (struct rect){r.x + r.w - 88, r.y + 4, 80, 16}, &font_sans, size, style.muted, ALIGN_RIGHT);
    if (m->count < 2)
        return;
    struct canvas in = *c;
    in.clip = rect_intersect(c->clip, rect_inset(r, 2));
    int step = MAX(1, (r.w - 4) / (SAMPLES - 1));
    int x0 = r.x + r.w - 3 - (m->count - 1) * step;
    int h = r.h - 6, base = r.y + r.h - 3;
    for (int i = 0; i < m->count; i++) {
        int x = x0 + i * step;
        int y = base - (int)((uint64_t)m->used[i] * (uint64_t)h / top);
        if (i) {
            int px = x - step;
            int py = base - (int)((uint64_t)m->used[i - 1] * (uint64_t)h / top);
            for (int k = 0; k < step; k++) {
                int yy = py + (y - py) * k / step;
                gfx_fill(&in, (struct rect){px + k, yy, 1, base - yy}, ALPHA(style.accent, 60));
            }
            gfx_thick_line(&in, px, py, x, y, 2, style.accent);
        }
    }
}

static void draw_task(struct canvas *c, struct rect row, int index, bool sel, void *ctx)
{
    struct monitor *m = ctx;
    struct window *w = m->task_list[index];
    if (!wm_window_alive(w))
        return;
    gfx_icon(c, row.x + 14, row.y + (row.h - 16) / 2, w->icon, 16);
    gfx_text_box(c, (struct rect){row.x + 38, row.y, row.w - 160, row.h}, &font_sans, w->title, ui_row_text(sel), ALIGN_LEFT);
    char size[32];
    fmt_size(size, sizeof(size), (uint64_t)w->surface.w * (uint64_t)w->surface.h * 4);
    gfx_text_box(c, (struct rect){row.x + row.w - 130, row.y, 110, row.h}, &font_sans, size,
                 sel && ui_row_text(sel) != style.text ? ALPHA(0xffffffffu, 200) : style.secondary, ALIGN_RIGHT);
}

static void refresh_tasks(struct monitor *m)
{
    m->task_count = wm_window_list(m->task_list, 32);
    m->tasks.count = m->task_count;
    if (m->tasks.selected >= m->task_count)
        m->tasks.selected = m->task_count - 1;
}

static void performance(struct ui *ui, struct monitor *m, struct rect area)
{
    struct heap_stats hs;
    heap_get_stats(&hs);
    char used[16], total[16], peak[16], line[96];
    fmt_size(used, sizeof(used), hs.used);
    fmt_size(total, sizeof(total), hs.total);
    fmt_size(peak, sizeof(peak), hs.peak);
    int x = area.x + 16, y = area.y + 12;
    ui_label(ui, (struct rect){x, y, area.w - 32, 26}, "Memory", &font_title, style.text, ALIGN_LEFT);
    ksnprintf(line, sizeof(line), "%s of %s in use   ·   peak %s   ·   %u blocks", used, total, peak, (unsigned)hs.blocks);
    ui_label(ui, (struct rect){x, y + 28, area.w - 32, 20}, line, &font_sans, style.muted, ALIGN_LEFT);
    if (ui->c)
        draw_graph(ui->c, (struct rect){x, y + 54, area.w - 32, 120}, m, hs.total);
    y += 190;
    ui_label(ui, (struct rect){x, y, area.w - 32, 26}, "Processor", &font_title, style.text, ALIGN_LEFT);
    uint64_t up = hal_ticks_ms() / 1000;
    ksnprintf(line, sizeof(line), "%s   ·   %s   ·   up %uh %02um %02us", hal_machine(), hal_arch(),
              (unsigned)(up / 3600), (unsigned)(up / 60 % 60), (unsigned)(up % 60));
    ui_label(ui, (struct rect){x, y + 28, area.w - 32, 20}, line, &font_sans, style.muted, ALIGN_LEFT);
    y += 64;
    ui_label(ui, (struct rect){x, y, area.w - 32, 26}, "Storage", &font_title, style.text, ALIGN_LEFT);
    y += 32;
    for (struct mount *mt = vfs_mounts(); mt && y < area.y + area.h - 30; mt = mt->next) {
        uint64_t t = 0, f = 0;
        if (!mt->fs->statfs || mt->fs->statfs(mt->root, &t, &f) != 0 || !t)
            continue;
        char ts[16], fs[16];
        fmt_size(ts, sizeof(ts), t);
        fmt_size(fs, sizeof(fs), f);
        ksnprintf(line, sizeof(line), "%s  (%s)   %s free of %s", mt->path, mt->fs->name, fs, ts);
        ui_label(ui, (struct rect){x, y, area.w - 32, 20}, line, &font_sans, style.text, ALIGN_LEFT);
        if (ui->c)
            bar(ui->c, (struct rect){x, y + 22, area.w - 32, 8}, (uint32_t)((t - f) * 1000 / t), style.accent2);
        y += 40;
    }
}

static void tasks(struct ui *ui, struct monitor *m, struct rect area)
{
    refresh_tasks(m);
    m->tasks.row_h = 28;
    struct rect list = {area.x + 12, area.y + 12, area.w - 24, area.h - 70};
    int r = ui_list(ui, list, &m->tasks, draw_task, m);
    struct window *sel = m->tasks.selected >= 0 && m->tasks.selected < m->task_count ? m->task_list[m->tasks.selected] : NULL;
    if (r == LIST_ACTIVATE && sel)
        wm_show(sel);
    if (ui_button(ui, (struct rect){area.x + area.w - 132, area.y + area.h - 44, 120, 28}, "Quit") && sel &&
        sel != ui->win)
        wm_close(sel);
#ifdef __x86_64__
    /* a program that does not answer: its process ends (a Windows program), or its window goes (the system's)
     */
    if (ui_button(ui, (struct rect){area.x + area.w - 264, area.y + area.h - 44, 120, 28}, "Force Quit") &&
        sel && sel != ui->win) {
#if CONFIG_WIN32
        if (!w32_force_quit(sel))
#endif
            wm_destroy(sel);
    }
    if (ui_button(ui, (struct rect){area.x + area.w - 396, area.y + area.h - 44, 120, 28}, "Show") && sel)
        wm_show(sel);
#else
    if (ui_button(ui, (struct rect){area.x + area.w - 264, area.y + area.h - 44, 120, 28}, "Show") && sel)
        wm_show(sel);
#endif
}

static void log_tab(struct ui *ui, struct monitor *m, struct rect area)
{
    if (!ui->c)
        return;
    log_snapshot(m->log, sizeof(m->log));
    gfx_round(ui->c, rect_inset(area, 10), 10, style.dark ? RGB(22, 22, 24) : RGB(248, 248, 250));
    int lines = 0;
    for (const char *p = m->log; *p; p++)
        lines += *p == '\n';
    int visible = (area.h - 30) / (font_mono.height + 1);
    const char *p = m->log;
    for (int skip = lines - visible; skip > 0 && *p; p++)
        if (*p == '\n')
            skip--;
    int y = area.y + 16;
    struct canvas inner = *ui->c;
    inner.clip = rect_intersect(ui->c->clip, rect_inset(area, 12));
    while (*p) {
        const char *end = strchr(p, '\n');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        gfx_text_n(&inner, area.x + 20, y, &font_mono, p, n, style.text);
        y += font_mono.height + 1;
        p += n + (end ? 1 : 0);
    }
}

static const char *const tab_names[TAB_COUNT] = {"Performance", "Windows", "Kernel Log"};

static const struct menu_item view_items[] = {
    {"Performance", KEY_COMMAND(0), NULL},
    {"Windows", KEY_COMMAND(1), NULL},
    {"Kernel Log", KEY_COMMAND(2), NULL},
};

static const struct app_menu menus[] = {{"View", view_items, ARRAY_SIZE(view_items)}};

#define SIDE 200

static void open_tool(const char *name)
{
    const struct gui_app *app = gui_app_find(name);
    if (app)
        gui_app_launch(app, NULL);
}

static void frame(struct ui *ui, void *data)
{
    struct monitor *m = data;
    int W = ui->win->surface.w, H = ui->win->surface.h;
    int tab = -1;
    if (ui->e && ui->e->type == EV_KEY)
        for (int i = 0; i < TAB_COUNT; i++)
            if (ui->e->key == KEY_COMMAND(i)) {
                tab = i;
                ui->consumed = true;
            }
    if (ui->c) {
        gfx_clear(ui->c, (struct rect){SIDE, 0, W - SIDE, H}, style.content);
        gfx_fill(ui->c, (struct rect){SIDE, TOOLBAR_HEIGHT - 1, W - SIDE, 1}, style.separator);
    }
    ui_sidebar_panel(ui, SIDE, H, style.window);
    static const enum symbol_id syms[TAB_COUNT] = {SYM_CHIP, SYM_WINDOW, SYM_DOC};
    ui_sidebar_header(ui, (struct rect){22, 46, SIDE - 32, 20}, "Monitor");
    for (int i = 0; i < TAB_COUNT; i++)
        if (ui_sidebar_item(ui, (struct rect){14, 68 + i * 30, SIDE - 26, 28}, syms[i], tab_names[i], m->tab == i))
            tab = i;
    static const char *const tools[] = {"Console", "System Information", "Disk Utility", "Network Utility"};
    static const enum symbol_id tool_syms[] = {SYM_TERMINAL, SYM_INFO, SYM_DISK, SYM_NETWORK};
    int y = 68 + TAB_COUNT * 30 + 10;
    ui_sidebar_header(ui, (struct rect){22, y, SIDE - 32, 20}, "More Tools");
    for (int i = 0; i < (int)ARRAY_SIZE(tools); i++)
        if (gui_app_find(tools[i]) &&
            ui_sidebar_item(ui, (struct rect){14, y + 22 + i * 30, SIDE - 26, 28}, tool_syms[i], tools[i], false))
            open_tool(tools[i]);
    if (tab >= 0 && tab != m->tab) {
        m->tab = tab;
        app_state_set_number("monitor", "tab", tab);
    }
    ui_label(ui, (struct rect){SIDE + 18, 0, W - SIDE - 80, TOOLBAR_HEIGHT}, tab_names[m->tab], &font_bold, style.text,
             ALIGN_LEFT);
    struct rect area = {SIDE + 1, TOOLBAR_HEIGHT, W - SIDE - 1, H - TOOLBAR_HEIGHT};
    if (m->tab == 0)
        performance(ui, m, area);
    else if (m->tab == 1)
        tasks(ui, m, area);
    else
        log_tab(ui, m, area);
    if (ui->e && ui->e->type == EV_TIMER)
        sample(m);
}

static void paint(struct window *w, struct canvas *c)
{
    struct monitor *m = w->data;
    ui_run(w, &m->st, c, NULL, frame, m);
}

static void event(struct window *w, struct gui_event *e)
{
    struct monitor *m = w->data;
    ui_run(w, &m->st, NULL, e, frame, m);
}

static void destroy(struct window *w)
{
    kfree(w->data);
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    struct monitor *m = kzalloc(sizeof(*m));
    if (!m)
        return;
    m->tasks.selected = -1;
    sample(m);
    m->tab = (int)CLAMP(app_state_number("monitor", "tab", 0), 0, TAB_COUNT - 1);
    if (arg && !strcmp(arg, "windows"))
        m->tab = 1;
    struct window *w = wm_open("System Monitor", ICON_MONITOR, 820, 560, &ops, m,
                               WIN_RESIZABLE | WIN_FULLSIZE | WIN_GLASS | WIN_NOTITLE);
    if (!w) {
        kfree(m);
        return;
    }
    w->toolbar_h = TOOLBAR_HEIGHT;
    w->min_w = 640;
    w->min_h = 420;
    wm_set_menus(w, menus, ARRAY_SIZE(menus));
    wm_set_timer(w, 1000);
}

static const struct gui_app monitor_app = {"System Monitor", "Memory, storage, windows and kernel log",
                                           ICON_MONITOR, launch, NULL, NULL};
GUI_APP(monitor_app);
