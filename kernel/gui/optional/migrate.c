#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/module.h>
#include <synth/path.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "systool.h"

/* Migration Assistant: finds the Windows user folders on the other disks (C:\Users\<name> mounted at
   /mnt/<disk>) and copies the chosen ones — Desktop, Documents, Downloads, Pictures, Music, Videos — into the
   same folders here, a piece at a time so the desktop keeps going. Chrome and Edge bookmarks become a
   bookmark file Obscura imports, and the Windows wallpaper becomes the wallpaper. Files that are already here
   are left alone. */

#define MAX_SOURCES 8
#define MAX_TODO 512
#define CHUNK 65536

static const char *const folders[] = {"Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos"};
#define NFOLDERS 6

struct source {
    char root[PATH_MAX_LEN]; /* /mnt/hdbp1/Users/anna */
    char label[96];
};

static struct {
    bool running, cancel;
    char *todo[MAX_TODO]; /* "from\tto" pairs still to do */
    int ntodo;
    struct file *src, *dst;
    char *buf;
    int files, skipped, failed;
    uint64_t bytes;
    char current[NAME_MAX_LEN];
    char status[160];
} job;

static struct source sources[MAX_SOURCES];
static int nsources;

static bool skip_name(const char *n)
{
    static const char *const junk[] = {"desktop.ini", "thumbs.db", "My Music",
                                       "My Pictures", "My Videos", "$RECYCLE.BIN"};
    if (n[0] == '.' || n[0] == '~')
        return true;
    for (size_t i = 0; i < ARRAY_SIZE(junk); i++)
        if (!str_casecmp(n, junk[i]))
            return true;
    return false;
}

static int scan(void)
{
    static const char *const not_users[] = {"Public", "Default", "Default User", "All Users", "defaultuser0"};
    nsources = 0;
    for (struct mount *m = vfs_mounts(); m && nsources < MAX_SOURCES; m = m->next) {
        if (strncmp(m->path, "/mnt/", 5))
            continue;
        char users[PATH_MAX_LEN];
        ksnprintf(users, sizeof(users), "%s/Users", m->path);
        struct vdir d;
        if (vfs_opendir(users, &d) != 0)
            continue;
        struct vfs_dirent e;
        while (vfs_readdir(&d, &e) == 0 && nsources < MAX_SOURCES) {
            bool skip = e.type != VN_DIR || e.name[0] == '.';
            for (size_t i = 0; i < ARRAY_SIZE(not_users) && !skip; i++)
                skip = !str_casecmp(e.name, not_users[i]);
            if (skip)
                continue;
            struct source *s = &sources[nsources];
            ksnprintf(s->root, sizeof(s->root), "%s/%s", users, e.name);
            char probe[PATH_MAX_LEN];
            ksnprintf(probe, sizeof(probe), "%s/Documents", s->root);
            bool docs = vfs_is_dir(probe);
            ksnprintf(probe, sizeof(probe), "%s/Desktop", s->root);
            if (!docs && !vfs_is_dir(probe))
                continue;
            ksnprintf(s->label, sizeof(s->label), "%s on %s", e.name, m->path + 5);
            nsources++;
        }
        vfs_closedir(&d);
    }
    return nsources;
}

static bool push(const char *from, const char *to)
{
    if (job.ntodo >= MAX_TODO)
        return false;
    size_t n = strlen(from) + strlen(to) + 2;
    char *p = kmalloc(n);
    if (!p)
        return false;
    ksnprintf(p, n, "%s\t%s", from, to);
    job.todo[job.ntodo++] = p;
    return true;
}

static void close_files(void)
{
    if (job.src)
        vfs_close(job.src);
    if (job.dst)
        vfs_close(job.dst);
    job.src = job.dst = NULL;
}

static void job_end(const char *why)
{
    close_files();
    while (job.ntodo)
        kfree(job.todo[--job.ntodo]);
    kfree(job.buf);
    job.buf = NULL;
    job.running = false;
    char size[24];
    fmt_size(size, sizeof(size), job.bytes);
    ksnprintf(job.status, sizeof(job.status), "%s: %d files (%s) copied, %d already here%s", why, job.files,
              size, job.skipped, job.failed ? ", some could not be read" : "");
    if (gui_active())
        gui_notify("Migration Assistant", job.status);
}

