#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/module.h>
#include <synth/path.h>
#include <synth/picture.h>
#include <synth/shell.h>
#include <synth/store.h>
#include <synth/string.h>
#include <synth/users.h>
#include <synth/vfs.h>
#include <synth/winpath.h>

#include "internal.h"

#define SPOT_W 680
#define SPOT_BAR 58
#define ROW_H 40
#define MAX_RESULTS 9

enum result_kind {
    R_APP,
    R_FILE,
    R_RUN,
    R_CALC,
    R_SETTING,
    R_FOLDER,
    R_WEB,
    R_ACTION,
    R_STORE,
    R_COMMAND,
};

struct result {
    enum result_kind kind;
    const struct gui_app *app;
    char path[PATH_MAX_LEN];
    char label[80];
    char detail[96];
    enum icon_id icon;
};

struct spot {
    struct ui_state st;
    struct ui_text query;
    char last[256];
    struct result res[MAX_RESULTS];
    int count;
    int selected;
};

static struct window *spot_win, *launch_win;

static bool contains_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n)
        return false;
    for (const char *p = hay; *p; p++)
        if (!str_ncasecmp(p, needle, n))
            return true;
    return false;
}

struct app_search {
    struct spot *s;
};

static void match_app(const struct gui_app *app, void *ctx)
{
    struct spot *s = ctx;
    if (s->count >= MAX_RESULTS - 1 || !contains_ci(app->name, s->query.buf))
        return;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_APP, .app = app, .icon = app->icon};
    str_copy(r->label, app->name, sizeof(r->label));
    str_copy(r->detail, "Application", sizeof(r->detail));
}

#ifdef __x86_64__
/* an app of the App Store not on this computer yet (Notes, Mail...): Enter shows its page there */
static void match_store(struct spot *s)
{
    if (s->query.len < 2 || (!store_count() && store_load() <= 0))
        return;
    for (int i = 0; i < store_count() && s->count < MAX_RESULTS - 2; i++) {
        const struct store_app *a = store_app(i);
        if (!contains_ci(a->name, s->query.buf) || store_state(a) == STORE_INSTALLED)
            continue;
        bool shown = false;
        for (int k = 0; k < s->count; k++)
            shown |= s->res[k].kind == R_APP && !str_casecmp(s->res[k].label, a->name);
        if (shown)
            continue;
        struct result *r = &s->res[s->count++];
        *r = (struct result){.kind = R_STORE, .icon = ICON_STORE};
        str_copy(r->label, a->name, sizeof(r->label));
        str_copy(r->path, a->id, sizeof(r->path));
        str_copy(r->detail, "Get in App Store", sizeof(r->detail));
    }
}
/* A phrase that asks for a setting ("volume 30", "сделай яркость 70", "turn wifi off", "accent green")
   becomes the command it means; the result shows the command, and Return runs it. */
static bool any_of(const char *q, const char *words)
{
    char w[32];
    for (const char *p = words; *p;) {
        const char *bar = strchr(p, '|');
        size_t n = bar ? (size_t)(bar - p) : strlen(p);
        str_copy(w, p, MIN(n + 1, sizeof(w)));
        if (contains_ci(q, w))
            return true;
        p += n + (bar ? 1 : 0);
    }
    return false;
}

/* 1 for on, 0 for off, -1 when the phrase does not say */
static int on_off(const char *q)
{
    if (any_of(q, " off|выкл|отключ|disable|turn off|hide|скрой|убери"))
        return 0;
    if (any_of(q, " on|вкл|enable|turn on|show|покажи"))
        return 1;
    return -1;
}

