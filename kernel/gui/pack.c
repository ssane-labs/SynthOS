#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/path.h>
#include <synth/shell.h>
#include <synth/stream.h>
#include <synth/string.h>
#include <synth/vfs.h>

#include "internal.h"

/* Packs: a name and a list of settings that go together, so the whole look of the desktop - glass, windows, buttons,
   colors - changes in one step and can be shared as one small text file. A pack is built in or lies as
   <name>.pack in /home/packs (yours) or /etc/packs (the system's); "Save as pack" in Settings > Appearance > Packs
   and `pack save <name>` write one from what is set now.

       name=Neon
       about=Dark glass with a bright rim
       windowedge=halo
       controlstyle=outline

   A pack may carry only the settings it cares about; the window, glass and control settings it leaves out go back to
   their standard values, so applying a pack always gives the same picture. The settings of Appearance itself (look,
   appearance, accent, icon shape, wallpaper) change only when the pack names them. */

#define MAX_PACKS 32
#define SETTINGS_FILE "/home/.synth.conf"
#define PACK_DIR "/home/packs"
#define SYSTEM_PACK_DIR "/etc/packs"

/* settings every pack resets, with their standard value */
static const struct {
    const char *key, *def;
} style_keys[] = {
    {"glass", "liquid"},         {"glasseffect", "halo"},      {"glassstrength", "70"},    {"glassedge", "50"},
    {"glassfrost", "50"},        {"glassclarity", "20"},       {"glasstint", "50"},        {"glassvibrancy", "50"},
    {"windowmaterial", "opaque"}, {"windowopacity", "88"},     {"windowedge", "halo"},     {"windowedgewidth", "1"},
    {"windowedgespan", "fade"},  {"windowedgeshape", "top"},   {"windowradius", "auto"},   {"windowshadow", "none"},
    {"windowborder", "default"}, {"titlealign", "left"},       {"lightstyle", "capsule"},  {"controlstyle", "glass"},
    {"controlshape", "pill"},
};

/* settings a pack changes only when it names them */
static const char *const extra_keys[] = {"look", "appearance", "accent", "iconshape", "wallpaper"};

struct entry {
    const char *key, *value;
};

struct builtin {
    const char *name, *about;
    const struct entry *entries;
    int count;
};

#define E(k, v) {k, v}

static const struct entry b_standard[] = {E("appearance", "auto"), E("accent", "auto"), E("iconshape", "squircle")};
static const struct entry b_liquid[] = {
    E("glass", "liquid"),        E("glasseffect", "clear"),   E("glassstrength", "92"),   E("glassfrost", "62"),
    E("glassclarity", "40"),     E("glasstint", "30"),        E("glassvibrancy", "70"),   E("windowmaterial", "glass"),
    E("windowopacity", "78"),    E("windowedge", "light"),    E("windowedgeshape", "outline"), E("windowradius", "24"),
    E("windowshadow", "soft"),   E("windowborder", "none"),   E("lightstyle", "dots"),    E("controlstyle", "glass"),
    E("controlshape", "pill"),
};
static const struct entry b_frosted[] = {
    E("glass", "frosted"),       E("glasseffect", "regular"), E("glassfrost", "70"),      E("windowmaterial", "glass"),
    E("windowopacity", "93"),    E("windowedge", "none"),     E("windowradius", "14"),    E("windowshadow", "soft"),
    E("lightstyle", "capsule"),  E("controlstyle", "soft"),   E("controlshape", "rounded"),
};
static const struct entry b_flat[] = {
    E("glass", "solid"),         E("windowedge", "none"),     E("windowradius", "8"),     E("windowshadow", "soft"),
    E("titlealign", "center"),   E("lightstyle", "symbols"),  E("controlstyle", "flat"),  E("controlshape", "rounded"),
};
static const struct entry b_neon[] = {
    E("appearance", "dark"),     E("glass", "liquid"),        E("glasseffect", "prism"),  E("glassedge", "85"),
    E("glasstint", "40"),        E("glassvibrancy", "80"),    E("windowedge", "halo"),    E("windowedgewidth", "2"),
    E("windowedgespan", "full"), E("windowedgeshape", "outline"), E("windowradius", "18"), E("windowshadow", "strong"),
    E("lightstyle", "dots"),     E("controlstyle", "outline"), E("controlshape", "pill"),
};
static const struct entry b_paper[] = {
    E("appearance", "light"),    E("glass", "frosted"),       E("windowedge", "none"),    E("windowradius", "12"),
    E("windowshadow", "strong"), E("titlealign", "center"),   E("lightstyle", "dots"),    E("controlstyle", "flat"),
    E("controlshape", "rounded"),
};
static const struct entry b_minimal[] = {
    E("glass", "solid"),         E("windowedge", "accent"),   E("windowedgespan", "full"), E("windowradius", "0"),
    E("windowborder", "accent"), E("titlealign", "center"),   E("lightstyle", "symbols"), E("controlstyle", "outline"),
    E("controlshape", "square"),
};

