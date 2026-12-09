#include <synth/command.h>
#include <synth/config.h>
#include <synth/hal.h>
#include <synth/input.h>
#include <synth/module.h>
#include <synth/net.h>
#include <synth/vfs.h>

#include "systool.h"

/* System Information: an overview of this computer, then the hardware, storage, network and software reports of
   the shell commands, each searchable and refreshable. */

struct page {
    enum symbol_id sym;
    const char *label, *header, *command;
};

static const struct page pages[] = {
    {SYM_LOGO, "Overview", "This Computer", NULL},
    {SYM_CHIP, "Slowdowns", "Diagnostics", "diagnose"},
    {SYM_MEMORY, "Memory", "Hardware", "mem"},
    {SYM_DISPLAY, "Displays", NULL, "displays"},
    {SYM_VOLUME, "Sound", NULL, "sound"},
    {SYM_USB, "USB", NULL, "lsusb"},
    {SYM_SNAP, "Thunderbolt & Docks", NULL, "thunderbolt"},
    {SYM_DISK, "Volumes", "Storage", "df"},
    {SYM_FOLDER, "Mounts", NULL, "mount"},
    {SYM_CHIP, "Disks & Partitions", NULL, "part"},
    {SYM_NETWORK, "Interfaces", "Network", "ifconfig"},
    {SYM_LOCK, "Certificates", NULL, "certs"},
    {SYM_APPS, "Program Formats", "Software", "formats"},
    {SYM_USERS, "Users", NULL, "users"},
    {SYM_GEAR, "Settings", NULL, "config"},
};
#define PAGES ((int)ARRAY_SIZE(pages))

struct sysinfo {
    struct ui_state st;
    struct ui_text find;
    struct tool_text view;
    int page;
};

static struct window *open_win;
static int go_page = -1; /* set by a button on the overview */

static void reload(struct sysinfo *s)
{
    if (pages[s->page].command)
        tool_text_set(&s->view, tool_run(pages[s->page].command));
    s->view.scroll = 0;
}

static void card(struct ui *ui, struct rect r, enum symbol_id sym, const char *title, const char *value,
                 const char *detail, int permille)
{
    if (ui->c) {
        gfx_round(ui->c, r, 12, style.group);
        gfx_round_frame(ui->c, r, 12, style.separator);
        gfx_symbol(ui->c, r.x + 16, r.y + 16, sym, 16, style.accent);
    }
    ui_label(ui, (struct rect){r.x + 42, r.y + 12, r.w - 54, 22}, title, &font_small, style.secondary, ALIGN_LEFT);
    ui_label(ui, (struct rect){r.x + 16, r.y + 38, r.w - 32, 26}, value, &font_bold, style.text, ALIGN_LEFT);
    ui_label(ui, (struct rect){r.x + 16, r.y + 62, r.w - 32, 18}, detail, &font_small, style.tertiary, ALIGN_LEFT);
    if (permille >= 0 && ui->c) {
        struct rect bar = {r.x + 16, r.y + r.h - 18, r.w - 32, 6};
        gfx_round(ui->c, bar, 3, style.dark ? RGB(70, 70, 76) : RGB(222, 222, 228));
        gfx_round(ui->c, (struct rect){bar.x, bar.y, MAX(6, bar.w * MIN(permille, 1000) / 1000), 6}, 3,
                  permille > 850 ? RGB(255, 105, 97) : style.accent);
    }
}