static bool phrase_command(const char *q, char *cmd, size_t cap)
{
    long n = -1;
    for (const char *p = q; *p; p++)
        if (*p >= '0' && *p <= '9') {
            n = str_to_long(p, NULL, 10);
            break;
        }
    int sw = on_off(q);
    if (any_of(q, "unmute|включи звук|верни звук"))
        return ksnprintf(cmd, cap, "config mute off"), true;
    if (any_of(q, "mute|без звука|выключи звук|отключи звук"))
        return ksnprintf(cmd, cap, "config mute on"), true;
    if (n >= 0 && any_of(q, "volume|громкост|звук"))
        return ksnprintf(cmd, cap, "config volume %ld", MIN(n, 100)), true;
    if (n >= 0 && any_of(q, "brightness|яркост"))
        return ksnprintf(cmd, cap, "config brightness %ld", CLAMP(n, 10, 100)), true;
    if (sw >= 0 && any_of(q, "wifi|wi-fi|вайфай|вай-фай"))
        return ksnprintf(cmd, cap, "config wifi %s", sw ? "on" : "off"), true;
    if (sw >= 0 && any_of(q, "night shift|ночн"))
        return ksnprintf(cmd, cap, "config nightshift %s", sw ? "on" : "off"), true;
    if (sw >= 0 && any_of(q, "dock|док"))
        return ksnprintf(cmd, cap, "config dockhide %s", sw ? "off" : "on"), true;
    if (sw >= 0 && any_of(q, "seconds|секунд"))
        return ksnprintf(cmd, cap, "config clockseconds %s", sw ? "on" : "off"), true;
    if (sw >= 0 && any_of(q, "animation|анимац"))
        return ksnprintf(cmd, cap, "config animations %s", sw ? "on" : "off"), true;
    static const char *const colors[][2] = {
        {"blue|син|голуб", "blue"},     {"purple|фиолет", "purple"},
        {"pink|розов", "pink"},         {"red|красн", "red"},
        {"orange|оранж", "orange"},     {"yellow|жёлт|желт", "yellow"},
        {"green|зелён|зелен", "green"}, {"graphite|gray|grey|сер", "graphite"}};
    if (any_of(q, "accent|акцент|цвет"))
        for (size_t i = 0; i < ARRAY_SIZE(colors); i++)
            if (any_of(q, colors[i][0]))
                return ksnprintf(cmd, cap, "config accent %s", colors[i][1]), true;
    static const char *const walls[] = {"aurora",  "dunes",    "glacier", "saturn", "milkyway",
                                        "sunrise", "earthset", "halo",    "mono"};
    if (any_of(q, "wallpaper|обои"))
        for (size_t i = 0; i < ARRAY_SIZE(walls); i++)
            if (contains_ci(q, walls[i]))
                return ksnprintf(cmd, cap, "config wallpaper %s", walls[i]), true;
    int w, h;
    const char *x = strchr(q, 'x');
    if (any_of(q, "resolution|разрешение") && n > 0 && x && (h = (int)str_to_long(x + 1, NULL, 10)) > 0 &&
        (w = (int)n) > 0)
        return ksnprintf(cmd, cap, "config resolution %dx%d", w, h), true;
    return false;
}

static void workspace_hit(const char *name, void *ctx)
{
    struct spot *s = ctx;
    if (s->count >= MAX_RESULTS - 2 ||
        (!contains_ci(name, s->query.buf) && !contains_ci("workspace", s->query.buf)))
        return;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_COMMAND, .icon = ICON_FOLDER};
    ksnprintf(r->label, sizeof(r->label), "Workspace \"%s\"", name);
    ksnprintf(r->path, sizeof(r->path), "workspace open %s", name);
    str_copy(r->detail, "Opens its windows", sizeof(r->detail));
}

static void match_phrase(struct spot *s)
{
    if (s->query.len >= 3)
        session_workspaces(workspace_hit, s);
    const char *save = NULL;
    static const char *const saves[] = {"save workspace ", "сохрани проект ", "сохранить проект "};
    for (size_t i = 0; i < ARRAY_SIZE(saves) && !save; i++)
        if (!str_ncasecmp(s->query.buf, saves[i], strlen(saves[i])) && s->query.buf[strlen(saves[i])])
            save = s->query.buf + strlen(saves[i]);
    if (save && s->count < MAX_RESULTS - 2) {
        struct result *r = &s->res[s->count++];
        *r = (struct result){.kind = R_COMMAND, .icon = ICON_FOLDER};
        ksnprintf(r->label, sizeof(r->label), "workspace save %s", save);
        str_copy(r->path, r->label, sizeof(r->path));
        str_copy(r->detail, "Keeps the open windows under this name", sizeof(r->detail));
        return;
    }
    char cmd[96];
    if (s->query.len < 4 || s->count >= MAX_RESULTS - 2 || !phrase_command(s->query.buf, cmd, sizeof(cmd)))
        return;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_COMMAND, .icon = ICON_TERMINAL};
    str_copy(r->label, cmd, sizeof(r->label));
    str_copy(r->path, cmd, sizeof(r->path));
    str_copy(r->detail, "Command: Return runs it", sizeof(r->detail));
}
#endif

static enum icon_id file_icon(const char *name, bool dir)
{
    if (dir)
        return ICON_FOLDER;
    const char *ext = path_ext(name);
    if (ext && !str_casecmp(ext, ".exe"))
        return ICON_APP;
    if (picture_is_image(name))
        return ICON_IMAGE;
    if (ext && (!str_casecmp(ext, ".sh") || !str_casecmp(ext, ".bat")))
        return ICON_SCRIPT;
    if (ext && !str_casecmp(ext, ".com"))
        return ICON_DOS;
    return ICON_TEXT;
}

