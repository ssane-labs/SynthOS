#include <synth/trash.h>
#include <synth/error.h>
#include <synth/exec.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/path.h>
#include <synth/picture.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/users.h>
#include <synth/vfs.h>
#include <synth/winpath.h>

#include "../internal.h"

#define SIDEBAR_W 200
#define NAV_H TOOLBAR_HEIGHT
#define HEADER_H 26
#define ROW_H 24
#define CELL_W 104
#define CELL_H 104
#define HISTORY 16
#define TRASH TRASH_DIR
#define THIS_PC "::this-pc" /* Windows mode's "This PC": drive C: and every disk that is mounted */
#define LOCAL_DISK "Local Disk (C:)"
#ifdef __x86_64__
#define is_pc(path) (!strcmp((path), THIS_PC))
#else
#define is_pc(path) ((void)(path), false)
#endif

enum {
    CMD_NEW_WINDOW,
    CMD_NEW_FOLDER,
    CMD_OPEN,
    CMD_RENAME,
    CMD_TRASH,
    CMD_BACK,
    CMD_FORWARD,
    CMD_UP,
    CMD_GO_HOME,
    CMD_GO_DESKTOP,
    CMD_GO_DOCS,
    CMD_GO_DOWNLOADS,
    CMD_GO_APPS,
    CMD_GO_COMPUTER,
    CMD_GO_TO,
    CMD_ICONS,
    CMD_LIST,
    CMD_HIDDEN,
    CMD_TERMINAL,
    CMD_EMPTY_TRASH,
    CMD_SIDEBAR,
    CMD_WINDOWS,
};

struct entry {
    char name[NAME_MAX_LEN];
    uint8_t type;
    uint32_t size;
};

struct files {
    struct ui_state st;
    char path[PATH_MAX_LEN];
    struct entry *all;
    int all_count;
    struct entry *entries;
    int count;
    struct ui_list list;
    struct ui_text search;
    char last_search[256];
    char back[HISTORY][PATH_MAX_LEN];
    int back_len;
    char forward[HISTORY][PATH_MAX_LEN];
    int forward_len;
    bool icons;
    bool hidden;
    bool sidebar;
    bool windows;
    int scroll;
    int press_x, press_y;
    bool armed, dragging; /* a press on a file that may become a drag to another window */
    struct disk *disks;   /* Disks: every disk with what is at its top */
    int disk_count;
    bool disk_shut[8]; /* the ones folded up */
};

struct disk {
    char path[PATH_MAX_LEN];
    char label[48];
    struct entry *top;
    int count;
};

static char file_clip[PATH_MAX_LEN];
static bool file_clip_cut;

struct place {
    const char *label;
    const char *path;
    enum symbol_id sym;
};

/* Applications: where the App Store puts what it installs, not /apps (the system's own programs and
 * libraries) */
#define APPS_DIR "/home/apps"
static char fav_paths[5][PATH_MAX_LEN];
static struct place favorites[6] = {
    {"Home", fav_paths[0], SYM_HOME},      {"Desktop", fav_paths[1], SYM_DESKTOP},
    {"Documents", fav_paths[2], SYM_DOC},  {"Downloads", fav_paths[3], SYM_DOWNLOAD},
    {"Pictures", fav_paths[4], SYM_PHOTO}, {"Applications", APPS_DIR, SYM_APPS},
};

static void update_favorites(void)
{
    static const char *const sub[5] = {"", "Desktop", "Documents", "Downloads", "Pictures"};
    for (int i = 0; i < 5; i++)
        if (i)
            path_join(user_home(), sub[i], fav_paths[i], PATH_MAX_LEN);
        else
            str_copy(fav_paths[0], user_home(), PATH_MAX_LEN);
}

static const struct place locations[] = {
    {"SynthOS HD", "/", SYM_DISK}, {"Windows", "/system", SYM_FOLDER}, {"DOS", "/dos", SYM_FOLDER},
    {"Commands", "/bin", SYM_TERMINAL}, {"Temp", "/tmp", SYM_CLOCK},  {"Trash", TRASH, SYM_TRASH},
};

static const struct menu_item file_items[] = {
    {"New Window", KEY_COMMAND(CMD_NEW_WINDOW), "⌘N"}, {"New Folder", KEY_COMMAND(CMD_NEW_FOLDER), "⇧⌘N"},
    {"Open", KEY_COMMAND(CMD_OPEN), "⌘O"},             {"", 0, NULL},
    {"Rename…", KEY_COMMAND(CMD_RENAME), "F2"},        {"Move to Trash", KEY_COMMAND(CMD_TRASH), "Del"},
    {"", 0, NULL},                                     {"Open in Terminal", KEY_COMMAND(CMD_TERMINAL), NULL},
    {"Empty Trash", KEY_COMMAND(CMD_EMPTY_TRASH), NULL},
};

static const struct menu_item edit_items[] = {
    {"Copy", KEY_CTRL('c'), "⌘C"},
    {"Cut", KEY_CTRL('x'), "⌘X"},
    {"Paste", KEY_CTRL('v'), "⌘V"},
};

static const struct menu_item view_items[] = {
    {"Show Sidebar", KEY_COMMAND(CMD_SIDEBAR), NULL},
    {"Show Hidden Files", KEY_COMMAND(CMD_HIDDEN), NULL},
    {"", 0, NULL},
    {"Windows Mode", KEY_COMMAND(CMD_WINDOWS), NULL},
};

/* Windows mode shows the same files the way Windows programs see them: drive C:, Users, Program Files, paths with
   backslashes. */
static const struct place win_quick[] = {
    {"Desktop", "~Desktop", SYM_DESKTOP},     {"Downloads", "~Downloads", SYM_DOWNLOAD},
    {"Documents", "~Documents", SYM_DOC},     {"Pictures", "~Pictures", SYM_PHOTO},
    {"Music", "~Music", SYM_MUSIC},           {"Videos", "~Videos", SYM_VIDEO},
};
static const struct place win_pc[] = {
#ifdef __x86_64__
    {"This PC", THIS_PC, SYM_DISPLAY},
#endif
    {LOCAL_DISK, "/", SYM_DISK},
    {"Users", "/home", SYM_USERS},
    {"Program Files", "/home/apps", SYM_APPS},
    {"Windows", "/system", SYM_FOLDER},
    {"Recycle Bin", TRASH, SYM_TRASH},
};

static const struct menu_item go_items[] = {
    {"Back", KEY_COMMAND(CMD_BACK), "⌘["},           {"Forward", KEY_COMMAND(CMD_FORWARD), "⌘]"},
    {"Enclosing Folder", KEY_COMMAND(CMD_UP), "⌫"},  {"", 0, NULL},
    {"Go to Folder…", KEY_COMMAND(CMD_GO_TO), "⌘L"},
};

static const struct app_menu menus[] = {
    {"File", file_items, ARRAY_SIZE(file_items)},
    {"Edit", edit_items, ARRAY_SIZE(edit_items)},
    {"View", view_items, ARRAY_SIZE(view_items)},
    {"Go", go_items, ARRAY_SIZE(go_items)},
};