static void overview(struct ui *ui, struct rect area)
{
    int x = area.x + 28, w = area.w - 56, y = area.y + 24;
    if (ui->c)
        gfx_icon(ui->c, x, y, ICON_LOGO, 72);
    char line[96];
    ksnprintf(line, sizeof(line), "%s %s", SYNTH_NAME, SYNTH_VERSION);
    ui_label(ui, (struct rect){x + 92, y + 4, w - 92, 32}, line, &font_title, style.text, ALIGN_LEFT);
    ksnprintf(line, sizeof(line), "\"%s\"  -  %s kernel", SYNTH_CODENAME, hal_arch());
    ui_label(ui, (struct rect){x + 92, y + 38, w - 92, 20}, line, &font_sans, style.secondary, ALIGN_LEFT);
    y += 100;
    int cols = w >= 600 ? 3 : 2, gap = 14, cw = (w - (cols - 1) * gap) / cols, ch = 104;
    struct rect cell[6];
    for (int i = 0; i < 6; i++)
        cell[i] = (struct rect){x + (i % cols) * (cw + gap), y + (i / cols) * (ch + gap), cw, ch};
    char value[64], detail[96];
    int cpus = hal_cpu_count();
    ksnprintf(detail, sizeof(detail), "%d processor%s  -  %s", cpus, cpus == 1 ? "" : "s", hal_arch());
    card(ui, cell[0], SYM_CHIP, "Processor", hal_machine(), detail, -1);
    struct heap_stats hs;
    heap_get_stats(&hs);
    char used[16], total[16];
    fmt_size(used, sizeof(used), hs.used);
    fmt_size(total, sizeof(total), hs.total);
    ksnprintf(value, sizeof(value), "%s", total);
    ksnprintf(detail, sizeof(detail), "%s in use", used);
    card(ui, cell[1], SYM_MEMORY, "Memory", value, detail, hs.total ? (int)(hs.used * 1000 / hs.total) : 0);
    uint64_t t_all = 0, f_all = 0;
    int volumes = 0;
    for (struct mount *mt = vfs_mounts(); mt; mt = mt->next) {
        uint64_t t = 0, f = 0;
        if (mt->fs->statfs && mt->fs->statfs(mt->root, &t, &f) == 0 && t && strcmp(mt->fs->name, "ramfs") &&
            strcmp(mt->fs->name, "devfs")) {
            t_all += t, f_all += f;
            volumes++;
        }
    }
    fmt_size(total, sizeof(total), t_all);
    fmt_size(used, sizeof(used), f_all);
    ksnprintf(detail, sizeof(detail), "%s free on %d volume%s", used, volumes, volumes == 1 ? "" : "s");
    card(ui, cell[2], SYM_DISK, "Storage", volumes ? total : "None", detail,
         t_all ? (int)((t_all - f_all) * 1000 / t_all) : -1);
    struct rect screen = wm_screen_rect(0);
    ksnprintf(value, sizeof(value), "%d x %d", screen.w, screen.h);
    card(ui, cell[3], SYM_DISPLAY, "Display", value, "the main display", -1);
    uint64_t up = hal_ticks_ms() / 1000;
    if (up >= 86400)
        ksnprintf(value, sizeof(value), "%ud %uh %um", (unsigned)(up / 86400), (unsigned)(up / 3600 % 24),
                  (unsigned)(up / 60 % 60));
    else
        ksnprintf(value, sizeof(value), "%uh %02um %02us", (unsigned)(up / 3600), (unsigned)(up / 60 % 60),
                  (unsigned)(up % 60));
    struct rtc_time t;
    time_local(&t);
    ksnprintf(detail, sizeof(detail), "%s, %d %s %d", time_weekday_name(time_weekday(&t)), t.day,
              time_month_name(t.month), t.year);
    card(ui, cell[4], SYM_CLOCK, "Up Time", value, detail, -1);
    struct window *list[64];
    int windows = wm_window_list(list, 64);
    ksnprintf(value, sizeof(value), "%d window%s open", windows, windows == 1 ? "" : "s");
    card(ui, cell[5], SYM_WINDOW, "Desktop", value, "Console shows the kernel log", -1);
    int by = y + (6 / cols) * (ch + gap) + 6;
    if (ui_button(ui, (struct rect){x, by, 130, 28}, "Open Console"))
        tool_launch("Console", NULL);
    if (ui_button(ui, (struct rect){x + 140, by, 150, 28}, "Activity Monitor"))
        tool_launch("System Monitor", NULL);
    if (ui_button(ui, (struct rect){x + 300, by, 120, 28}, "Disk Utility"))
        tool_launch("Disk Utility", NULL);
    if (ui_button(ui, (struct rect){x + 430, by, 140, 28}, "Why Is It Slow?"))
        go_page = 1;
}

static void frame(struct ui *ui, void *data)
{
    struct sysinfo *s = data;
    int W = ui->win->surface.w, H = ui->win->surface.h;
    struct tool_item items[PAGES];
    for (int i = 0; i < PAGES; i++)
        items[i] = (struct tool_item){pages[i].sym, pages[i].label, pages[i].header};
    if (tool_sidebar(ui, H, items, PAGES, &s->page)) {
        ui_text_set(&s->find, "");
        app_state_set_number("sysinfo", "page", s->page);
        reload(s);
    }
    const struct page *p = &pages[s->page];
    char sub[64] = "";
    if (p->command)
        ksnprintf(sub, sizeof(sub), "from the '%s' command", p->command);
    struct rect area = tool_page(ui, W, H, p->label, sub);
    if (ui->e && ui->e->type == EV_TIMER)
        ui->consumed = true;
    if (!p->command) {
        overview(ui, area);
        if (go_page >= 0) {
            s->page = go_page;
            go_page = -1;
            reload(s);
            wm_invalidate(ui->win);
        }
        return;
    }
    if (ui_symbol_button(ui, (struct rect){W - 76, 12, 28, 28}, SYM_RESTART, false))
        reload(s);
    ui_search(ui, (struct rect){W - 266, 12, 180, 28}, &s->find, "Search");
    tool_text_view(ui, rect_inset(area, 12), &s->view, s->find.buf);
}