#define B(name, about, arr) {name, about, arr, (int)ARRAY_SIZE(arr)}
static const struct builtin builtins[] = {
    B("SynthOS", "Liquid glass, a halo along the top, round glass buttons", b_standard),
    B("Liquid Everything", "Every window made of clear, bright liquid glass", b_liquid),
    B("Frosted Calm", "Soft frosted glass and gentle translucent buttons", b_frosted),
    B("Flat Matte", "No glass: solid, flat surfaces and small corners", b_flat),
    B("Neon", "Dark glass, a bright prismatic rim, outlined buttons", b_neon),
    B("Paper", "Light, flat and quiet, with deep window shadows", b_paper),
    B("Minimal", "Square outlined controls and thin accent lines", b_minimal),
};

struct pack_info {
    char name[32];
    char about[100];
    char file[PATH_MAX_LEN]; /* empty for a built-in pack */
    int builtin;             /* index into builtins, or -1 */
    bool user;               /* in /home/packs, so it can be removed */
};

static struct pack_info *packs;
static int pack_n;

/* what a pack sets before it was applied, for pack undo */
static struct {
    bool have;
    char value[ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)][40];
} before;

static void get_value(const char *key, char *out, size_t cap)
{
    gui_setting_get(key, out, cap);
}

static int put_value(const char *key, const char *value)
{
    char now[64];
    get_value(key, now, sizeof(now));
    if (!strcmp(now, value))
        return 0;
    return setting_apply(shell_current(), key, value);
}

static bool name_ok(const char *name)
{
    size_t n = strlen(name);
    if (!n || n > 28)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' ||
              c == '_'))
            return false;
    }
    return name[0] != ' ' && name[n - 1] != ' ';
}

static void pack_path(const char *name, char *out, size_t cap)
{
    ksnprintf(out, cap, "%s/%s.pack", PACK_DIR, name);
}

/* one "key=value" line of a pack file; false when the line is a comment or has no value */
static bool split_line(char *line, char **key, char **value)
{
    while (*line == ' ' || *line == '\t')
        line++;
    if (!*line || *line == '#')
        return false;
    char *eq = strchr(line, '=');
    if (!eq)
        return false;
    *eq = 0;
    char *end = eq;
    while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
        *--end = 0;
    char *v = eq + 1;
    while (*v == ' ' || *v == '\t')
        v++;
    size_t n = strlen(v);
    while (n && (v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '\r'))
        v[--n] = 0;
    *key = line;
    *value = v;
    return true;
}

/* walks the lines of a pack file's text; fn is called for every key=value */
static void each_line(char *text, void (*fn)(const char *key, const char *value, void *ctx), void *ctx)
{
    for (char *p = text; *p;) {
        char *nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        char *key, *value;
        if (split_line(p, &key, &value))
            fn(key, value, ctx);
        if (!nl)
            break;
        p = nl + 1;
    }
}