static enum icon_id icon_for(const char *dir, const struct entry *e)
{
    if (is_pc(dir))
        return !strchr(e->name, '(') ? ICON_DISKUTIL : ICON_USB;
    if (e->type == VN_DIR) {
        if (!strcmp(dir, "/home")) {
            if (!strcmp(e->name, "Desktop"))
                return ICON_FOLDER_DESKTOP;
            if (!strcmp(e->name, "Documents"))
                return ICON_FOLDER_DOCS;
            if (!strcmp(e->name, "Downloads"))
                return ICON_FOLDER_DOWNLOADS;
        }
        if (!strcmp(dir, "/") && !strcmp(e->name, "home"))
            return ICON_HOME;
        if (!strcmp(dir, "/") && !strcmp(e->name, "apps"))
            return ICON_FOLDER_APPS;
        return ICON_FOLDER;
    }
    const char *ext = path_ext(e->name);
    if (!ext)
        return ICON_FILE;
    if (!str_casecmp(ext, ".exe"))
        return ICON_APP;
    if (!str_casecmp(ext, ".dll"))
        return ICON_DLL;
    if (!str_casecmp(ext, ".com"))
        return ICON_DOS;
    if (!str_casecmp(ext, ".sx"))
        return ICON_SX;
    if (!str_casecmp(ext, ".sh") || !str_casecmp(ext, ".bat"))
        return ICON_SCRIPT;
    if (picture_is_image(e->name))
        return ICON_IMAGE;
    if (str_in_list(ext + 1, "wav,mp3,ogg"))
        return ICON_MUSIC;
    if (str_in_list(ext + 1, "avi,mp4,webm"))
        return ICON_VIDEO;
    if (str_in_list(ext + 1, "txt,md,c,h,cpp,asm,sasm,inc,conf,theme,log,ini,cfg,json,xml,html,css,js,py"))
        return ICON_TEXT;
    return ICON_FILE;
}

static const char *kind_name(const char *dir, const struct entry *e)
{
    if (is_pc(dir))
        return "Drive";
    switch (icon_for(dir, e)) {
    case ICON_FOLDER:
    case ICON_HOME:
    case ICON_FOLDER_APPS:
    case ICON_FOLDER_DOCS:
    case ICON_FOLDER_DESKTOP:
    case ICON_FOLDER_DOWNLOADS: return "Folder";
    case ICON_APP: return "Windows Application";
    case ICON_DLL: return "Windows Library";
    case ICON_DOS: return "DOS Program";
    case ICON_SX: return "SX Program";
    case ICON_SCRIPT: return "Shell Script";
    case ICON_IMAGE: return "BMP Image";
    case ICON_TEXT: return "Plain Text";
    default: return e->type == VN_DEV ? "Device" : "Document";
    }
}

static int compare(const struct entry *a, const struct entry *b)
{
    if ((a->type == VN_DIR) != (b->type == VN_DIR))
        return a->type == VN_DIR ? -1 : 1;
    return str_casecmp(a->name, b->name);
}

static bool contains_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++)
        if (!str_ncasecmp(p, needle, n))
            return true;
    return !n;
}

static void filter(struct files *f)
{
    kfree(f->entries);
    f->entries = kmalloc(sizeof(struct entry) * (size_t)MAX(f->all_count, 1));
    f->count = 0;
    if (!f->entries)
        return;
    for (int i = 0; i < f->all_count; i++) {
        struct entry *e = &f->all[i];
        if (!f->hidden && e->name[0] == '.')
            continue;
        if (!contains_ci(e->name, f->search.buf))
            continue;
        f->entries[f->count++] = *e;
    }
    f->list.count = f->count;
    if (f->list.selected >= f->count)
        f->list.selected = -1;
}

/* folders first, then by name: merged in runs, so a folder of thousands opens at once (moving entries one
   place at a time took seconds there) */
static void sort_entries(struct entry *list, int n)
{
    struct entry *tmp = n > 1 ? kmalloc(sizeof(struct entry) * (size_t)n) : NULL;
    if (!tmp) {
        for (int i = 1; i < n; i++)
            for (int j = i; j > 0 && compare(&list[j - 1], &list[j]) > 0; j--) {
                struct entry t = list[j];
                list[j] = list[j - 1];
                list[j - 1] = t;
            }
        return;
    }
    for (int width = 1; width < n; width *= 2) {
        for (int lo = 0; lo < n; lo += 2 * width) {
            int mid = MIN(lo + width, n), hi = MIN(lo + 2 * width, n), a = lo, b = mid, k = lo;
            while (a < mid && b < hi)
                tmp[k++] = compare(&list[b], &list[a]) < 0 ? list[b++] : list[a++];
            while (a < mid)
                tmp[k++] = list[a++];
            while (b < hi)
                tmp[k++] = list[b++];
        }
        memcpy(list, tmp, sizeof(struct entry) * (size_t)n);
    }
    kfree(tmp);
}

static bool windows_mode(void);
#ifdef __x86_64__
static void load_disks(struct files *f);
#endif

static void load(struct files *f)
{
    kfree(f->all);
    f->all = NULL;
    f->all_count = 0;
    struct vdir d;
#ifdef __x86_64__
    if (is_pc(f->path)) {
        struct volume volumes[8];
        int n = vfs_volumes(volumes, (int)ARRAY_SIZE(volumes));
        if ((f->all = kzalloc(sizeof(struct entry) * (size_t)(n + 1))) != NULL) {
            str_copy(f->all[0].name, windows_mode() ? LOCAL_DISK : "SynthOS HD", sizeof(f->all[0].name));
            f->all[0].type = VN_DIR;
            for (int i = 0; i < n; i++) {
                struct entry *e = &f->all[1 + i];
                ksnprintf(e->name, sizeof(e->name), "%s (%s)", volumes[i].label,
                          path_basename(volumes[i].path));
                e->type = VN_DIR;
            }
            f->all_count = n + 1;
        }
    } else
#endif
        if (vfs_opendir(f->path, &d) == 0) {
        int cap = 0;
        struct vfs_dirent ent;
        while (vfs_readdir(&d, &ent) == 0) {
            if (!strcmp(ent.name, ".") || !strcmp(ent.name, ".."))
                continue;
            if (f->all_count == cap) {
                cap = cap ? cap * 2 : 32;
                struct entry *grown = krealloc(f->all, sizeof(struct entry) * (size_t)cap);
                if (!grown)
                    break;
                f->all = grown;
            }
            struct entry *e = &f->all[f->all_count++];
            str_copy(e->name, ent.name, sizeof(e->name));
            e->type = ent.type;
            e->size = ent.size;
        }
        vfs_closedir(&d);
    }
    sort_entries(f->all, f->all_count);
    filter(f);
#ifdef __x86_64__
    if (is_pc(f->path) && !windows_mode())
        load_disks(f);
#endif
}

static bool windows_mode(void);

static const char *display_name(const char *path)
{
    if (is_pc(path))
        return windows_mode() ? "This PC" : "Disks";
    if (!strcmp(path, "/"))
        return windows_mode() ? "Local Disk (C:)" : "SynthOS HD";
    if (!strcmp(path, TRASH) && windows_mode())
        return "Recycle Bin";
    if (!strcmp(path, TRASH))
        return "Trash";
    static struct volume volumes[6];
    int n = vfs_volumes(volumes, (int)ARRAY_SIZE(volumes));
    for (int i = 0; i < n; i++)
        if (!strcmp(path, volumes[i].path))
            return volumes[i].label;
    return path_basename(path);
}

static void navigate(struct window *w, struct files *f, const char *path, bool remember)
{
    char resolved[PATH_MAX_LEN];
    if (!strcmp(path, APPS_DIR))
        vfs_mkdirs(APPS_DIR);
    int err = is_pc(path)                   ? (str_copy(resolved, THIS_PC, sizeof(resolved)), 0)
              : (path[0] && path[1] == ':') ? winpath_to_vfs(f->path, path, resolved, sizeof(resolved))
                                            : path_resolve(f->path, path, resolved, sizeof(resolved));
    if (!err && !strcmp(resolved, TRASH))
        vfs_mkdirs(TRASH);
    if (err || (!is_pc(resolved) && !vfs_is_dir(resolved))) {
        if (!err && vfs_exists(resolved)) {
            gui_open_file(resolved);
            return;
        }
        gui_message("Folder not found", "The folder can't be found.");
        return;
    }
    if (remember && f->path[0] && strcmp(resolved, f->path) != 0) {
        if (f->back_len == HISTORY) {
            memmove(f->back[0], f->back[1], sizeof(f->back[0]) * (HISTORY - 1));
            f->back_len--;
        }
        str_copy(f->back[f->back_len++], f->path, PATH_MAX_LEN);
        f->forward_len = 0;
    }
    str_copy(f->path, resolved, sizeof(f->path));
    ui_text_set(&f->search, "");
    f->last_search[0] = 0;
    f->list.selected = -1;
    f->list.scroll = 0;
    f->scroll = 0;
    load(f);
    wm_set_title(w, display_name(f->path));
}