static void search_dir(struct spot *s, const char *dir, int depth)
{
    if (depth > 4 || s->count >= MAX_RESULTS - 1)
        return;
    struct vdir d;
    if (vfs_opendir(dir, &d) != 0)
        return;
    char subdirs[16][NAME_MAX_LEN];
    int nsub = 0;
    struct vfs_dirent ent;
    while (vfs_readdir(&d, &ent) == 0 && s->count < MAX_RESULTS - 1) {
        if (ent.name[0] == '.')
            continue;
        bool is_dir = ent.type == VN_DIR;
        if (contains_ci(ent.name, s->query.buf)) {
            struct result *r = &s->res[s->count++];
            *r = (struct result){.kind = R_FILE, .icon = file_icon(ent.name, is_dir)};
            path_join(dir, ent.name, r->path, sizeof(r->path));
            str_copy(r->label, ent.name, sizeof(r->label));
            str_copy(r->detail, dir, sizeof(r->detail));
        }
        if (is_dir && nsub < 16)
            str_copy(subdirs[nsub++], ent.name, NAME_MAX_LEN);
    }
    vfs_closedir(&d);
    for (int i = 0; i < nsub; i++) {
        char sub[PATH_MAX_LEN];
        path_join(dir, subdirs[i], sub, sizeof(sub));
        search_dir(s, sub, depth + 1);
    }
}

/* files whose text holds the words, from the search index the Reader module keeps */
static void content_hit(const char *path, void *ctx)
{
    struct spot *s = ctx;
    for (int i = 0; i < s->count; i++)
        if (s->res[i].kind == R_FILE && !strcmp(s->res[i].path, path))
            return;
    if (s->count >= MAX_RESULTS - 1)
        return;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_FILE, .icon = file_icon(path, false)};
    str_copy(r->path, path, sizeof(r->path));
    str_copy(r->label, path_basename(path), sizeof(r->label));
    ksnprintf(r->detail, sizeof(r->detail), "Contains \"%s\"", s->query.buf);
}

/* "12*(3+4)" and the like: the answer is the first result, Enter copies it. */
static void match_calc(struct spot *s)
{
    const char *q = s->query.buf;
    bool digit = false, op = false;
    for (const char *p = q; *p; p++) {
        if (*p >= '0' && *p <= '9')
            digit = true;
        else if (strchr("+-*/%()^&|<> ", *p))
            op |= *p != ' ' && *p != '(' && *p != ')';
        else
            return;
    }
    long v;
    char err[64];
    if (!digit || !op || calc_eval(NULL, q, &v, err, sizeof(err)) != 0)
        return;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_CALC, .icon = ICON_CALC};
    ksnprintf(r->label, sizeof(r->label), "= %ld", v);
    ksnprintf(r->path, sizeof(r->path), "%ld", v);
    str_copy(r->detail, "Calculator · Enter copies", sizeof(r->detail));
}

static void match_pane(const char *name, const char *key, void *ctx)
{
    struct spot *s = ctx;
    if (s->count >= MAX_RESULTS - 1 || (!contains_ci(name, s->query.buf) && !contains_ci(key, s->query.buf)))
        return;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_SETTING, .icon = ICON_SETTINGS};
    str_copy(r->label, name, sizeof(r->label));
    str_copy(r->path, key, sizeof(r->path));
    str_copy(r->detail, "System Settings", sizeof(r->detail));
}

/* A typed path, SynthOS or Windows style, opens in Files. */
static void match_path(struct spot *s)
{
    const char *q = s->query.buf;
    char path[PATH_MAX_LEN];
    bool win = ((q[0] | 32) >= 'a' && (q[0] | 32) <= 'z' && q[1] == ':');
    if (q[0] != '/' && q[0] != '~' && !win)
        return;
    int err = win ? winpath_to_vfs("/", q, path, sizeof(path)) : path_resolve(user_home(), q, path, sizeof(path));
    if (err || !vfs_exists(path))
        return;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_FOLDER, .icon = vfs_is_dir(path) ? ICON_FOLDER : ICON_FILE};
    str_copy(r->path, path, sizeof(r->path));
    ksnprintf(r->label, sizeof(r->label), "Open %s", q);
    str_copy(r->detail, vfs_is_dir(path) ? "Folder" : "File", sizeof(r->detail));
}

/* An address goes to the browser chosen in Settings; anything else can be searched on the web there. */
static bool looks_like_url(const char *q)
{
    if (strstr(q, "://"))
        return true;
    if (strchr(q, ' ') || q[0] == '/' || q[0] == '.')
        return false;
    const char *dot = strrchr(q, '.');
    if (!dot || dot == q)
        return false;
    int letters = 0;
    for (const char *p = dot + 1; *p && *p != '/' && *p != ':'; p++) {
        if (!((*p | 32) >= 'a' && (*p | 32) <= 'z'))
            return false;
        letters++;
    }
    return letters >= 2;
}