/* one directory entry or one file opened; false when there is nothing left */
static int start_item(char *item)
{
    char *tab = strchr(item, '\t');
    if (!tab)
        return 0;
    *tab = 0;
    const char *from = item, *to = tab + 1;
    if (vfs_is_dir(from)) {
        vfs_mkdirs(to);
        struct vdir d;
        if (vfs_opendir(from, &d) != 0)
            return E_IO;
        struct vfs_dirent e;
        while (vfs_readdir(&d, &e) == 0) {
            if (skip_name(e.name))
                continue;
            char a[PATH_MAX_LEN], b[PATH_MAX_LEN];
            ksnprintf(a, sizeof(a), "%s/%s", from, e.name);
            ksnprintf(b, sizeof(b), "%s/%s", to, e.name);
            if (!push(a, b))
                job.failed++;
        }
        vfs_closedir(&d);
        return 0;
    }
    if (vfs_exists(to)) {
        job.skipped++;
        return 0;
    }
    str_copy(job.current, path_basename(from), sizeof(job.current));
    if (vfs_open(from, VFS_READ, &job.src) != 0)
        return E_IO;
    int err = vfs_open(to, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &job.dst);
    if (err)
        close_files();
    return err;
}

static bool job_step(uint64_t deadline)
{
    while (job.running && hal_ticks_ms() < deadline) {
        if (job.cancel) {
            job_end("Stopped");
            return false;
        }
        if (job.src) {
            long n = vfs_read(job.src, job.buf, CHUNK);
            if (n > 0) {
                if (vfs_write(job.dst, job.buf, (size_t)n) != n) {
                    job_end("The disk is full");
                    return false;
                }
                job.bytes += (uint64_t)n;
            } else {
                close_files();
                if (n < 0)
                    job.failed++;
                else
                    job.files++;
            }
        } else if (job.ntodo) {
            char *item = job.todo[--job.ntodo];
            if (start_item(item))
                job.failed++;
            kfree(item);
        } else {
            job_end("Done");
            return false;
        }
    }
    return job.running;
}

/* a JSON string value at p (after its opening quote), unescaped into out; returns the end */
static const char *json_string(const char *p, char *out, size_t cap)
{
    size_t n = 0;
    for (; *p && *p != '"'; p++) {
        char c = *p;
        if (c == '\\' && p[1]) {
            c = *++p;
            if (c == 'u') { /* a \uXXXX outside ASCII becomes '?' */
                long v = 0;
                for (int i = 0; i < 4 && p[1]; i++, p++)
                    v = v * 16 + (p[1] <= '9' ? p[1] - '0' : (p[1] | 32) - 'a' + 10);
                c = v < 128 ? (char)v : '?';
            } else if (c == 'n' || c == 't') {
                c = ' ';
            }
        }
        if (n + 1 < cap)
            out[n++] = c;
    }
    out[n] = 0;
    return p;
}

static void html_escaped(char *out, size_t cap, size_t *len, const char *s)
{
    for (; *s && *len + 8 < cap; s++) {
        const char *rep = *s == '&'   ? "&amp;"
                          : *s == '<' ? "&lt;"
                          : *s == '>' ? "&gt;"
                          : *s == '"' ? "&quot;"
                                      : NULL;
        if (rep)
            *len += (size_t)ksnprintf(out + *len, cap - *len, "%s", rep);
        else
            out[(*len)++] = *s;
    }
    out[*len] = 0;
}

/* Chrome and Edge keep bookmarks as JSON where every "url" entry follows its "name"; they become a Netscape
   bookmark file. Returns how many. */