/* the enclosing folder; in Windows mode drive C: and the other disks are in This PC */
static void go_up(struct window *w, struct files *f)
{
#ifdef __x86_64__
    if (is_pc(f->path))
        return;
    bool top = !strcmp(f->path, "/") || (!strncmp(f->path, "/mnt/", 5) && !strchr(f->path + 5, '/'));
    navigate(w, f, top && f->windows ? THIS_PC : "..", true);
#else
    navigate(w, f, "..", true);
#endif
}

static void go_back(struct window *w, struct files *f)
{
    if (!f->back_len)
        return;
    if (f->forward_len < HISTORY)
        str_copy(f->forward[f->forward_len++], f->path, PATH_MAX_LEN);
    char target[PATH_MAX_LEN];
    str_copy(target, f->back[--f->back_len], sizeof(target));
    navigate(w, f, target, false);
}

static void go_forward(struct window *w, struct files *f)
{
    if (!f->forward_len)
        return;
    if (f->back_len < HISTORY)
        str_copy(f->back[f->back_len++], f->path, PATH_MAX_LEN);
    char target[PATH_MAX_LEN];
    str_copy(target, f->forward[--f->forward_len], sizeof(target));
    navigate(w, f, target, false);
}

static void child_path(struct files *f, const char *name, char *out)
{
#ifdef __x86_64__
    if (is_pc(f->path)) { /* "Label (hdb)": the disk mounted at /mnt/hdb */
        const char *open = strrchr(name, '(');
        if (!strcmp(name, LOCAL_DISK) || !open) {
            str_copy(out, "/", PATH_MAX_LEN);
        } else {
            ksnprintf(out, PATH_MAX_LEN, "/mnt/%s", open + 1);
            out[strlen(out) - 1] = 0;
        }
        return;
    }
#endif
    path_join(f->path, name, out, PATH_MAX_LEN);
}

static struct entry *selected(struct files *f)
{
    return f->list.selected >= 0 && f->list.selected < f->count ? &f->entries[f->list.selected] : NULL;
}

static void open_entry(struct window *w, struct files *f, struct entry *e)
{
    char path[PATH_MAX_LEN];
    child_path(f, e->name, path);
    if (e->type == VN_DIR)
        navigate(w, f, path, true);
    else
        gui_open_file(path);
}

static void report(int err, const char *what)
{
    if (err) {
        char msg[160];
        ksnprintf(msg, sizeof(msg), "The item could not be %s: %s.", what, err_str(err));
        gui_message("The operation can't be completed", msg);
    }
}

static void refresh(struct window *w, struct files *f)
{
    load(f);
    wm_invalidate(w);
}

static void do_rename(struct window *w, const char *value)
{
    struct files *f = w->data;
    struct entry *e = selected(f);
    if (!e || !*value)
        return;
    char a[PATH_MAX_LEN], b[PATH_MAX_LEN];
    child_path(f, e->name, a);
    child_path(f, value, b);
    report(vfs_rename(a, b), "renamed");
    refresh(w, f);
}

static void new_folder(struct window *w, struct files *f)
{
    char p[PATH_MAX_LEN];
    for (int i = 1; i < 100; i++) {
        char name[32];
        if (i == 1)
            str_copy(name, "untitled folder", sizeof(name));
        else
            ksnprintf(name, sizeof(name), "untitled folder %d", i);
        child_path(f, name, p);
        if (!vfs_exists(p)) {
            report(vfs_mkdir(p), "created");
            refresh(w, f);
            for (int k = 0; k < f->count; k++)
                if (!strcmp(f->entries[k].name, name))
                    f->list.selected = k;
            return;
        }
    }
}

static void do_delete(struct window *w, const char *value)
{
    UNUSED(value);
    struct files *f = w->data;
    struct entry *e = selected(f);
    if (!e)
        return;
    char p[PATH_MAX_LEN];
    child_path(f, e->name, p);
    report(vfs_remove_tree(p), "deleted");
    refresh(w, f);
}

static void trash(struct window *w, struct files *f)
{
    struct entry *e = selected(f);
    if (!e)
        return;
    if (str_starts(f->path, TRASH)) {
        char msg[160];
        ksnprintf(msg, sizeof(msg), "\"%s\" will be deleted immediately. You can't undo this action.", e->name);
        ui_confirm(w, "Delete immediately?", msg, do_delete);
        return;
    }
    char from[PATH_MAX_LEN];
    child_path(f, e->name, from);
    report(trash_put(from, NULL, 0), "moved to the Trash");
    refresh(w, f);
    chrome_changed();
}

static void empty_trash(struct window *w, const char *value)
{
    UNUSED(value);
    struct files *f = w->data;
    vfs_remove_tree(TRASH);
    vfs_mkdirs(TRASH);
    refresh(w, f);
    chrome_changed();
}

static void paste(struct window *w, struct files *f)
{
    if (!file_clip[0])
        return;
    char target[PATH_MAX_LEN];
    child_path(f, path_basename(file_clip), target);
    if (strcmp(target, file_clip) == 0)
        return;
    int err = file_clip_cut ? vfs_move(file_clip, target) : vfs_copy(file_clip, target);
    report(err, file_clip_cut ? "moved" : "copied");
    if (file_clip_cut && !err)
        file_clip[0] = 0;
    refresh(w, f);
}

static void go_to(struct window *w, const char *value)
{
    struct files *f = w->data;
    if (*value)
        navigate(w, f, value, true);
}

static void open_terminal_here(struct files *f)
{
    char line[PATH_MAX_LEN + 8];
    ksnprintf(line, sizeof(line), "cd '%s'", f->path);
    gui_terminal_run(line);
}

enum {
    M_OPEN,
    M_EDIT,
    M_WITH,
    M_RUN,
    M_SEP1,
    M_COPY,
    M_CUT,
    M_RENAME,
    M_TRASH,
    M_VERSIONS,
    M_COMPRESS,
    M_EXTRACT,
    M_PUT_BACK,
    M_CHECK,
};

static const char *const item_menu[] = {"Open",
                                        "Open with Notepad",
                                        "Open With…",
                                        "Run in Terminal",
                                        "",
                                        "Copy",
                                        "Cut",
                                        "Rename…",
                                        "Move to Trash",
                                        "Earlier Versions…",
                                        "Compress",
                                        "Extract Here",
                                        "Put Back",
                                        "Check Compatibility"};
static int menu_map[ARRAY_SIZE(item_menu)];

static bool is_program(const char *name)
{
    const char *ext = path_ext(name);
    return ext && (!str_casecmp(ext, ".exe") || !str_casecmp(ext, ".dll"));
}

static bool is_archive(const char *name)
{
    static const char *const exts[] = {".zip", ".7z", ".tar", ".gz", ".tgz", ".xz", ".txz", ".lzma"};
    const char *ext = path_ext(name);
    for (size_t i = 0; ext && i < ARRAY_SIZE(exts); i++)
        if (!str_casecmp(ext, exts[i]))
            return true;
    return false;
}