static void match_web(struct spot *s, bool url)
{
    const struct gui_app *b = gui_default_browser();
    if (!b || s->count >= MAX_RESULTS)
        return;
    const char *q = s->query.buf;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_WEB, .icon = ICON_BROWSER};
    if (url) {
        ksnprintf(r->path, sizeof(r->path), "%s%s", strstr(q, "://") ? "" : "https://", q);
        ksnprintf(r->label, sizeof(r->label), "Open %s", q);
    } else {
        size_t n = str_copy(r->path, "https://duckduckgo.com/?q=", sizeof(r->path));
        for (const char *c = q; *c && n + 4 < sizeof(r->path); c++) {
            unsigned char ch = (unsigned char)*c;
            if ((ch | 32) >= 'a' && (ch | 32) <= 'z' ? true : (ch >= '0' && ch <= '9') || strchr("-_.~", ch))
                r->path[n++] = (char)ch;
            else
                n += (size_t)ksnprintf(r->path + n, sizeof(r->path) - n, ch == ' ' ? "+" : "%%%02X", ch);
        }
        r->path[n] = 0;
        ksnprintf(r->label, sizeof(r->label), "Search the web for \"%s\"", q);
    }
    str_copy(r->detail, b->name, sizeof(r->detail));
}

/* things the system does, found by name: "shut", "dark", "trash"... */
static const struct {
    const char *name, *words;
    enum icon_id icon;
} actions[] = {
    {"Shut Down", "shut down power off turn off", ICON_POWER},
    {"Restart", "restart reboot", ICON_POWER},
    {"Lock Screen", "lock screen", ICON_USER},
    {"Dark Mode", "dark mode appearance night", ICON_SETTINGS},
    {"Light Mode", "light mode appearance day", ICON_SETTINGS},
    {"Empty Trash", "empty trash bin", ICON_TRASH},
    {"Take Screenshot", "screenshot screen capture", ICON_SCREENSHOT},
    {"Open Downloads", "downloads", ICON_FOLDER_DOWNLOADS},
    {"Focus for 25 Minutes", "focus concentrate pomodoro work", ICON_CLOCK},
    {"End Focus Session", "focus stop end", ICON_CLOCK},
    {"Undo Last Setting Change", "undo setting revert change", ICON_SETTINGS},
    {"Open Timeline", "timeline history recent activity rewind versions", ICON_TIMELINE},
};

static void match_actions(struct spot *s)
{
    for (int i = 0; i < (int)ARRAY_SIZE(actions) && s->count < MAX_RESULTS - 2; i++) {
        if (!contains_ci(actions[i].name, s->query.buf) && !contains_ci(actions[i].words, s->query.buf))
            continue;
        struct result *r = &s->res[s->count++];
        *r = (struct result){.kind = R_ACTION, .icon = actions[i].icon};
        str_copy(r->label, actions[i].name, sizeof(r->label));
        ksnprintf(r->path, sizeof(r->path), "%d", i);
        str_copy(r->detail, "Action", sizeof(r->detail));
    }
}

static void run_action(int i)
{
    switch (i) {
    case 0: shell_power_menu(false); break;
    case 1: shell_power_menu(true); break;
    case 2: gui_lock(); break;
    case 3: gui_setting("appearance", "dark"); break;
    case 4: gui_setting("appearance", "light"); break;
    case 5: dock_empty_trash(); break;
    case 6: gui_app_launch(gui_app_find("Screenshot"), NULL); break;
    case 7: {
        char path[PATH_MAX_LEN];
        path_join(user_home(), "Downloads", path, sizeof(path));
        gui_app_launch(gui_app_find("Files"), path);
        break;
    }
    case 8: focus_start(25, NULL); break;
    case 9: shell_exec(shell_current(), "focus stop"); break;
    case 10: {
        const char *name, *was, *now;
        uint32_t t;
        if (setting_history(0, &name, &was, &now, &t) == 0) {
            char text[128];
            ksnprintf(text, sizeof(text), "%s is %s again.", name, was);
            if (setting_undo(0) == 0)
                gui_notify("Setting undone", text);
        } else {
            gui_notify("Nothing to undo", "No setting was changed since the start.");
        }
        chrome_changed();
        break;
    }
    case 11: gui_app_launch(gui_app_find("Timeline"), NULL); break;
    }
}

static void update(struct spot *s)
{
    if (!strcmp(s->last, s->query.buf))
        return;
    str_copy(s->last, s->query.buf, sizeof(s->last));
    s->count = 0;
    s->selected = 0;
    if (!s->query.len)
        return;
    match_calc(s);
    match_path(s);
    bool url = looks_like_url(s->query.buf);
    if (url)
        match_web(s, true);
#ifdef __x86_64__
    match_phrase(s);
#endif
    if (s->query.len >= 3)
        match_actions(s);
    gui_app_foreach(match_app, s);
#ifdef __x86_64__
    match_store(s);
#endif
    if (s->query.len >= 2)
        settings_foreach_pane(match_pane, s);
    search_dir(s, "/home", 0);
    search_dir(s, "/apps", 0);
    search_dir(s, "/docs", 0);
    if (s->query.len >= 3 && !url && module_content_search)
        module_content_search(s->query.buf, content_hit, s);
    if (!url && s->count >= MAX_RESULTS - 1)
        s->count = MAX_RESULTS - 2;
    if (!url)
        match_web(s, false);
    if (s->count >= MAX_RESULTS)
        s->count = MAX_RESULTS - 1;
    struct result *r = &s->res[s->count++];
    *r = (struct result){.kind = R_RUN, .icon = ICON_TERMINAL};
    ksnprintf(r->label, sizeof(r->label), "Run \"%s\"", s->query.buf);
    str_copy(r->detail, "Terminal", sizeof(r->detail));
}

