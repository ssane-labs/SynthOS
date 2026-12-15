#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vfs.h>

#include "win32.h"

/* the 64-bit kernel only: the 32-bit one must stay below 3.5 MiB (devices.c has its empty device tree) */
#if defined(SYNTH_X32) || defined(SYNTH_W32SIG)

/* INF files and driver packages.

   The setupapi functions installers read INF files with: SetupOpenInfFile, SetupFindFirstLine, SetupGetStringField and
   the rest. A file is read whole: sections, lines of "key = value, value", quotes, comments, lines continued with '\',
   %strings% from [Strings] (and [Strings.0409]) and %dirids% such as %11% for the system folder.

   And the ones a driver package is installed with: SetupCopyOEMInf puts the INF in C:\Windows\INF as oemN.inf;
   UpdateDriverForPlugAndPlayDevices, DiInstallDriver and DriverPackageInstall match its models against the devices
   of devtree.c and carry out the install section for each device found: CopyFiles, AddReg and the AddService lines
   of its .Services section. The device's Enum key then names the driver and its service, the way Windows records
   them, and the service manager lists the service. Loading the .sys file itself into the kernel is another matter. */

#define INF_MAGIC 0x31464e49u
#define CHUNK 65536

#define ERROR_SECTION_NOT_FOUND 0xe0000101u
#define ERROR_LINE_NOT_FOUND 0xe0000102u
#define ERROR_NO_INF 0xe000020au
#define ERROR_WRONG_INF_STYLE 0xe0000100u
#define ERROR_NO_SUCH_DEVINST 0xe000020bu
#define ERROR_NO_DRIVER_SELECTED 0xe0000203u
#define ERROR_INVALID_CLASS 0xe0000206u
#define ERROR_CLASS_MISMATCH 0xe0000201u
#define ERROR_NO_ASSOCIATED_CLASS 0xe0000200u

#define SPDRP_DEVICEDESC 0u
#define SPDRP_HARDWAREID 1u
#define SPDRP_COMPATIBLEIDS 2u
#define SPDRP_CLASS 7u
#define SPDRP_CLASSGUID 8u
#define SPDRP_DRIVER 9u

#define SP_COPY_REPLACEONLY 0x2u
#define SP_COPY_NOOVERWRITE 0x8u
#define SP_COPY_OEMINF_CATALOG_ONLY 0x40000u
#define INSTALLFLAG_FORCE 1u
#define DIIRFLAG_FORCE_INF 2u

#define DRIVER_PACKAGE_FORCE 4u
#define ERROR_NO_DEVICE_ID 0xe0000216u /* DIFx: no device matches the package */

struct chunk {
    struct chunk *next;
    size_t used;
    char data[];
};

struct inf_line {
    int section;
    int count;     /* the values after the key */
    char *key;     /* NULL when the line has no '=' */
    char **fields; /* the values */
};

struct inf_section {
    char *name;
    int first, count; /* its lines in the sorted array */
};

struct inf {
    uint32_t magic;
    char path[PATH_MAX_LEN]; /* as the program named it, Windows form */
    char dir[PATH_MAX_LEN];  /* its folder, Windows form */
    struct chunk *chunks;
    struct inf_section *sections;
    int nsections;
    struct inf_line *lines;
    int nlines;
    struct inf *append; /* files added with SetupOpenAppendInfFile */
};

/* ---- memory: one arena per file, freed with it ---- */

static void *arena(struct inf *f, size_t n)
{
    n = (n + 3) & ~(size_t)3;
    struct chunk *c = f->chunks;
    if (!c || c->used + n > CHUNK) {
        size_t cap = n > CHUNK ? n : CHUNK;
        c = w32_alloc(sizeof(*c) + cap);
        if (!c)
            return NULL;
        c->used = 0;
        c->next = f->chunks;
        f->chunks = c;
    }
    void *p = c->data + c->used;
    c->used += n;
    return p;
}

static char *arena_str(struct inf *f, const char *s, size_t n)
{
    char *p = arena(f, n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = 0;
    }
    return p;
}

static void inf_free(struct inf *f)
{
    while (f) {
        struct inf *next = f->append;
        for (struct chunk *c = f->chunks, *n; c; c = n) {
            n = c->next;
            w32_free(c);
        }
        w32_free(f->lines);
        w32_free(f->sections);
        f->magic = 0;
        w32_free(f);
        f = next;
    }
}

/* ---- text ---- */

/* the text of the file as UTF-8: from UTF-16 when it starts with FF FE, from the ANSI code page otherwise */
static char *decode(char *data, size_t len)
{
    if (len >= 2 && (uint8_t)data[0] == 0xff && (uint8_t)data[1] == 0xfe) {
        int units = (int)((len - 2) / 2);
        const WCHAR *w = (const WCHAR *)(data + 2);
        size_t n = w32_wide_to_cp(w, units, NULL, 0, 65001);
        char *out = w32_alloc(n + 1);
        if (out) {
            w32_wide_to_cp(w, units, out, n, 65001);
            out[n] = 0;
        }
        return out;
    }
    if (len >= 3 && !memcmp(data, "\xef\xbb\xbf", 3)) {
        char *out = w32_alloc(len - 2);
        if (out) {
            memcpy(out, data + 3, len - 3);
            out[len - 3] = 0;
        }
        return out;
    }
    bool ascii = true;
    for (size_t i = 0; i < len && ascii; i++)
        ascii = (uint8_t)data[i] < 0x80;
    size_t wn = w32_cp_to_wide(data, (int)len, NULL, 0, 0);
    WCHAR *w = ascii ? NULL : w32_alloc((wn + 1) * 2);
    if (!ascii && !w)
        return NULL;
    size_t n = ascii ? len : (w32_cp_to_wide(data, (int)len, w, wn, 0), w32_wide_to_cp(w, (int)wn, NULL, 0, 65001));
    char *out = w32_alloc(n + 1);
    if (out) {
        if (ascii)
            memcpy(out, data, len);
        else
            w32_wide_to_cp(w, (int)wn, out, n, 65001);
        out[n] = 0;
    }
    w32_free(w);
    return out;
}

static bool inf_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

/* one value of a line: spaces around it dropped, quotes removed ("" inside them is one quote) */
static char *field_text(struct inf *f, const char *s, const char *e)
{
    while (s < e && inf_space(*s))
        s++;
    while (e > s && inf_space(e[-1]))
        e--;
    char *out = arena(f, (size_t)(e - s) + 1), *o = out;
    if (!out)
        return NULL;
    bool quoted = false;
    for (const char *p = s; p < e; p++) {
        if (*p == '"') {
            if (quoted && p + 1 < e && p[1] == '"') {
                *o++ = '"';
                p++;
            } else {
                quoted = !quoted;
            }
            continue;
        }
        *o++ = *p;
    }
    *o = 0;
    return out;
}

struct raw_line {
    int section;
    char *key;
    int count;
    char **fields;
};

struct parser {
    struct inf *f;
    struct raw_line *lines;
    int nlines, cap;
    char **names;
    int nnames, names_cap;
};

static int section_index(struct parser *p, const char *name, size_t n, bool add)
{
    for (int i = 0; i < p->nnames; i++)
        if (strlen(p->names[i]) == n && !str_ncasecmp(p->names[i], name, n))
            return i;
    if (!add)
        return -1;
    if (p->nnames == p->names_cap) {
        int cap = p->names_cap ? p->names_cap * 2 : 32;
        char **m = w32_realloc(p->names, (size_t)cap * sizeof(char *));
        if (!m)
            return -1;
        p->names = m;
        p->names_cap = cap;
    }
    char *copy = arena_str(p->f, name, n);
    if (!copy)
        return -1;
    p->names[p->nnames] = copy;
    return p->nnames++;
}

/* one logical line (continuations already joined, comment already cut) */
static bool add_line(struct parser *p, int section, const char *s, const char *e)
{
    while (s < e && inf_space(*s))
        s++;
    while (e > s && inf_space(e[-1]))
        e--;
    if (s == e)
        return true;
    /* where the key ends and where each value ends: '=' and ',' outside quotes */
    const char *eq = NULL;
    int commas = 0;
    bool q = false;
    for (const char *c = s; c < e; c++) {
        if (*c == '"')
            q = !q;
        else if (!q && *c == '=' && !eq)
            eq = c;
        else if (!q && *c == ',')
            commas++;
    }
    if (p->nlines == p->cap) {
        int cap = p->cap ? p->cap * 2 : 256;
        struct raw_line *m = w32_realloc(p->lines, (size_t)cap * sizeof(*m));
        if (!m)
            return false;
        p->lines = m;
        p->cap = cap;
    }
    struct raw_line *l = &p->lines[p->nlines];
    l->section = section;
    l->key = eq ? field_text(p->f, s, eq) : NULL;
    const char *v = eq ? eq + 1 : s;
    int max = commas + 1;
    l->fields = arena(p->f, (size_t)max * sizeof(char *));
    if (!l->fields)
        return false;
    l->count = 0;
    q = false;
    const char *start = v;
    for (const char *c = v;; c++) {
        if (c < e && *c == '"')
            q = !q;
        if (c == e || (!q && *c == ',')) {
            l->fields[l->count++] = field_text(p->f, start, c);
            if (c == e)
                break;
            start = c + 1;
        }
    }
    p->nlines++;
    return true;
}

static void parse(struct parser *p, char *text)
{
    int section = -1;
    char *s = text;
    char *joined = NULL;
    size_t jlen = 0;
    while (*s) {
        char *e = s;
        bool q = false;
        char *comment = NULL;
        while (*e && *e != '\n') {
            if (*e == '"')
                q = !q;
            else if (*e == ';' && !q && !comment)
                comment = e;
            e++;
        }
        char *next = *e ? e + 1 : e;
        char *end = comment ? comment : e;
        while (end > s && inf_space(end[-1]))
            end--;
        bool more = !comment && end > s && end[-1] == '\\';
        if (more)
            end--;
        /* gather continued lines */
        size_t n = (size_t)(end - s);
        char *line = s;
        if (joined || more) {
            char *m = w32_realloc(joined, jlen + n + 2);
            if (!m)
                break;
            joined = m;
            memcpy(joined + jlen, s, n);
            jlen += n;
            joined[jlen] = 0;
            if (more) {
                s = next;
                continue;
            }
            line = joined;
            n = jlen;
        }
        const char *ls = line, *le = line + n;
        while (ls < le && inf_space(*ls))
            ls++;
        if (ls < le && *ls == '[') {
            const char *close = memchr(ls, ']', (size_t)(le - ls));
            if (close) {
                const char *ns = ls + 1, *ne = close;
                while (ns < ne && inf_space(*ns))
                    ns++;
                while (ne > ns && inf_space(ne[-1]))
                    ne--;
                section = section_index(p, ns, (size_t)(ne - ns), true);
            }
        } else if (section >= 0) {
            add_line(p, section, ls, le);
        }
        if (joined) {
            w32_free(joined);
            joined = NULL;
            jlen = 0;
        }
        s = next;
    }
    w32_free(joined);
}