/* Compress and Extract Here: the zip, unzip, un7z and tar commands, quietly; a message only when they fail */
static void archive_run(struct window *w, struct files *f, const char *name)
{
    char src[PATH_MAX_LEN], line[3 * PATH_MAX_LEN];
    child_path(f, name, src);
    const char *ext = path_ext(name);
    if (!is_archive(name)) {
        char out[PATH_MAX_LEN], base[NAME_MAX_LEN];
        str_copy(base, name, sizeof(base));
        char *dot = strrchr(base, '.');
        if (dot && dot != base && !vfs_is_dir(src))
            *dot = 0;
        child_path(f, base, out);
        str_append(out, ".zip", sizeof(out));
        for (int n = 2; vfs_exists(out) && n < 100; n++) {
            child_path(f, base, out);
            ksnprintf(out + strlen(out), sizeof(out) - strlen(out), " %d.zip", n);
        }
        ksnprintf(line, sizeof(line), "zip '%s' '%s'", out, src);
    } else if (!str_casecmp(ext, ".zip")) {
        ksnprintf(line, sizeof(line), "unzip -q -d '%s' '%s'", f->path, src);
    } else if (!str_casecmp(ext, ".7z")) {
        ksnprintf(line, sizeof(line), "un7z '%s' '%s'", src, f->path);
    } else {
        ksnprintf(line, sizeof(line), "tar -C '%s' '%s'", f->path, src);
    }
    char *out = NULL;
    if (shell_capture(shell_current(), line, &out) != 0)
        gui_message(is_archive(name) ? "The archive could not be extracted" : "The archive could not be made",
                    out && *out ? out : "Something went wrong while working on the archive.");
    kfree(out);
    refresh(w, f);
}
static const char *const space_menu[] = {"New Folder", "Paste", "", "Open in Terminal", "View as Icons",
                                         "View as List"};

#ifdef __x86_64__
#define WITH_ON true
static char with_path[PATH_MAX_LEN];

static void open_with(void *ctx, const struct gui_app *app)
{
    UNUSED(ctx);
    gui_app_launch(app, with_path);
}
#else
#define WITH_ON false
#endif

static void pick_item(struct window *w, int index)
{
    index = menu_map[index];
    struct files *f = w->data;
    struct entry *e = selected(f);
    if (!e)
        return;
    char p[PATH_MAX_LEN];
    child_path(f, e->name, p);
    switch (index) {
    case M_OPEN: open_entry(w, f, e); break;
    case M_EDIT: gui_app_launch(gui_app_find("Notepad"), p); break;
#ifdef __x86_64__
    case M_WITH: {
        str_copy(with_path, p, sizeof(with_path));
        char sub[96];
        ksnprintf(sub, sizeof(sub), "Choose an app to open \"%s\".", e->name);
        gui_choose_app(w, "Open With", sub, NULL, open_with, NULL);
        break;
    }
#endif
    case M_CHECK: {
        char line[PATH_MAX_LEN + 16];
        ksnprintf(line, sizeof(line), "w32check '%s'", p);
        gui_terminal_run(line);
        break;
    }
    case M_RUN: {
        char line[PATH_MAX_LEN + 8];
        ksnprintf(line, sizeof(line), "'%s'", p);
        gui_terminal_run(line);
        break;
    }
    case M_COPY:
    case M_CUT:
        str_copy(file_clip, p, sizeof(file_clip));
        file_clip_cut = index == M_CUT;
        break;
    case M_RENAME: ui_prompt(w, "Rename", "Enter a new name:", e->name, do_rename); break;
    case M_TRASH: trash(w, f); break;
    case M_VERSIONS: gui_app_launch(gui_app_find("Timeline"), p); break;
    case M_COMPRESS:
    case M_EXTRACT: archive_run(w, f, e->name); break;
    case M_PUT_BACK: report(trash_restore(e->name, NULL, 0), "put back"); refresh(w, f); chrome_changed(); break;
    }
    wm_invalidate(w);
}

static bool files_windows;

static bool windows_mode(void)
{
    return files_windows;
}

static void remember(const struct files *f)
{
    app_state_set_on("files", "sidebar", f->sidebar);
    app_state_set_on("files", "icons", f->icons);
    app_state_set_on("files", "hidden", f->hidden);
}

static void pick_space(struct window *w, int index)
{
    struct files *f = w->data;
    if (index == 0)
        new_folder(w, f);
    else if (index == 1)
        paste(w, f);
    else if (index == 3)
        open_terminal_here(f);
    else if (index == 4 || index == 5)
        f->icons = index == 4;
    remember(f);
    wm_invalidate(w);
}

static void command(struct window *w, struct files *f, int cmd)
{
    switch (cmd) {
    case CMD_NEW_WINDOW: gui_app_launch(w->app, f->path); break;
    case CMD_NEW_FOLDER: new_folder(w, f); break;
    case CMD_OPEN:
        if (selected(f))
            open_entry(w, f, selected(f));
        break;
    case CMD_RENAME:
        if (selected(f))
            ui_prompt(w, "Rename", "Enter a new name:", selected(f)->name, do_rename);
        break;
    case CMD_TRASH: trash(w, f); break;
    case CMD_BACK: go_back(w, f); break;
    case CMD_FORWARD: go_forward(w, f); break;
    case CMD_UP:
        go_up(w, f);
        break;
    case CMD_GO_HOME: navigate(w, f, user_home(), true); break;
    case CMD_GO_DESKTOP: update_favorites(); navigate(w, f, fav_paths[1], true); break;
    case CMD_GO_DOCS: update_favorites(); navigate(w, f, fav_paths[2], true); break;
    case CMD_GO_DOWNLOADS: update_favorites(); navigate(w, f, fav_paths[3], true); break;
    case CMD_GO_APPS:
        navigate(w, f, APPS_DIR, true);
        break;
    case CMD_GO_COMPUTER: navigate(w, f, "/", true); break;
    case CMD_GO_TO: ui_prompt(w, "Go to Folder", "Type a path, for example C:\\Windows or /home:", f->path, go_to); break;
    case CMD_ICONS: f->icons = true; break;
    case CMD_LIST: f->icons = false; break;
    case CMD_HIDDEN:
        f->hidden = !f->hidden;
        filter(f);
        break;
    case CMD_TERMINAL: open_terminal_here(f); break;
    case CMD_EMPTY_TRASH:
        ui_confirm(w, "Empty the Trash?", "You can't undo this action.", empty_trash);
        break;
    case CMD_SIDEBAR: f->sidebar = !f->sidebar; break;
    case CMD_WINDOWS:
        files_windows = !files_windows;
        f->windows = files_windows;
        wm_set_title(w, display_name(f->path));
        break;
    }
    remember(f);
}

static void draw_row(struct canvas *c, struct rect row, int index, bool sel, void *ctx)
{
    struct files *f = ctx;
    struct entry *e = &f->entries[index];
    uint32_t ink = ui_row_text(sel), dim = sel && ink != style.text ? ALPHA(0xffffffffu, 200) : style.secondary;
    int name_w = row.w - 280;
    gfx_icon(c, row.x + 14, row.y + (row.h - 16) / 2, icon_for(f->path, e), 16);
    gfx_text_box(c, (struct rect){row.x + 38, row.y, name_w - 38, row.h}, &font_sans, e->name, ink, ALIGN_LEFT);
    char size[16];
    if (e->type == VN_DIR)
        str_copy(size, "--", sizeof(size));
    else
        fmt_size(size, sizeof(size), e->size);
    gfx_text_box(c, (struct rect){row.x + name_w, row.y, 90, row.h}, &font_sans, size, dim, ALIGN_RIGHT);
    gfx_text_box(c, (struct rect){row.x + name_w + 110, row.y, 160, row.h}, &font_sans, kind_name(f->path, e), dim,
                 ALIGN_LEFT);
}

static void sidebar_section(struct ui *ui, struct window *w, struct files *f, int *y, const char *title,
                            const struct place *places, int n)
{
    ui_sidebar_header(ui, (struct rect){24, *y, SIDEBAR_W - 34, 20}, title);
    *y += 22;
    for (int i = 0; i < n; i++) {
        struct rect r = {14, *y, SIDEBAR_W - 26, 28};
        char path[PATH_MAX_LEN];
        if (places[i].path[0] == '~')
            path_join(user_home(), places[i].path + 1, path, sizeof(path));
        else
            str_copy(path, places[i].path, sizeof(path));
        if (ui_sidebar_item(ui, r, places[i].sym, places[i].label, !strcmp(f->path, path)))
            navigate(w, f, path, true);
        *y += 28;
    }
    *y += 10;
}