static int spot_height(struct spot *s)
{
    return SPOT_BAR + (s->count ? s->count * ROW_H + 14 : 0);
}

static void open_result(struct spot *s, int i)
{
    if (i < 0 || i >= s->count)
        return;
    struct result r = s->res[i];
    char query[256];
    str_copy(query, s->query.buf, sizeof(query));
    wm_destroy(spot_win);
    if (r.kind == R_APP)
        gui_app_launch(r.app, NULL);
    else if (r.kind == R_FILE)
        gui_open_file(r.path);
    else if (r.kind == R_CALC)
        gui_set_clipboard(r.path, strlen(r.path));
    else if (r.kind == R_SETTING)
        gui_app_launch(gui_app_find("System Settings"), r.path);
    else if (r.kind == R_FOLDER)
        vfs_is_dir(r.path) ? gui_app_launch(gui_app_find("Files"), r.path) : gui_open_file(r.path);
    else if (r.kind == R_WEB)
        gui_app_launch(gui_default_browser(), r.path);
    else if (r.kind == R_STORE)
        gui_app_launch(gui_app_find("App Store"), r.path);
    else if (r.kind == R_COMMAND) {
        char *out = NULL;
        int err = shell_capture(shell_current(), r.path, &out);
        gui_notify(err ? "The command failed" : "Done", out && *out ? out : r.path);
        kfree(out);
    } else if (r.kind == R_ACTION)
        run_action((int)str_to_long(r.path, NULL, 10));
    else
        gui_terminal_run(query);
}

static void spot_frame(struct ui *ui, void *data)
{
    struct spot *s = data;
    int W = ui->win->surface.w;
    if (ui->c) {
        gfx_clear(ui->c, (struct rect){0, 0, ui->c->w, ui->c->h}, 0);
        gfx_symbol(ui->c, 20, (SPOT_BAR - 24) / 2, SYM_SEARCH, 24, style.secondary);
        int ty = (SPOT_BAR - font_large.height) / 2;
        if (s->query.len) {
            gfx_text(ui->c, 58, ty, &font_large, s->query.buf, style.text);
            int caret = gfx_text_width_n(&font_large, s->query.buf, (size_t)s->query.cursor);
            gfx_fill(ui->c, (struct rect){58 + caret, ty + 4, 2, font_large.height - 8}, style.accent);
        } else {
            gfx_text(ui->c, 58, ty, &font_large, "Spotlight Search", style.tertiary);
            gfx_fill(ui->c, (struct rect){58, ty + 4, 2, font_large.height - 8}, style.accent);
        }
        if (s->count)
            gfx_fill(ui->c, (struct rect){0, SPOT_BAR, W, 1}, style.separator);
        for (int i = 0; i < s->count; i++) {
            struct rect row = {8, SPOT_BAR + 7 + i * ROW_H, W - 16, ROW_H};
            bool sel = i == s->selected;
            if (sel)
                gfx_round(ui->c, row, 8, style.accent);
            gfx_icon(ui->c, row.x + 10, row.y + 6, s->res[i].icon, 28);
            uint32_t ink = sel ? RGB(255, 255, 255) : style.text;
            gfx_text_box(ui->c, (struct rect){row.x + 50, row.y, row.w - 260, row.h}, &font_sans, s->res[i].label, ink,
                         ALIGN_LEFT);
            gfx_text_box(ui->c, (struct rect){row.x + row.w - 210, row.y, 200, row.h}, &font_sans, s->res[i].detail,
                         sel ? ALPHA(0xffffffffu, 200) : style.secondary, ALIGN_RIGHT);
        }
    }
    struct gui_event *e = ui->e;
    if (!e)
        return;
    if (e->type == EV_MOUSE_MOVE || e->type == EV_MOUSE_DOWN) {
        int i = e->y >= SPOT_BAR + 7 ? (e->y - SPOT_BAR - 7) / ROW_H : -1;
        if (i >= 0 && i < s->count && i != s->selected) {
            s->selected = i;
            ui->changed = true;
        }
        if (e->type == EV_MOUSE_DOWN) {
            ui->consumed = true;
            if (i >= 0 && i < s->count) {
                ui->win = NULL;
                open_result(s, i);
            }
        }
        return;
    }
    if (e->type != EV_KEY)
        return;
    int key = e->key, base = KEY_BASE(key);
    ui->consumed = true;
    if (base == KEY_ESC) {
        ui->win = NULL;
        wm_destroy(spot_win);
        return;
    }
    if (base == KEY_DOWN && s->count)
        s->selected = (s->selected + 1) % s->count;
    else if (base == KEY_UP && s->count)
        s->selected = (s->selected + s->count - 1) % s->count;
    else if (base == KEY_ENTER || key == '\r') {
        ui->win = NULL;
        open_result(s, s->selected);
        return;
    } else {
        ui_text_edit(&s->query, key);
    }
    update(s);
    int h = spot_height(s);
    if (h != ui->win->frame.h)
        wm_resize_client(ui->win, W, h);
}