static int convert_bookmarks(const char *json_path, char *html, size_t cap, size_t *len)
{
    char *data;
    size_t size;
    if (vfs_read_all(json_path, &data, &size) != 0)
        return 0;
    int count = 0;
    char name[160] = "", url[512];
    for (const char *p = data; (p = strstr(p, "\"")) != NULL;) {
        p++;
        bool is_name = !strncmp(p, "name\"", 5), is_url = !strncmp(p, "url\"", 4);
        const char *key_end = strchr(p, '"');
        if (!key_end)
            break;
        p = key_end + 1;
        if (!is_name && !is_url)
            continue;
        while (*p == ' ' || *p == ':')
            p++;
        if (*p != '"')
            continue;
        p = json_string(p + 1, is_name ? name : url, is_name ? sizeof(name) : sizeof(url));
        if (*p)
            p++;
        if (is_url && !strncmp(url, "http", 4) && *len + 1024 < cap) {
            *len += (size_t)ksnprintf(html + *len, cap - *len, "<DT><A HREF=\"");
            html_escaped(html, cap, len, url);
            *len += (size_t)ksnprintf(html + *len, cap - *len, "\">");
            html_escaped(html, cap, len, name[0] ? name : url);
            *len += (size_t)ksnprintf(html + *len, cap - *len, "</A>\n");
            count++;
        }
    }
    kfree(data);
    return count;
}

static int migrate_bookmarks(const char *root, char *where, size_t where_cap)
{
    static const char *const browsers[] = {"AppData/Local/Google/Chrome/User Data/Default/Bookmarks",
                                           "AppData/Local/Microsoft/Edge/User Data/Default/Bookmarks"};
    size_t cap = 512 * 1024, len = 0;
    char *html = kmalloc(cap);
    if (!html)
        return 0;
    len = (size_t)ksnprintf(html, cap,
                            "<!DOCTYPE NETSCAPE-Bookmark-file-1>\n<TITLE>Bookmarks</TITLE>\n<DL><p>\n");
    int count = 0;
    for (size_t i = 0; i < ARRAY_SIZE(browsers); i++) {
        char path[PATH_MAX_LEN];
        ksnprintf(path, sizeof(path), "%s/%s", root, browsers[i]);
        count += convert_bookmarks(path, html, cap, &len);
    }
    if (count) {
        len += (size_t)ksnprintf(html + len, cap - len, "</DL><p>\n");
        ksnprintf(where, where_cap, "%s/Documents/Bookmarks from Windows.html", user_home());
        if (vfs_write_all(where, html, len) != 0)
            count = 0;
    }
    kfree(html);
    return count;
}

static bool migrate_wallpaper(const char *root)
{
    char from[PATH_MAX_LEN], to[PATH_MAX_LEN];
    ksnprintf(from, sizeof(from), "%s/AppData/Roaming/Microsoft/Windows/Themes/TranscodedWallpaper", root);
    if (!vfs_exists(from))
        return false;
    ksnprintf(to, sizeof(to), "%s/Pictures", user_home());
    vfs_mkdirs(to);
    str_append(to, "/Windows Wallpaper.jpg", sizeof(to));
    if (vfs_copy(from, to) != 0)
        return false;
    return setting_apply(shell_current(), "wallpaper", to) == 0;
}

/* starts copying the chosen folders (bit i: folders[i]); bookmarks and the wallpaper are done at once */
static int start(const struct source *s, unsigned which, bool bookmarks, bool wallpaper, char *note,
                 size_t cap)
{
    if (job.running)
        return E_BUSY;
    note[0] = 0;
    if (bookmarks) {
        char where[PATH_MAX_LEN];
        int n = migrate_bookmarks(s->root, where, sizeof(where));
        if (n)
            ksnprintf(note, cap, "%d bookmarks are in Documents: import them in Obscura. ", n);
    }
    if (wallpaper && migrate_wallpaper(s->root))
        str_append(note, "The wallpaper came along. ", cap);
    job = (typeof(job)){0};
    if (!(job.buf = kmalloc(CHUNK)))
        return E_NOMEM;
    for (int i = 0; i < NFOLDERS; i++) {
        char from[PATH_MAX_LEN], to[PATH_MAX_LEN];
        ksnprintf(from, sizeof(from), "%s/%s", s->root, folders[i]);
        ksnprintf(to, sizeof(to), "%s/%s", user_home(), folders[i]);
        if ((which & (1u << i)) && vfs_is_dir(from))
            push(from, to);
    }
    job.running = true;
    return 0;
}

