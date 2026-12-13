/* Office documents: DOCX, XLSX and PPTX (Office Open XML) and OpenDocument (ODT/ODS/ODP), all zip files of XML.
   Only what shows the content is read: paragraphs, runs with bold/italic/size/colour, headings, tables, sheets as
   tables, slides with their text boxes and pictures. */

struct xtag {
    const char *name, *attrs;
    int nlen, alen;
    bool close, empty;
};

/* the next tag after *p; text holds what came before it (still encoded) */
static bool xml_next(const char **p, const char *end, struct xtag *t, const char **text, int *tlen)
{
    const char *s = *p;
    const char *lt = memchr(s, '<', (size_t)(end - s));
    if (!lt)
        return false;
    *text = s;
    *tlen = (int)(lt - s);
    s = lt + 1;
    if (s < end && (*s == '?' || *s == '!')) {
        const char *gt = memchr(s, '>', (size_t)(end - s));
        if (s + 2 < end && !memcmp(s, "!--", 3)) {
            for (gt = s; gt + 2 < end && memcmp(gt, "-->", 3); gt++)
                ;
            gt += 2;
        }
        if (!gt || gt >= end)
            return false;
        *p = gt + 1;
        t->name = "";
        t->nlen = 0;
        t->alen = 0;
        t->attrs = gt;
        t->close = t->empty = true;
        return true;
    }
    t->close = s < end && *s == '/';
    if (t->close)
        s++;
    t->name = s;
    while (s < end && *s != ' ' && *s != '>' && *s != '/' && *s != '\n' && *s != '\t' && *s != '\r')
        s++;
    t->nlen = (int)(s - t->name);
    t->attrs = s;
    char quote = 0;
    while (s < end && (quote || *s != '>')) {
        if (quote && *s == quote)
            quote = 0;
        else if (!quote && (*s == '"' || *s == '\''))
            quote = *s;
        s++;
    }
    if (s >= end)
        return false;
    t->empty = s[-1] == '/';
    t->alen = (int)(s - t->attrs) - (t->empty ? 1 : 0);
    *p = s + 1;
    return true;
}

static bool tag_is(const struct xtag *t, const char *name)
{
    return (int)strlen(name) == t->nlen && !memcmp(t->name, name, (size_t)t->nlen);
}