static void spot_paint(struct window *w, struct canvas *c)
{
    struct spot *s = w->data;
    ui_run(w, &s->st, c, NULL, spot_frame, s);
}

static void spot_event(struct window *w, struct gui_event *e)
{
    struct spot *s = w->data;
    ui_run(w, &s->st, NULL, e, spot_frame, s);
}

static void spot_destroy(struct window *w)
{
    kfree(w->data);
    if (spot_win == w)
        spot_win = NULL;
}

static const struct window_ops spot_ops = {spot_paint, spot_event, NULL, spot_destroy};

void spotlight_toggle(void)
{
    if (spot_win) {
        wm_destroy(spot_win);
        return;
    }
    wm_close_popups();
    struct spot *s = kzalloc(sizeof(*s));
    if (!s)
        return;
    struct rect scr = wm_screen_rect(0);
    spot_win = wm_popup(scr.x + (scr.w - SPOT_W) / 2, scr.y + scr.h / 4, SPOT_W, SPOT_BAR, &spot_ops, s, NULL);
    if (!spot_win) {
        kfree(s);
        return;
    }
    spot_win->radius = 22;
}

#ifdef __x86_64__
/* Spotlight opened on a search already started elsewhere: the start menu hands its typing over */
void spotlight_search(const char *text)
{
    if (!spot_win)
        spotlight_toggle();
    if (!spot_win)
        return;
    struct spot *s = spot_win->data;
    ui_text_set(&s->query, text);
    update(s);
    wm_resize_client(spot_win, SPOT_W, spot_height(s));
    wm_invalidate(spot_win);
}
#endif

struct pad {
    struct ui_state st;
    struct ui_text filter;
    const struct gui_app *apps[256];
    int count;
    int hover;
    int scroll; /* pixels the grid is moved up, when there are more apps than fit */
#ifdef __x86_64__
    const struct gui_app *utils[48]; /* the Utilities folder, after the apps */
    int nutils;
    bool folder_open;
    int folder_hover;
#endif
};

#ifdef __x86_64__
#define PAD_CELLS(p) ((p)->count + ((p)->nutils > 0))
#else
#define PAD_CELLS(p) ((p)->count)
#endif

static void sorted_add(const struct gui_app **list, int *n, const struct gui_app *app)
{
    int i = (*n)++;
    while (i > 0 && strcmp(list[i - 1]->name, app->name) > 0) {
        list[i] = list[i - 1];
        i--;
    }
    list[i] = app;
}

static void collect_app(const struct gui_app *app, void *ctx)
{
    struct pad *p = ctx;
    if (p->count >= (int)ARRAY_SIZE(p->apps) || (p->filter.len && !contains_ci(app->name, p->filter.buf)))
        return;
#ifdef __x86_64__
    if (!p->filter.len && gui_app_is_utility(app)) {
        if (p->nutils < (int)ARRAY_SIZE(p->utils))
            sorted_add(p->utils, &p->nutils, app);
        return;
    }
#endif
    sorted_add(p->apps, &p->count, app);
}

static void pad_collect(struct pad *p)
{
    p->count = 0;
#ifdef __x86_64__
    p->nutils = 0;
    p->folder_open = false;
#endif
    gui_app_foreach(collect_app, p);
}

#define PAD_CELL_W 150
#define PAD_CELL_H 130
#define PAD_ICON 80

static int pad_columns(int W)
{
    return CLAMP((W - 160) / PAD_CELL_W, 3, 7);
}

static struct rect pad_cell(struct window *w, struct pad *p, int i)
{
    int W = w->surface.w, H = w->surface.h;
    int cols = pad_columns(W), rows = (PAD_CELLS(p) + cols - 1) / MAX(cols, 1);
    int gx = (W - cols * PAD_CELL_W) / 2, gy = MAX(110, (H - rows * PAD_CELL_H) / 2 - 20);
    p->scroll = CLAMP(p->scroll, 0, MAX(0, gy + rows * PAD_CELL_H + 40 - H));
    return (struct rect){gx + (i % cols) * PAD_CELL_W, gy + (i / cols) * PAD_CELL_H - p->scroll, PAD_CELL_W,
                         PAD_CELL_H};
}

#ifdef __x86_64__
static int folder_cols(struct window *w)
{
    return CLAMP((w->surface.w - 100) / PAD_CELL_W, 3, 6);
}