static void add_pack(const char *name, const char *about, const char *file, int builtin, bool user)
{
    if (pack_n >= MAX_PACKS)
        return;
    for (int i = 0; i < pack_n; i++)
        if (!str_casecmp(packs[i].name, name))
            return;
    struct pack_info *p = &packs[pack_n++];
    str_copy(p->name, name, sizeof(p->name));
    str_copy(p->about, about, sizeof(p->about));
    str_copy(p->file, file, sizeof(p->file));
    p->builtin = builtin;
    p->user = user;
}

struct head {
    char name[32], about[100];
};

static void head_line(const char *key, const char *value, void *ctx)
{
    struct head *h = ctx;
    if (!strcmp(key, "name"))
        str_copy(h->name, value, sizeof(h->name));
    else if (!strcmp(key, "about"))
        str_copy(h->about, value, sizeof(h->about));
}

static void scan_dir(const char *dir, bool user)
{
    struct vdir d;
    if (vfs_opendir(dir, &d) != 0)
        return;
    struct vfs_dirent ent;
    while (vfs_readdir(&d, &ent) == 0) {
        const char *ext = path_ext(ent.name);
        if (!ext || strcmp(ext, ".pack"))
            continue;
        char file[PATH_MAX_LEN], *data;
        size_t size;
        ksnprintf(file, sizeof(file), "%s/%s", dir, ent.name);
        if (vfs_read_all(file, &data, &size) != 0)
            continue;
        char *text = kmalloc(size + 1);
        if (text) {
            memcpy(text, data, size);
            text[size] = 0;
            struct head h = {"", ""};
            each_line(text, head_line, &h);
            if (!h.name[0]) { /* no name=: the file's own */
                size_t n = MIN((size_t)(ext - ent.name), sizeof(h.name) - 1);
                memcpy(h.name, ent.name, n);
                h.name[n] = 0;
            }
            add_pack(h.name, h.about, file, -1, user);
            kfree(text);
        }
        kfree(data);
    }
    vfs_closedir(&d);
}

void pack_rescan(void)
{
    if (!packs && !(packs = kzalloc(sizeof(*packs) * MAX_PACKS)))
        return;
    pack_n = 0;
    for (size_t i = 0; i < ARRAY_SIZE(builtins); i++)
        add_pack(builtins[i].name, builtins[i].about, "", (int)i, false);
    scan_dir(SYSTEM_PACK_DIR, false);
    scan_dir(PACK_DIR, true);
}

int pack_count(void)
{
    if (!packs)
        pack_rescan();
    return pack_n;
}

bool pack_info_get(int i, const char **name, const char **about, bool *builtin, bool *user)
{
    if (i < 0 || i >= pack_count())
        return false;
    *name = packs[i].name;
    *about = packs[i].about;
    *builtin = packs[i].builtin >= 0;
    *user = packs[i].user;
    return true;
}

struct apply_ctx {
    const char *want[ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)];
    char value[ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)][64];
    bool set[ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)];
};

static int key_index(const char *key)
{
    for (size_t i = 0; i < ARRAY_SIZE(style_keys); i++)
        if (!strcmp(key, style_keys[i].key))
            return (int)i;
    for (size_t i = 0; i < ARRAY_SIZE(extra_keys); i++)
        if (!strcmp(key, extra_keys[i]))
            return (int)(ARRAY_SIZE(style_keys) + i);
    return -1;
}

static const char *index_key(int i)
{
    return i < (int)ARRAY_SIZE(style_keys) ? style_keys[i].key : extra_keys[i - (int)ARRAY_SIZE(style_keys)];
}

static void collect_line(const char *key, const char *value, void *ctx)
{
    struct apply_ctx *a = ctx;
    int i = key_index(key);
    if (i < 0)
        return;
    str_copy(a->value[i], value, sizeof(a->value[i]));
    a->set[i] = true;
}