/* ---- %strings% and %dirids% ---- */

static const char *find_string(struct parser *p, int strings, int local, const char *name, size_t n)
{
    for (int pass = 0; pass < 2; pass++) {
        int sec = pass ? strings : local;
        if (sec < 0)
            continue;
        for (int i = 0; i < p->nlines; i++) {
            struct raw_line *l = &p->lines[i];
            if (l->section == sec && l->key && strlen(l->key) == n && !str_ncasecmp(l->key, name, n))
                return l->count ? l->fields[0] : "";
        }
    }
    return NULL;
}

/* the folder a directory id stands for */
static bool dirid_path(struct inf *f, long id, char *out, size_t cap)
{
    const char *s;
    switch (id) {
    case -1:
        s = "";
        break;
    case 1:
        s = f->dir;
        break;
    case 10:
        s = "C:\\Windows";
        break;
    case 11:
        s = "C:\\Windows\\System32";
        break;
    case 12:
        s = "C:\\Windows\\System32\\drivers";
        break;
    case 13:
        s = "C:\\Windows\\System32\\DriverStore\\FileRepository";
        break;
    case 17:
        s = "C:\\Windows\\INF";
        break;
    case 18:
        s = "C:\\Windows\\Help";
        break;
    case 20:
        s = "C:\\Windows\\Fonts";
        break;
    case 23:
        s = "C:\\Windows\\System32\\spool\\drivers\\color";
        break;
    case 24:
        s = "C:";
        break;
    case 25:
        s = "C:\\Windows";
        break;
    case 30:
        s = "C:";
        break;
    case 50:
        s = "C:\\Windows\\System";
        break;
    case 53:
        s = "C:\\Users\\Default";
        break;
    case 54:
        s = "C:";
        break;
    case 55:
        s = "C:\\Windows\\System32\\spool\\prtprocs";
        break;
    case 16422:
        s = "C:\\Program Files";
        break;
    case 16426:
        s = "C:\\Program Files\\Common Files";
        break;
    case 16425:
    case 16386:
        s = "C:\\Windows\\SysWOW64";
        break;
    case 16424:
        s = "C:\\Program Files (x86)";
        break;
    case 16427:
        s = "C:\\Program Files (x86)\\Common Files";
        break;
    case 16419:
        s = "C:\\ProgramData";
        break;
    default:
        return false;
    }
    str_copy(out, s, cap);
    return true;
}

/* a value with every %name% replaced; %% is one percent sign */
static char *substitute(struct parser *p, int strings, int local, char *v)
{
    if (!v || !strchr(v, '%'))
        return v;
    char out[1024];
    size_t o = 0;
    for (const char *c = v; *c && o + 1 < sizeof(out);) {
        if (*c != '%') {
            out[o++] = *c++;
            continue;
        }
        const char *close = strchr(c + 1, '%');
        if (!close) {
            out[o++] = *c++;
            continue;
        }
        size_t n = (size_t)(close - c - 1);
        char repl[PATH_MAX_LEN];
        const char *r = NULL;
        if (n == 0) {
            r = "%";
        } else {
            long id;
            char num[16];
            if (n < sizeof(num)) {
                memcpy(num, c + 1, n);
                num[n] = 0;
                if (str_parse_long(num, &id) && dirid_path(p->f, id, repl, sizeof(repl)))
                    r = repl;
            }
            if (!r)
                r = find_string(p, strings, local, c + 1, n);
        }
        if (!r) { /* unknown: left as it is */
            size_t k = (size_t)(close - c + 1);
            if (o + k >= sizeof(out))
                break;
            memcpy(out + o, c, k);
            o += k;
        } else {
            size_t k = strlen(r);
            if (o + k >= sizeof(out))
                k = sizeof(out) - o - 1;
            memcpy(out + o, r, k);
            o += k;
        }
        c = close + 1;
    }
    out[o] = 0;
    return arena_str(p->f, out, o);
}

static struct inf *inf_load(const char *win)
{
    char vfs[PATH_MAX_LEN];
    char *data = NULL;
    size_t size = 0;
    if (w32_path(win, vfs, sizeof(vfs)) != 0 || vfs_read_all(vfs, &data, &size) != 0)
        return NULL;
    char *text = decode(data, size);
    kfree(data);
    struct inf *f = text ? w32_zalloc(sizeof(*f)) : NULL;
    if (!f) {
        w32_free(text);
        return NULL;
    }
    f->magic = INF_MAGIC;
    str_copy(f->path, win, sizeof(f->path));
    str_copy(f->dir, win, sizeof(f->dir));
    char *slash = strrchr(f->dir, '\\');
    if (slash)
        *slash = 0;
    else
        str_copy(f->dir, ".", sizeof(f->dir));
    struct parser p = {.f = f};
    parse(&p, text);
    w32_free(text);

    int strings = section_index(&p, "Strings", 7, false);
    int local = section_index(&p, "Strings.0409", 12, false);
    for (int i = 0; i < p.nlines; i++) {
        struct raw_line *l = &p.lines[i];
        if (l->section == strings || l->section == local)
            continue;
        l->key = substitute(&p, strings, local, l->key);
        for (int k = 0; k < l->count; k++)
            l->fields[k] = substitute(&p, strings, local, l->fields[k]);
    }

    /* the lines of each section together, in file order */
    f->nsections = p.nnames;
    f->sections = w32_zalloc((size_t)(p.nnames + 1) * sizeof(*f->sections));
    f->lines = w32_zalloc((size_t)(p.nlines + 1) * sizeof(*f->lines));
    if (!f->sections || !f->lines) {
        w32_free(p.lines);
        w32_free(p.names);
        inf_free(f);
        return NULL;
    }
    for (int i = 0; i < p.nlines; i++)
        f->sections[p.lines[i].section].count++;
    int at = 0;
    for (int s = 0; s < p.nnames; s++) {
        f->sections[s].name = p.names[s];
        f->sections[s].first = at;
        at += f->sections[s].count;
        f->sections[s].count = 0;
    }
    for (int i = 0; i < p.nlines; i++) {
        struct inf_section *s = &f->sections[p.lines[i].section];
        struct inf_line *l = &f->lines[s->first + s->count++];
        l->section = p.lines[i].section;
        l->key = p.lines[i].key;
        l->count = p.lines[i].count;
        l->fields = p.lines[i].fields;
    }
    f->nlines = p.nlines;
    w32_free(p.lines);
    w32_free(p.names);
    return f;
}

static struct inf *inf_of(HANDLE h)
{
    struct inf *f = h;
    if (!f || h == INVALID_HANDLE_VALUE || !w32_heap_owns(f, sizeof(*f)) || f->magic != INF_MAGIC) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return f;
}

static int find_section(const struct inf *f, const char *name)
{
    for (int i = 0; name && i < f->nsections; i++)
        if (!str_casecmp(f->sections[i].name, name))
            return i;
    return -1;
}

/* ---- strings in and out ---- */

static void from_wide(const WCHAR *w, char *out, size_t cap)
{
    out[0] = 0;
    if (!w)
        return;
    size_t n = w32_wide_to_cp(w, -1, out, cap - 1, 65001);
    out[n < cap ? n : cap - 1] = 0;
}

static void from_ansi(const char *a, char *out, size_t cap)
{
    out[0] = 0;
    if (!a)
        return;
    WCHAR w[PATH_MAX_LEN];
    size_t n = w32_cp_to_wide(a, -1, w, PATH_MAX_LEN - 1, 0);
    w[n < PATH_MAX_LEN ? n : PATH_MAX_LEN - 1] = 0;
    from_wide(w, out, cap);
}

/* a UTF-8 string, or a list ('\n' between its strings, ending with an extra NUL), into the program's buffer in its
   form; size and the count are in characters */
static BOOL put_text(const char *s, bool list, bool wide, void *buf, DWORD size, DWORD *required)
{
    size_t len = strlen(s);
    size_t wn = w32_cp_to_wide(s, (int)len, NULL, 0, 65001);
    WCHAR *w = w32_alloc((wn + 2) * 2);
    if (!w) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    w32_cp_to_wide(s, (int)len, w, wn, 65001);
    for (size_t i = 0; list && i < wn; i++)
        if (w[i] == '\n')
            w[i] = 0;
    w[wn] = 0;
    w[wn + 1] = 0;
    size_t units = wn + 1 + (list ? 1 : 0);
    size_t need = wide ? units : w32_wide_to_cp(w, (int)units, NULL, 0, 0);
    if (required)
        *required = (DWORD)need;
    BOOL ok = TRUE;
    if (buf && size < need) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        ok = FALSE;
    } else if (buf) {
        if (wide)
            memcpy(buf, w, units * 2);
        else
            w32_wide_to_cp(w, (int)units, buf, size, 0);
    }
    w32_free(w);
    if (ok)
        w32_set_error(ERROR_SUCCESS);
    return ok;
}

/* ---- INFCONTEXT: Inf, CurrentInf (pointers: 4 or 8 bytes), Section, Line ---- */

static void ctx_set(void *ctx, struct inf *top, struct inf *cur, int section, int line)
{
    uint8_t *c = ctx;
    if (w32->win64) {
        uint64_t a = (uint32_t)(uintptr_t)top, b = (uint32_t)(uintptr_t)cur;
        memcpy(c, &a, 8);
        memcpy(c + 8, &b, 8);
        c += 16;
    } else {
        uint32_t a = (uint32_t)(uintptr_t)top, b = (uint32_t)(uintptr_t)cur;
        memcpy(c, &a, 4);
        memcpy(c + 4, &b, 4);
        c += 8;
    }
    uint32_t s = (uint32_t)section, l = (uint32_t)line;
    memcpy(c, &s, 4);
    memcpy(c + 4, &l, 4);
}