static struct rect folder_rect(struct window *w, struct pad *p)
{
    int cols = folder_cols(w), rows = (p->nutils + cols - 1) / cols;
    int fw = cols * PAD_CELL_W + 40, fh = rows * PAD_CELL_H + 70;
    return (struct rect){(w->surface.w - fw) / 2, MAX(20, (w->surface.h - fh) / 2), fw, fh};
}

static struct rect folder_cell(struct window *w, struct pad *p, int i)
{
    struct rect f = folder_rect(w, p);
    int cols = folder_cols(w);
    return (struct rect){f.x + 20 + (i % cols) * PAD_CELL_W, f.y + 56 + (i / cols) * PAD_CELL_H, PAD_CELL_W,
                         PAD_CELL_H};
}

static void pad_label(struct canvas *c, struct rect cell, const char *name)
{
    struct rect label = {cell.x, cell.y + PAD_ICON + 16, cell.w, 18};
    gfx_text_box(c, (struct rect){label.x + 1, label.y + 1, label.w, label.h}, &font_sans, name,
                 ALPHA(0, 140), ALIGN_CENTER);
    gfx_text_box(c, label, &font_sans, name, RGB(255, 255, 255), ALIGN_CENTER);
}

/* the folder's tile: its first nine apps, small, on frosted glass */
static void folder_tile(struct canvas *c, struct rect cell, struct pad *p, bool hot)
{
    int size = hot ? PAD_ICON + 6 : PAD_ICON;
    struct rect t = {cell.x + (cell.w - size) / 2, cell.y + 8 + (PAD_ICON - size) / 2, size, size};
    gfx_round(c, t, size / 4, ALPHA(0xffffffffu, 70));
    gfx_round_frame(c, t, size / 4, ALPHA(0xffffffffu, 90));
    int mini = (size - 16) / 3 - 4;
    for (int i = 0; i < MIN(p->nutils, 9); i++)
        gfx_icon(c, t.x + 8 + (i % 3) * (mini + 4) + 2, t.y + 8 + (i / 3) * (mini + 4) + 2, p->utils[i]->icon,
                 mini);
    pad_label(c, cell, "Utilities");
}

/* the open folder: its apps on a panel over the dimmed grid; a click outside closes it */
static void folder_frame(struct ui *ui, struct pad *p)
{
    struct window *w = ui->win;
    struct rect f = folder_rect(w, p);
    if (ui->c) {
        gfx_clear(ui->c, (struct rect){0, 0, ui->c->w, ui->c->h}, 0);
        gfx_round(ui->c, f, 28, ALPHA(RGB(24, 24, 28), 120));
        gfx_round_frame(ui->c, f, 28, ALPHA(0xffffffffu, 60));
        gfx_text_box(ui->c, (struct rect){f.x, f.y + 14, f.w, 28}, &font_large, "Utilities",
                     RGB(255, 255, 255), ALIGN_CENTER);
        for (int i = 0; i < p->nutils; i++) {
            struct rect cell = folder_cell(w, p, i);
            int size = i == p->folder_hover ? PAD_ICON + 6 : PAD_ICON;
            gfx_icon(ui->c, cell.x + (cell.w - size) / 2, cell.y + 8 + (PAD_ICON - size) / 2,
                     p->utils[i]->icon, size);
            pad_label(ui->c, cell, p->utils[i]->name);
        }
    }
    struct gui_event *e = ui->e;
    if (!e)
        return;
    int at = -1;
    for (int i = 0; i < p->nutils; i++) {
        struct rect cell = folder_cell(w, p, i);
        if (rect_contains(
                (struct rect){cell.x + (cell.w - PAD_ICON) / 2 - 10, cell.y, PAD_ICON + 20, PAD_ICON + 40},
                e->x, e->y))
            at = i;
    }
    if (e->type == EV_MOUSE_MOVE && at != p->folder_hover) {
        p->folder_hover = at;
        ui->changed = true;
    } else if (e->type == EV_MOUSE_DOWN) {
        ui->consumed = true;
        if (at >= 0) {
            const struct gui_app *app = p->utils[at];
            ui->win = NULL;
            wm_destroy(w);
            gui_app_launch(app, NULL);
        } else if (!rect_contains(f, e->x, e->y)) {
            p->folder_open = false;
            ui->changed = true;
        }
    } else if (e->type == EV_KEY) {
        ui->consumed = true;
        if (KEY_BASE(e->key) == KEY_ESC) {
            p->folder_open = false;
            ui->changed = true;
        }
    }
}
#endif