static void icon_label(struct canvas *c, struct rect r, const char *name, bool sel, bool focused)
{
    const struct ui_font *font = &font_small;
    size_t n = strlen(name), first = n;
    while (first > 0 && gfx_text_width_n(font, name, first) > r.w - 8)
        first--;
    if (first < n) {
        size_t cut = first;
        while (cut > 0 && name[cut] != ' ' && name[cut] != '.' && name[cut] != '_')
            cut--;
        if (cut > first / 2)
            first = cut;
    }
    char line1[NAME_MAX_LEN], line2[NAME_MAX_LEN];
    memcpy(line1, name, first);
    line1[first] = 0;
    str_copy(line2, name + first, sizeof(line2));
    while (line2[0] == ' ')
        memmove(line2, line2 + 1, strlen(line2));
    int lines = line2[0] ? 2 : 1;
    int w1 = gfx_text_width(font, line1), w2 = MIN(gfx_text_width(font, line2), r.w - 8);
    if (sel) {
        uint32_t bg = focused ? style.accent : style.selection_inactive;
        gfx_round(c, (struct rect){r.x + (r.w - w1) / 2 - 4, r.y, w1 + 8, 16}, 4, bg);
        if (lines == 2)
            gfx_round(c, (struct rect){r.x + (r.w - w2) / 2 - 4, r.y + 15, w2 + 8, 16}, 4, bg);
    }
    uint32_t ink = sel && focused ? RGB(255, 255, 255) : style.text;
    gfx_text_box(c, (struct rect){r.x, r.y, r.w, 16}, font, line1, ink, ALIGN_CENTER);
    if (lines == 2)
        gfx_text_box(c, (struct rect){r.x + 4, r.y + 15, r.w - 8, 16}, font, line2, ink, ALIGN_CENTER);
}

#ifdef __x86_64__
#define THUMBS 96
#else
#define THUMBS 24
#endif
/* pictures are made a few at a time: the folder shows at once with plain icons, the pictures follow frame by
 * frame */
static uint64_t thumb_budget;
static bool thumbs_pending;

static struct thumb {
    char path[PATH_MAX_LEN];
    uint32_t size;
    struct canvas c;
    bool failed;
} *thumbs; /* THUMBS of them, made when the first is needed */
static int thumb_next;

static const struct canvas *thumbnail(struct files *f, const struct entry *e)
{
    char path[PATH_MAX_LEN];
    child_path(f, e->name, path);
    if (!thumbs && !(thumbs = kzalloc(THUMBS * sizeof(*thumbs))))
        return NULL;
    for (int i = 0; i < THUMBS; i++)
        if (thumbs[i].size == e->size && !strcmp(thumbs[i].path, path))
            return thumbs[i].failed ? NULL : &thumbs[i].c;
    if (hal_ticks_ms() - thumb_budget > 12) {
        thumbs_pending = true;
        return NULL;
    }
    struct thumb *t = &thumbs[thumb_next++ % THUMBS];
    canvas_free(&t->c);
    str_copy(t->path, path, sizeof(t->path));
    t->size = e->size;
    t->failed = true;
    struct picture p;
    if (e->size > (16u << 20) || picture_load_fit(path, 64, 64, &p) != 0)
        return NULL;
    int w = p.w >= p.h ? 64 : MAX(8, 64 * p.w / MAX(p.h, 1)), h = p.h > p.w ? 64 : MAX(8, 64 * p.h / MAX(p.w, 1));
    if (canvas_alloc(&t->c, w, h)) {
        struct canvas src = canvas_make(p.px, p.w, p.h);
        gfx_clear(&t->c, (struct rect){0, 0, w, h}, style.content);
        gfx_scale(&t->c, (struct rect){0, 0, w, h}, &src, 255);
        t->failed = false;
    }
    picture_free(&p);
    return t->failed ? NULL : &t->c;
}

/* Files dropped on this window move into its folder (or are copied when they cannot be moved, as from /system). */
static void as_user(bool on);

static void files_drop(struct window *w, int x, int y, const char *paths)
{
    UNUSED(x);
    UNUSED(y);
    struct files *f = w->data;
    as_user(true);
    char path[PATH_MAX_LEN], dir[PATH_MAX_LEN], target[PATH_MAX_LEN];
    int err = 0, done = 0;
    for (const char *p = paths; *p;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        str_copy(path, p, MIN(n + 1, sizeof(path)));
        p += n + (nl ? 1 : 0);
        path_dirname(path, dir, sizeof(dir));
        if (!path[0] || !strcmp(dir, f->path) || str_starts(f->path, path))
            continue;
        child_path(f, path_basename(path), target);
        int e = vfs_move(path, target);
        if (e)
            e = vfs_copy(path, target);
        err = err ? err : e;
        done += !e;
    }
    if (done || err)
        report(err, "moved");
    refresh(w, f);
    as_user(false);
}

/* A file pressed and pulled away: its ghost follows the pointer, and let go over another window (or the desktop)
   the file is dropped there. */
static void file_drag(struct window *w, struct files *f, struct ui *ui, int result)
{
    struct gui_event *e = ui->e;
    if (!e)
        return;
    if (e->type == EV_MOUSE_DOWN) {
        f->armed = e->button == BUTTON_LEFT && result == LIST_SELECT && selected(f);
        f->dragging = false;
        f->press_x = e->x;
        f->press_y = e->y;
        return;
    }
    if (!f->armed || !selected(f))
        return;
    struct rect cr = wm_client_rect(w);
    int sx = cr.x + e->x, sy = cr.y + e->y;
    if (e->type == EV_MOUSE_MOVE && (e->buttons & BUTTON_LEFT)) {
        int dx = e->x - f->press_x, dy = e->y - f->press_y;
        if (!f->dragging && dx * dx + dy * dy < 64)
            return;
        f->dragging = true;
        wm_file_drag(sx, sy, 1, icon_for(f->path, selected(f)));
        ui->consumed = true;
    } else if (e->type == EV_MOUSE_UP) {
        bool was = f->dragging;
        f->armed = f->dragging = false;
        wm_file_drag(0, 0, 0, ICON_FILE);
        if (!was)
            return;
        ui->consumed = true;
        char path[PATH_MAX_LEN + 1];
        child_path(f, selected(f)->name, path);
        struct window *over = wm_window_at(sx, sy);
        if (over && over != w) {
            str_append(path, "\n", sizeof(path));
            wm_file_drop(sx, sy, path);
        } else if (!over) {
            char desk[PATH_MAX_LEN], target[PATH_MAX_LEN];
            path_join(user_home(), "Desktop", desk, sizeof(desk));
            path_join(desk, path_basename(path), target, sizeof(target));
            if (strcmp(target, path)) {
                report(vfs_move(path, target), "moved to the desktop");
                refresh(w, f);
            }
        }
    }
}

static int grid_columns(struct rect area)
{
    return MAX(1, (area.w - 16) / CELL_W);
}

static struct rect grid_cell(struct files *f, struct rect area, int i)
{
    int cols = grid_columns(area);
    int x0 = area.x + (area.w - cols * CELL_W) / 2;
    return (struct rect){x0 + (i % cols) * CELL_W, area.y + 10 + (i / cols) * CELL_H - f->scroll, CELL_W, CELL_H};
}