static bool ctx_get(const void *ctx, struct inf **top, struct inf **cur, int *section, int *line)
{
    if (!ctx)
        return false;
    const uint8_t *c = ctx;
    uint32_t a, b, s, l;
    memcpy(&a, c, 4);
    memcpy(&b, c + (w32->win64 ? 8 : 4), 4);
    c += w32->win64 ? 16 : 8;
    memcpy(&s, c, 4);
    memcpy(&l, c + 4, 4);
    *top = (struct inf *)(uintptr_t)a;
    *cur = (struct inf *)(uintptr_t)b;
    if (!inf_of(*top) || !inf_of(*cur) || (int)s >= (*cur)->nsections || (int)l >= (*cur)->sections[s].count)
        return false;
    *section = (int)s;
    *line = (int)l;
    return true;
}

static const struct inf_line *ctx_line(const void *ctx)
{
    struct inf *top, *cur;
    int s, l;
    if (!ctx_get(ctx, &top, &cur, &s, &l)) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    return &cur->lines[cur->sections[s].first + l];
}

/* the first line of a section (with that key, when one is given) in the file or the files appended to it */
static BOOL find_first(struct inf *top, const char *section, const char *key, void *ctx)
{
    bool any = false;
    for (struct inf *f = top; f; f = f->append) {
        int s = find_section(f, section);
        if (s < 0)
            continue;
        any = true;
        for (int i = 0; i < f->sections[s].count; i++) {
            const struct inf_line *l = &f->lines[f->sections[s].first + i];
            if (key && (!l->key || str_casecmp(l->key, key)))
                continue;
            ctx_set(ctx, top, f, s, i);
            w32_set_error(ERROR_SUCCESS);
            return TRUE;
        }
    }
    w32_set_error(any ? ERROR_LINE_NOT_FOUND : ERROR_SECTION_NOT_FOUND);
    return FALSE;
}

static BOOL find_next(const void *in, const char *key, void *out)
{
    struct inf *top, *cur;
    int s, l;
    if (!ctx_get(in, &top, &cur, &s, &l)) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const char *name = cur->sections[s].name;
    for (struct inf *f = cur; f; f = f->append) {
        int sec = f == cur ? s : find_section(f, name);
        if (sec < 0)
            continue;
        for (int i = f == cur ? l + 1 : 0; i < f->sections[sec].count; i++) {
            const struct inf_line *line = &f->lines[f->sections[sec].first + i];
            if (key && (!line->key || str_casecmp(line->key, key)))
                continue;
            ctx_set(out, top, f, sec, i);
            w32_set_error(ERROR_SUCCESS);
            return TRUE;
        }
    }
    w32_set_error(ERROR_LINE_NOT_FOUND);
    return FALSE;
}

/* field 0 is the key (the first value when the line has none), 1.. the values */
static const char *field(const struct inf_line *l, DWORD index)
{
    if (index == 0)
        return l->key ? l->key : (l->count ? l->fields[0] : "");
    return index <= (DWORD)l->count ? l->fields[index - 1] : NULL;
}

/* the INF path: a bare name is looked for in C:\Windows\INF */
static void inf_name(const char *name, char *out, size_t cap)
{
    if (!strchr(name, '\\') && !strchr(name, '/') && !strchr(name, ':'))
        ksnprintf(out, cap, "C:\\Windows\\INF\\%s", name);
    else
        str_copy(out, name, cap);
}

static HANDLE open_inf(const char *name, const char *cls, DWORD *error_line)
{
    char path[PATH_MAX_LEN];
    if (error_line)
        *error_line = 0;
    if (!name || !name[0]) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    inf_name(name, path, sizeof(path));
    struct inf *f = inf_load(path);
    if (!f) {
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (cls && cls[0]) {
        void *ctx = w32_zalloc(32);
        char got[64] = "";
        if (ctx && find_first(f, "Version", "Class", ctx)) {
            const char *v = field(ctx_line(ctx), 1);
            str_copy(got, v ? v : "", sizeof(got));
        }
        w32_free(ctx);
        if (str_casecmp(got, cls)) {
            inf_free(f);
            w32_set_error(ERROR_CLASS_MISMATCH);
            return INVALID_HANDLE_VALUE;
        }
    }
    w32_set_error(ERROR_SUCCESS);
    return f;
}

/* ---- reading INF files ---- */

static HANDLE WINAPI SetupOpenInfFileW(const WCHAR *name, const WCHAR *cls, DWORD style, DWORD *error_line)
{
    UNUSED(style);
    char n[PATH_MAX_LEN], c[64];
    from_wide(name, n, sizeof(n));
    from_wide(cls, c, sizeof(c));
    return open_inf(n, c, error_line);
}

static HANDLE WINAPI SetupOpenInfFileA(const char *name, const char *cls, DWORD style, DWORD *error_line)
{
    UNUSED(style);
    char n[PATH_MAX_LEN], c[64];
    from_ansi(name, n, sizeof(n));
    from_ansi(cls, c, sizeof(c));
    return open_inf(n, c, error_line);
}

static void WINAPI SetupCloseInfFile(HANDLE h)
{
    struct inf *f = inf_of(h);
    if (f)
        inf_free(f);
}

static BOOL append_inf(HANDLE h, const char *name, DWORD *error_line)
{
    struct inf *top = inf_of(h);
    if (error_line)
        *error_line = 0;
    if (!top)
        return FALSE;
    char layouts[4][PATH_MAX_LEN];
    int n = 0;
    if (name && name[0]) {
        str_copy(layouts[n++], name, sizeof(layouts[0]));
    } else {
        /* no name: the LayoutFile entries of [Version] */
        int s = find_section(top, "Version");
        for (int i = 0; s >= 0 && i < top->sections[s].count; i++) {
            const struct inf_line *l = &top->lines[top->sections[s].first + i];
            if (!l->key || str_casecmp(l->key, "LayoutFile"))
                continue;
            for (int k = 0; k < l->count && n < 4; k++)
                str_copy(layouts[n++], l->fields[k], sizeof(layouts[0]));
        }
        if (!n) {
            w32_set_error(ERROR_SUCCESS);
            return TRUE;
        }
    }
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX_LEN];
        if (!strchr(layouts[i], '\\') && !strchr(layouts[i], ':'))
            ksnprintf(path, sizeof(path), "%s\\%s", top->dir, layouts[i]);
        else
            str_copy(path, layouts[i], sizeof(path));
        struct inf *f = inf_load(path);
        if (!f) {
            inf_name(layouts[i], path, sizeof(path));
            f = inf_load(path);
        }
        if (!f) {
            w32_set_error(ERROR_FILE_NOT_FOUND);
            return FALSE;
        }
        struct inf *last = top;
        while (last->append)
            last = last->append;
        last->append = f;
    }
    w32_set_error(ERROR_SUCCESS);
    return TRUE;
}

static BOOL WINAPI SetupOpenAppendInfFileW(const WCHAR *name, HANDLE h, DWORD *error_line)
{
    char n[PATH_MAX_LEN];
    from_wide(name, n, sizeof(n));
    return append_inf(h, n, error_line);
}

static BOOL WINAPI SetupOpenAppendInfFileA(const char *name, HANDLE h, DWORD *error_line)
{
    char n[PATH_MAX_LEN];
    from_ansi(name, n, sizeof(n));
    return append_inf(h, n, error_line);
}

static BOOL WINAPI SetupFindFirstLineW(HANDLE h, const WCHAR *section, const WCHAR *key, void *ctx)
{
    struct inf *f = inf_of(h);
    if (!f || !ctx)
        return FALSE;
    char s[256], k[256];
    from_wide(section, s, sizeof(s));
    from_wide(key, k, sizeof(k));
    return find_first(f, s, key ? k : NULL, ctx);
}

static BOOL WINAPI SetupFindFirstLineA(HANDLE h, const char *section, const char *key, void *ctx)
{
    struct inf *f = inf_of(h);
    if (!f || !ctx)
        return FALSE;
    char s[256], k[256];
    from_ansi(section, s, sizeof(s));
    from_ansi(key, k, sizeof(k));
    return find_first(f, s, key ? k : NULL, ctx);
}

static BOOL WINAPI SetupFindNextLine(const void *in, void *out)
{
    return find_next(in, NULL, out);
}

static BOOL WINAPI SetupFindNextMatchLineW(const void *in, const WCHAR *key, void *out)
{
    char k[256];
    from_wide(key, k, sizeof(k));
    return find_next(in, key ? k : NULL, out);
}

static BOOL WINAPI SetupFindNextMatchLineA(const void *in, const char *key, void *out)
{
    char k[256];
    from_ansi(key, k, sizeof(k));
    return find_next(in, key ? k : NULL, out);
}

static LONG line_count(HANDLE h, const char *section)
{
    struct inf *top = inf_of(h);
    LONG n = -1;
    for (struct inf *f = top; f; f = f->append) {
        int s = find_section(f, section);
        if (s >= 0)
            n = (n < 0 ? 0 : n) + f->sections[s].count;
    }
    w32_set_error(n < 0 ? ERROR_SECTION_NOT_FOUND : ERROR_SUCCESS);
    return n;
}

static LONG WINAPI SetupGetLineCountW(HANDLE h, const WCHAR *section)
{
    char s[256];
    from_wide(section, s, sizeof(s));
    return line_count(h, s);
}

static LONG WINAPI SetupGetLineCountA(HANDLE h, const char *section)
{
    char s[256];
    from_ansi(section, s, sizeof(s));
    return line_count(h, s);
}

static BOOL line_by_index(HANDLE h, const char *section, DWORD index, void *ctx)
{
    struct inf *top = inf_of(h);
    if (!top || !ctx)
        return FALSE;
    bool any = false;
    for (struct inf *f = top; f; f = f->append) {
        int s = find_section(f, section);
        if (s < 0)
            continue;
        any = true;
        if (index < (DWORD)f->sections[s].count) {
            ctx_set(ctx, top, f, s, (int)index);
            w32_set_error(ERROR_SUCCESS);
            return TRUE;
        }
        index -= (DWORD)f->sections[s].count;
    }
    w32_set_error(any ? ERROR_LINE_NOT_FOUND : ERROR_SECTION_NOT_FOUND);
    return FALSE;
}

static BOOL WINAPI SetupGetLineByIndexW(HANDLE h, const WCHAR *section, DWORD index, void *ctx)
{
    char s[256];
    from_wide(section, s, sizeof(s));
    return line_by_index(h, s, index, ctx);
}

static BOOL WINAPI SetupGetLineByIndexA(HANDLE h, const char *section, DWORD index, void *ctx)
{
    char s[256];
    from_ansi(section, s, sizeof(s));
    return line_by_index(h, s, index, ctx);
}