static void pad_frame(struct ui *ui, void *data)
{
    struct pad *p = data;
    struct window *w = ui->win;
    int W = w->surface.w;
    if (ui->c) {
        gfx_clear(ui->c, (struct rect){0, 0, ui->c->w, ui->c->h}, 0);
        struct rect field = {(W - 260) / 2, 48, 260, 30};
        gfx_round(ui->c, field, 15, ALPHA(0xffffffffu, 46));
        gfx_round_frame(ui->c, field, 15, ALPHA(0xffffffffu, 70));
        gfx_symbol(ui->c, field.x + 10, field.y + 7, SYM_SEARCH, 16, ALPHA(0xffffffffu, 200));
        gfx_text_box(ui->c, (struct rect){field.x + 32, field.y, field.w - 40, field.h}, &font_sans,
                     p->filter.len ? p->filter.buf : "Search", p->filter.len ? RGB(255, 255, 255) : ALPHA(0xffffffffu, 170),
                     ALIGN_LEFT);
        for (int i = 0; i < p->count; i++) {
            struct rect cell = pad_cell(w, p, i);
            if (cell.y < 90) /* scrolled under the search field */
                continue;
            int size = i == p->hover ? PAD_ICON + 6 : PAD_ICON;
            gfx_icon(ui->c, cell.x + (cell.w - size) / 2, cell.y + 8 + (PAD_ICON - size) / 2, p->apps[i]->icon, size);
            struct rect label = {cell.x, cell.y + PAD_ICON + 16, cell.w, 18};
            gfx_text_box(ui->c, (struct rect){label.x + 1, label.y + 1, label.w, label.h}, &font_sans, p->apps[i]->name,
                         ALPHA(0, 140), ALIGN_CENTER);
            gfx_text_box(ui->c, label, &font_sans, p->apps[i]->name, RGB(255, 255, 255), ALIGN_CENTER);
        }
#ifdef __x86_64__
        if (p->nutils) {
            struct rect cell = pad_cell(w, p, p->count);
            if (cell.y >= 90)
                folder_tile(ui->c, cell, p, p->hover == p->count);
        }
#endif
    }
#ifdef __x86_64__
    if (p->folder_open) {
        folder_frame(ui, p);
        return;
    }
#endif
    struct gui_event *e = ui->e;
    if (!e)
        return;
    int at = -1;
    for (int i = 0; i < PAD_CELLS(p); i++) {
        struct rect cell = pad_cell(w, p, i);
        if (cell.y < 90)
            continue;
        struct rect hit = {cell.x + (cell.w - PAD_ICON) / 2 - 10, cell.y, PAD_ICON + 20, PAD_ICON + 40};
        if (rect_contains(hit, e->x, e->y))
            at = i;
    }
    if (e->type == EV_MOUSE_MOVE && at != p->hover) {
        p->hover = at;
        ui->changed = true;
#ifdef __x86_64__
    } else if (e->type == EV_WHEEL && e->wheel) {
        ui->consumed = true;
        p->scroll += e->wheel * PAD_CELL_H / 2;
        if (p->count)
            pad_cell(w, p, 0);
        ui->changed = true;
#endif
    } else if (e->type == EV_MOUSE_DOWN) {
        ui->consumed = true;
#ifdef __x86_64__
        if (at == p->count) {
            p->folder_open = true;
            p->folder_hover = -1;
            ui->changed = true;
            return;
        }
#endif
        const struct gui_app *app = at >= 0 ? p->apps[at] : NULL;
        ui->win = NULL;
        wm_destroy(w);
        if (app)
            gui_app_launch(app, NULL);
    } else if (e->type == EV_KEY) {
        ui->consumed = true;
        int base = KEY_BASE(e->key);
        if (base == KEY_ESC || e->key == KEY_SUPER) {
            ui->win = NULL;
            wm_destroy(w);
            return;
        }
        if ((base == KEY_ENTER || e->key == '\r') && p->count) {
            const struct gui_app *app = p->apps[0];
            ui->win = NULL;
            wm_destroy(w);
            gui_app_launch(app, NULL);
            return;
        }
        ui_text_edit(&p->filter, e->key);
        pad_collect(p);
        p->hover = -1;
        p->scroll = 0;
    }
}

static void pad_paint(struct window *w, struct canvas *c)
{
    struct pad *p = w->data;
    ui_run(w, &p->st, c, NULL, pad_frame, p);
}

static void pad_event(struct window *w, struct gui_event *e)
{
    struct pad *p = w->data;
    ui_run(w, &p->st, NULL, e, pad_frame, p);
}

static void pad_destroy(struct window *w)
{
    kfree(w->data);
    if (launch_win == w)
        launch_win = NULL;
}

static const struct window_ops pad_ops = {pad_paint, pad_event, NULL, pad_destroy};

void launchpad_toggle(void)
{
    if (launch_win) {
        wm_destroy(launch_win);
        return;
    }
    wm_close_popups();
    struct pad *p = kzalloc(sizeof(*p));
    if (!p)
        return;
    p->hover = -1;
    pad_collect(p);
    struct rect s = wm_screen_rect(0);
    launch_win = wm_popup(s.x, s.y, s.w, s.h, &pad_ops, p, NULL);
    if (!launch_win) {
        kfree(p);
        return;
    }
    launch_win->flags |= WIN_OVERLAY | WIN_NOSHADOW;
    launch_win->radius = 0;
    wm_move(launch_win, s.x, s.y);
}