static int icon_grid(struct ui *ui, struct files *f, struct rect area)
{
    int result = LIST_NONE;
    int id = ui_next_id(ui);
    int cols = grid_columns(area), rows = (f->count + cols - 1) / cols;
    int content = rows * CELL_H + 20;
    struct gui_event *e = ui->e;
    if (e && rect_contains(area, e->x, e->y)) {
        if (e->type == EV_WHEEL) {
            f->scroll += e->wheel * 40;
            ui->changed = true;
        } else if (e->type == EV_MOUSE_DOWN) {
            ui->consumed = true;
            ui->st->focus = id;
            int hit = -1;
            for (int i = 0; i < f->count; i++) {
                struct rect cell = grid_cell(f, area, i);
                struct rect body = {cell.x + 12, cell.y, cell.w - 24, cell.h - 8};
                if (rect_contains(body, e->x, e->y))
                    hit = i;
            }
            f->list.selected = hit;
            result = e->button == BUTTON_RIGHT ? LIST_CONTEXT : hit >= 0 && e->clicks >= 2 ? LIST_ACTIVATE : LIST_SELECT;
        }
    }
    if (e && e->type == EV_KEY && ui->st->focus == id && !ui->consumed && f->count) {
        int key = KEY_BASE(e->key), s = f->list.selected;
        int old = s;
        if (key == KEY_RIGHT)
            s = MIN(f->count - 1, s + 1);
        else if (key == KEY_LEFT)
            s = MAX(0, s - 1);
        else if (key == KEY_DOWN)
            s = s < 0 ? 0 : MIN(f->count - 1, s + cols);
        else if (key == KEY_UP)
            s = MAX(0, s - cols);
        else if (key == KEY_ENTER || e->key == '\r')
            result = LIST_ACTIVATE;
        if (s != old) {
            f->list.selected = s;
            result = LIST_SELECT;
            struct rect cell = grid_cell(f, area, s);
            if (cell.y < area.y)
                f->scroll -= area.y - cell.y + 10;
            if (cell.y + cell.h > area.y + area.h)
                f->scroll += cell.y + cell.h - area.y - area.h;
        }
        if (result != LIST_NONE)
            ui->consumed = true;
    }
    f->scroll = CLAMP(f->scroll, 0, MAX(0, content - area.h));
    if (ui->c) {
        struct canvas inner = *ui->c;
        inner.clip = rect_intersect(ui->c->clip, area);
        bool focused = ui->win == wm_focused();
        thumb_budget = hal_ticks_ms();
        thumbs_pending = false;
        for (int i = 0; i < f->count; i++) {
            struct rect cell = grid_cell(f, area, i);
            if (cell.y + cell.h < area.y || cell.y > area.y + area.h)
                continue;
            bool sel = i == f->list.selected;
            if (sel)
                gfx_round(&inner, (struct rect){cell.x + (cell.w - 72) / 2, cell.y - 2, 72, 70}, 8,
                          style.dark ? ALPHA(0xffffffffu, 36) : ALPHA(0, 26));
            const struct canvas *thumb = picture_is_image(f->entries[i].name) ? thumbnail(f, &f->entries[i]) : NULL;
            if (thumb) {
                struct rect tr = {cell.x + (cell.w - thumb->w) / 2, cell.y + 1 + (64 - thumb->h) / 2, thumb->w, thumb->h};
                gfx_drop_shadow(&inner, tr, 4, 6, 60, 2);
                gfx_blit_round(&inner, tr, thumb, 4, false);
                gfx_round_frame(&inner, tr, 4, ALPHA(0xffffffffu, 120));
            } else {
                gfx_icon(&inner, cell.x + (cell.w - 64) / 2, cell.y + 1, icon_for(f->path, &f->entries[i]), 64);
            }
            icon_label(&inner, (struct rect){cell.x + 2, cell.y + 70, cell.w - 4, 34}, f->entries[i].name, sel, focused);
        }
    }
    if (ui->c && thumbs_pending)
        wm_set_timer(ui->win, 16);
    ui_scrollbar(ui, (struct rect){area.x + area.w - 10, area.y, 10, area.h}, &f->scroll, content, area.h);
    return result;
}

#ifdef __x86_64__
static void free_disks(struct files *f)
{
    for (int i = 0; f->disks && i < f->disk_count; i++)
        kfree(f->disks[i].top);
    kfree(f->disks);
    f->disks = NULL;
    f->disk_count = 0;
}

/* Disks: each disk with the first things on it, read once when the page opens */
static void load_disks(struct files *f)
{
    free_disks(f);
    struct volume volumes[7];
    int n = vfs_volumes(volumes + 1, 6) + 1;
    str_copy(volumes[0].label, "SynthOS HD", sizeof(volumes[0].label));
    str_copy(volumes[0].path, "/", sizeof(volumes[0].path));
    if (!(f->disks = kzalloc(sizeof(struct disk) * (size_t)n)))
        return;
    for (int i = 0; i < n; i++) {
        struct disk *d = &f->disks[f->disk_count++];
        str_copy(d->path, volumes[i].path, sizeof(d->path));
        str_copy(d->label, volumes[i].label, sizeof(d->label));
        struct vdir dir;
        if (vfs_opendir(d->path, &dir) != 0)
            continue;
        struct vfs_dirent ent;
        int cap = 0;
        while (vfs_readdir(&dir, &ent) == 0 && d->count < 400) {
            if (ent.name[0] == '.' || (!i && !strcmp(ent.name, "mnt")))
                continue;
            if (d->count == cap) {
                struct entry *grown =
                    krealloc(d->top, sizeof(struct entry) * (size_t)(cap = cap ? cap * 2 : 16));
                if (!grown)
                    break;
                d->top = grown;
            }
            struct entry *e = &d->top[d->count++];
            str_copy(e->name, ent.name, sizeof(e->name));
            e->type = ent.type;
            e->size = ent.size;
        }
        vfs_closedir(&dir);
        sort_entries(d->top, d->count);
    }
}

#define PEEK_W 84
#define PEEK_H 78

/* All the disks on one page, each unfolded in place: what is at its top shows under it and opens with a
   click; a disk folds up with its arrow, and its name opens it. */
static void disks_view(struct ui *ui, struct window *w, struct files *f, struct rect area)
{
    const struct gui_event *e = ui->e;
    int cols = MAX(1, (area.w - 40) / PEEK_W), content = 12;
    for (int i = 0; i < f->disk_count; i++)
        content += 56 + (i < 8 && f->disk_shut[i] ? 0 : (f->disks[i].count + cols - 1) / cols * PEEK_H + 8);
    if (e && e->type == EV_WHEEL && rect_contains(area, e->x, e->y)) {
        f->scroll += e->wheel * 40;
        ui->changed = true;
    }
    f->scroll = CLAMP(f->scroll, 0, MAX(0, content - area.h));
    struct canvas inner = ui->c ? *ui->c : (struct canvas){0};
    if (ui->c)
        inner.clip = rect_intersect(ui->c->clip, area);
    int y = area.y + 12 - f->scroll;
    char open[PATH_MAX_LEN] = "";
    for (int i = 0; i < f->disk_count; i++) {
        struct disk *d = &f->disks[i];
        bool shut = i < 8 && f->disk_shut[i];
        struct rect head = {area.x + 16, y, area.w - 40, 44};
        bool hot = ui_hover(ui, head) && rect_contains(area, e ? e->x : -1, e ? e->y : -1);
        if (ui->c && head.y + head.h > area.y && head.y < area.y + area.h) {
            gfx_round(&inner, head, 10, ui_hover(ui, head) ? style.hover : style.group);
            gfx_symbol(&inner, head.x + 10, head.y + 14, shut ? SYM_RIGHT : SYM_DOWN, 16, style.secondary);
            gfx_icon(&inner, head.x + 34, head.y + 6, i ? ICON_USB : ICON_DISKUTIL, 32);
            gfx_text_box(&inner, (struct rect){head.x + 76, head.y, head.w - 200, head.h}, &font_bold,
                         d->label, style.text, ALIGN_LEFT);
            char info[48];
            ksnprintf(info, sizeof(info), "%d item%s", d->count, d->count == 1 ? "" : "s");
            gfx_text_box(&inner, (struct rect){head.x + head.w - 140, head.y, 126, head.h}, &font_small, info,
                         style.secondary, ALIGN_RIGHT);
        }
        if (hot && e->type == EV_MOUSE_DOWN) {
            ui->consumed = true;
            if (e->x < head.x + 32 && i < 8) {
                f->disk_shut[i] = !shut;
                ui->changed = true;
            } else if (e->clicks >= 2 || e->x >= head.x + 76) {
                str_copy(open, d->path, sizeof(open));
            }
        }
        y += 52;
        if (shut)
            continue;
        for (int k = 0; k < d->count; k++) {
            struct rect cell = {area.x + 20 + (k % cols) * PEEK_W, y + (k / cols) * PEEK_H, PEEK_W, PEEK_H};
            if (cell.y + cell.h < area.y || cell.y > area.y + area.h)
                continue;
            struct entry *en = &d->top[k];
            if (ui->c) {
                if (ui_hover(ui, cell))
                    gfx_round(&inner, rect_inset(cell, 4), 8, style.hover);
                gfx_icon(&inner, cell.x + (PEEK_W - 40) / 2, cell.y + 6, icon_for(d->path, en), 40);
                icon_label(&inner, (struct rect){cell.x + 2, cell.y + 48, cell.w - 4, 28}, en->name, false,
                           false);
            }
            if (e && e->type == EV_MOUSE_DOWN && rect_contains(cell, e->x, e->y) &&
                rect_contains(area, e->x, e->y)) {
                ui->consumed = true;
                path_join(d->path, en->name, open, sizeof(open));
            }
        }
        y += (d->count + cols - 1) / cols * PEEK_H + 8;
    }
    ui_scrollbar(ui, (struct rect){area.x + area.w - 10, area.y, 10, area.h}, &f->scroll, content, area.h);
    if (open[0])
        navigate(w, f, open, true);
}
#endif