static DWORD WINAPI SetupGetFieldCount(const void *ctx)
{
    const struct inf_line *l = ctx_line(ctx);
    return l ? (DWORD)l->count : 0;
}

static BOOL string_field(const void *ctx, DWORD index, void *buf, DWORD size, DWORD *required, bool wide)
{
    const struct inf_line *l = ctx_line(ctx);
    if (!l)
        return FALSE;
    const char *v = field(l, index);
    if (!v) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return put_text(v, false, wide, buf, size, required);
}

static BOOL WINAPI SetupGetStringFieldW(const void *ctx, DWORD index, WCHAR *buf, DWORD size, DWORD *required)
{
    return string_field(ctx, index, buf, size, required, true);
}

static BOOL WINAPI SetupGetStringFieldA(const void *ctx, DWORD index, char *buf, DWORD size, DWORD *required)
{
    return string_field(ctx, index, buf, size, required, false);
}

static bool parse_int(const char *v, long *out)
{
    if (!v || !*v)
        return false;
    const char *end;
    bool neg = *v == '-';
    const char *p = neg || *v == '+' ? v + 1 : v;
    long n = (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) ? str_to_long(p + 2, &end, 16) : str_to_long(p, &end, 10);
    while (*end && inf_space(*end))
        end++;
    if (end == p || *end)
        return false;
    *out = neg ? -n : n;
    return true;
}

static BOOL WINAPI SetupGetIntField(const void *ctx, DWORD index, int *value)
{
    const struct inf_line *l = ctx_line(ctx);
    long n;
    if (!l)
        return FALSE;
    if (!parse_int(field(l, index), &n)) {
        w32_set_error(ERROR_INVALID_DATA);
        return FALSE;
    }
    if (value)
        *value = (int)n;
    w32_set_error(ERROR_SUCCESS);
    return TRUE;
}

/* the values from index on, as a list */
static BOOL multi_sz_field(const void *ctx, DWORD index, void *buf, DWORD size, DWORD *required, bool wide)
{
    const struct inf_line *l = ctx_line(ctx);
    if (!l)
        return FALSE;
    if (index == 0 || index > (DWORD)l->count) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    char text[2048];
    size_t n = 0;
    text[0] = 0;
    for (int k = (int)index - 1; k < l->count; k++) {
        if (!l->fields[k][0])
            break;
        n += (size_t)ksnprintf(text + n, sizeof(text) - n, "%s%s", n ? "\n" : "", l->fields[k]);
        if (n >= sizeof(text))
            break;
    }
    return put_text(text, true, wide, buf, size, required);
}

static BOOL WINAPI SetupGetMultiSzFieldW(const void *ctx, DWORD index, WCHAR *buf, DWORD size, DWORD *required)
{
    return multi_sz_field(ctx, index, buf, size, required, true);
}

static BOOL WINAPI SetupGetMultiSzFieldA(const void *ctx, DWORD index, char *buf, DWORD size, DWORD *required)
{
    return multi_sz_field(ctx, index, buf, size, required, false);
}

/* the values of a line joined with commas, as the line reads after its key */
static BOOL line_text(const void *ctx, HANDLE h, const char *section, const char *key, void *buf, DWORD size,
                      DWORD *required, bool wide)
{
    uint8_t own[32];
    if (!ctx) {
        struct inf *f = inf_of(h);
        if (!f || !find_first(f, section, key, own))
            return FALSE;
        ctx = own;
    }
    const struct inf_line *l = ctx_line(ctx);
    if (!l)
        return FALSE;
    char text[2048];
    size_t n = 0;
    text[0] = 0;
    for (int k = 0; k < l->count && n < sizeof(text); k++)
        n += (size_t)ksnprintf(text + n, sizeof(text) - n, "%s%s", k ? "," : "", l->fields[k]);
    return put_text(text, false, wide, buf, size, required);
}

static BOOL WINAPI SetupGetLineTextW(const void *ctx, HANDLE h, const WCHAR *section, const WCHAR *key, WCHAR *buf,
                                     DWORD size, DWORD *required)
{
    char s[256], k[256];
    from_wide(section, s, sizeof(s));
    from_wide(key, k, sizeof(k));
    return line_text(ctx, h, s, key ? k : NULL, buf, size, required, true);
}

static BOOL WINAPI SetupGetLineTextA(const void *ctx, HANDLE h, const char *section, const char *key, char *buf,
                                     DWORD size, DWORD *required)
{
    char s[256], k[256];
    from_ansi(section, s, sizeof(s));
    from_ansi(key, k, sizeof(k));
    return line_text(ctx, h, s, key ? k : NULL, buf, size, required, false);
}

/* a value of [Version] */
static bool version_value(struct inf *f, const char *key, char *out, size_t cap)
{
    uint8_t ctx[32];
    out[0] = 0;
    if (!find_first(f, "Version", key, ctx))
        return false;
    const char *v = field(ctx_line(ctx), 1);
    str_copy(out, v ? v : "", cap);
    return out[0] != 0;
}

static bool parse_guid(const char *s, uint8_t out[16])
{
    if (strlen(s) != 38 || s[0] != '{' || s[37] != '}')
        return false;
    static const int at[16] = {7, 5, 3, 1, 12, 10, 17, 15, 20, 22, 25, 27, 29, 31, 33, 35};
    for (int i = 0; i < 16; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[at[i] + k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0)
                return false;
            v = v * 16 + d;
        }
        out[i] = (uint8_t)v;
    }
    return true;
}

static BOOL inf_class(const char *name, void *guid, void *buf, DWORD size, DWORD *required, bool wide)
{
    char path[PATH_MAX_LEN];
    inf_name(name, path, sizeof(path));
    struct inf *f = inf_load(path);
    if (!f) {
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return FALSE;
    }
    char cls[64], g[64];
    version_value(f, "Class", cls, sizeof(cls));
    version_value(f, "ClassGUID", g, sizeof(g));
    inf_free(f);
    uint8_t bin[16] = {0};
    if (!cls[0] && !parse_guid(g, bin)) {
        w32_set_error(ERROR_NO_ASSOCIATED_CLASS);
        return FALSE;
    }
    if (guid) {
        parse_guid(g, bin);
        memcpy(guid, bin, 16);
    }
    return put_text(cls, false, wide, buf, size, required);
}

static BOOL WINAPI SetupDiGetINFClassW(const WCHAR *name, void *guid, WCHAR *buf, DWORD size, DWORD *required)
{
    char n[PATH_MAX_LEN];
    from_wide(name, n, sizeof(n));
    return inf_class(n, guid, buf, size, required, true);
}

static BOOL WINAPI SetupDiGetINFClassA(const char *name, void *guid, char *buf, DWORD size, DWORD *required)
{
    char n[PATH_MAX_LEN];
    from_ansi(name, n, sizeof(n));
    return inf_class(n, guid, buf, size, required, false);
}

/* ---- installing a driver package ---- */

#define ENUM_KEY "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\"
#define CLASS_KEY "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Class\\"
#define SERVICE_KEY "HKLM\\SYSTEM\\CurrentControlSet\\Services\\"
#define STAGED_KEY "HKLM\\SYSTEM\\DriverDatabase\\DriverInfFiles\\"

struct install {
    struct inf *f;
    char src[PATH_MAX_LEN]; /* the folder the package's files are copied from */
    char hkr[256];          /* what HKR stands for in the section being carried out ("" when nothing) */
    char service[64];       /* the service an AddService line made the device's own */
    DWORD error;
    int files, values, services;
};

static void fail(struct install *in, DWORD error)
{
    if (!in->error)
        in->error = error;
}

/* the section as the INF decorates it for this system: name.NTamd64, name.NT, then name */
static int decorated(struct inf *f, const char *base, char *out, size_t cap)
{
    static const char *const suffix[] = {".NTamd64", ".NTx86", ".NT", ""};
    for (size_t i = 0; i < ARRAY_SIZE(suffix); i++) {
        ksnprintf(out, cap, "%s%s", base, suffix[i]);
        int s = find_section(f, out);
        if (s >= 0)
            return s;
    }
    return -1;
}

static const struct inf_line *line_of(struct inf *f, int s, int i)
{
    return &f->lines[f->sections[s].first + i];
}

/* the value of "key = value" in a section, first or nth field */
static const char *keyed(struct inf *f, const char *section, const char *key, int n)
{
    int s = find_section(f, section);
    for (int i = 0; s >= 0 && i < f->sections[s].count; i++) {
        const struct inf_line *l = line_of(f, s, i);
        if (l->key && !str_casecmp(l->key, key))
            return n < l->count ? l->fields[n] : "";
    }
    return NULL;
}

static void join(char *out, size_t cap, const char *a, const char *b)
{
    if (!b || !b[0]) {
        str_copy(out, a, cap);
        return;
    }
    size_t n = strlen(a);
    ksnprintf(out, cap, "%s%s%s", a, n && a[n - 1] != '\\' ? "\\" : "", b);
}

/* where a copy section's files go: [DestinationDirs], by the section's name or DefaultDestDir (11 when absent) */
static void dest_dir(struct install *in, const char *section, char *out, size_t cap)
{
    const char *id = section ? keyed(in->f, "DestinationDirs", section, 0) : NULL;
    const char *sub = section ? keyed(in->f, "DestinationDirs", section, 1) : NULL;
    if (!id) {
        id = keyed(in->f, "DestinationDirs", "DefaultDestDir", 0);
        sub = keyed(in->f, "DestinationDirs", "DefaultDestDir", 1);
    }
    long n = 11;
    char dir[PATH_MAX_LEN];
    if (id)
        parse_int(id, &n);
    if (!dirid_path(in->f, n, dir, sizeof(dir)))
        dirid_path(in->f, 11, dir, sizeof(dir));
    join(out, cap, dir, sub);
}

/* where a file of the package is: [SourceDisksFiles] gives its disk and folder, [SourceDisksNames] the disk's path */
static void source_of(struct install *in, const char *name, char *out, size_t cap)
{
    const char *disk = NULL, *sub = NULL, *path = NULL;
    static const char *const files[] = {"SourceDisksFiles.amd64", "SourceDisksFiles"};
    static const char *const names[] = {"SourceDisksNames.amd64", "SourceDisksNames"};
    for (size_t i = 0; i < 2 && !disk; i++) {
        disk = keyed(in->f, files[i], name, 0);
        sub = keyed(in->f, files[i], name, 1);
    }
    for (size_t i = 0; i < 2 && disk && !path; i++)
        path = keyed(in->f, names[i], disk, 3);
    char dir[PATH_MAX_LEN];
    join(dir, sizeof(dir), in->src, path && path[0] == '\\' ? path + 1 : path);
    char sub_dir[PATH_MAX_LEN];
    join(sub_dir, sizeof(sub_dir), dir, sub);
    join(out, cap, sub_dir, name);
}