/* the settings a pack wants: its own, the standard value for the style ones it leaves out */
static bool collect(int pack, struct apply_ctx *a)
{
    memset(a, 0, sizeof(*a));
    if (pack < 0 || pack >= pack_count())
        return false;
    const struct pack_info *p = &packs[pack];
    if (p->builtin >= 0) {
        const struct builtin *b = &builtins[p->builtin];
        for (int i = 0; i < b->count; i++)
            collect_line(b->entries[i].key, b->entries[i].value, a);
    } else {
        char *data;
        size_t size;
        if (vfs_read_all(p->file, &data, &size) != 0)
            return false;
        char *text = kmalloc(size + 1);
        if (!text) {
            kfree(data);
            return false;
        }
        memcpy(text, data, size);
        text[size] = 0;
        each_line(text, collect_line, a);
        kfree(text);
        kfree(data);
    }
    for (size_t i = 0; i < ARRAY_SIZE(style_keys); i++)
        if (!a->set[i]) {
            str_copy(a->value[i], style_keys[i].def, sizeof(a->value[i]));
            a->set[i] = true;
        }
    return true;
}

/* true when what is set now is what the pack asks for */
bool pack_active(int pack)
{
    struct apply_ctx *a = kmalloc(sizeof(*a));
    if (!a)
        return false;
    bool same = collect(pack, a);
    for (int i = 0; same && i < (int)(ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)); i++) {
        if (!a->set[i])
            continue;
        char now[64];
        get_value(index_key(i), now, sizeof(now));
        same = !strcmp(now, a->value[i]);
    }
    kfree(a);
    return same;
}

static void remember(void)
{
    for (int i = 0; i < (int)(ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)); i++)
        get_value(index_key(i), before.value[i], sizeof(before.value[i]));
    before.have = true;
}

static void finish(void)
{
    settings_save(SETTINGS_FILE);
    gui_restyle();
}

int pack_apply(int pack)
{
    struct apply_ctx *a = kmalloc(sizeof(*a));
    if (!a)
        return E_NOMEM;
    int err = collect(pack, a) ? 0 : E_NOENT;
    if (!err) {
        remember();
        /* the look and appearance first: they reset colors the pack's other settings may then override */
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < (int)(ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)); i++) {
                bool extra = i >= (int)ARRAY_SIZE(style_keys);
                if (!a->set[i] || extra != (pass == 0))
                    continue;
                put_value(index_key(i), a->value[i]);
            }
        finish();
    }
    kfree(a);
    return err;
}

bool pack_undo(void)
{
    if (!before.have)
        return false;
    for (int i = 0; i < (int)(ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)); i++)
        put_value(index_key(i), before.value[i]);
    before.have = false;
    finish();
    return true;
}

bool pack_can_undo(void)
{
    return before.have;
}

int pack_save(const char *name)
{
    if (!name_ok(name))
        return E_INVAL;
    vfs_mkdirs(PACK_DIR);
    char file[PATH_MAX_LEN];
    pack_path(name, file, sizeof(file));
    int err;
    struct stream *s = stream_file(file, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &err);
    if (!s)
        return err;
    stream_printf(s, "# SynthOS pack - applied by 'pack apply' and Settings > Appearance > Packs\nname=%s\n"
                     "about=Saved from this desktop\n", name);
    for (int i = 0; i < (int)(ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys)); i++) {
        char v[64];
        get_value(index_key(i), v, sizeof(v));
        stream_printf(s, "%s=%s\n", index_key(i), v);
    }
    stream_close(s);
    pack_rescan();
    return 0;
}