/* the window */

struct migrate_win {
    struct ui_state st;
    int source;
    bool pick[NFOLDERS], bookmarks, wallpaper;
    char note[200];
};

static struct window *open_win;

static void frame(struct ui *ui, void *data)
{
    struct migrate_win *m = data;
    int W = ui->win->surface.w, H = ui->win->surface.h, x = 24, w = W - 48, y = TOOLBAR_HEIGHT + 8;
    if (ui->c)
        gfx_clear(ui->c, (struct rect){0, 0, W, H}, style.content);
    ui_label(ui, (struct rect){0, 0, W, TOOLBAR_HEIGHT}, "Migration Assistant", &font_bold, style.text,
             ALIGN_CENTER);
    if (ui->c)
        ui_wrap_text(
            ui->c, (struct rect){x, y, w, 40}, &font_small,
            "Brings your files, browser bookmarks and wallpaper over from a Windows disk. Connect the disk "
            "or start this computer with it, then choose what to bring.",
            style.secondary);
    y += 46;
    if (!nsources) {
        ui_label(ui, (struct rect){x, y + 20, w, 20},
                 "No Windows user folders were found on the other disks.", &font_sans, style.tertiary,
                 ALIGN_LEFT);
        if (ui_button(ui, (struct rect){x, y + 56, 120, 30}, "Look Again"))
            scan();
        return;
    }
    ui_label(ui, (struct rect){x, y, w, 20}, "From", &font_bold, style.text, ALIGN_LEFT);
    y += 24;
    for (int i = 0; i < nsources; i++, y += 26)
        if (ui_radio(ui, (struct rect){x + 8, y, w - 8, 22}, sources[i].label, m->source == i))
            m->source = i;
    y += 8;
    ui_label(ui, (struct rect){x, y, w, 20}, "Bring", &font_bold, style.text, ALIGN_LEFT);
    y += 24;
    for (int i = 0; i < NFOLDERS; i++)
        ui_checkbox(ui, (struct rect){x + 8 + (i % 3) * 150, y + (i / 3) * 26, 140, 22}, folders[i],
                    &m->pick[i]);
    y += 56;
    ui_checkbox(ui, (struct rect){x + 8, y, 260, 22}, "Chrome and Edge bookmarks", &m->bookmarks);
    ui_checkbox(ui, (struct rect){x + 308, y, 140, 22}, "Wallpaper", &m->wallpaper);
    y += 36;
    char line[200];
    if (job.running)
        ksnprintf(line, sizeof(line), "Copying %s… %d files so far", job.current, job.files);
    else
        ksnprintf(line, sizeof(line), "%s%s", m->note, job.status);
    if (ui->c)
        ui_wrap_text(ui->c, (struct rect){x, y, w, 40}, &font_small, line, style.secondary);
    int by = H - 46;
    if (job.running) {
        if (ui_button(ui, (struct rect){x + w - 120, by, 120, 30}, "Stop"))
            job.cancel = true;
    } else if (ui_button_primary(ui, (struct rect){x + w - 120, by, 120, 30}, "Start")) {
        unsigned which = 0;
        for (int i = 0; i < NFOLDERS; i++)
            which |= m->pick[i] ? 1u << i : 0;
        job.status[0] = 0;
        int err = start(&sources[m->source], which, m->bookmarks, m->wallpaper, m->note, sizeof(m->note));
        if (err)
            ksnprintf(m->note, sizeof(m->note), "Cannot start: %s. ", err_str(err));
    }
}

static void paint(struct window *w, struct canvas *c)
{
    struct migrate_win *m = w->data;
    ui_run(w, &m->st, c, NULL, frame, m);
}

static void event(struct window *w, struct gui_event *e)
{
    struct migrate_win *m = w->data;
    ui_run(w, &m->st, NULL, e, frame, m);
}