static void copy_one(struct install *in, const char *dir, const char *dest, const char *source)
{
    char from_win[PATH_MAX_LEN], to_win[PATH_MAX_LEN], from[PATH_MAX_LEN], to[PATH_MAX_LEN], to_dir[PATH_MAX_LEN];
    source_of(in, source && source[0] ? source : dest, from_win, sizeof(from_win));
    join(to_win, sizeof(to_win), dir, dest);
    if (w32_path(from_win, from, sizeof(from)) || w32_path(to_win, to, sizeof(to)) ||
        w32_path(dir, to_dir, sizeof(to_dir))) {
        fail(in, ERROR_PATH_NOT_FOUND);
        return;
    }
    vfs_mkdirs(to_dir);
    if (vfs_copy(from, to) != 0) {
        klog("win32: inf: could not copy %s to %s", from_win, to_win);
        fail(in, ERROR_FILE_NOT_FOUND);
        return;
    }
    in->files++;
}

/* CopyFiles = section, section, @file */
static void copy_files(struct install *in, const struct inf_line *l)
{
    for (int k = 0; k < l->count; k++) {
        const char *v = l->fields[k];
        char dir[PATH_MAX_LEN];
        if (!v[0])
            continue;
        if (v[0] == '@') {
            dest_dir(in, NULL, dir, sizeof(dir));
            copy_one(in, dir, v + 1, v + 1);
            continue;
        }
        int s = find_section(in->f, v);
        if (s < 0) {
            fail(in, ERROR_SECTION_NOT_FOUND);
            continue;
        }
        dest_dir(in, v, dir, sizeof(dir));
        for (int i = 0; i < in->f->sections[s].count; i++) {
            const struct inf_line *c = line_of(in->f, s, i);
            const char *dest = field(c, 1), *source = field(c, 2);
            if (dest && dest[0])
                copy_one(in, dir, dest, source);
        }
    }
}

static bool reg_path(struct install *in, const char *root, const char *sub, char *out, size_t cap)
{
    const char *base;
    if (!str_casecmp(root, "HKR")) {
        if (!in->hkr[0])
            return false;
        base = in->hkr;
    } else if (!str_casecmp(root, "HKLM") || !str_casecmp(root, "HKCU") || !str_casecmp(root, "HKCR") ||
               !str_casecmp(root, "HKU")) {
        base = root;
    } else {
        return false;
    }
    join(out, cap, base, sub);
    return true;
}

static void reg_text(const char *key, const char *name, uint32_t type, const char *text, bool list)
{
    size_t n = strlen(text);
    size_t wn = w32_cp_to_wide(text, (int)n, NULL, 0, 65001);
    WCHAR *w = w32_alloc((wn + 2) * 2);
    if (!w)
        return;
    w32_cp_to_wide(text, (int)n, w, wn, 65001);
    for (size_t i = 0; list && i < wn; i++)
        if (w[i] == '\n')
            w[i] = 0;
    w[wn] = 0;
    w[wn + 1] = 0;
    w32_reg_set(key, name, type, w, (uint32_t)(wn + 1 + (list ? 1 : 0)) * 2);
    w32_free(w);
}

static void reg_dword(const char *key, const char *name, uint32_t v)
{
    w32_reg_set(key, name, 4, &v, 4);
}

/* AddReg sections: root, subkey, value name, flags, data */
static void add_reg(struct install *in, const char *section)
{
    int s = find_section(in->f, section);
    if (s < 0) {
        fail(in, ERROR_SECTION_NOT_FOUND);
        return;
    }
    for (int i = 0; i < in->f->sections[s].count; i++) {
        const struct inf_line *l = line_of(in->f, s, i);
        const char *root = field(l, 1), *sub = field(l, 2), *name = field(l, 3), *fl = field(l, 4);
        char key[300];
        long flags = 0;
        if (!root || !reg_path(in, root, sub, key, sizeof(key)))
            continue;
        if (fl && fl[0])
            parse_int(fl, &flags);
        uint32_t f = (uint32_t)flags;
        char probe[8];
        if (f & 0x4) { /* FLG_ADDREG_DELVAL */
            w32_reg_delete_value(key, name ? name : "");
            continue;
        }
        if (f & 0x10) /* FLG_ADDREG_KEYONLY */
            continue;
        if ((f & 0x2) && w32_reg_read(key, name ? name : "", probe, sizeof(probe))) /* NOCLOBBER */
            continue;
        if (f & 0x1) { /* binary data: a DWORD, another type, or bytes */
            uint32_t type = f >> 16;
            type = type == 1 ? 4u : type == 2 ? 0u : type == 0 ? 3u : type;
            uint8_t bytes[256];
            uint32_t n = 0;
            long v;
            if (type == 4 && l->count == 5 && parse_int(l->fields[4], &v)) {
                reg_dword(key, name, (uint32_t)v);
            } else {
                for (int k = 4; k < l->count && n < sizeof(bytes); k++)
                    bytes[n++] = (uint8_t)str_to_long(l->fields[k], NULL, 16);
                w32_reg_set(key, name ? name : "", type, bytes, n);
            }
        } else {
            uint32_t kind = (f >> 16) & 0xffff;
            char text[1024];
            size_t n = 0;
            text[0] = 0;
            for (int k = 4; k < l->count && n < sizeof(text); k++)
                n += (size_t)ksnprintf(text + n, sizeof(text) - n, "%s%s", k > 4 ? (kind == 1 ? "\n" : ",") : "",
                                       l->fields[k]);
            reg_text(key, name ? name : "", kind == 1 ? 7u : kind == 2 ? 2u : 1u, text, kind == 1);
        }
        in->values++;
    }
}

/* the path a service's binary is recorded under: \SystemRoot\... for files below C:\Windows */
static void image_path(const char *bin, char *out, size_t cap)
{
    if (!str_ncasecmp(bin, "C:\\Windows\\", 11))
        ksnprintf(out, cap, "\\SystemRoot\\%s", bin + 11);
    else
        str_copy(out, bin, cap);
}

/* AddService = name, flags, section: the service's key, as the service manager reads it */
static void add_service(struct install *in, const struct inf_line *l)
{
    const char *name = field(l, 1), *fl = field(l, 2), *section = field(l, 3);
    if (!name || !name[0])
        return;
    long flags = 0;
    if (fl && fl[0])
        parse_int(fl, &flags);
    if (flags & 0x2) /* SPSVCINST_ASSOCSERVICE */
        str_copy(in->service, name, sizeof(in->service));
    if (!section || !section[0])
        return; /* a null service: the device needs none */
    int s = find_section(in->f, section);
    if (s < 0) {
        fail(in, ERROR_SECTION_NOT_FOUND);
        return;
    }
    char key[160];
    ksnprintf(key, sizeof(key), SERVICE_KEY "%s", name);
    char saved[256];
    str_copy(saved, in->hkr, sizeof(saved));
    str_copy(in->hkr, key, sizeof(in->hkr));
    bool display = false;
    for (int i = 0; i < in->f->sections[s].count; i++) {
        const struct inf_line *d = line_of(in->f, s, i);
        const char *v = field(d, 1);
        long n;
        if (!d->key || !v)
            continue;
        if (!str_casecmp(d->key, "ServiceType") && parse_int(v, &n))
            reg_dword(key, "Type", (uint32_t)n);
        else if (!str_casecmp(d->key, "StartType") && parse_int(v, &n))
            reg_dword(key, "Start", (uint32_t)n);
        else if (!str_casecmp(d->key, "ErrorControl") && parse_int(v, &n))
            reg_dword(key, "ErrorControl", (uint32_t)n);
        else if (!str_casecmp(d->key, "ServiceBinary")) {
            char path[PATH_MAX_LEN];
            image_path(v, path, sizeof(path));
            reg_text(key, "ImagePath", 2, path, false);
        } else if (!str_casecmp(d->key, "DisplayName")) {
            reg_text(key, "DisplayName", 1, v, false);
            display = true;
        } else if (!str_casecmp(d->key, "Description"))
            reg_text(key, "Description", 1, v, false);
        else if (!str_casecmp(d->key, "LoadOrderGroup"))
            reg_text(key, "Group", 1, v, false);
        else if (!str_casecmp(d->key, "Dependencies")) {
            char list[512];
            size_t n2 = 0;
            list[0] = 0;
            for (int k = 0; k < d->count && n2 < sizeof(list); k++)
                n2 += (size_t)ksnprintf(list + n2, sizeof(list) - n2, "%s%s", k ? "\n" : "", d->fields[k]);
            reg_text(key, "DependOnService", 7, list, true);
        } else if (!str_casecmp(d->key, "AddReg"))
            for (int k = 0; k < d->count; k++)
                add_reg(in, d->fields[k]);
    }
    if (!display)
        reg_text(key, "DisplayName", 1, name, false);
    str_copy(in->hkr, saved, sizeof(in->hkr));
    in->services++;
}

/* the directives of an install section that change the system */
static void run_section(struct install *in, int s, bool files, bool registry)
{
    for (int i = 0; i < in->f->sections[s].count; i++) {
        const struct inf_line *l = line_of(in->f, s, i);
        if (!l->key)
            continue;
        if (files && !str_casecmp(l->key, "CopyFiles"))
            copy_files(in, l);
        else if (registry && !str_casecmp(l->key, "AddReg"))
            for (int k = 0; k < l->count; k++)
                add_reg(in, l->fields[k]);
    }
}

static void run_services(struct install *in, const char *section)
{
    int s = find_section(in->f, section);
    for (int i = 0; s >= 0 && i < in->f->sections[s].count; i++) {
        const struct inf_line *l = line_of(in->f, s, i);
        if (l->key && !str_casecmp(l->key, "AddService"))
            add_service(in, l);
    }
}