static int utf8_put(char *out, uint32_t c)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xc0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3f));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xe0 | c >> 12);
        out[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        out[2] = (char)(0x80 | (c & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | c >> 18);
    out[1] = (char)(0x80 | ((c >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3f));
    out[3] = (char)(0x80 | (c & 0x3f));
    return 4;
}

/* decodes entities; returns the length written */
static int xml_decode(const char *s, int n, char *out, int cap)
{
    int k = 0;
    for (int i = 0; i < n && k + 4 < cap; i++) {
        if (s[i] != '&') {
            out[k++] = s[i] == '\n' || s[i] == '\r' || s[i] == '\t' ? ' ' : s[i];
            continue;
        }
        const char *semi = memchr(s + i, ';', (size_t)MIN(n - i, 10));
        if (!semi) {
            out[k++] = '&';
            continue;
        }
        const char *e = s + i + 1;
        int len = (int)(semi - e);
        uint32_t c = '?';
        if (len == 3 && !memcmp(e, "amp", 3))
            c = '&';
        else if (len == 2 && !memcmp(e, "lt", 2))
            c = '<';
        else if (len == 2 && !memcmp(e, "gt", 2))
            c = '>';
        else if (len == 4 && !memcmp(e, "quot", 4))
            c = '"';
        else if (len == 4 && !memcmp(e, "apos", 4))
            c = '\'';
        else if (len > 1 && e[0] == '#')
            c = (uint32_t)str_to_long(e + (e[1] == 'x' ? 2 : 1), NULL, e[1] == 'x' ? 16 : 10);
        k += utf8_put(out + k, c ? c : '?');
        i = (int)(semi - s);
    }
    return k;
}

/* the value of an attribute of the tag, decoded */
static bool xml_attr(const struct xtag *t, const char *name, char *out, int cap)
{
    int n = (int)strlen(name);
    const char *s = t->attrs, *end = t->attrs + t->alen;
    while (s + n < end) {
        if ((s == t->attrs || s[-1] == ' ' || s[-1] == '\n' || s[-1] == '\t' || s[-1] == '\r') && !memcmp(s, name, (size_t)n) &&
            s[n] == '=' && s + n + 1 < end) {
            char q = s[n + 1];
            const char *v = s + n + 2, *ve = v;
            while (ve < end && *ve != q)
                ve++;
            int k = xml_decode(v, (int)(ve - v), out, cap);
            out[k] = 0;
            return true;
        }
        s++;
    }
    if (cap)
        out[0] = 0;
    return false;
}

static long xml_attr_num(const struct xtag *t, const char *name, long dflt)
{
    char v[32];
    return xml_attr(t, name, v, sizeof(v)) && v[0] ? str_to_long(v, NULL, 10) : dflt;
}

static uint32_t hex_color(const char *v)
{
    if (strlen(v) != 6)
        return 0xff000000;
    return 0xff000000 | (uint32_t)str_to_long(v, NULL, 16);
}

struct zip_find {
    const char *name;
    struct zip_entry found;
    bool ok;
};

static int zip_find_fn(const struct zip_entry *e, void *ctx)
{
    struct zip_find *f = ctx;
    if (e->name_len == strlen(f->name) && !memcmp(e->name, f->name, e->name_len)) {
        f->found = *e;
        f->ok = true;
        return 1;
    }
    return 0;
}

static char *zip_read(const uint8_t *zip, size_t size, const char *name, size_t *len)
{
    struct zip_find f = {name, {0}, false};
    zip_each(zip, size, zip_find_fn, &f);
    uint8_t *out;
    if (!f.ok || f.found.usize > (64u << 20) || zip_extract(zip, size, &f.found, &out))
        return NULL;
    *len = f.found.usize;
    return (char *)out;
}

/* ---- paragraphs of runs, shared by DOCX, ODF and slides ---- */

#define PARA_TEXT 16384
#define PARA_RUNS 256

struct para {
    char text[PARA_TEXT];
    int len;
    struct run runs[PARA_RUNS];
    int count;
};

static void para_add(struct para *p, const char *raw, int n, int style, int size, uint32_t color, bool decode)
{
    if (p->count == PARA_RUNS || n <= 0)
        return;
    int k = decode ? xml_decode(raw, n, p->text + p->len, PARA_TEXT - p->len)
                   : MIN(n, PARA_TEXT - p->len - 1);
    if (!decode)
        memcpy(p->text + p->len, raw, (size_t)k);
    if (k <= 0)
        return;
    struct run *last = p->count ? &p->runs[p->count - 1] : NULL;
    if (last && last->style == style && last->size == size && last->color == color &&
        last->s + last->n == p->text + p->len)
        last->n += k;
    else
        p->runs[p->count++] = (struct run){p->text + p->len, k, style, size, color};
    p->len += k;
}

static void para_flush(struct doc *d, struct para *p, int32_t after)
{
    flow_para(d, p->runs, p->count, after);
    p->len = p->count = 0;
}

/* ---- DOCX ---- */

static int docx_read(struct doc *d, const uint8_t *zip, size_t size)
{
    size_t len;
    char *xml = zip_read(zip, size, "word/document.xml", &len);
    if (!xml)
        return E_INVAL;
    struct para *p = kzalloc(sizeof(*p));
    if (!p) {
        kfree(xml);
        return E_NOMEM;
    }
    d->kind = "Word document";
    flow_start(d);
    const char *s = xml, *end = xml + len, *text;
    int tlen, psize = 11 * PT, rsize = psize, style = ST_NORMAL, list = 0;
    bool in_ppr = false, in_t = false, page_break = false, bold = false, italic = false, heading = false;
    uint32_t color = 0xff000000;
    struct xtag t;
    char v[64];
    while (xml_next(&s, end, &t, &text, &tlen)) {
        if (in_t && tlen)
            para_add(p, text, tlen, style, rsize, color, true);
        if (tag_is(&t, "w:t")) {
            in_t = !t.close && !t.empty;
        } else if (tag_is(&t, "w:p")) {
            if (!t.close) {
                psize = 11 * PT;
                d->align = 0;
                d->indent = 0;
                heading = false;
                list = 0;
                p->len = p->count = 0;
            }
            if (t.close || t.empty) {
                para_flush(d, p, heading ? 6 * PT : 4 * PT);
                if (page_break)
                    flow_break(d);
                page_break = false;
            }
        } else if (tag_is(&t, "w:pPr")) {
            in_ppr = !t.close && !t.empty;
        } else if (tag_is(&t, "w:pStyle") && xml_attr(&t, "w:val", v, sizeof(v))) {
            if (!str_ncasecmp(v, "Heading", 7) && v[7] >= '1' && v[7] <= '9') {
                psize = (22 - 2 * (v[7] - '1')) * PT;
                heading = true;
            } else if (!str_casecmp(v, "Title")) {
                psize = 28 * PT;
                heading = true;
            } else if (!str_casecmp(v, "Subtitle")) {
                psize = 15 * PT;
            } else if (!str_ncasecmp(v, "List", 4)) {
                list = 1;
            }
        } else if (tag_is(&t, "w:numPr") && !t.close) {
            list = 1;
        } else if (tag_is(&t, "w:jc") && in_ppr && xml_attr(&t, "w:val", v, sizeof(v))) {
            d->align = !strcmp(v, "center") ? 1 : 0;
        } else if (tag_is(&t, "w:r") && !t.close) {
            bold = heading;
            italic = false;
            rsize = psize;
            color = 0xff000000;
            style = bold ? ST_BOLD : ST_NORMAL;
            if (list && !p->len) {
                d->indent = 18 * PT;
                para_add(p, "\xe2\x80\xa2 ", 4, ST_NORMAL, rsize, color, false);
            }
        } else if (!in_ppr && (tag_is(&t, "w:b") || tag_is(&t, "w:i"))) {
            bool on = !xml_attr(&t, "w:val", v, sizeof(v)) || (strcmp(v, "0") && strcmp(v, "false"));
            if (t.name[2] == 'b')
                bold = on;
            else
                italic = on;
            style = bold ? ST_BOLD : italic ? ST_ITALIC : ST_NORMAL;
        } else if (!in_ppr && tag_is(&t, "w:sz")) {
            rsize = (int)xml_attr_num(&t, "w:val", 22) * PT / 2;
        } else if (!in_ppr && tag_is(&t, "w:color") && xml_attr(&t, "w:val", v, sizeof(v))) {
            color = hex_color(v);
        } else if (tag_is(&t, "w:tab")) {
            para_add(p, "    ", 4, style, rsize, color, false);
        } else if (tag_is(&t, "w:br")) {
            if (xml_attr(&t, "w:type", v, sizeof(v)) && !strcmp(v, "page"))
                page_break = true;
            else
                para_add(p, " ", 1, style, rsize, color, false);
        } else if (tag_is(&t, "w:tc") && t.close) {
            para_flush(d, p, 0);
        }
    }
    kfree(p);
    kfree(xml);
    return 0;
}

/* ---- OpenDocument: text:h and text:p of content.xml ---- */

static int odf_read(struct doc *d, const uint8_t *zip, size_t size)
{
    size_t len;
    char *xml = zip_read(zip, size, "content.xml", &len);
    if (!xml)
        return E_INVAL;
    struct para *p = kzalloc(sizeof(*p));
    if (!p) {
        kfree(xml);
        return E_NOMEM;
    }
    d->kind = "OpenDocument";
    flow_start(d);
    const char *s = xml, *end = xml + len, *text;
    int tlen, depth = 0, fsize = 11 * PT, style = ST_NORMAL;
    struct xtag t;
    while (xml_next(&s, end, &t, &text, &tlen)) {
        if (depth && tlen)
            para_add(p, text, tlen, style, fsize, 0xff000000, true);
        bool h = tag_is(&t, "text:h");
        if (h || tag_is(&t, "text:p")) {
            if (!t.close && !t.empty) {
                if (!depth++) {
                    int level = (int)xml_attr_num(&t, "text:outline-level", 1);
                    fsize = h ? (22 - 2 * CLAMP(level - 1, 0, 5)) * PT : 11 * PT;
                    style = h ? ST_BOLD : ST_NORMAL;
                }
            } else if (t.close && depth && !--depth) {
                para_flush(d, p, h ? 6 * PT : 4 * PT);
            } else if (t.empty && !depth) {
                para_flush(d, p, 4 * PT);
            }
        } else if (depth && (tag_is(&t, "text:s") || tag_is(&t, "text:tab"))) {
            para_add(p, "  ", tag_is(&t, "text:s") ? 1 : 2, style, fsize, 0xff000000, false);
        } else if (depth && tag_is(&t, "text:line-break")) {
            para_add(p, " ", 1, style, fsize, 0xff000000, false);
        } else if (tag_is(&t, "table:table-row") && t.close) {
            para_flush(d, p, 2 * PT);
        }
    }
    kfree(p);
    kfree(xml);
    return 0;
}

/* ---- XLSX: every sheet as a table ---- */

#define SHEET_ROWS 1000
#define SHEET_COLS 40

struct strings {
    char **s;
    int count, cap;
};

static void strings_free(struct strings *st)
{
    for (int i = 0; i < st->count; i++)
        kfree(st->s[i]);
    kfree(st->s);
}

static void shared_strings(const uint8_t *zip, size_t size, struct strings *st)
{
    size_t len;
    char *xml = zip_read(zip, size, "xl/sharedStrings.xml", &len);
    if (!xml)
        return;
    const char *s = xml, *end = xml + len, *text;
    int tlen;
    struct xtag t;
    char buf[1024];
    int n = 0;
    bool in_t = false;
    while (xml_next(&s, end, &t, &text, &tlen)) {
        if (in_t && tlen)
            n += xml_decode(text, tlen, buf + n, (int)sizeof(buf) - n);
        if (tag_is(&t, "t"))
            in_t = !t.close && !t.empty;
        else if (tag_is(&t, "si") && !t.close)
            n = 0;
        else if (tag_is(&t, "si") && t.close && doc_grow((void **)&st->s, &st->cap, st->count + 1, sizeof(char *), 1 << 20)) {
            buf[n] = 0;
            st->s[st->count++] = kstrdup(buf);
        }
    }
    kfree(xml);
}

static void sheet_names(const uint8_t *zip, size_t size, struct strings *st)
{
    size_t len;
    char *xml = zip_read(zip, size, "xl/workbook.xml", &len);
    if (!xml)
        return;
    const char *s = xml, *end = xml + len, *text;
    int tlen;
    struct xtag t;
    char name[96];
    while (xml_next(&s, end, &t, &text, &tlen))
        if (tag_is(&t, "sheet") && xml_attr(&t, "name", name, sizeof(name)) &&
            doc_grow((void **)&st->s, &st->cap, st->count + 1, sizeof(char *), 256))
            st->s[st->count++] = kstrdup(name);
    kfree(xml);
}

static void xlsx_sheet(struct doc *d, const char *xml, size_t len, const struct strings *shared, const char *name)
{
    char ***cells = kzalloc(SHEET_ROWS * sizeof(char **));
    if (!cells)
        return;
    int rows = 0, cols = 0, row = -1, col = 0;
    const char *s = xml, *end = xml + len, *text;
    int tlen;
    struct xtag t;
    char type[16], ref[16], buf[512];
    int n = 0;
    bool in_v = false;
    while (xml_next(&s, end, &t, &text, &tlen)) {
        if (in_v && tlen)
            n += xml_decode(text, tlen, buf + n, (int)sizeof(buf) - n - 1);
        if (tag_is(&t, "row") && !t.close) {
            row = (int)xml_attr_num(&t, "r", row + 2) - 1;
        } else if (tag_is(&t, "c") && !t.close) {
            xml_attr(&t, "t", type, sizeof(type));
            if (xml_attr(&t, "r", ref, sizeof(ref))) {
                col = 0;
                for (const char *c = ref; *c >= 'A' && *c <= 'Z'; c++)
                    col = col * 26 + (*c - 'A' + 1);
                col--;
            }
            n = 0;
        } else if ((tag_is(&t, "v") || tag_is(&t, "t")) && !t.empty) {
            in_v = !t.close;
        } else if (tag_is(&t, "c") && (t.close || t.empty)) {
            buf[n] = 0;
            if (n && row >= 0 && row < SHEET_ROWS && col >= 0 && col < SHEET_COLS) {
                const char *value = buf;
                if (!strcmp(type, "s")) {
                    long i = str_to_long(buf, NULL, 10);
                    value = i >= 0 && i < shared->count ? shared->s[i] : "";
                } else if (!strcmp(type, "b")) {
                    value = buf[0] == '1' ? "TRUE" : "FALSE";
                }
                if (!cells[row])
                    cells[row] = kzalloc(SHEET_COLS * sizeof(char *));
                if (cells[row]) {
                    kfree(cells[row][col]);
                    cells[row][col] = kstrdup(value);
                    rows = MAX(rows, row + 1);
                    cols = MAX(cols, col + 1);
                }
            }
            col++;
            n = 0;
        }
    }
    static char *empty_row[SHEET_COLS];
    for (int r = 0; r < rows; r++)
        if (!cells[r])
            cells[r] = empty_row;
    struct run title = {name, (int)strlen(name), ST_BOLD, 16 * PT, 0xff000000};
    flow_para(d, &title, 1, 6 * PT);
    if (rows)
        flow_table(d, cells, rows, cols, true);
    for (int r = 0; r < rows; r++)
        if (cells[r] != empty_row) {
            for (int c = 0; c < SHEET_COLS; c++)
                kfree(cells[r][c]);
            kfree(cells[r]);
        }
    kfree(cells);
}

static int xlsx_read(struct doc *d, const uint8_t *zip, size_t size)
{
    struct strings shared = {0}, names = {0};
    shared_strings(zip, size, &shared);
    sheet_names(zip, size, &names);
    d->kind = "Excel workbook";
    flow_start(d);
    int found = 0;
    for (int i = 1; i <= 64; i++) {
        char path[48];
        size_t len;
        ksnprintf(path, sizeof(path), "xl/worksheets/sheet%d.xml", i);
        char *xml = zip_read(zip, size, path, &len);
        if (!xml)
            continue;
        if (found++)
            flow_break(d);
        char name[32];
        ksnprintf(name, sizeof(name), "Sheet %d", i);
        xlsx_sheet(d, xml, len, &shared, i - 1 < names.count ? names.s[i - 1] : name);
        kfree(xml);
    }
    strings_free(&shared);
    strings_free(&names);
    return found ? 0 : E_INVAL;
}

/* ---- PPTX: a page per slide in the order of the presentation, its background, filled shapes, text boxes where
   they are and pictures; theme colours come from the slide master's theme and colour map ---- */

#define EMU 12700 /* per point */

/* "../media/image1.png" next to "ppt/slides/slide3.xml" is "ppt/media/image1.png"; "/ppt/..." is from the root */
static void part_resolve(const char *part, const char *target, char *out, int cap)
{
    if (target[0] == '/') {
        str_copy(out, target + 1, (size_t)cap);
        return;
    }
    char dir[128];
    str_copy(dir, part, sizeof(dir));
    char *slash = strrchr(dir, '/');
    *(slash ? slash : dir) = 0;
    while (!strncmp(target, "../", 3)) {
        target += 3;
        slash = strrchr(dir, '/');
        *(slash ? slash : dir) = 0;
    }
    if (!strncmp(target, "./", 2))
        target += 2;
    ksnprintf(out, (size_t)cap, dir[0] ? "%s/%s" : "%s%s", dir, target);
}

/* the target of relationship id (or, with id NULL, of the first relationship whose type ends in kind) of a part */
static void part_rel(const uint8_t *zip, size_t size, const char *part, const char *id, const char *kind, char *out,
                     int cap)
{
    out[0] = 0;
    char rels[160];
    const char *slash = strrchr(part, '/');
    int dlen = slash ? (int)(slash - part) : 0;
    ksnprintf(rels, sizeof(rels), "%.*s%s_rels/%s.rels", dlen, part, dlen ? "/" : "", slash ? slash + 1 : part);
    size_t len;
    char *xml = zip_read(zip, size, rels, &len);
    if (!xml)
        return;
    const char *s = xml, *end = xml + len, *text;
    int tlen;
    struct xtag t;
    char v[128], target[128];
    while (xml_next(&s, end, &t, &text, &tlen)) {
        if (!tag_is(&t, "Relationship") || !xml_attr(&t, "Target", target, sizeof(target)))
            continue;
        bool match = id ? xml_attr(&t, "Id", v, sizeof(v)) && !strcmp(v, id)
                        : xml_attr(&t, "Type", v, sizeof(v)) && strlen(v) >= strlen(kind) &&
                              !strcmp(v + strlen(v) - strlen(kind), kind);
        if (match) {
            part_resolve(part, target, out, cap);
            break;
        }
    }
    kfree(xml);
}

/* the theme: scheme colours by name (dk1 lt1 dk2 lt2 accent1-6 hlink folHlink), mapped through the master's clrMap */
#define THEME_COLORS 12
static const char *const pptx_theme_names[THEME_COLORS] = {"dk1",     "lt1",     "dk2",     "lt2",   "accent1",  "accent2",
                                                      "accent3", "accent4", "accent5", "accent6", "hlink", "folHlink"};
struct pptx_theme {
    uint32_t c[THEME_COLORS];
    char map[THEME_COLORS][10]; /* clrMap: bg1 tx1 bg2 tx2 to a scheme name */
};

static int pptx_theme_index(const char *name)
{
    for (int i = 0; i < THEME_COLORS; i++)
        if (!strcmp(name, pptx_theme_names[i]))
            return i;
    return -1;
}

static uint32_t pptx_theme_color(const struct pptx_theme *th, const char *name)
{
    static const char *const mapped[4] = {"bg1", "tx1", "bg2", "tx2"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(name, mapped[i]))
            name = th->map[i];
    if (!strcmp(name, "phClr"))
        name = th->map[1];
    int k = pptx_theme_index(name);
    return k >= 0 ? th->c[k] : 0xff000000;
}

static void pptx_theme_load(struct pptx_theme *th, const uint8_t *zip, size_t size, const char *master)
{
    static const uint32_t office[THEME_COLORS] = {0xff000000, 0xffffffff, 0xff44546a, 0xffe7e6e6, 0xff4472c4,
                                                  0xffed7d31, 0xffa5a5a5, 0xffffc000, 0xff5b9bd5, 0xff70ad47,
                                                  0xff0563c1, 0xff954f72};
    memcpy(th->c, office, sizeof(office));
    str_copy(th->map[0], "lt1", 10);
    str_copy(th->map[1], "dk1", 10);
    str_copy(th->map[2], "lt2", 10);
    str_copy(th->map[3], "dk2", 10);
    size_t len;
    char *xml = master[0] ? zip_read(zip, size, master, &len) : NULL;
    if (xml) {
        const char *s = xml, *end = xml + len, *text;
        int tlen;
        struct xtag t;
        static const char *const keys[4] = {"bg1", "tx1", "bg2", "tx2"};
        while (xml_next(&s, end, &t, &text, &tlen))
            if (tag_is(&t, "p:clrMap")) {
                for (int i = 0; i < 4; i++) {
                    char v[10];
                    if (xml_attr(&t, keys[i], v, sizeof(v)) && pptx_theme_index(v) >= 0)
                        str_copy(th->map[i], v, 10);
                }
                break;
            }
        kfree(xml);
    }
    char theme[128];
    part_rel(zip, size, master, NULL, "/theme", theme, sizeof(theme));
    xml = theme[0] ? zip_read(zip, size, theme, &len) : NULL;
    if (!xml)
        return;
    const char *s = xml, *end = xml + len, *text;
    int tlen, cur = -1;
    struct xtag t;
    char v[16];
    while (xml_next(&s, end, &t, &text, &tlen)) {
        if (tag_is(&t, "a:clrScheme") && t.close)
            break;
        if (t.name[0] == 'a' && t.name[1] == ':' && !t.close && !t.empty) {
            char name[16];
            ksnprintf(name, sizeof(name), "%.*s", MIN(t.nlen - 2, 15), t.name + 2);
            int k = pptx_theme_index(name);
            if (k >= 0)
                cur = k;
        } else if (cur >= 0 && tag_is(&t, "a:srgbClr") && xml_attr(&t, "val", v, sizeof(v))) {
            th->c[cur] = hex_color(v);
            cur = -1;
        } else if (cur >= 0 && tag_is(&t, "a:sysClr") && xml_attr(&t, "lastClr", v, sizeof(v))) {
            th->c[cur] = hex_color(v);
            cur = -1;
        }
    }
    kfree(xml);
}

/* lumMod/lumOff (in 1/1000 %) as PowerPoint applies them to a scheme colour, on the lightness of HSL */
static uint32_t color_lum(uint32_t c, long mod, long off)
{
    int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255);
    int mx = MAX(r, MAX(g, b)), mn = MIN(r, MIN(g, b));
    long l = (mx + mn) * 100000L / 510; /* 0..100000 */
    long nl = CLAMP(l * mod / 100000 + off, 0L, 100000L);
    if (mx == mn) {
        int v = (int)(nl * 255 / 100000);
        return 0xff000000u | (uint32_t)v * 0x010101u;
    }
    /* keep hue and saturation: scale the colour around grey of the new lightness */
    long s = l <= 50000 ? (mx - mn) * 100000L / (mx + mn) : (mx - mn) * 100000L / (510 - mx - mn);
    long c2 = (nl <= 50000 ? nl * 2 : (100000 - nl) * 2) * s / 100000; /* new chroma, 0..100000 */
    long oc = mx - mn, mid = (mx + mn) / 2;
    int ch[3] = {r, g, b};
    uint32_t out = 0xff000000u;
    for (int i = 0; i < 3; i++) {
        long v = nl * 255 / 100000 + (oc ? (ch[i] - mid) * c2 * 255 / 100000 / oc : 0);
        out |= (uint32_t)CLAMP(v, 0L, 255L) << (16 - 8 * i);
    }
    return out;
}

/* a colour element: srgbClr, schemeClr, sysClr or prstClr; NULL-free, 0 when it is none of them */
static uint32_t pptx_color(const struct xtag *t, const struct pptx_theme *th)
{
    char v[16];
    if (tag_is(t, "a:srgbClr") && xml_attr(t, "val", v, sizeof(v)))
        return hex_color(v);
    if (tag_is(t, "a:schemeClr") && xml_attr(t, "val", v, sizeof(v)))
        return pptx_theme_color(th, v);
    if (tag_is(t, "a:sysClr") && xml_attr(t, "lastClr", v, sizeof(v)))
        return hex_color(v);
    if (tag_is(t, "a:prstClr") && xml_attr(t, "val", v, sizeof(v)))
        return !strcmp(v, "white") ? 0xffffffff : 0xff000000;
    return 0;
}

static void pptx_picture(struct doc *d, const uint8_t *zip, size_t size, const char *path, int32_t x, int32_t y,
                         int32_t w, int32_t h)
{
    size_t len;
    char *data = zip_read(zip, size, path, &len);
    if (!data || !doc_grow((void **)&d->pics, &d->pic_cap, d->pic_count + 1, sizeof(struct picture), 512)) {
        kfree(data);
        return;
    }
    struct picture *pic = &d->pics[d->pic_count];
    if (picture_decode((const uint8_t *)data, len, pic) == 0) {
        struct item *it = doc_add(d, IT_IMAGE);
        if (it) {
            *it = (struct item){.kind = IT_IMAGE, .x = x, .y = y, .w = w, .h = h, .text = (uint32_t)d->pic_count};
            d->pic_count++;
        } else {
            picture_free(pic);
        }
    }
    kfree(data);
}

/* the background of a slide, its layout or its master (the first that has one): a colour, or a picture */
static bool pptx_background(struct doc *d, const uint8_t *zip, size_t size, const char *part,
                            const struct pptx_theme *th, int32_t sw, int32_t sh)
{
    size_t len;
    char *xml = zip_read(zip, size, part, &len);
    if (!xml)
        return false;
    const char *s = xml, *end = xml + len, *text;
    int tlen;
    struct xtag t;
    bool in_bg = false, done = false;
    char v[64];
    while (!done && xml_next(&s, end, &t, &text, &tlen)) {
        if (tag_is(&t, "p:bg")) {
            if (t.close)
                break;
            in_bg = true;
        } else if (!in_bg) {
            if (tag_is(&t, "p:spTree"))
                break;
        } else if (tag_is(&t, "a:blip") && xml_attr(&t, "r:embed", v, sizeof(v))) {
            char media[128];
            part_rel(zip, size, part, v, NULL, media, sizeof(media));
            if (media[0]) {
                int before = d->count;
                pptx_picture(d, zip, size, media, 0, 0, sw, sh);
                done = d->count > before;
            }
        } else {
            uint32_t c = pptx_color(&t, th);
            if (c) {
                if (!t.empty) { /* lumMod/lumOff follow inside */
                    long mod = 100000, off = 0;
                    struct xtag m;
                    while (xml_next(&s, end, &m, &text, &tlen) && !(m.close && m.nlen == t.nlen &&
                                                                    !memcmp(m.name, t.name, (size_t)t.nlen))) {
                        if (tag_is(&m, "a:lumMod"))
                            mod = xml_attr_num(&m, "val", 100000);
                        else if (tag_is(&m, "a:lumOff"))
                            off = xml_attr_num(&m, "val", 0);
                    }
                    c = color_lum(c, mod, off);
                }
                doc_shape(d, IT_RECT, 0, 0, sw, sh, c);
                done = true;
            }
        }
    }
    kfree(xml);
    return done;
}

static int pptx_read(struct doc *d, const uint8_t *zip, size_t size)
{
    size_t len;
    int32_t sw = 960 * PT, sh = 540 * PT;
    /* the slides in the presentation's order: its sldIdLst names them by relationship */
    enum { MAX_SLIDES = 500 };
    char (*slides)[64] = kzalloc(sizeof(char[64]) * MAX_SLIDES);
    if (!slides)
        return E_NOMEM;
    int nslides = 0;
    char *pres = zip_read(zip, size, "ppt/presentation.xml", &len);
    if (pres) {
        const char *s = pres, *end = pres + len, *text;
        int tlen;
        struct xtag t;
        char rid[32];
        while (xml_next(&s, end, &t, &text, &tlen))
            if (tag_is(&t, "p:sldSz")) {
                sw = (int32_t)(xml_attr_num(&t, "cx", 12192000) * PT / EMU);
                sh = (int32_t)(xml_attr_num(&t, "cy", 6858000) * PT / EMU);
            } else if (tag_is(&t, "p:sldId") && nslides < MAX_SLIDES && xml_attr(&t, "r:id", rid, sizeof(rid))) {
                part_rel(zip, size, "ppt/presentation.xml", rid, NULL, slides[nslides], 64);
                if (slides[nslides][0])
                    nslides++;
            }
        kfree(pres);
    }
    if (!nslides) /* no list: slide1.xml, slide2.xml... as they are numbered */
        for (int n = 1, miss = 0; n <= MAX_SLIDES && miss < 20 && nslides < MAX_SLIDES; n++) {
            ksnprintf(slides[nslides], 64, "ppt/slides/slide%d.xml", n);
            struct zip_find f = {slides[nslides], {0}, false};
            zip_each(zip, size, zip_find_fn, &f);
            if (f.ok)
                nslides++;
            else
                miss++;
        }
    struct para *p = kzalloc(sizeof(*p));
    struct pptx_theme *th = kzalloc(sizeof(*th));
    if (!p || !th) {
        kfree(p);
        kfree(th);
        kfree(slides);
        return E_NOMEM;
    }
    d->kind = "PowerPoint presentation";
    int found = 0;
    char master_loaded[128] = "?";
    for (int n = 0; n < nslides; n++) {
        const char *part = slides[n];
        char *xml = zip_read(zip, size, part, &len);
        if (!xml)
            continue;
        found++;
        doc_new_page(d, sw, sh);
        char layout[128], master[128];
        part_rel(zip, size, part, NULL, "/slideLayout", layout, sizeof(layout));
        master[0] = 0;
        if (layout[0])
            part_rel(zip, size, layout, NULL, "/slideMaster", master, sizeof(master));
        if (strcmp(master, master_loaded)) {
            pptx_theme_load(th, zip, size, master);
            str_copy(master_loaded, master, sizeof(master_loaded));
        }
        if (!pptx_background(d, zip, size, part, th, sw, sh) &&
            !(layout[0] && pptx_background(d, zip, size, layout, th, sw, sh)) && master[0])
            pptx_background(d, zip, size, master, th, sw, sh);
        uint32_t text_default = pptx_theme_color(th, "tx1");
        const char *s = xml, *end = xml + len, *text;
        int tlen, size_pt = 18 * PT, style = ST_NORMAL, auto_y = sh / 10;
        int32_t bx = 0, by = 0, bw = 0, bh = 0;
        bool in_t = false, in_shape = false, title = false, in_pic = false, bold = false;
        bool in_sppr = false, in_ln = false, in_rpr = false, in_style = false, no_fill = false, filled = false;
        bool in_grad = false;
        uint32_t color = text_default, shape_text = text_default, fill = 0, *target = NULL;
        char media[128];
        struct xtag t;
        char v[64];
        while (xml_next(&s, end, &t, &text, &tlen)) {
            if (in_t && tlen)
                para_add(p, text, tlen, style, size_pt, color, true);
            if ((tag_is(&t, "p:sp") || tag_is(&t, "p:pic") || tag_is(&t, "p:cxnSp")) && !t.close) {
                in_shape = true;
                in_pic = tag_is(&t, "p:pic");
                bx = by = bw = bh = 0;
                title = no_fill = filled = false;
                fill = 0;
                media[0] = 0;
                shape_text = text_default;
                d->fx = sw / 12;
                d->fy = auto_y;
                d->fw = sw * 10 / 12;
                d->fh = INT32_MAX / 2;
                d->align = 0;
                d->indent = 0;
            } else if ((tag_is(&t, "p:sp") || tag_is(&t, "p:pic") || tag_is(&t, "p:cxnSp")) && t.close) {
                if (in_pic && media[0] && bw > 0)
                    pptx_picture(d, zip, size, media, bx, by, bw, bh);
                in_shape = in_pic = false;
                auto_y = MAX(auto_y, d->fy + 8 * PT);
            } else if (in_shape && tag_is(&t, "p:spPr")) {
                in_sppr = !t.close && !t.empty;
                if (t.close && fill && !no_fill && bw > 0 && bh > 0) {
                    doc_shape(d, IT_RECT, bx, by, bw, bh, fill);
                    filled = true;
                }
            } else if (in_shape && tag_is(&t, "p:style")) {
                in_style = !t.close && !t.empty;
            } else if (in_style && tag_is(&t, "a:fillRef") && !t.close) {
                target = xml_attr_num(&t, "idx", 0) > 0 && !no_fill && !filled ? &fill : NULL;
                if (target)
                    fill = 0;
            } else if (in_style && tag_is(&t, "a:fillRef") && t.close) {
                if (target == &fill && fill && bw > 0 && bh > 0 && !in_pic) {
                    doc_shape(d, IT_RECT, bx, by, bw, bh, fill);
                    filled = true;
                }
                target = NULL;
            } else if (in_style && tag_is(&t, "a:fontRef")) {
                target = t.close || t.empty ? NULL : &shape_text;
            } else if (in_style && (tag_is(&t, "a:lnRef") || tag_is(&t, "a:effectRef"))) {
                target = NULL;
            } else if (in_sppr && tag_is(&t, "a:ln")) {
                in_ln = !t.close && !t.empty;
            } else if (in_sppr && !in_ln && tag_is(&t, "a:noFill")) {
                no_fill = true;
            } else if (in_sppr && !in_ln && tag_is(&t, "a:solidFill")) {
                target = t.close ? NULL : &fill;
            } else if (in_sppr && !in_ln && tag_is(&t, "a:gradFill")) {
                in_grad = !t.close && !t.empty;
                target = in_grad && !fill ? &fill : NULL;
            } else if (in_shape && tag_is(&t, "a:off")) {
                bx = (int32_t)(xml_attr_num(&t, "x", 0) * PT / EMU);
                by = (int32_t)(xml_attr_num(&t, "y", 0) * PT / EMU);
            } else if (in_shape && tag_is(&t, "a:ext") && xml_attr(&t, "cx", v, sizeof(v)) && (in_sppr || !bw)) {
                bw = (int32_t)(xml_attr_num(&t, "cx", 0) * PT / EMU);
                bh = (int32_t)(xml_attr_num(&t, "cy", 0) * PT / EMU);
                if (bw > 0) {
                    d->fx = bx + 7 * PT;
                    d->fy = by + 4 * PT;
                    d->fw = bw - 14 * PT;
                }
            } else if (in_shape && tag_is(&t, "p:ph")) {
                title = xml_attr(&t, "type", v, sizeof(v)) && (!strcmp(v, "title") || !strcmp(v, "ctrTitle"));
                if (title && !bw) {
                    d->fy = sh / 14;
                    d->align = 1;
                }
            } else if (in_pic && tag_is(&t, "a:blip") && xml_attr(&t, "r:embed", v, sizeof(v))) {
                part_rel(zip, size, part, v, NULL, media, sizeof(media));
            } else if (tag_is(&t, "a:p") && !t.close) {
                p->len = p->count = 0;
            } else if (tag_is(&t, "a:pPr") && xml_attr(&t, "algn", v, sizeof(v))) {
                d->align = !strcmp(v, "ctr") ? 1 : 0;
            } else if (tag_is(&t, "a:p") && t.close) {
                para_flush(d, p, 4 * PT);
            } else if (tag_is(&t, "a:r") && !t.close) {
                size_pt = (title ? 36 : 20) * PT;
                bold = title;
                style = bold ? ST_BOLD : ST_NORMAL;
                color = shape_text;
            } else if (tag_is(&t, "a:rPr") || tag_is(&t, "a:endParaRPr")) {
                in_rpr = !t.close && !t.empty;
                if (!t.close) {
                    long sz = xml_attr_num(&t, "sz", 0);
                    if (sz > 0 && tag_is(&t, "a:rPr"))
                        size_pt = (int)(sz * PT / 100);
                    if (xml_attr(&t, "b", v, sizeof(v)))
                        bold = v[0] == '1';
                    style = bold ? ST_BOLD : ST_NORMAL;
                }
            } else if (in_rpr && tag_is(&t, "a:solidFill")) {
                target = t.close ? NULL : tag_is(&t, "a:solidFill") && in_rpr ? &color : NULL;
            } else if (in_rpr && (tag_is(&t, "a:ln") || tag_is(&t, "a:highlight"))) {
                target = NULL;
            } else if (tag_is(&t, "a:t")) {
                in_t = !t.close && !t.empty;
            } else if (tag_is(&t, "a:br")) {
                para_add(p, " ", 1, style, size_pt, color, false);
            } else if (target && !t.close) {
                uint32_t c = pptx_color(&t, th);
                if (c) {
                    *target = c;
                    if (in_grad) /* the first stop of a gradient stands for it */
                        target = NULL;
                } else if (tag_is(&t, "a:lumMod")) {
                    *target = color_lum(*target, xml_attr_num(&t, "val", 100000), 0);
                } else if (tag_is(&t, "a:lumOff")) {
                    *target = color_lum(*target, 100000, xml_attr_num(&t, "val", 0));
                }
            }
        }
        kfree(xml);
    }
    kfree(p);
    kfree(th);
    kfree(slides);
    return found ? 0 : E_INVAL;
}

static int office_read(struct doc *d, const uint8_t *data, size_t size)
{
    size_t len;
    char *mime = zip_read(data, size, "mimetype", &len);
    if (mime) {
        kfree(mime);
        return odf_read(d, data, size);
    }
    struct zip_find f = {"word/document.xml", {0}, false};
    zip_each(data, size, zip_find_fn, &f);
    if (f.ok)
        return docx_read(d, data, size);
    f = (struct zip_find){"xl/workbook.xml", {0}, false};
    zip_each(data, size, zip_find_fn, &f);
    if (f.ok)
        return xlsx_read(d, data, size);
    f = (struct zip_find){"ppt/presentation.xml", {0}, false};
    zip_each(data, size, zip_find_fn, &f);
    if (f.ok)
        return pptx_read(d, data, size);
    return E_INVAL;
}