static void paint(struct window *w, struct canvas *c)
{
    struct sysinfo *s = w->data;
    ui_run(w, &s->st, c, NULL, frame, s);
}

static void event(struct window *w, struct gui_event *e)
{
    struct sysinfo *s = w->data;
    ui_run(w, &s->st, NULL, e, frame, s);
}

static void destroy(struct window *w)
{
    struct sysinfo *s = w->data;
    if (open_win == w)
        open_win = NULL;
    kfree(s->view.text);
    kfree(s);
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    if (open_win && wm_window_alive(open_win)) {
        wm_show(open_win);
        return;
    }
    struct sysinfo *s = kzalloc(sizeof(*s));
    if (!s)
        return;
    s->page = (int)CLAMP(app_state_number("sysinfo", "page", 0), 0, PAGES - 1);
    for (int i = 0; arg && i < PAGES; i++)
        if (!str_casecmp(arg, pages[i].label) || (pages[i].command && !str_casecmp(arg, pages[i].command)))
            s->page = i;
    reload(s);
    open_win = tool_open("System Information", ICON_SYSINFO, 860, 580, &ops, s);
    if (!open_win) {
        kfree(s->view.text);
        kfree(s);
        return;
    }
    wm_set_timer(open_win, 1000);
}

/* diagnose: looks for the usual reasons the computer feels slow and says what to do about each */
static int verdicts[3];

static void finding(struct shell *sh, int level, const char *area, const char *fmt, ...)
{
    static const char *const tag[] = {"OK     ", "Check  ", "Problem"};
    static const enum theme_role role[] = {ROLE_OK, ROLE_WARN, ROLE_ERROR};
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    verdicts[level]++;
    sh_role(sh, role[level]);
    sh_puts(sh, tag[level]);
    sh_reset(sh);
    sh_printf(sh, "  %-11s %s\n", area, text);
}

static uint32_t cpu_speed(void)
{
    uint64_t end = hal_ticks_ms() + 200;
    uint32_t x = 2463534242u, rounds = 0;
    while (hal_ticks_ms() < end) {
        for (int i = 0; i < 10000; i++) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
        }
        rounds++;
    }
    return rounds * 5 * 10000 / 1000000 + (x & 0); /* million steps a second */
}

static bool setting_is(const char *name, const char *value)
{
    const struct setting *st = setting_find(name);
    char buf[64] = "";
    if (st && st->get)
        st->get(buf, sizeof(buf));
    return !strcmp(buf, value);
}