static void frame(struct ui *ui, void *data)
{
    struct files *f = data;
    struct window *w = ui->win;
    int W = w->surface.w, H = w->surface.h;
    int mx = f->sidebar ? SIDEBAR_W : 0;
    if (ui->c) {
        gfx_clear(ui->c, (struct rect){mx, 0, W - mx, H}, style.content);
        gfx_fill(ui->c, (struct rect){mx, NAV_H - 1, W - mx, 1}, style.separator);
        if (f->sidebar)
            ui_sidebar_panel(ui, mx, H, style.content);
    }
    int y = 46;
    update_favorites();
    f->windows = files_windows;
    if (f->sidebar && f->windows) {
        sidebar_section(ui, w, f, &y, "Quick access", win_quick, ARRAY_SIZE(win_quick));
        sidebar_section(ui, w, f, &y, "This PC", win_pc, ARRAY_SIZE(win_pc));
    } else if (f->sidebar) {
        sidebar_section(ui, w, f, &y, "Favorites", favorites, ARRAY_SIZE(favorites));
#ifdef __x86_64__
        ui_sidebar_header(ui, (struct rect){24, y, SIDEBAR_W - 34, 20}, "Locations");
        y += 22;
        if (ui_sidebar_item(ui, (struct rect){14, y, SIDEBAR_W - 26, 28}, SYM_GRID, "All Disks",
                            is_pc(f->path)))
            navigate(w, f, THIS_PC, true);
        y += 28;
        if (ui_sidebar_item(ui, (struct rect){14, y, SIDEBAR_W - 26, 28}, locations[0].sym,
                            locations[0].label, !strcmp(f->path, "/")))
            navigate(w, f, "/", true);
        y += 38;
#else
        sidebar_section(ui, w, f, &y, "Locations", locations, 1);
#endif
        y -= 10;
        struct volume volumes[6];
        int volume_count = vfs_volumes(volumes, (int)ARRAY_SIZE(volumes));
        for (int i = 0; i < volume_count; i++) {
            struct rect r = {14, y, SIDEBAR_W - 26, 28};
            bool here = str_starts(f->path, volumes[i].path) &&
                        (f->path[strlen(volumes[i].path)] == 0 || f->path[strlen(volumes[i].path)] == '/');
            if (ui_sidebar_item(ui, (struct rect){r.x, r.y, r.w - 26, r.h}, SYM_USB, volumes[i].label,
                                !strcmp(f->path, volumes[i].path)))
                navigate(w, f, volumes[i].path, true);
            if (ui_symbol_button(ui, (struct rect){r.x + r.w - 24, r.y + 4, 20, 20}, SYM_EJECT, false)) {
                char path[PATH_MAX_LEN];
                str_copy(path, volumes[i].path, sizeof(path));
                if (here)
                    navigate(w, f, user_home(), true);
                gui_eject(path);
            }
            y += 28;
        }
        for (size_t i = 1; i < ARRAY_SIZE(locations); i++) {
            struct rect r = {14, y, SIDEBAR_W - 26, 28};
            if (ui_sidebar_item(ui, r, locations[i].sym, locations[i].label, !strcmp(f->path, locations[i].path)))
                navigate(w, f, locations[i].path, true);
            y += 28;
        }
    }
    if (strcmp(f->search.buf, f->last_search)) {
        str_copy(f->last_search, f->search.buf, sizeof(f->last_search));
        f->list.selected = -1;
        filter(f);
    }

    int nx = mx + (mx ? 1 : 0), bx = mx ? nx + 10 : 84, by = (NAV_H - 28) / 2;
    if (ui_symbol_button(ui, (struct rect){bx, by, 28, 28}, SYM_LEFT, false))
        go_back(w, f);
    if (ui_symbol_button(ui, (struct rect){bx + 30, by, 28, 28}, SYM_RIGHT, false))
        go_forward(w, f);
    if (ui->c) {
        if (!f->back_len)
            gfx_round(ui->c, (struct rect){bx, by, 28, 28}, 6, ALPHA(style.content, 150));
        if (!f->forward_len)
            gfx_round(ui->c, (struct rect){bx + 30, by, 28, 28}, 6, ALPHA(style.content, 150));
        char shown[PATH_MAX_LEN];
        if (is_pc(f->path))
            shown[0] = 0;
        else if (f->windows)
            winpath_from_vfs(f->path, shown, sizeof(shown));
        else
            str_copy(shown, f->path, sizeof(shown));
        const char *name = is_pc(f->path)                  ? (f->windows ? "This PC" : "Disks")
                           : !strcmp(f->path, "/")         ? "Computer"
                           : !strcmp(f->path, user_home()) ? "Home"
                           : !strcmp(f->path, TRASH)       ? "Trash"
                                                           : path_basename(f->path);
        int tw = gfx_text_width(&font_bold, name);
        gfx_text_box(ui->c, (struct rect){bx + 70, 0, tw + 4, NAV_H}, &font_bold, name, style.text, ALIGN_LEFT);
        gfx_text_box(ui->c, (struct rect){bx + 84 + tw, 0, W - bx - 180 - tw, NAV_H}, &font_small, shown,
                     style.tertiary, ALIGN_LEFT);
    }
    if (ui_symbol_button(ui, (struct rect){W - 112, by, 28, 28}, SYM_UP, false))
        go_up(w, f);
    if (ui_symbol_button(ui, (struct rect){W - 80, by, 28, 28}, f->icons ? SYM_LIST : SYM_GRID, false)) {
        f->icons = !f->icons;
        app_state_set_on("files", "icons", f->icons);
    }
    struct rect area = {nx, NAV_H, W - nx, H - NAV_H};
    int result;
#ifdef __x86_64__
    if (is_pc(f->path) && !f->windows) {
        disks_view(ui, w, f, area);
        return;
    }
#endif
    if (f->icons) {
        result = icon_grid(ui, f, area);
    } else {
        if (ui->c) {
            int name_w = area.w - 280;
            gfx_text_box(ui->c, (struct rect){area.x + 38, area.y, 100, HEADER_H}, &font_small, "Name", style.secondary,
                         ALIGN_LEFT);
            gfx_text_box(ui->c, (struct rect){area.x + name_w, area.y, 90, HEADER_H}, &font_small, "Size",
                         style.secondary, ALIGN_RIGHT);
            gfx_text_box(ui->c, (struct rect){area.x + name_w + 110, area.y, 100, HEADER_H}, &font_small, "Kind",
                         style.secondary, ALIGN_LEFT);
            gfx_fill(ui->c, (struct rect){area.x, area.y + HEADER_H - 1, area.w, 1}, style.separator);
        }
        f->list.row_h = ROW_H;
        f->list.zebra = true;
        result = ui_list(ui, (struct rect){area.x, area.y + HEADER_H, area.w, area.h - HEADER_H}, &f->list, draw_row, f);
    }
    file_drag(w, f, ui, result);
    if (result == LIST_ACTIVATE && selected(f)) {
        open_entry(w, f, selected(f));
        return;
    }
    if (result == LIST_CONTEXT && ui->e) {
        if (selected(f)) {
            static const char *labels[ARRAY_SIZE(item_menu)];
            int n = 0;
            bool in_trash = str_starts(f->path, TRASH), archive = is_archive(selected(f)->name);
            for (int i = 0; i < (int)ARRAY_SIZE(item_menu); i++)
                if ((i != M_PUT_BACK || in_trash) && (i != M_WITH || WITH_ON) &&
                    (i != M_EXTRACT || archive) && (i != M_COMPRESS || !in_trash) &&
                    (i != M_CHECK || (WITH_ON && is_program(selected(f)->name)))) {
                    menu_map[n] = i;
                    labels[n++] = item_menu[i];
                }
            ui_menu(w, ui->e->x, ui->e->y, labels, n, pick_item);
        }
        else
            ui_menu(w, ui->e->x, ui->e->y, space_menu, (int)ARRAY_SIZE(space_menu), pick_space);
        return;
    }

    if (ui->c && f->search.len) {
        char text[300];
        ksnprintf(text, sizeof(text), "%s  ·  %d", f->search.buf, f->count);
        int tw = gfx_text_width(&font_sans, text) + 44;
        struct rect pill = {area.x + area.w - tw - 14, area.y + area.h - 44, tw, 32};
        gfx_drop_shadow(ui->c, pill, 16, 6, 40, 1);
        gfx_round(ui->c, pill, 16, style.menu);
        gfx_symbol(ui->c, pill.x + 12, pill.y + 8, SYM_SEARCH, 16, style.secondary);
        gfx_text_box(ui->c, (struct rect){pill.x + 34, pill.y, pill.w - 40, pill.h}, &font_sans, text, style.text, ALIGN_LEFT);
    } else if (ui->c && !f->count) {
        gfx_text_box(ui->c, (struct rect){area.x, area.y + area.h / 2 - 10, area.w, 20}, &font_sans,
                     !strcmp(f->path, TRASH) ? "The Trash is empty" : "This folder is empty", style.tertiary, ALIGN_CENTER);
    }

    int key = ui_key(ui);
    if (key >= KEY_COMMAND(0) && key < KEY_COMMAND(64)) {
        command(w, f, key - KEY_COMMAND(0));
        return;
    }
    int base = KEY_BASE(key);
    if (key == KEY_ESC && f->search.len) {
        ui_text_set(&f->search, "");
        ui->changed = true;
    } else if (key == KEY_BACKSPACE && f->search.len) {
        f->search.buf[--f->search.len] = 0;
        f->search.cursor = f->search.len;
        ui->changed = true;
    } else if (key > ' ' && key < 127 && f->search.len < (int)sizeof(f->search.buf) - 1) {
        f->search.buf[f->search.len++] = (char)key;
        f->search.buf[f->search.len] = 0;
        f->search.cursor = f->search.len;
        ui->changed = true;
    } else if (key == ' ' && !f->search.len && selected(f)) {
        char path[PATH_MAX_LEN];
        child_path(f, selected(f)->name, path);
        quicklook_toggle(path);
    } else if (key == ' ' && f->search.len) {
        f->search.buf[f->search.len++] = ' ';
        f->search.buf[f->search.len] = 0;
        ui->changed = true;
    } else if (key == KEY_BACKSPACE)
        go_up(w, f);
    else if (base == KEY_DELETE)
        trash(w, f);
    else if (base == KEY_F2 && selected(f))
        ui_prompt(w, "Rename", "Enter a new name:", selected(f)->name, do_rename);
    else if (base == KEY_F5)
        refresh(w, f);
    else if (key == KEY_CTRL('c') || key == KEY_CTRL('x')) {
        if (selected(f)) {
            child_path(f, selected(f)->name, file_clip);
            file_clip_cut = key == KEY_CTRL('x');
        }
    } else if (key == KEY_CTRL('v'))
        paste(w, f);
    else if (key == KEY_CTRL('n'))
        command(w, f, CMD_NEW_WINDOW);
    else if (key == (KEY_CTRL('n') | KEY_MOD_SHIFT))
        command(w, f, CMD_NEW_FOLDER);
    else if (key == KEY_CTRL('o'))
        command(w, f, CMD_OPEN);
    else if (key == KEY_CTRL('l'))
        command(w, f, CMD_GO_TO);
    else if (key == KEY_CTRL('['))
        go_back(w, f);
    else if (key == KEY_CTRL(']'))
        go_forward(w, f);
    else if (key == ('1' | KEY_MOD_SUPER) || key == ('1' | KEY_MOD_CTRL))
        command(w, f, CMD_ICONS);
    else if (key == ('2' | KEY_MOD_SUPER) || key == ('2' | KEY_MOD_CTRL))
        command(w, f, CMD_LIST);
}