/* a pack file from anywhere, copied into /home/packs once it reads as a pack */
int pack_import(const char *path)
{
    char *data;
    size_t size;
    int err = vfs_read_all(path, &data, &size);
    if (err)
        return err;
    char *text = size < 8192 ? kmalloc(size + 1) : NULL;
    if (!text) {
        kfree(data);
        return size < 8192 ? E_NOMEM : E_RANGE;
    }
    memcpy(text, data, size);
    text[size] = 0;
    struct apply_ctx *a = kmalloc(sizeof(*a));
    struct head h = {"", ""};
    int found = 0;
    if (a) {
        memset(a, 0, sizeof(*a));
        each_line(text, collect_line, a);
        for (size_t i = 0; i < ARRAY_SIZE(style_keys) + ARRAY_SIZE(extra_keys); i++)
            found += a->set[i];
        kfree(a);
    }
    memcpy(text, data, size);
    text[size] = 0;
    each_line(text, head_line, &h);
    kfree(text);
    if (!found || !name_ok(h.name[0] ? h.name : "x")) {
        kfree(data);
        return E_INVAL;
    }
    if (!h.name[0]) {
        const char *base = path_basename(path);
        const char *ext = path_ext(base);
        size_t n = MIN((size_t)(ext ? ext - base : (long)strlen(base)), sizeof(h.name) - 1);
        memcpy(h.name, base, n);
        h.name[n] = 0;
        if (!name_ok(h.name)) {
            kfree(data);
            return E_INVAL;
        }
    }
    vfs_mkdirs(PACK_DIR);
    char file[PATH_MAX_LEN];
    pack_path(h.name, file, sizeof(file));
    struct stream *s = stream_file(file, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &err);
    if (s) {
        stream_write(s, data, size);
        stream_close(s);
    }
    kfree(data);
    if (!s)
        return err;
    pack_rescan();
    return 0;
}

int pack_remove(int pack)
{
    if (pack < 0 || pack >= pack_count() || !packs[pack].user)
        return E_PERM;
    int err = vfs_unlink(packs[pack].file);
    pack_rescan();
    return err;
}

int pack_find(const char *name)
{
    for (int i = 0; i < pack_count(); i++)
        if (!str_casecmp(packs[i].name, name))
            return i;
    return -1;
}

COMMAND(pack, NULL, "system", "pack [list | apply <name> | undo | save <name> | import <file> | remove <name>]",
        "change the whole look of the desktop at once with a pack: glass, windows, buttons and colors")
{
    pack_rescan();
    if (argc == 1 || !strcmp(argv[1], "list")) {
        for (int i = 0; i < pack_n; i++)
            sh_printf(sh, "%s %-20s %s%s\n", pack_active(i) ? "*" : " ", packs[i].name, packs[i].about,
                      packs[i].user ? "  (yours)" : "");
        return 0;
    }
    if (!strcmp(argv[1], "undo")) {
        if (!pack_undo())
            return sh_error(sh, "pack", "nothing to undo");
        return 0;
    }
    if (argc < 3)
        return command_usage(sh, command_find("pack"));
    char name[64] = "";
    for (int i = 2; i < argc; i++) {
        if (i > 2)
            str_append(name, " ", sizeof(name));
        str_append(name, argv[i], sizeof(name));
    }
    if (!strcmp(argv[1], "apply")) {
        int i = pack_find(name);
        if (i < 0)
            return sh_error(sh, "pack", "no pack called '%s' (pack list shows them)", name);
        return pack_apply(i) ? sh_error(sh, "pack", "the pack could not be applied") : 0;
    }
    if (!strcmp(argv[1], "save")) {
        int err = pack_save(name);
        return err ? sh_error(sh, "pack", "a name has letters, digits, spaces, - and _ (28 at most)") : 0;
    }
    if (!strcmp(argv[1], "import")) {
        int err = pack_import(name);
        return err ? sh_error(sh, "pack", "'%s' is not a pack file", name) : 0;
    }
    if (!strcmp(argv[1], "remove")) {
        int i = pack_find(name);
        if (i < 0 || pack_remove(i))
            return sh_error(sh, "pack", "only your own packs (in /home/packs) can be removed");
        return 0;
    }
    return command_usage(sh, command_find("pack"));
}