/* a models decoration this system takes: NTamd64 or NT, with an OS version no newer than 10.0 */
static int decoration_score(const char *d)
{
    int score;
    const char *p;
    if (!str_ncasecmp(d, "NTamd64", 7)) {
        score = 100;
        p = d + 7;
    } else if (!str_ncasecmp(d, "NTx86", 5) || !str_ncasecmp(d, "NTarm", 5) || !str_ncasecmp(d, "NTia64", 6)) {
        return -1;
    } else if (!str_ncasecmp(d, "NT", 2)) {
        score = 50;
        p = d + 2;
    } else {
        return -1;
    }
    long part[5] = {0};
    int parts = 0;
    while (*p == '.' && parts < 5) {
        const char *end;
        part[parts] = p[1] && p[1] != '.' ? str_to_long(p + 1, &end, 0) : 0;
        if (p[1] && p[1] != '.')
            p = end;
        else
            p++;
        parts++;
    }
    if (part[0] > 10 || (part[0] == 10 && part[1] > 0) || (parts >= 5 && part[4] > 19045))
        return -1;
    return score + parts;
}

/* the models section the [Manufacturer] line names for this system */
static int models_section(struct inf *f, const struct inf_line *m, char *out, size_t cap)
{
    int best = -1, score = -1;
    for (int k = 1; k < m->count; k++) {
        int sc = decoration_score(m->fields[k]);
        char name[256];
        ksnprintf(name, sizeof(name), "%s.%s", m->fields[0], m->fields[k]);
        int s = sc > score ? find_section(f, name) : -1;
        if (s >= 0) {
            best = s;
            score = sc;
            str_copy(out, name, cap);
        }
    }
    if (best < 0) {
        best = find_section(f, m->fields[0]);
        str_copy(out, m->fields[0], cap);
    }
    return best;
}

struct match {
    int rank; /* where the id stands in the device's list: hardware ids first; lower is better */
    char mfg[128], desc[256], section[128], id[200];
};

static bool split_next(const char **p, char *out, size_t cap)
{
    if (!**p)
        return false;
    const char *e = strchr(*p, '\n');
    size_t n = e ? (size_t)(e - *p) : strlen(*p);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, *p, n);
    out[n] = 0;
    *p = e ? e + 1 : *p + strlen(*p);
    return true;
}

/* the device's rank for one id, -1 when it does not have it */
static int id_rank(const char *hw, const char *compat, const char *id)
{
    char one[200];
    int r = 0;
    for (const char *p = hw; split_next(&p, one, sizeof(one)); r++)
        if (!str_casecmp(one, id))
            return r;
    r = 1000;
    for (const char *p = compat; split_next(&p, one, sizeof(one)); r++)
        if (!str_casecmp(one, id))
            return r;
    return -1;
}

static bool best_match(struct inf *f, int dev, struct match *best)
{
    char hw[1024], compat[1024];
    if (!w32_dev_property(dev, SPDRP_HARDWAREID, hw, sizeof(hw)))
        return false;
    if (!w32_dev_property(dev, SPDRP_COMPATIBLEIDS, compat, sizeof(compat)))
        compat[0] = 0;
    best->rank = -1;
    int m = find_section(f, "Manufacturer");
    for (int i = 0; m >= 0 && i < f->sections[m].count; i++) {
        const struct inf_line *ml = line_of(f, m, i);
        char models[256];
        if (!ml->count)
            continue;
        int s = models_section(f, ml, models, sizeof(models));
        for (int j = 0; s >= 0 && j < f->sections[s].count; j++) {
            const struct inf_line *l = line_of(f, s, j);
            for (int k = 1; k < l->count; k++) {
                int r = id_rank(hw, compat, l->fields[k]);
                if (r < 0 || (best->rank >= 0 && r >= best->rank))
                    continue;
                best->rank = r;
                str_copy(best->mfg, ml->key ? ml->key : ml->fields[0], sizeof(best->mfg));
                str_copy(best->desc, l->key ? l->key : "", sizeof(best->desc));
                str_copy(best->section, l->fields[0], sizeof(best->section));
                str_copy(best->id, l->fields[k], sizeof(best->id));
            }
        }
    }
    return best->rank >= 0;
}

/* the driver for one device: its install section carried out, then the device's keys pointing at it */
static bool install_device(struct install *in, int dev, const struct match *m, const char *inf_file)
{
    char dd[256], key[300], instance[128], driver[80], text[1024];
    int s = decorated(in->f, m->section, dd, sizeof(dd));
    if (s < 0 || !w32_dev_instance(dev, instance, sizeof(instance)) ||
        !w32_dev_property(dev, SPDRP_DRIVER, driver, sizeof(driver))) {
        fail(in, ERROR_SECTION_NOT_FOUND);
        return false;
    }
    char class_key[200], enum_key[200];
    ksnprintf(enum_key, sizeof(enum_key), ENUM_KEY "%s", instance);
    /* a USB device takes its setup class from its driver's INF (an FTDI adapter is under Ports once installed), as
       a bus that gives no class of its own does: its driver key moves with it */
    const char *inf_class = keyed(in->f, "Version", "ClassGUID", 0);
    if (inf_class && inf_class[0] == '{' && !str_ncasecmp(instance, "USB\\", 4)) {
        reg_text(enum_key, "ClassGUID", 1, inf_class, false);
        w32_dev_property(dev, SPDRP_DRIVER, driver, sizeof(driver));
    }
    ksnprintf(class_key, sizeof(class_key), CLASS_KEY "%s", driver);
    in->service[0] = 0;

    str_copy(in->hkr, class_key, sizeof(in->hkr));
    run_section(in, s, true, true);
    ksnprintf(key, sizeof(key), "%s.HW", dd);
    int hw = find_section(in->f, key);
    if (hw >= 0) {
        ksnprintf(in->hkr, sizeof(in->hkr), "%s\\Device Parameters", enum_key);
        run_section(in, hw, false, true);
    }
    ksnprintf(key, sizeof(key), "%s.Services", dd);
    in->hkr[0] = 0;
    run_services(in, key);
    if (in->error)
        return false;

    reg_text(enum_key, "DeviceDesc", 1, m->desc, false);
    reg_text(enum_key, "Mfg", 1, m->mfg, false);
    reg_text(enum_key, "Driver", 1, driver, false);
    if (in->service[0])
        reg_text(enum_key, "Service", 1, in->service, false);
    if (w32_dev_property(dev, SPDRP_HARDWAREID, text, sizeof(text)))
        reg_text(enum_key, "HardwareID", 7, text, true);
    if (w32_dev_property(dev, SPDRP_COMPATIBLEIDS, text, sizeof(text)))
        reg_text(enum_key, "CompatibleIDs", 7, text, true);
    if (w32_dev_property(dev, SPDRP_CLASS, text, sizeof(text)))
        reg_text(enum_key, "Class", 1, text, false);
    if (w32_dev_property(dev, SPDRP_CLASSGUID, text, sizeof(text)))
        reg_text(enum_key, "ClassGUID", 1, text, false);
    reg_dword(enum_key, "ConfigFlags", 0);

    reg_text(class_key, "DriverDesc", 1, m->desc, false);
    reg_text(class_key, "InfPath", 1, inf_file, false);
    reg_text(class_key, "InfSection", 1, dd, false);
    reg_text(class_key, "MatchingDeviceId", 1, m->id, false);
    const char *v = keyed(in->f, "Version", "Provider", 0);
    if (v)
        reg_text(class_key, "ProviderName", 1, v, false);
    v = keyed(in->f, "Version", "DriverVer", 0);
    if (v)
        reg_text(class_key, "DriverDate", 1, v, false);
    v = keyed(in->f, "Version", "DriverVer", 1);
    if (v)
        reg_text(class_key, "DriverVersion", 1, v, false);
    klog("win32: inf: %s installed for %s (%d files, %d values, %d services)", dd, instance, in->files, in->values,
         in->services);
    if (in->service[0])
        w32_driver_for_device(in->service);
    return true;
}

static bool same_file(const char *vfs, const char *data, size_t size)
{
    char *other = NULL;
    size_t n = 0;
    if (vfs_read_all(vfs, &other, &n) != 0)
        return false;
    bool same = n == size && !memcmp(other, data, size);
    kfree(other);
    return same;
}

/* the package's INF in C:\Windows\INF as oemN.inf (the same file already there is used again), and where its files
   are, for installs from that copy later */