static void paint(struct window *w, struct canvas *c)
{
    struct files *f = w->data;
    ui_run(w, &f->st, c, NULL, frame, f);
}

/* what a standard account does in Files is held to its file rules, as its commands are */
static void as_user(bool on)
{
    const struct user *me = user_current();
    vfs_guard = on && me && !me->admin ? me : NULL;
}

static void event(struct window *w, struct gui_event *e)
{
    struct files *f = w->data;
    if (e->type == EV_TIMER) { /* more pictures to make */
        wm_invalidate(w);
        return;
    }
    as_user(true);
    ui_run(w, &f->st, NULL, e, frame, f);
    as_user(false);
}

static void destroy(struct window *w)
{
    struct files *f = w->data;
#ifdef __x86_64__
    free_disks(f);
#endif
    kfree(f->all);
    kfree(f->entries);
    kfree(f);
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    struct files *f = kzalloc(sizeof(*f));
    if (!f)
        return;
    f->icons = app_state_on("files", "icons", true);
    f->sidebar = app_state_on("files", "sidebar", true);
    f->hidden = app_state_on("files", "hidden", false);
    f->list.selected = -1;
    struct window *w = wm_open("Files", ICON_FILES, 820, 560, &ops, f,
                               WIN_RESIZABLE | WIN_FULLSIZE | WIN_GLASS | WIN_NOTITLE);
    if (!w) {
        kfree(f);
        return;
    }
    w->toolbar_h = NAV_H;
    w->drop = files_drop;
    w->min_w = 640;
    w->min_h = 560;
    wm_set_menus(w, menus, ARRAY_SIZE(menus));
    navigate(w, f, arg && *arg ? arg : user_home(), false);
}

static void get_mode(char *buf, size_t cap)
{
    str_copy(buf, files_windows ? "windows" : "synthos", cap);
}

static int set_mode(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "windows") && strcmp(value, "synthos"))
        return E_INVAL;
    files_windows = !strcmp(value, "windows");
    return 0;
}

static const struct setting s_files_mode = {"filesmode", "synthos|windows",
                                            "Files shows SynthOS paths, or drive C: and Windows paths", get_mode,
                                            set_mode};
SETTING(s_files_mode);

static const struct gui_app files_app = {"Files", "Browse folders and open files", ICON_FILES, launch, NULL, NULL};
GUI_APP(files_app);