COMMAND(diagnose, "slow", "system", "diagnose",
        "look for what makes the computer slow (memory, disk space, open windows, Windows programs, startup "
        "items, "
        "the processor, the display) and say what to do")
{
    UNUSED(argc);
    UNUSED(argv);
    memset(verdicts, 0, sizeof(verdicts));
    struct heap_stats hs;
    heap_get_stats(&hs);
    unsigned pct = hs.total ? (unsigned)(hs.used * 100 / hs.total) : 0;
    size_t free_mb = hs.free >> 20;
    if (pct >= 90)
        finding(sh, 2, "Memory", "%u%% in use, %u MB free. Close programs you do not need or add memory.",
                pct, (unsigned)free_mb);
    else if (pct >= 75)
        finding(sh, 1, "Memory", "%u%% in use, %u MB free. Closing unused windows frees it.", pct,
                (unsigned)free_mb);
    else
        finding(sh, 0, "Memory", "%u%% in use, %u MB free.", pct, (unsigned)free_mb);
    if (hs.total && hs.largest_free < hs.free / 8 && hs.free > (32u << 20))
        finding(sh, 1, "Memory", "free memory is in small pieces; restarting the computer joins it again.");

    uint64_t disk = 0;
    if (vfs_free_space("/home", &disk) == 0) {
        unsigned mb = (unsigned)(disk >> 20);
        if (mb < 200)
            finding(sh, 2, "Disk", "only %u MB free. Empty the Trash and open Storage to remove large files.",
                    mb);
        else if (mb < 1024)
            finding(sh, 1, "Disk", "%u MB free. Programs slow down when the disk is nearly full.", mb);
        else
            finding(sh, 0, "Disk", "%u.%u GB free.", mb / 1024, mb % 1024 * 10 / 1024);
    }

    struct window *list[64];
    int windows = wm_window_list(list, 64);
    if (windows > 15)
        finding(sh, 1, "Windows", "%d windows open. Each one takes memory and time to draw; close some.",
                windows);
    else
        finding(sh, 0, "Windows", "%d window%s open.", windows, windows == 1 ? "" : "s");

    char *ps = NULL;
    int programs = 0, threads = 0;
    shell_capture(sh, "w32ps 2>&1", &ps);
    for (const char *l = ps; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : "") {
        if (str_starts(l, "pid "))
            programs++;
        else if (str_starts(l, "  tid "))
            threads++;
    }
    kfree(ps);
    if (programs > 4)
        finding(sh, 1, "Programs",
                "%d Windows programs are running (%d threads). Quit the ones you do not use "
                "(the 'w32ps' command lists them).",
                programs, threads);
    else
        finding(sh, 0, "Programs", "%d Windows program%s running.", programs, programs == 1 ? "" : "s");

    char(*items)[AUTOSTART_LEN] = kmalloc(sizeof(*items) * AUTOSTART_MAX);
    int starting = items ? autostart_items(items, AUTOSTART_MAX) : 0;
    kfree(items);
    if (starting > 5)
        finding(sh, 1, "Startup",
                "%d programs start at login. Remove some under Open at Login in Settings "
                "('autostart list').",
                starting);
    else
        finding(sh, 0, "Startup", "%d item%s start%s at login.", starting, starting == 1 ? "" : "s",
                starting == 1 ? "s" : "");

    struct net_socket_info *socks = kmalloc(sizeof(*socks) * NET_MAX_SOCKETS);
    int open_socks = socks ? net_sockets(socks, NET_MAX_SOCKETS) : 0;
    kfree(socks);
    if (open_socks >= NET_MAX_SOCKETS * 3 / 4)
        finding(sh, 2, "Network",
                "%d of %d connections are taken; new ones fail. Quit the program holding them "
                "('netstat' shows them).",
                open_socks, NET_MAX_SOCKETS);
    else
        finding(sh, 0, "Network", "%d of %d connections in use.", open_socks, NET_MAX_SOCKETS);

    uint32_t slow, lag = input_lag_take(&slow);
    if (lag >= 500 || slow > 10)
        finding(sh, 2, "Response",
                "the desktop waited up to %u ms (%u waits over 100 ms). Something worked too long "
                "without a break: 'prof -s start', then 'prof stop', shows what.",
                lag, slow);
    else if (lag >= 150)
        finding(sh, 1, "Response", "the desktop waited up to %u ms once since the last check.", lag);
    else
        finding(sh, 0, "Response", "the desktop answers quickly (longest wait %u ms).", lag);

    uint32_t speed = cpu_speed();
    bool anim = setting_is("animations", "on");
    if (speed < 60)
        finding(sh, 1, "Processor", "slow (%u M steps/s)%s", speed,
                anim ? ". Turn off animations: 'config animations off'." : "; animations are already off.");
    else
        finding(sh, 0, "Processor", "%u M steps/s, %d core%s.", speed, hal_cpu_count(),
                hal_cpu_count() == 1 ? "" : "s");

    int sw = 0, shh = 0;
    wm_screen_size(&sw, &shh);
    if ((long)sw * shh > 2560L * 1600 && speed < 400)
        finding(sh, 1, "Display", "%dx%d is drawn by the processor; a lower resolution draws faster.", sw,
                shh);
    else if (sw)
        finding(sh, 0, "Display", "%dx%d.", sw, shh);

    sh_puts(sh, "\n");
    if (verdicts[2])
        sh_printf(sh, "%d problem%s found: start with the lines marked Problem.\n", verdicts[2],
                  verdicts[2] == 1 ? "" : "s");
    else if (verdicts[1])
        sh_printf(sh, "Nothing serious; %d thing%s worth a look.\n", verdicts[1],
                  verdicts[1] == 1 ? "" : "s");
    else
        sh_puts(sh, "Nothing found that would slow this computer down.\n");
    return 0;
}

static const struct command *const commands[] = {&cmddef_diagnose};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL,
                                      NULL};

static const struct gui_app sysinfo_app = {
    .name = "System Information", .description = "Hardware, storage, network and software of this computer",
    .icon = ICON_SYSINFO, .launch = launch};
GUI_APP_FULL(&sysinfo_app, NULL, &ext);