static void destroy(struct window *w)
{
    kfree(w->data);
    if (open_win == w)
        open_win = NULL;
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    UNUSED(arg);
    if (open_win && wm_window_alive(open_win)) {
        wm_show(open_win);
        return;
    }
    struct migrate_win *m = kzalloc(sizeof(*m));
    if (!m)
        return;
    for (int i = 0; i < NFOLDERS; i++)
        m->pick[i] = true;
    m->bookmarks = m->wallpaper = true;
    scan();
    open_win = wm_open("Migration Assistant", ICON_MIGRATE, 560, 440, &ops, m, WIN_FULLSIZE | WIN_NOTITLE);
    if (open_win)
        open_win->toolbar_h = TOOLBAR_HEIGHT;
    else
        kfree(m);
}

static void tick(void)
{
    if (job.running) {
        job_step(hal_ticks_ms() + 15);
        if (open_win && wm_window_alive(open_win))
            wm_invalidate(open_win);
    }
}

static const struct gui_app migrate_app = {.name = "Migration Assistant",
                                           .description =
                                               "Bring files, bookmarks and the wallpaper from Windows",
                                           .icon = ICON_MIGRATE,
                                           .launch = launch};

COMMAND(migrate, NULL, "files",
        "migrate [list | <n>|<user> [folder...] [--only] [--background] [--no-bookmarks] [--no-wallpaper]]",
        "bring files, bookmarks and the wallpaper over from a Windows disk")
{
    scan();
    if (argc < 2 || !strcmp(argv[1], "list")) {
        for (int i = 0; i < nsources; i++)
            sh_printf(sh, "%d  %s  (%s)\n", i + 1, sources[i].label, sources[i].root);
        if (!nsources)
            sh_puts(sh, "no Windows user folders found under /mnt\n");
        return 0;
    }
    /* the source: its number in the list, or the name of the Windows user's folder */
    long n = 0;
    if (!str_parse_long(argv[1], &n)) {
        n = 0;
        for (int i = 0; i < nsources && !n; i++) {
            const char *leaf = strrchr(sources[i].root, '/');
            if (leaf && !str_casecmp(leaf + 1, argv[1]))
                n = i + 1;
        }
    }
    if (n < 1 || n > nsources)
        return sh_error(sh, "migrate", "no source %s; see 'migrate list'", argv[1]);
    /* --only: just what is named (folders, "bookmarks", "wallpaper"); otherwise the named folders, or all,
       with the bookmarks and the wallpaper */
    unsigned which = 0;
    bool bookmarks = true, wallpaper = true, only = false, background = false, named_b = false,
         named_w = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--no-bookmarks"))
            bookmarks = false;
        else if (!strcmp(argv[i], "--no-wallpaper"))
            wallpaper = false;
        else if (!strcmp(argv[i], "--only"))
            only = true;
        else if (!strcmp(argv[i], "--background"))
            background = true;
        else if (!str_casecmp(argv[i], "bookmarks"))
            named_b = true;
        else if (!str_casecmp(argv[i], "wallpaper"))
            named_w = true;
        for (int f = 0; f < NFOLDERS; f++)
            if (!str_casecmp(argv[i], folders[f]))
                which |= 1u << f;
    }
    if (only)
        bookmarks = bookmarks && named_b, wallpaper = wallpaper && named_w;
    else if (!which)
        which = (1u << NFOLDERS) - 1;
    char note[200];
    int err = start(&sources[n - 1], which, bookmarks, wallpaper, note, sizeof(note));
    if (err)
        return sh_error(sh, "migrate", "%s", err_str(err));
    if (background) { /* the app's tick copies the rest and tells when it is done */
        sh_printf(sh, "%scopying in the background\n", note);
        return 0;
    }
    while (job_step(hal_ticks_ms() + 1000))
        ;
    sh_printf(sh, "%s%s\n", note, job.status);
    return 0;
}

static const struct command *const commands[] = {&cmddef_migrate};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL,
                                      NULL};
GUI_APP_FULL(&migrate_app, tick, &ext);