static DWORD stage(const char *inf, bool no_overwrite, char *name, size_t cap)
{
    char vfs[PATH_MAX_LEN], *data = NULL;
    size_t size = 0;
    if (w32_path(inf, vfs, sizeof(vfs)) || vfs_read_all(vfs, &data, &size) != 0)
        return ERROR_FILE_NOT_FOUND;
    int free_slot = -1, misses = 0;
    DWORD result = ERROR_SUCCESS;
    for (int n = 0; n < 1000 && misses < 32; n++) {
        char win[64], path[PATH_MAX_LEN];
        ksnprintf(win, sizeof(win), "C:\\Windows\\INF\\oem%d.inf", n);
        if (w32_path(win, path, sizeof(path)))
            break;
        struct vstat st;
        if (vfs_stat(path, &st) != 0) {
            if (free_slot < 0)
                free_slot = n;
            misses++;
            continue;
        }
        misses = 0;
        if (same_file(path, data, size)) {
            ksnprintf(name, cap, "oem%d.inf", n);
            kfree(data);
            return no_overwrite ? ERROR_FILE_EXISTS : ERROR_SUCCESS;
        }
    }
    char win[64], path[PATH_MAX_LEN], dir[PATH_MAX_LEN];
    ksnprintf(win, sizeof(win), "C:\\Windows\\INF\\oem%d.inf", free_slot < 0 ? 0 : free_slot);
    if (free_slot < 0 || w32_path(win, path, sizeof(path)) || w32_path("C:\\Windows\\INF", dir, sizeof(dir))) {
        kfree(data);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    vfs_mkdirs(dir);
    if (vfs_write_all(path, data, size) != 0)
        result = ERROR_WRITE_FAULT;
    kfree(data);
    if (result)
        return result;
    ksnprintf(name, cap, "oem%d.inf", free_slot);
    char key[160], src[PATH_MAX_LEN];
    ksnprintf(key, sizeof(key), STAGED_KEY "%s", name);
    str_copy(src, inf, sizeof(src));
    char *slash = strrchr(src, '\\');
    const char *base = slash ? slash + 1 : src;
    w32_reg_write(key, "OriginalInf", base);
    if (slash)
        *slash = 0;
    w32_reg_write(key, "OriginalSource", slash ? src : ".");
    return ERROR_SUCCESS;
}

/* the folder an INF's files come from: its own, or for a staged oemN.inf the one it was staged from */
static void package_source(const struct inf *f, char *out, size_t cap)
{
    const char *name = strrchr(f->path, '\\');
    char key[160];
    name = name ? name + 1 : f->path;
    ksnprintf(key, sizeof(key), STAGED_KEY "%s", name);
    if (!str_ncasecmp(f->path, "C:\\Windows\\INF\\", 15) && w32_reg_read(key, "OriginalSource", out, cap) && out[0])
        return;
    str_copy(out, f->dir, cap);
}

/* stage the package and install it on the devices it has a driver for (those with hwid, when one is given) */
static DWORD install_package(const char *inf, const char *hwid, bool need_device, int *installed)
{
    char path[PATH_MAX_LEN], oem[64] = "";
    *installed = 0;
    if (!inf || !inf[0])
        return ERROR_INVALID_PARAMETER;
    inf_name(inf, path, sizeof(path));
    struct install in = {.f = inf_load(path)};
    if (!in.f)
        return ERROR_FILE_NOT_FOUND;
    if (find_section(in.f, "Version") < 0) {
        inf_free(in.f);
        return ERROR_WRONG_INF_STYLE;
    }
    package_source(in.f, in.src, sizeof(in.src));
    DWORD err = stage(path, false, oem, sizeof(oem));
    if (err) {
        inf_free(in.f);
        return err;
    }
    int count = w32_dev_count();
    for (int d = 0; d < count; d++) {
        struct match m;
        if (!best_match(in.f, d, &m))
            continue;
        if (hwid && hwid[0]) {
            char hw[1024], compat[1024];
            if (!w32_dev_property(d, SPDRP_HARDWAREID, hw, sizeof(hw)))
                continue;
            if (!w32_dev_property(d, SPDRP_COMPATIBLEIDS, compat, sizeof(compat)))
                compat[0] = 0;
            if (id_rank(hw, compat, hwid) < 0)
                continue;
        }
        if (install_device(&in, d, &m, oem))
            (*installed)++;
        else
            break;
    }
    err = in.error;
    inf_free(in.f);
    if (err)
        return err;
    return need_device && !*installed ? ERROR_NO_SUCH_DEVINST : ERROR_SUCCESS;
}

/* ---- netcfgx.dll: network components, installed by id rather than for a device ---- */

#ifndef ERROR_NOT_FOUND
#define ERROR_NOT_FOUND 1168u
#endif

/* the staged INF (oemN.inf) with a model whose id is this one: the INF loaded, with what the model says */
static struct inf *component_inf(const char *id, struct w32_net_component *c)
{
    int misses = 0;
    for (int n = 0; n < 1000 && misses < 32; n++) {
        char win[64];
        ksnprintf(win, sizeof(win), "C:\\Windows\\INF\\oem%d.inf", n);
        struct inf *f = inf_load(win);
        if (!f) {
            misses++;
            continue;
        }
        misses = 0;
        int m = find_section(f, "Manufacturer");
        for (int i = 0; m >= 0 && i < f->sections[m].count; i++) {
            const struct inf_line *ml = line_of(f, m, i);
            char models[256];
            int s = ml->count ? models_section(f, ml, models, sizeof(models)) : -1;
            for (int j = 0; s >= 0 && j < f->sections[s].count; j++) {
                const struct inf_line *l = line_of(f, s, j);
                for (int k = 1; k < l->count; k++) {
                    if (str_casecmp(l->fields[k], id))
                        continue;
                    memset(c, 0, sizeof(*c));
                    str_copy(c->desc, l->key ? l->key : id, sizeof(c->desc));
                    str_copy(c->inf, win + 15, sizeof(c->inf));
                    const char *cls = keyed(f, "Version", "ClassGUID", 0);
                    str_copy(c->cls, cls ? cls : "", sizeof(c->cls));
                    char dd[256];
                    if (decorated(f, l->fields[0], dd, sizeof(dd)) >= 0) {
                        str_copy(c->section, dd, sizeof(c->section));
                        const char *ch = keyed(f, dd, "Characteristics", 0);
                        long v;
                        if (ch && parse_int(ch, &v))
                            c->characteristics = (uint32_t)v;
                    }
                    return f;
                }
            }
        }
        inf_free(f);
    }
    return NULL;
}

uint32_t w32_inf_find_component(const char *id, struct w32_net_component *c)
{
    struct inf *f = id && id[0] ? component_inf(id, c) : NULL;
    if (!f)
        return ERROR_NOT_FOUND;
    inf_free(f);
    return c->section[0] ? ERROR_SUCCESS : ERROR_SECTION_NOT_FOUND;
}

/* the model's install section carried out with HKR at the component's key, then its services added */
uint32_t w32_inf_install_component(const char *id, const char *hkr, struct w32_net_component *c)
{
    struct install in = {.f = id && id[0] ? component_inf(id, c) : NULL};
    if (!in.f)
        return ERROR_NOT_FOUND;
    if (!c->section[0]) {
        inf_free(in.f);
        return ERROR_SECTION_NOT_FOUND;
    }
    package_source(in.f, in.src, sizeof(in.src));
    str_copy(in.hkr, hkr, sizeof(in.hkr));
    run_section(&in, find_section(in.f, c->section), true, true);
    char key[300];
    ksnprintf(key, sizeof(key), "%s.Services", c->section);
    in.hkr[0] = 0;
    run_services(&in, key);
    int s = find_section(in.f, key);
    for (int i = 0; s >= 0 && i < in.f->sections[s].count && c->nservices < (int)ARRAY_SIZE(c->services); i++) {
        const struct inf_line *l = line_of(in.f, s, i);
        const char *name = field(l, 1);
        if (l->key && !str_casecmp(l->key, "AddService") && name && name[0])
            str_copy(c->services[c->nservices++], name, sizeof(c->services[0]));
    }
    DWORD err = in.error;
    inf_free(in.f);
    return err;
}

/* newdev.dll */
static BOOL update_driver(const char *hwid, const char *inf, BOOL *reboot)
{
    int n;
    if (reboot)
        *reboot = FALSE;
    if (!hwid || !hwid[0]) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD err = install_package(inf, hwid, true, &n);
    w32_set_error(err);
    return err == ERROR_SUCCESS;
}

static BOOL WINAPI UpdateDriverForPlugAndPlayDevicesW(HANDLE owner, const WCHAR *hwid, const WCHAR *inf, DWORD flags,
                                                      BOOL *reboot)
{
    UNUSED(owner);
    UNUSED(flags);
    char h[256], i[PATH_MAX_LEN];
    from_wide(hwid, h, sizeof(h));
    from_wide(inf, i, sizeof(i));
    return update_driver(h, i, reboot);
}

static BOOL WINAPI UpdateDriverForPlugAndPlayDevicesA(HANDLE owner, const char *hwid, const char *inf, DWORD flags,
                                                      BOOL *reboot)
{
    UNUSED(owner);
    UNUSED(flags);
    char h[256], i[PATH_MAX_LEN];
    from_ansi(hwid, h, sizeof(h));
    from_ansi(inf, i, sizeof(i));
    return update_driver(h, i, reboot);
}

static BOOL install_driver(const char *inf, BOOL *reboot)
{
    int n;
    if (reboot)
        *reboot = FALSE;
    DWORD err = install_package(inf, NULL, false, &n);
    w32_set_error(err);
    return err == ERROR_SUCCESS;
}

static BOOL WINAPI DiInstallDriverW(HANDLE owner, const WCHAR *inf, DWORD flags, BOOL *reboot)
{
    UNUSED(owner);
    UNUSED(flags);
    char i[PATH_MAX_LEN];
    from_wide(inf, i, sizeof(i));
    return install_driver(i, reboot);
}

static BOOL WINAPI DiInstallDriverA(HANDLE owner, const char *inf, DWORD flags, BOOL *reboot)
{
    UNUSED(owner);
    UNUSED(flags);
    char i[PATH_MAX_LEN];
    from_ansi(inf, i, sizeof(i));
    return install_driver(i, reboot);
}

/* setupapi.dll: staging and unstaging */
static BOOL copy_oem_inf(const char *src, DWORD style, void *dest, DWORD size, DWORD *required, uint32_t *component,
                         bool wide)
{
    char name[64] = "", full[PATH_MAX_LEN];
    if (!src || !src[0]) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    char path[PATH_MAX_LEN];
    str_copy(path, src, sizeof(path));
    DWORD err = stage(path, (style & SP_COPY_NOOVERWRITE) != 0, name, sizeof(name));
    if (!name[0]) {
        w32_set_error(err);
        return FALSE;
    }
    ksnprintf(full, sizeof(full), "C:\\Windows\\INF\\%s", name);
    BOOL ok = put_text(full, false, wide, dest, size, required);
    if (ok && dest && component) /* points into the caller's buffer, at the file name */
        *component = (uint32_t)(uintptr_t)dest + (uint32_t)(15 * (wide ? 2 : 1));
    if (err) {
        w32_set_error(err);
        return FALSE;
    }
    return ok;
}

static BOOL WINAPI SetupCopyOEMInfW(const WCHAR *src, const WCHAR *media, DWORD media_type, DWORD style, WCHAR *dest,
                                    DWORD size, DWORD *required, uint32_t *component)
{
    UNUSED(media);
    UNUSED(media_type);
    char s[PATH_MAX_LEN];
    from_wide(src, s, sizeof(s));
    return copy_oem_inf(s, style, dest, size, required, component, true);
}

static BOOL WINAPI SetupCopyOEMInfA(const char *src, const char *media, DWORD media_type, DWORD style, char *dest,
                                    DWORD size, DWORD *required, uint32_t *component)
{
    UNUSED(media);
    UNUSED(media_type);
    char s[PATH_MAX_LEN];
    from_ansi(src, s, sizeof(s));
    return copy_oem_inf(s, style, dest, size, required, component, false);
}

static BOOL uninstall_oem_inf(const char *name)
{
    char win[PATH_MAX_LEN], vfs[PATH_MAX_LEN], key[160];
    const char *base = strrchr(name, '\\');
    base = base ? base + 1 : name;
    if (str_ncasecmp(base, "oem", 3)) {
        w32_set_error(ERROR_INVALID_NAME);
        return FALSE;
    }
    ksnprintf(win, sizeof(win), "C:\\Windows\\INF\\%s", base);
    if (w32_path(win, vfs, sizeof(vfs)) || vfs_unlink(vfs) != 0) {
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return FALSE;
    }
    ksnprintf(key, sizeof(key), STAGED_KEY "%s", base);
    w32_reg_delete_key(key);
    w32_set_error(ERROR_SUCCESS);
    return TRUE;
}

static BOOL WINAPI SetupUninstallOEMInfW(const WCHAR *name, DWORD flags, void *reserved)
{
    UNUSED(flags);
    UNUSED(reserved);
    char n[PATH_MAX_LEN];
    from_wide(name, n, sizeof(n));
    return uninstall_oem_inf(n);
}

static BOOL WINAPI SetupUninstallOEMInfA(const char *name, DWORD flags, void *reserved)
{
    UNUSED(flags);
    UNUSED(reserved);
    char n[PATH_MAX_LEN];
    from_ansi(name, n, sizeof(n));
    return uninstall_oem_inf(n);
}

/* setupapi.dll: an install section of an open INF carried out directly (SPINST_REGISTRY 4, SPINST_FILES 0x10) */
static BOOL install_section(HANDLE h, const char *section, DWORD flags, const char *root)
{
    struct inf *f = inf_of(h);
    if (!f)
        return FALSE;
    char dd[256];
    int s = decorated(f, section, dd, sizeof(dd));
    if (s < 0) {
        w32_set_error(ERROR_SECTION_NOT_FOUND);
        return FALSE;
    }
    struct install in = {.f = f};
    if (root && root[0])
        str_copy(in.src, root, sizeof(in.src));
    else
        package_source(f, in.src, sizeof(in.src));
    run_section(&in, s, (flags & 0x10) != 0, (flags & 0x4) != 0);
    w32_set_error(in.error);
    return in.error == 0;
}

static BOOL WINAPI SetupInstallFromInfSectionW(HANDLE owner, HANDLE h, const WCHAR *section, DWORD flags,
                                               HANDLE relkey, const WCHAR *root, DWORD copy, void *cb, void *ctx,
                                               HANDLE devinfo, void *devdata)
{
    UNUSED(owner);
    UNUSED(relkey);
    UNUSED(copy);
    UNUSED(cb);
    UNUSED(ctx);
    UNUSED(devinfo);
    UNUSED(devdata);
    char s[256], r[PATH_MAX_LEN];
    from_wide(section, s, sizeof(s));
    from_wide(root, r, sizeof(r));
    return install_section(h, s, flags, r);
}

static BOOL WINAPI SetupInstallFromInfSectionA(HANDLE owner, HANDLE h, const char *section, DWORD flags, HANDLE relkey,
                                               const char *root, DWORD copy, void *cb, void *ctx, HANDLE devinfo,
                                               void *devdata)
{
    UNUSED(owner);
    UNUSED(relkey);
    UNUSED(copy);
    UNUSED(cb);
    UNUSED(ctx);
    UNUSED(devinfo);
    UNUSED(devdata);
    char s[256], r[PATH_MAX_LEN];
    from_ansi(section, s, sizeof(s));
    from_ansi(root, r, sizeof(r));
    return install_section(h, s, flags, r);
}

static BOOL install_services(HANDLE h, const char *section)
{
    struct inf *f = inf_of(h);
    if (!f)
        return FALSE;
    if (find_section(f, section) < 0) {
        w32_set_error(ERROR_SECTION_NOT_FOUND);
        return FALSE;
    }
    struct install in = {.f = f};
    run_services(&in, section);
    w32_set_error(in.error);
    return in.error == 0;
}

static BOOL WINAPI SetupInstallServicesFromInfSectionW(HANDLE h, const WCHAR *section, DWORD flags)
{
    UNUSED(flags);
    char s[256];
    from_wide(section, s, sizeof(s));
    return install_services(h, s);
}

static BOOL WINAPI SetupInstallServicesFromInfSectionA(HANDLE h, const char *section, DWORD flags)
{
    UNUSED(flags);
    char s[256];
    from_ansi(section, s, sizeof(s));
    return install_services(h, s);
}

/* rundll32 setupapi,InstallHinfSection DefaultInstall 132 path\to.inf */
static void hinf_section(const char *cmd)
{
    char section[128] = "", path[PATH_MAX_LEN] = "";
    const char *p = cmd;
    while (*p == ' ')
        p++;
    size_t n = 0;
    while (*p && *p != ' ' && n + 1 < sizeof(section))
        section[n++] = *p++;
    section[n] = 0;
    while (*p == ' ')
        p++;
    while (*p && *p != ' ')
        p++; /* the reboot mode */
    while (*p == ' ')
        p++;
    str_copy(path, p, sizeof(path));
    str_trim(path);
    size_t len = strlen(path);
    if (len >= 2 && path[0] == '"' && path[len - 1] == '"') {
        memmove(path, path + 1, len - 2);
        path[len - 2] = 0;
    }
    HANDLE h = open_inf(path, NULL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    char dd[256];
    if (decorated(h, section, dd, sizeof(dd)) >= 0) {
        install_section(h, section, 0x14, NULL);
        char services[300];
        ksnprintf(services, sizeof(services), "%s.Services", dd);
        if (find_section(h, services) >= 0)
            install_services(h, services);
    }
    SetupCloseInfFile(h);
}

static void WINAPI InstallHinfSectionW(HANDLE owner, HANDLE inst, const WCHAR *cmd, int show)
{
    UNUSED(owner);
    UNUSED(inst);
    UNUSED(show);
    char c[PATH_MAX_LEN + 160];
    from_wide(cmd, c, sizeof(c));
    hinf_section(c);
}

static void WINAPI InstallHinfSectionA(HANDLE owner, HANDLE inst, const char *cmd, int show)
{
    UNUSED(owner);
    UNUSED(inst);
    UNUSED(show);
    char c[PATH_MAX_LEN + 160];
    from_ansi(cmd, c, sizeof(c));
    hinf_section(c);
}

/* difxapi.dll: the Driver Install Frameworks calls, returning error codes */
static DWORD WINAPI DriverPackagePreinstallW(const WCHAR *inf, DWORD flags)
{
    UNUSED(flags);
    char i[PATH_MAX_LEN], path[PATH_MAX_LEN], name[64];
    from_wide(inf, i, sizeof(i));
    inf_name(i, path, sizeof(path));
    return stage(path, false, name, sizeof(name));
}

static DWORD WINAPI DriverPackagePreinstallA(const char *inf, DWORD flags)
{
    UNUSED(flags);
    char i[PATH_MAX_LEN], path[PATH_MAX_LEN], name[64];
    from_ansi(inf, i, sizeof(i));
    inf_name(i, path, sizeof(path));
    return stage(path, false, name, sizeof(name));
}

static DWORD package_install(const char *inf, DWORD flags, BOOL *reboot)
{
    int n;
    if (reboot)
        *reboot = FALSE;
    DWORD err = install_package(inf, NULL, (flags & 0x8) != 0 /* ONLY_IF_DEVICE_PRESENT */, &n);
    return err == ERROR_SUCCESS && !n ? ERROR_NO_SUCH_DEVINST : err;
}

static DWORD WINAPI DriverPackageInstallW(const WCHAR *inf, DWORD flags, void *installer, BOOL *reboot)
{
    UNUSED(installer);
    char i[PATH_MAX_LEN];
    from_wide(inf, i, sizeof(i));
    return package_install(i, flags, reboot);
}

static DWORD WINAPI DriverPackageInstallA(const char *inf, DWORD flags, void *installer, BOOL *reboot)
{
    UNUSED(installer);
    char i[PATH_MAX_LEN];
    from_ansi(inf, i, sizeof(i));
    return package_install(i, flags, reboot);
}

static DWORD WINAPI DriverPackageUninstallW(const WCHAR *inf, DWORD flags, void *installer, BOOL *reboot)
{
    UNUSED(flags);
    UNUSED(installer);
    if (reboot)
        *reboot = FALSE;
    char i[PATH_MAX_LEN], path[PATH_MAX_LEN], name[64] = "";
    from_wide(inf, i, sizeof(i));
    inf_name(i, path, sizeof(path));
    DWORD err = stage(path, true, name, sizeof(name));
    if (err != ERROR_FILE_EXISTS)
        return err ? err : ERROR_SUCCESS;
    return uninstall_oem_inf(name) ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND;
}

static const struct w32_export inf_setupapi_exports[] = {
    W32_FN(SetupOpenInfFileW),
    W32_FN(SetupOpenInfFileA),
    W32_FN(SetupCloseInfFile),
    W32_FN(SetupOpenAppendInfFileW),
    W32_FN(SetupOpenAppendInfFileA),
    W32_FN(SetupFindFirstLineW),
    W32_FN(SetupFindFirstLineA),
    W32_FN(SetupFindNextLine),
    W32_FN(SetupFindNextMatchLineW),
    W32_FN(SetupFindNextMatchLineA),
    W32_FN(SetupGetLineCountW),
    W32_FN(SetupGetLineCountA),
    W32_FN(SetupGetLineByIndexW),
    W32_FN(SetupGetLineByIndexA),
    W32_FN(SetupGetFieldCount),
    W32_FN(SetupGetStringFieldW),
    W32_FN(SetupGetStringFieldA),
    W32_FN(SetupGetIntField),
    W32_FN(SetupGetMultiSzFieldW),
    W32_FN(SetupGetMultiSzFieldA),
    W32_FN(SetupGetLineTextW),
    W32_FN(SetupGetLineTextA),
    W32_FN(SetupDiGetINFClassW),
    W32_FN(SetupDiGetINFClassA),
    W32_FN(SetupCopyOEMInfW),
    W32_FN(SetupCopyOEMInfA),
    W32_FN(SetupUninstallOEMInfW),
    W32_FN(SetupUninstallOEMInfA),
    W32_FN(SetupInstallFromInfSectionW),
    W32_FN(SetupInstallFromInfSectionA),
    W32_FN(SetupInstallServicesFromInfSectionW),
    W32_FN(SetupInstallServicesFromInfSectionA),
    W32_FN(InstallHinfSectionW),
    W32_FN(InstallHinfSectionA),
};

W32_EXPORTS(inf_setupapi_module, "setupapi.dll", inf_setupapi_exports);

static const struct w32_export inf_newdev_exports[] = {
    W32_FN(UpdateDriverForPlugAndPlayDevicesW),
    W32_FN(UpdateDriverForPlugAndPlayDevicesA),
    W32_FN(DiInstallDriverW),
    W32_FN(DiInstallDriverA),
};

W32_EXPORTS(inf_newdev_module, "newdev.dll", inf_newdev_exports);

static const struct w32_export inf_difxapi_exports[] = {
    W32_FN(DriverPackagePreinstallW),
    W32_FN(DriverPackagePreinstallA),
    W32_FN(DriverPackageInstallW),
    W32_FN(DriverPackageInstallA),
    W32_FN(DriverPackageUninstallW),
};

W32_EXPORTS(inf_difxapi_module, "difxapi.dll", inf_difxapi_exports);

#endif
