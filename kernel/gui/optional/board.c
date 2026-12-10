#include <synth/codepage.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/module.h>
#include <synth/path.h>
#include <synth/picture.h>
#include <synth/string.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "../internal.h"

/* The infinite desktop (Settings -> Desktop & Dock -> Desktop: Board): the desktop becomes a board without
   edges, as on a whiteboard app. Notes, text, shapes, arrows that join them, drawing with a pen, frames that
   hold a part of the board, pictures and files; the files of the Desktop folder are on it too. Dragging the
   empty board moves it (and it glides on when let go), the wheel moves it up and down (with Shift sideways),
   Ctrl+wheel or the buttons at the bottom right zoom around the pointer, and a little map shows where
   everything is.

   Everything is in whole numbers: the board's points are pixels at 100 %, the view is where the window's
   corner is (in 1/256 of a point) and how big the board is drawn (1024 = 100 %). Only what is in view is
   drawn, small text is drawn as lines, and pictures are scaled the quick way while the board moves. Kept in
   ~/.board, a moment after a change and when the board closes. */

#define MAX_ITEMS 2048
#define ZOOM_MIN 48   /* 5 % */
#define ZOOM_MAX 8192 /* 800 % */
#define UNDO 40
#define NOTE_SIZE 200
#define GRID 40

enum kind { K_NOTE, K_TEXT, K_RECT, K_OVAL, K_LINK, K_PEN, K_FRAME, K_FILE, K_IMAGE, K_KINDS };
enum tool { T_SELECT, T_HAND, T_NOTE, T_TEXT, T_RECT, T_OVAL, T_LINK, T_PEN, T_ERASER, T_FRAME, T_TOOLS };

struct item {
    uint8_t kind, color;
    bool sel;
    uint32_t id;
    int x, y, w, h; /* on the board */
    uint32_t a, b;  /* an arrow: the ids of what it joins (0: a loose end at x,y or x+w,y+h) */
    char *text;     /* a note's words, a frame's title, a file's or picture's path */
    int16_t *pts;   /* a drawing: points from x, y, in pairs */
    int npts;
    struct canvas pic; /* a picture, made smaller once */
    bool pic_tried;
};

static const uint32_t palette[] = {0xfffff3a0, 0xffffc9dc, 0xffc8f2c2, 0xffc4e4ff,
                                   0xffdcd2ff, 0xffffd9ad, 0xffffffff, 0xffe3e3e8};
#define COLORS 8

static struct board {
    struct window *win;
    struct item *items;
    int count;
    uint32_t next_id;
    int64_t cx, cy; /* the board point at the window's corner, in 1/256 */
    int zoom;       /* 1024: 100 % */
    int zoom_to, zoom_ax, zoom_ay;
    int64_t vx, vy; /* gliding after a drag, 1/256 point per 16 ms */
    enum tool tool;
    int color;
    /* what the pointer is doing */
    enum { D_NONE, D_PAN, D_MOVE, D_RESIZE, D_BAND, D_CREATE, D_PEN, D_LINK, D_ERASE, D_MAP } drag;
    int px, py, sx, sy; /* the pointer now and where the drag started (window points) */
    int wx0, wy0;       /* where the drag started on the board */
    int target;         /* a resize, an arrow's start */
    int64_t last_x, last_y;
    uint64_t last_t;
    int16_t *stroke;
    int stroke_n, stroke_cap;
    int edit;    /* the note whose words are typed, -1: none */
    bool moving; /* drawn the quick way */
    bool map;
    bool changed;
    uint64_t changed_at, scanned_at;
    char *undo[UNDO], *redo[UNDO];
    int undo_n, redo_n;
    char *clip;
    struct canvas bg;
    const uint32_t *bg_from;
    bool bg_dark;
    int menu_item;
} *B;

/* ---- the view ---- */

static int to_sx(int wx)
{
    return (int)((((int64_t)wx << 8) - B->cx) * B->zoom >> 18);
}

static int to_sy(int wy)
{
    return (int)((((int64_t)wy << 8) - B->cy) * B->zoom >> 18);
}

static int to_wx(int sx)
{
    return (int)((((int64_t)sx << 18) / B->zoom + B->cx) >> 8);
}

static int to_wy(int sy)
{
    return (int)((((int64_t)sy << 18) / B->zoom + B->cy) >> 8);
}

static int scaled(int n)
{
    return (int)((int64_t)n * B->zoom >> 10);
}

static struct rect on_screen(const struct item *it)
{
    int x0 = to_sx(it->x), y0 = to_sy(it->y);
    return (struct rect){x0, y0, MAX(to_sx(it->x + it->w) - x0, 1), MAX(to_sy(it->y + it->h) - y0, 1)};
}

/* zooms to z keeping the board point under (ax, ay) where it is */
static void zoom_at(int z, int ax, int ay)
{
    z = CLAMP(z, ZOOM_MIN, ZOOM_MAX);
    int64_t wx = ((int64_t)ax << 18) / B->zoom + B->cx, wy = ((int64_t)ay << 18) / B->zoom + B->cy;
    B->zoom = z;
    B->cx = wx - ((int64_t)ax << 18) / z;
    B->cy = wy - ((int64_t)ay << 18) / z;
}

static void animate(void)
{
    if (B->win)
        wm_set_timer(B->win, 16);
}

static void redraw(void)
{
    if (B->win)
        wm_invalidate(B->win);
}

static void zoom_smooth(int z, int ax, int ay)
{
    B->zoom_to = CLAMP(z, ZOOM_MIN, ZOOM_MAX);
    B->zoom_ax = ax;
    B->zoom_ay = ay;
    animate();
}

/* ---- the items ---- */

static struct item *find(uint32_t id)
{
    for (int i = 0; id && i < B->count; i++)
        if (B->items[i].id == id)
            return &B->items[i];
    return NULL;
}

static void item_free(struct item *it)
{
    kfree(it->text);
    kfree(it->pts);
    canvas_free(&it->pic);
    memset(it, 0, sizeof(*it));
}

static void clear_all(void)
{
    for (int i = 0; i < B->count; i++)
        item_free(&B->items[i]);
    B->count = 0;
    B->edit = -1;
}

static struct item *add(enum kind kind, int x, int y, int w, int h, const char *text)
{
    if (B->count == MAX_ITEMS)
        return NULL;
    struct item *it = &B->items[B->count++];
    memset(it, 0, sizeof(*it));
    it->kind = (uint8_t)kind;
    it->id = ++B->next_id;
    it->x = x;
    it->y = y;
    it->w = w;
    it->h = h;
    it->color = (uint8_t)B->color;
    if (text) {
        size_t n = strlen(text) + 1;
        if ((it->text = kmalloc(n)) != NULL)
            memcpy(it->text, text, n);
    }
    return it;
}

static void remove_at(int i)
{
    uint32_t id = B->items[i].id;
    item_free(&B->items[i]);
    memmove(&B->items[i], &B->items[i + 1], sizeof(struct item) * (size_t)(B->count - i - 1));
    B->count--;
    memset(&B->items[B->count], 0, sizeof(struct item));
    /* arrows that joined it go too */
    for (int k = B->count - 1; k >= 0; k--)
        if (B->items[k].kind == K_LINK && (B->items[k].a == id || B->items[k].b == id))
            remove_at(k);
    if (B->edit >= B->count)
        B->edit = -1;
}

static bool has_box(const struct item *it)
{
    return it->kind != K_LINK;
}

/* an arrow's two ends: on the edge of what it joins, facing the other end */
static void edge_point(const struct item *it, int tx, int ty, int *ox, int *oy)
{
    int cx = it->x + it->w / 2, cy = it->y + it->h / 2, dx = tx - cx, dy = ty - cy;
    if (!dx && !dy) {
        *ox = cx;
        *oy = cy;
        return;
    }
    int hw = it->w / 2 + 6, hh = it->h / 2 + 6;
    /* scale (dx, dy) until it leaves the box */
    int64_t kx = dx ? (int64_t)hw * 1024 / ABS(dx) : INT32_MAX,
            ky = dy ? (int64_t)hh * 1024 / ABS(dy) : INT32_MAX;
    int64_t k = MIN(kx, ky);
    *ox = cx + (int)(dx * k / 1024);
    *oy = cy + (int)(dy * k / 1024);
}

static void link_ends(const struct item *it, int *x0, int *y0, int *x1, int *y1)
{
    const struct item *a = find(it->a), *b = find(it->b);
    int ax = a ? a->x + a->w / 2 : it->x, ay = a ? a->y + a->h / 2 : it->y;
    int bx = b ? b->x + b->w / 2 : it->x + it->w, by = b ? b->y + b->h / 2 : it->y + it->h;
    if (a)
        edge_point(a, bx, by, &ax, &ay);
    if (b)
        edge_point(b, ax, ay, &bx, &by);
    *x0 = ax;
    *y0 = ay;
    *x1 = bx;
    *y1 = by;
}

static int seg_dist(int px, int py, int x0, int y0, int x1, int y1)
{
    int64_t dx = x1 - x0, dy = y1 - y0, l = dx * dx + dy * dy;
    int64_t t = l ? ((int64_t)(px - x0) * dx + (int64_t)(py - y0) * dy) * 1024 / l : 0;
    t = CLAMP(t, 0, 1024);
    int qx = x0 + (int)(dx * t / 1024), qy = y0 + (int)(dy * t / 1024);
    int64_t ex = px - qx, ey = py - qy;
    int64_t d2 = ex * ex + ey * ey, r = 0;
    while ((r + 1) * (r + 1) <= d2 && r < 100000)
        r = r ? (r + d2 / r) / 2 : 1;
    while (r * r > d2)
        r--;
    return (int)r;
}

/* the topmost item under window point (x, y), frames last */
static int hit(int x, int y)
{
    int wx = to_wx(x), wy = to_wy(y), slack = (int)((int64_t)6 * 1024 / B->zoom) + 1;
    for (int pass = 0; pass < 2; pass++)
        for (int i = B->count - 1; i >= 0; i--) {
            const struct item *it = &B->items[i];
            if ((it->kind == K_FRAME) != (pass == 1))
                continue;
            if (it->kind == K_LINK) {
                int x0, y0, x1, y1;
                link_ends(it, &x0, &y0, &x1, &y1);
                if (seg_dist(wx, wy, x0, y0, x1, y1) <= slack)
                    return i;
                continue;
            }
            if (it->kind == K_PEN) {
                for (int k = 0; k + 3 < it->npts * 2; k += 2)
                    if (seg_dist(wx, wy, it->x + it->pts[k], it->y + it->pts[k + 1], it->x + it->pts[k + 2],
                                 it->y + it->pts[k + 3]) <= slack + 2)
                        return i;
                continue;
            }
            if (it->kind ==
                K_FRAME) { /* a frame is taken by its title or its edge, the inside is the board */
                bool title = wx >= it->x && wx < it->x + it->w && wy >= it->y - 30 && wy < it->y;
                bool edge =
                    rect_contains(
                        (struct rect){it->x - slack, it->y - slack, it->w + 2 * slack, it->h + 2 * slack}, wx,
                        wy) &&
                    !rect_contains(rect_inset((struct rect){it->x, it->y, it->w, it->h}, slack), wx, wy);
                if (title || edge)
                    return i;
                continue;
            }
            if (rect_contains((struct rect){it->x, it->y, it->w, it->h}, wx, wy))
                return i;
        }
    return -1;
}

static int selected_count(void)
{
    int n = 0;
    for (int i = 0; i < B->count; i++)
        n += B->items[i].sel;
    return n;
}

static void select_none(void)
{
    for (int i = 0; i < B->count; i++)
        B->items[i].sel = false;
}

/* ---- keeping it: one line an item ---- */

struct out {
    char *buf;
    size_t len, cap;
};

static void put(struct out *o, const char *s, size_t n)
{
    if (o->len + n + 1 > o->cap) {
        size_t cap = MAX(o->cap * 2, o->len + n + 256);
        char *grown = krealloc(o->buf, cap);
        if (!grown)
            return;
        o->buf = grown;
        o->cap = cap;
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
    o->buf[o->len] = 0;
}

static void putf(struct out *o, const char *fmt, long a, long b, long c, long d)
{
    char tmp[96];
    ksnprintf(tmp, sizeof(tmp), fmt, a, b, c, d);
    put(o, tmp, strlen(tmp));
}

static void put_text(struct out *o, const char *t)
{
    for (; t && *t; t++) {
        if (*t == '\n')
            put(o, "\\n", 2);
        else if (*t == '\\')
            put(o, "\\\\", 2);
        else
            put(o, t, 1);
    }
}

static void put_item(struct out *o, const struct item *it)
{
    putf(o, "%ld %ld %ld ", it->kind, it->color, (long)it->id, 0);
    putf(o, "%ld %ld %ld %ld ", it->x, it->y, it->w, it->h);
    putf(o, "%ld %ld %ld ", (long)it->a, (long)it->b, it->npts, 0);
    for (int k = 0; k < it->npts * 2; k++)
        putf(o, "%ld ", it->pts[k], 0, 0, 0);
    put(o, "|", 1);
    put_text(o, it->text);
    put(o, "\n", 1);
}

static char *serialize(bool only_selected)
{
    struct out o = {0};
    putf(&o, "board 1 %ld %ld %ld\n", (long)(B->cx >> 8), (long)(B->cy >> 8), B->zoom, 0);
    for (int i = 0; i < B->count; i++)
        if (!only_selected || B->items[i].sel)
            put_item(&o, &B->items[i]);
    return o.buf;
}

static bool number(const char **p, long *out)
{
    const char *s = *p;
    while (*s == ' ')
        s++;
    bool neg = *s == '-';
    if (neg)
        s++;
    if (*s < '0' || *s > '9')
        return false;
    long v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    *out = neg ? -v : v;
    *p = s;
    return true;
}

/* reads items in; with offset, as pasted copies (new ids, moved, selected) */
static void parse(const char *text, bool view, int dx, int dy, bool paste)
{
    const char *p = text;
    uint32_t base = B->next_id;
    if (!strncmp(p, "board 1 ", 8)) {
        p += 8;
        long x, y, z;
        if (number(&p, &x) && number(&p, &y) && number(&p, &z) && view) {
            B->cx = (int64_t)x << 8;
            B->cy = (int64_t)y << 8;
            B->zoom = B->zoom_to = (int)CLAMP(z, ZOOM_MIN, ZOOM_MAX);
        }
        p = strchr(p, '\n');
        p = p ? p + 1 : p;
    }
    uint32_t top = B->next_id;
    while (p && *p && B->count < MAX_ITEMS) {
        long v[10];
        int n = 0;
        while (n < 10 && number(&p, &v[n]))
            n++;
        const char *nl = strchr(p, '\n');
        if (n < 10 || v[0] < 0 || v[0] >= K_KINDS) {
            p = nl ? nl + 1 : NULL;
            continue;
        }
        struct item *it = &B->items[B->count++];
        memset(it, 0, sizeof(*it));
        it->kind = (uint8_t)v[0];
        it->color = (uint8_t)CLAMP(v[1], 0, COLORS - 1);
        it->id = paste ? base + (uint32_t)v[2] : (uint32_t)v[2];
        it->x = (int)v[3] + dx;
        it->y = (int)v[4] + dy;
        it->w = (int)v[5];
        it->h = (int)v[6];
        it->a = v[7] ? (paste ? base + (uint32_t)v[7] : (uint32_t)v[7]) : 0;
        it->b = v[8] ? (paste ? base + (uint32_t)v[8] : (uint32_t)v[8]) : 0;
        it->sel = paste;
        int pts = (int)CLAMP(v[9], 0, 100000);
        if (pts && (it->pts = kmalloc(sizeof(int16_t) * 2 * (size_t)pts)) != NULL) {
            long q;
            while (it->npts < pts && number(&p, &q) && (it->pts[2 * it->npts] = (int16_t)q, number(&p, &q))) {
                it->pts[2 * it->npts + 1] = (int16_t)q;
                it->npts++;
            }
        }
        const char *bar = strchr(p, '|');
        if (bar && (!nl || bar < nl)) {
            const char *e = nl ? nl : bar + strlen(bar);
            char *t = kmalloc((size_t)(e - bar));
            size_t k = 0;
            for (const char *s = bar + 1; t && s < e; s++) {
                if (*s == '\\' && s + 1 < e)
                    t[k++] = *++s == 'n' ? '\n' : *s;
                else
                    t[k++] = *s;
            }
            if (t) {
                t[k] = 0;
                if (k)
                    it->text = t;
                else
                    kfree(t);
            }
        }
        top = MAX(top, it->id);
        p = nl ? nl + 1 : NULL;
    }
    if (paste) /* arrows whose ends were not copied keep loose ends */
        for (int i = 0; i < B->count; i++)
            if (B->items[i].sel && B->items[i].kind == K_LINK) {
                if (B->items[i].a && !find(B->items[i].a))
                    B->items[i].a = 0;
                if (B->items[i].b && !find(B->items[i].b))
                    B->items[i].b = 0;
            }
    B->next_id = MAX(B->next_id, top);
}

static void board_path(char *out)
{
    path_join(user_home(), ".board", out, PATH_MAX_LEN);
}

static void save(void)
{
    char *s = serialize(false), path[PATH_MAX_LEN];
    board_path(path);
    if (s)
        vfs_write_all(path, s, strlen(s));
    kfree(s);
    B->changed = false;
}

/* every change: the board as it was goes on the undo list, and it is kept a moment later */
static void before_change(void)
{
    char *s = serialize(false);
    if (!s)
        return;
    if (B->undo_n == UNDO) {
        kfree(B->undo[0]);
        memmove(B->undo, B->undo + 1, sizeof(char *) * (UNDO - 1));
        B->undo_n--;
    }
    B->undo[B->undo_n++] = s;
    for (int i = 0; i < B->redo_n; i++)
        kfree(B->redo[i]);
    B->redo_n = 0;
    B->changed = true;
    B->changed_at = hal_ticks_ms();
}

static void restore(char **from, int *from_n, char **to, int *to_n)
{
    if (!*from_n)
        return;
    char *now = serialize(false);
    if (now && *to_n < UNDO)
        to[(*to_n)++] = now;
    else
        kfree(now);
    char *s = from[--*from_n];
    int64_t cx = B->cx, cy = B->cy;
    int z = B->zoom;
    clear_all();
    parse(s, false, 0, 0, false);
    B->cx = cx;
    B->cy = cy;
    B->zoom = z;
    kfree(s);
    B->changed = true;
    B->changed_at = hal_ticks_ms();
    redraw();
}

/* ---- the Desktop folder's files are on the board ---- */

static void desktop_files(void)
{
    char dir[PATH_MAX_LEN];
    path_join(user_home(), "Desktop", dir, sizeof(dir));
    size_t dl = strlen(dir);
    /* files that went away leave the board */
    for (int i = B->count - 1; i >= 0; i--) {
        struct item *it = &B->items[i];
        if ((it->kind == K_FILE || it->kind == K_IMAGE) && it->text && !strncmp(it->text, dir, dl) &&
            it->text[dl] == '/' && !vfs_exists(it->text))
            remove_at(i);
    }
    struct vdir d;
    if (vfs_opendir(dir, &d) != 0)
        return;
    struct vfs_dirent e;
    int placed = 0;
    while (vfs_readdir(&d, &e) == 0) {
        if (e.name[0] == '.')
            continue;
        char path[PATH_MAX_LEN];
        path_join(dir, e.name, path, sizeof(path));
        bool known = false;
        for (int i = 0; i < B->count && !known; i++)
            known = B->items[i].text && (B->items[i].kind == K_FILE || B->items[i].kind == K_IMAGE) &&
                    !strcmp(B->items[i].text, path);
        if (known)
            continue;
        /* new ones line up on the right of what is in view */
        int vw = (int)((int64_t)B->win->surface.w * 1024 / B->zoom);
        int x = to_wx(0) + vw - 140 - placed / 6 * 110, y = to_wy(0) + 60 + placed % 6 * 110;
        add(K_FILE, x, y, 96, 96, path);
        placed++;
    }
    vfs_closedir(&d);
    if (placed)
        redraw();
}

/* ---- drawing ---- */

static void build_bg(struct canvas *c)
{
    const struct canvas *wp = desktop_wallpaper(0);
    if (B->bg.px && B->bg.w == c->w && B->bg.h == c->h && B->bg_from == (wp ? wp->px : NULL) &&
        B->bg_dark == style.dark)
        return;
    canvas_free(&B->bg);
    if (!canvas_alloc(&B->bg, c->w, c->h))
        return;
    B->bg_from = wp ? wp->px : NULL;
    B->bg_dark = style.dark;
    struct rect all = B->win->frame;
    gfx_clear(&B->bg, (struct rect){0, 0, c->w, c->h}, style.dark ? RGB(30, 30, 34) : RGB(242, 242, 245));
    for (int i = 0; i < wm_screen_count(); i++) {
        const struct canvas *p = desktop_wallpaper(i);
        struct rect s = wm_screen_rect(i);
        if (p)
            gfx_blit(&B->bg, s.x - all.x, s.y - all.y, p, (struct rect){0, 0, p->w, p->h});
    }
    /* the wallpaper shows through, faintly: the board is a calm surface to work on */
    gfx_fill(&B->bg, (struct rect){0, 0, c->w, c->h},
             style.dark ? ALPHA(RGB(24, 24, 28), 214) : ALPHA(RGB(247, 247, 249), 222));
}

static void dots(struct canvas *c)
{
    int step = GRID;
    while ((int64_t)step * B->zoom >> 10 < 18)
        step *= 2;
    int64_t sstep = (int64_t)step * B->zoom; /* in 1/1024 window points */
    int wx0 = to_wx(0) / step * step - step, wy0 = to_wy(0) / step * step - step;
    uint32_t col = style.dark ? ALPHA(0xffffffffu, 34) : ALPHA(0, 30);
    int64_t fy = ((((int64_t)wy0 << 8) - B->cy) * B->zoom) >> 8;
    for (; fy >> 10 < c->h + 2; fy += sstep) {
        int y = (int)(fy >> 10);
        int64_t fx = ((((int64_t)wx0 << 8) - B->cx) * B->zoom) >> 8;
        for (; fx >> 10 < c->w + 2; fx += sstep) {
            int x = (int)(fx >> 10);
            if (x >= 0 && y >= 0)
                gfx_fill(c, (struct rect){x, y, 2, 2}, col);
        }
    }
}

/* the font nearest the size the words have at this zoom (17 points at 100 %), NULL: too small to read */
static const struct ui_font *font_for(int base)
{
    int want = (int)((int64_t)base * B->zoom >> 10);
    if (want < 8)
        return NULL;
    static const struct ui_font *const sizes[] = {&font_small, &font_sans, &font_title, &font_large,
#ifdef __x86_64__
                                                  &font_hero
#endif
    };
    const struct ui_font *best = sizes[0];
    for (size_t i = 0; i < ARRAY_SIZE(sizes); i++)
        if (sizes[i]->height <= want + want / 8)
            best = sizes[i];
    return best;
}

static void words(struct canvas *c, struct rect r, const char *text, int base, uint32_t color, bool center)
{
    if (!text || !*text || r.w < 6 || r.h < 4)
        return;
    const struct ui_font *f = font_for(base);
    struct canvas cl = *c;
    cl.clip = rect_intersect(c->clip, r);
    if (rect_empty(cl.clip))
        return;
    if (!f) { /* too small to read: lines where the words are */
        int lh = MAX(2, scaled(base + 6)), n = 1;
        for (const char *p = text; *p; p++)
            n += *p == '\n';
        for (int i = 0; i < MIN(n, 6) && i * lh < r.h; i++)
            gfx_fill(&cl, (struct rect){r.x, r.y + i * lh, r.w * (i == n - 1 ? 2 : 4) / 5, MAX(1, lh / 2)},
                     ALPHA(color, 90));
        return;
    }
    if (center) {
        int h = ui_wrap_text(NULL, (struct rect){0, 0, r.w, 0}, f, text, 0);
        r.y += MAX(0, (r.h - h) / 2);
        ui_wrap_text_align(&cl, r, f, text, color, ALIGN_CENTER);
    } else {
        ui_wrap_text(&cl, r, f, text, color);
    }
}

static uint32_t darker(uint32_t c)
{
    return color_mix(c, RGB(0, 0, 0), 110);
}

static void arrow_head(struct canvas *c, int x0, int y0, int x1, int y1, int size, int width, uint32_t col)
{
    int dx = x1 - x0, dy = y1 - y0;
    int len = MAX(1, ABS(dx) + ABS(dy));
    int ux = dx * 1024 / len, uy = dy * 1024 / len;
    int bx = x1 - ux * size / 1024, by = y1 - uy * size / 1024;
    gfx_thick_line(c, x1, y1, bx - uy * size / 2048, by + ux * size / 2048, width, col);
    gfx_thick_line(c, x1, y1, bx + uy * size / 2048, by - ux * size / 2048, width, col);
}

static enum icon_id file_icon(const char *path)
{
    if (vfs_is_dir(path))
        return ICON_FOLDER;
    const char *ext = path_ext(path);
    if (!ext)
        return ICON_FILE;
    if (!str_casecmp(ext, ".app"))
        return ICON_APP;
    if (picture_is_image(path))
        return ICON_IMAGE;
    if (str_in_list(ext + 1, "txt,md,c,h,log,ini,cfg,json,html"))
        return ICON_TEXT;
    if (str_in_list(ext + 1, "wav,mp3,ogg,flac"))
        return ICON_MUSIC;
    if (str_in_list(ext + 1, "mp4,avi,webm"))
        return ICON_VIDEO;
    if (!str_casecmp(ext, ".exe"))
        return ICON_APP;
    return ICON_FILE;
}

static void picture_of(struct item *it)
{
    if (it->pic_tried || !it->text)
        return;
    it->pic_tried = true;
    struct picture p;
    if (picture_load_fit(it->text, 640, 640, &p) != 0)
        return;
    int w = p.w, h = p.h;
    if (w > 640 || h > 640) {
        w = p.w >= p.h ? 640 : 640 * p.w / MAX(p.h, 1);
        h = p.h > p.w ? 640 : 640 * p.h / MAX(p.w, 1);
    }
    if (canvas_alloc(&it->pic, MAX(w, 1), MAX(h, 1))) {
        struct canvas src = canvas_make(p.px, p.w, p.h);
        for (int i = 0; i < p.w * p.h; i++)
            p.px[i] |= 0xff000000u;
        gfx_scale(&it->pic, (struct rect){0, 0, it->pic.w, it->pic.h}, &src, 255);
    }
    picture_free(&p);
}

static void draw_item(struct canvas *c, struct item *it, int index)
{
    struct rect r = on_screen(it);
    uint32_t col = palette[it->color % COLORS], ink = style.dark ? RGB(236, 236, 240) : RGB(28, 28, 30);
    int rad = MAX(2, scaled(10));
    switch (it->kind) {
    case K_NOTE:
        if (!B->moving && r.w > 24)
            gfx_drop_shadow(c, r, rad, MAX(2, scaled(10)), 34, MAX(1, scaled(3)));
        gfx_round(c, r, rad, col);
        words(c, rect_inset(r, scaled(14)), it->text, 17, RGB(28, 28, 30), false);
        break;
    case K_TEXT:
        words(c, r, it->text, 25, ink, false);
        break;
    case K_RECT:
    case K_OVAL: {
        if (it->kind == K_RECT) {
            gfx_round(c, r, rad, col);
            gfx_round_frame(c, r, rad, darker(col));
        } else {
            int rr = MIN(r.w, r.h) / 2;
            gfx_round(c, r, rr, col);
            gfx_round_frame(c, r, rr, darker(col));
        }
        words(c, rect_inset(r, scaled(10)), it->text, 17, RGB(28, 28, 30), true);
        break;
    }
    case K_LINK: {
        int x0, y0, x1, y1;
        link_ends(it, &x0, &y0, &x1, &y1);
        uint32_t lc = it->sel ? style.accent : (style.dark ? RGB(200, 200, 210) : RGB(80, 80, 90));
        int width = MAX(1, scaled(3));
        gfx_thick_line(c, to_sx(x0), to_sy(y0), to_sx(x1), to_sy(y1), width, lc);
        arrow_head(c, to_sx(x0), to_sy(y0), to_sx(x1), to_sy(y1), MAX(6, scaled(16)), width, lc);
        if (it->text)
            words(c,
                  (struct rect){(to_sx(x0) + to_sx(x1)) / 2 - scaled(80),
                                (to_sy(y0) + to_sy(y1)) / 2 - scaled(12), scaled(160), scaled(24)},
                  it->text, 15, ink, true);
        return;
    }
    case K_PEN: {
        uint32_t pc = it->color == 6 ? ink : darker(darker(col));
        int width = MAX(1, scaled(4));
        for (int k = 0; k + 3 < it->npts * 2; k += 2)
            gfx_thick_line(c, to_sx(it->x + it->pts[k]), to_sy(it->y + it->pts[k + 1]),
                           to_sx(it->x + it->pts[k + 2]), to_sy(it->y + it->pts[k + 3]), width, pc);
        break;
    }
    case K_FRAME: {
        gfx_round(c, r, rad, style.dark ? ALPHA(0xffffffffu, 16) : ALPHA(0xffffffffu, 150));
        gfx_round_frame(c, r, rad, style.dark ? ALPHA(0xffffffffu, 60) : ALPHA(0, 46));
        const struct ui_font *f = font_for(15);
        if (f)
            gfx_text_box(c, (struct rect){r.x + 2, r.y - f->height - 6, r.w, f->height + 2}, f,
                         it->text ? it->text : "Frame", style.secondary, ALIGN_LEFT);
        break;
    }
    case K_FILE: {
        int s = MAX(8, scaled(64));
        enum icon_id icon = file_icon(it->text ? it->text : "");
        gfx_icon(c, r.x + (r.w - s) / 2, r.y + scaled(4), icon, s);
        const struct ui_font *f = font_for(13);
        if (f && it->text) {
            struct rect lr = {r.x - scaled(20), r.y + scaled(72), r.w + scaled(40), f->height * 2 + 2};
            const char *name = path_basename(it->text);
            int tw = MIN(gfx_text_width(f, name) + 10, lr.w);
            gfx_round(c, (struct rect){lr.x + (lr.w - tw) / 2, lr.y, tw, f->height + 2}, 5,
                      style.dark ? ALPHA(0, 120) : ALPHA(0xffffffffu, 170));
            gfx_text_box(c, (struct rect){lr.x, lr.y, lr.w, f->height + 2}, f, name, ink, ALIGN_CENTER);
        }
        break;
    }
    case K_IMAGE:
        picture_of(it);
        if (it->pic.px) {
            if (!B->moving && r.w > 24)
                gfx_drop_shadow(c, r, 4, MAX(2, scaled(8)), 40, MAX(1, scaled(2)));
            if (B->moving || r.w > it->pic.w * 2)
                gfx_scale_fast(c, r, &it->pic, 255);
            else
                gfx_scale_smooth(c, r, &it->pic, 255);
        } else {
            gfx_round(c, r, rad, ALPHA(0x808080u, 60));
            gfx_icon(c, r.x + (r.w - MAX(8, scaled(64))) / 2, r.y + (r.h - MAX(8, scaled(64))) / 2,
                     ICON_IMAGE, MAX(8, scaled(64)));
        }
        break;
    }
    if (it->sel) {
        gfx_round_frame(c, rect_inset(r, -3), rad + 3, style.accent);
        if (selected_count() == 1 && it->kind != K_PEN)
            gfx_round(c, (struct rect){r.x + r.w - 5, r.y + r.h - 5, 10, 10}, 3, style.accent);
    }
    if (index == B->edit && (hal_ticks_ms() / 500) % 2 == 0) /* where the words are typed */
        gfx_fill(c, (struct rect){r.x + scaled(14), r.y + r.h - scaled(30), 2, MAX(6, scaled(18))},
                 style.accent);
}

/* the controls over the board: the tools on the left, the zoom and the map at the bottom right */
static const enum symbol_id tool_sym[T_TOOLS] = {SYM_MOUSE,   SYM_HAND, SYM_DOC,    SYM_TEXT,   SYM_RECT,
                                                 SYM_ELLIPSE, SYM_LINE, SYM_PENCIL, SYM_ERASER, SYM_CROP};
static const char *const tool_names[T_TOOLS] = {
    "Select (V)", "Move the board (H)", "Note (N)", "Text (T)",   "Rectangle (R)",
    "Oval (O)",   "Arrow (L)",          "Pen (P)",  "Eraser (E)", "Frame (F)"};
#define TOOL 36

static struct rect main_area(void)
{
    struct rect s = wm_work_area(0), f = B->win->frame;
    return (struct rect){s.x - f.x, s.y - f.y, s.w, s.h};
}

static struct rect toolbar_rect(void)
{
    struct rect a = main_area();
    int h = TOOL * (T_TOOLS + 2) + 16;
    return (struct rect){a.x + 14, a.y + MAX(10, (a.h - h) / 2), TOOL + 12, h};
}

static struct rect tool_rect(int i)
{
    struct rect t = toolbar_rect();
    return (struct rect){t.x + 6, t.y + 8 + i * TOOL + (i >= T_TOOLS ? 8 : 0), TOOL, TOOL};
}

static struct rect zoom_rect(void)
{
    struct rect a = main_area();
    return (struct rect){a.x + a.w - 226, a.y + a.h - 50, 212, 38};
}

static struct rect map_rect(void)
{
    struct rect z = zoom_rect();
    return (struct rect){z.x, z.y - 146, z.w, 136};
}

static bool bounds(struct rect *out)
{
    bool any = false;
    struct rect b = {0, 0, 0, 0};
    for (int i = 0; i < B->count; i++) {
        const struct item *it = &B->items[i];
        struct rect r = {it->x, it->y, MAX(it->w, 1), MAX(it->h, 1)};
        b = any ? rect_union(b, r) : r;
        any = true;
    }
    *out = b;
    return any;
}

static void draw_map(struct canvas *c)
{
    struct rect m = map_rect(), b;
    gfx_drop_shadow(c, m, 12, 10, 40, 2);
    gfx_round(c, m, 12, style.menu);
    gfx_round_frame(c, m, 12, style.separator);
    struct rect view = {to_wx(0), to_wy(0), to_wx(B->win->surface.w) - to_wx(0),
                        to_wy(B->win->surface.h) - to_wy(0)};
    b = bounds(&b) ? rect_union(b, view) : view;
    b = rect_inset(b, -MAX(b.w, b.h) / 20 - 20);
    int iw = m.w - 16, ih = m.h - 16;
    int64_t k = MAX((int64_t)b.w * 1024 / iw, (int64_t)b.h * 1024 / ih) + 1;
    int ox = m.x + 8 + (int)((iw - b.w * 1024 / k) / 2), oy = m.y + 8 + (int)((ih - b.h * 1024 / k) / 2);
    struct canvas cl = *c;
    cl.clip = rect_intersect(c->clip, rect_inset(m, 4));
    for (int i = 0; i < B->count; i++) {
        const struct item *it = &B->items[i];
        if (it->kind == K_LINK)
            continue;
        struct rect r = {ox + (int)((it->x - b.x) * 1024 / k), oy + (int)((it->y - b.y) * 1024 / k),
                         MAX(2, (int)(it->w * 1024 / k)), MAX(2, (int)(it->h * 1024 / k))};
        uint32_t col = it->kind == K_FRAME ? ALPHA(style.text, 40)
                       : it->kind == K_PEN ? ALPHA(style.text, 120)
                                           : palette[it->color % COLORS];
        gfx_fill(&cl, r, col);
    }
    struct rect v = {ox + (int)((view.x - b.x) * 1024 / k), oy + (int)((view.y - b.y) * 1024 / k),
                     MAX(4, (int)(view.w * 1024 / k)), MAX(4, (int)(view.h * 1024 / k))};
    gfx_fill(&cl, v, ALPHA(style.accent, 36));
    gfx_frame(&cl, v, style.accent);
}

/* where the map's point (x, y) is on the board: the map is drawn from the same bounds */
static void map_point(int x, int y, int *wx, int *wy)
{
    struct rect m = map_rect(), b;
    struct rect view = {to_wx(0), to_wy(0), to_wx(B->win->surface.w) - to_wx(0),
                        to_wy(B->win->surface.h) - to_wy(0)};
    b = bounds(&b) ? rect_union(b, view) : view;
    b = rect_inset(b, -MAX(b.w, b.h) / 20 - 20);
    int iw = m.w - 16, ih = m.h - 16;
    int64_t k = MAX((int64_t)b.w * 1024 / iw, (int64_t)b.h * 1024 / ih) + 1;
    int ox = m.x + 8 + (int)((iw - b.w * 1024 / k) / 2), oy = m.y + 8 + (int)((ih - b.h * 1024 / k) / 2);
    *wx = b.x + (int)((int64_t)(x - ox) * k / 1024);
    *wy = b.y + (int)((int64_t)(y - oy) * k / 1024);
}

static void draw_controls(struct canvas *c)
{
    struct rect t = toolbar_rect();
    gfx_drop_shadow(c, t, 14, 12, 46, 3);
    gfx_round(c, t, 14, style.menu);
    gfx_round_frame(c, t, 14, style.separator);
    for (int i = 0; i < T_TOOLS; i++) {
        struct rect r = tool_rect(i);
        bool on = B->tool == (enum tool)i, hot = rect_contains(r, B->px, B->py);
        if (on || hot)
            gfx_round(c, rect_inset(r, 2), 8, on ? ALPHA(style.accent, 46) : style.hover);
        gfx_symbol(c, r.x + 9, r.y + 9, tool_sym[i], 18, on ? style.accent : style.text);
    }
    gfx_fill(c, (struct rect){t.x + 10, tool_rect(T_TOOLS).y - 5, t.w - 20, 1}, style.separator);
    struct rect u = tool_rect(T_TOOLS), cr = tool_rect(T_TOOLS + 1);
    gfx_symbol(c, u.x + 9, u.y + 9, SYM_UNDO, 18, B->undo_n ? style.text : style.tertiary);
    gfx_circle(c, cr.x + TOOL / 2, cr.y + TOOL / 2, 9, palette[B->color]);
    gfx_ring(c, cr.x + TOOL / 2, cr.y + TOOL / 2, 10, ALPHA(0, 60));
    for (int i = 0; i < T_TOOLS + 2; i++) /* the name of the one under the pointer */
        if (rect_contains(tool_rect(i), B->px, B->py) && B->drag == D_NONE) {
            const char *name = i < T_TOOLS ? tool_names[i] : i == T_TOOLS ? "Undo (Ctrl+Z)" : "Color (1-8)";
            struct rect r = tool_rect(i);
            int tw = gfx_text_width(&font_small, name) + 16;
            struct rect tip = {t.x + t.w + 8, r.y + 7, tw, 22};
            gfx_round(c, tip, 7, style.menu);
            gfx_round_frame(c, tip, 7, style.separator);
            gfx_text_box(c, tip, &font_small, name, style.text, ALIGN_CENTER);
        }
    struct rect z = zoom_rect();
    gfx_drop_shadow(c, z, 12, 10, 40, 2);
    gfx_round(c, z, 12, style.menu);
    gfx_round_frame(c, z, 12, style.separator);
    gfx_symbol(c, z.x + 12, z.y + 11, SYM_MINUS, 16, style.text);
    char pct[16];
    ksnprintf(pct, sizeof(pct), "%d%%", (B->zoom * 100 + 512) / 1024);
    gfx_text_box(c, (struct rect){z.x + 36, z.y, 60, z.h}, &font_bold, pct, style.text, ALIGN_CENTER);
    gfx_symbol(c, z.x + 102, z.y + 11, SYM_PLUS, 16, style.text);
    gfx_symbol(c, z.x + 140, z.y + 11, SYM_MISSION, 16, style.text);
    gfx_symbol(c, z.x + 178, z.y + 11, SYM_WINDOW, 16, B->map ? style.accent : style.text);
    if (B->map)
        draw_map(c);
    if (!B->count) {
        static const char hint[] =
            "Double-click anywhere for a note. Drag the board to move it, Ctrl+wheel to zoom.";
        struct rect a = main_area();
        int tw = gfx_text_width(&font_sans, hint) + 40;
        struct rect r = {a.x + (a.w - tw) / 2, a.y + a.h / 2 - 22, tw, 44};
        gfx_round(c, r, 22, style.menu);
        gfx_text_box(c, r, &font_sans, hint, style.secondary, ALIGN_CENTER);
    }
}

static void paint(struct window *w, struct canvas *c)
{
    UNUSED(w);
    build_bg(c);
    if (B->bg.px)
        gfx_blit(c, 0, 0, &B->bg, (struct rect){0, 0, c->w, c->h});
    else
        gfx_clear(c, (struct rect){0, 0, c->w, c->h}, style.desktop);
    dots(c);
    struct rect view = {-40, -40, c->w + 80, c->h + 80};
    for (int pass = 0; pass < 2; pass++) /* frames under everything */
        for (int i = 0; i < B->count; i++) {
            struct item *it = &B->items[i];
            if ((it->kind == K_FRAME) != (pass == 0))
                continue;
            if (it->kind != K_LINK && rect_empty(rect_intersect(on_screen(it), view)))
                continue;
            draw_item(c, it, i);
        }
    /* what is being made */
    if (B->drag == D_BAND || B->drag == D_CREATE) {
        struct rect r = {MIN(B->sx, B->px), MIN(B->sy, B->py), ABS(B->px - B->sx), ABS(B->py - B->sy)};
        gfx_fill(c, r, ALPHA(style.accent, 30));
        gfx_frame(c, r, style.accent);
    }
    if (B->drag == D_LINK) {
        const struct item *a = B->target >= 0 && B->target < B->count ? &B->items[B->target] : NULL;
        int x0 = a ? to_sx(a->x + a->w / 2) : B->sx, y0 = a ? to_sy(a->y + a->h / 2) : B->sy;
        gfx_thick_line(c, x0, y0, B->px, B->py, 2, style.accent);
        arrow_head(c, x0, y0, B->px, B->py, 12, 2, style.accent);
    }
    if (B->drag == D_PEN)
        for (int k = 0; k + 3 < B->stroke_n * 2; k += 2)
            gfx_thick_line(c, to_sx(B->stroke[k]), to_sy(B->stroke[k + 1]), to_sx(B->stroke[k + 2]),
                           to_sy(B->stroke[k + 3]), MAX(1, scaled(4)), darker(darker(palette[B->color])));
    draw_controls(c);
}

/* ---- doing things ---- */

static void new_note_at(int x, int y)
{
    before_change();
    select_none();
    int wx = to_wx(x) - NOTE_SIZE / 2, wy = to_wy(y) - NOTE_SIZE / 2;
    struct item *it = add(K_NOTE, wx, wy, NOTE_SIZE, NOTE_SIZE, NULL);
    if (it) {
        it->sel = true;
        B->edit = B->count - 1;
    }
    B->tool = T_SELECT;
    redraw();
}

static void delete_selected(void)
{
    if (!selected_count())
        return;
    before_change();
    for (int i = B->count - 1; i >= 0; i--)
        if (B->items[i].sel)
            remove_at(i);
    B->edit = -1;
    redraw();
}

static void paste_at(int dx, int dy)
{
    if (B->clip) {
        before_change();
        select_none();
        parse(B->clip, false, dx, dy, true);
        redraw();
        return;
    }
    const char *t = gui_clipboard();
    if (t && *t) { /* words copied elsewhere become a note */
        before_change();
        select_none();
        struct item *it =
            add(K_NOTE, to_wx(B->px) - NOTE_SIZE / 2, to_wy(B->py) - NOTE_SIZE / 2, NOTE_SIZE, NOTE_SIZE, t);
        if (it)
            it->sel = true;
        redraw();
    }
}

static void fit(void)
{
    struct rect b, a = main_area();
    if (!bounds(&b)) {
        zoom_smooth(1024, a.x + a.w / 2, a.y + a.h / 2);
        return;
    }
    b = rect_inset(b, -60);
    int z = (int)MIN((int64_t)(a.w - 160) * 1024 / MAX(b.w, 1), (int64_t)(a.h - 120) * 1024 / MAX(b.h, 1));
    z = CLAMP(z, ZOOM_MIN, 2048);
    B->zoom = B->zoom_to = z;
    B->cx = ((int64_t)(b.x + b.w / 2) << 8) - ((int64_t)(a.x + a.w / 2) << 18) / z;
    B->cy = ((int64_t)(b.y + b.h / 2) << 8) - ((int64_t)(a.y + a.h / 2) << 18) / z;
    redraw();
}

static void recolor(int color)
{
    B->color = color;
    if (selected_count()) {
        before_change();
        for (int i = 0; i < B->count; i++)
            if (B->items[i].sel)
                B->items[i].color = (uint8_t)color;
    }
    redraw();
}

static void to_front(bool front)
{
    before_change();
    struct item *tmp = kmalloc(sizeof(struct item) * (size_t)MAX(B->count, 1));
    if (!tmp)
        return;
    int n = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < B->count; i++)
            if (B->items[i].sel == (front ? pass == 1 : pass == 0))
                tmp[n++] = B->items[i];
    memcpy(B->items, tmp, sizeof(struct item) * (size_t)n);
    kfree(tmp);
    B->edit = -1;
    redraw();
}

static const char *const item_menu[] = {
    "Edit Text", "Duplicate", "Bring to Front", "Send to Back", "",     "Yellow", "Pink",  "Green",
    "Blue",      "Purple",    "Orange",         "White",        "Gray", "",       "Delete"};
static const char *const board_menu[] = {
    "New Note", "New Text", "Paste", "", "Zoom to Fit", "Actual Size", "Show Map", "", "Classic Desktop"};

static void duplicate(void)
{
    char *s = serialize(true);
    if (!s)
        return;
    before_change();
    select_none();
    parse(s, false, 30, 30, true);
    kfree(s);
    redraw();
}

static void pick_item(struct window *w, int index)
{
    UNUSED(w);
    if (!B)
        return;
    if (index == 0) {
        for (int i = 0; i < B->count; i++)
            if (B->items[i].sel && B->items[i].kind != K_PEN && B->items[i].kind != K_FILE &&
                B->items[i].kind != K_IMAGE)
                B->edit = i;
    } else if (index == 1) {
        duplicate();
    } else if (index == 2 || index == 3) {
        to_front(index == 2);
    } else if (index >= 5 && index < 5 + COLORS) {
        recolor(index - 5);
    } else if (index == 14) {
        delete_selected();
    }
    redraw();
}

static void pick_board(struct window *w, int index)
{
    UNUSED(w);
    if (!B)
        return;
    switch (index) {
    case 0:
        new_note_at(B->sx, B->sy);
        break;
    case 1: {
        before_change();
        select_none();
        struct item *it = add(K_TEXT, to_wx(B->sx), to_wy(B->sy), 360, 44, NULL);
        if (it) {
            it->sel = true;
            B->edit = B->count - 1;
        }
        break;
    }
    case 2:
        paste_at(to_wx(B->sx) - 40, to_wy(B->sy) - 40);
        break;
    case 4:
        fit();
        break;
    case 5:
        zoom_smooth(1024, B->sx, B->sy);
        break;
    case 6:
        B->map = !B->map;
        break;
    case 8:
        gui_setting("desktopmode", "classic");
        break;
    }
    redraw();
}

/* typing into the note being edited */
static void type_key(int key)
{
    struct item *it = &B->items[B->edit];
    size_t n = it->text ? strlen(it->text) : 0;
    char buf[8];
    size_t add_n = 0;
    if (KEY_IS_TEXT(key))
        add_n = utf8_encode((uint32_t)KEY_TEXT_CP(key), buf);
    else if (key == KEY_ENTER || key == '\r')
        buf[0] = '\n', add_n = 1;
    else if (key >= 0x20 && key < 0x7f)
        buf[0] = (char)key, add_n = 1;
    if (key == KEY_BACKSPACE && n) {
        size_t k = n - 1;
        while (k && ((uint8_t)it->text[k] & 0xc0) == 0x80)
            k--;
        if (n == strlen(it->text))
            before_change();
        it->text[k] = 0;
    } else if (add_n && n < 4000) {
        char *t = kmalloc(n + add_n + 1);
        if (!t)
            return;
        if (n)
            memcpy(t, it->text, n);
        memcpy(t + n, buf, add_n);
        t[n + add_n] = 0;
        kfree(it->text);
        it->text = t;
        B->changed = true;
        B->changed_at = hal_ticks_ms();
    }
    /* a text grows with its words */
    if (it->kind == K_TEXT && it->text) {
        int lines = 1, width = 0, start = 0;
        for (int i = 0;; i++) {
            if (!it->text[i] || it->text[i] == '\n') {
                width = MAX(width, gfx_text_width_n(&font_title, it->text + start, (size_t)(i - start)));
                if (!it->text[i])
                    break;
                lines++;
                start = i + 1;
            }
        }
        it->w = MAX(120, width + 24);
        it->h = MAX(40, lines * font_title.height + 14);
    }
    redraw();
}

static void finish_pen(void)
{
    if (B->stroke_n < 2)
        return;
    int x0 = B->stroke[0], y0 = B->stroke[1], x1 = x0, y1 = y0;
    for (int k = 0; k < B->stroke_n; k++) {
        x0 = MIN(x0, B->stroke[2 * k]);
        y0 = MIN(y0, B->stroke[2 * k + 1]);
        x1 = MAX(x1, B->stroke[2 * k]);
        y1 = MAX(y1, B->stroke[2 * k + 1]);
    }
    if (x1 - x0 > 30000 || y1 - y0 > 30000)
        return;
    before_change();
    struct item *it = add(K_PEN, x0, y0, MAX(x1 - x0, 1), MAX(y1 - y0, 1), NULL);
    if (!it || !(it->pts = kmalloc(sizeof(int16_t) * 2 * (size_t)B->stroke_n)))
        return;
    for (int k = 0; k < B->stroke_n; k++) {
        it->pts[2 * k] = (int16_t)(B->stroke[2 * k] - x0);
        it->pts[2 * k + 1] = (int16_t)(B->stroke[2 * k + 1] - y0);
    }
    it->npts = B->stroke_n;
}

static void stroke_add(int wx, int wy)
{
    if (B->stroke_n == B->stroke_cap) {
        int cap = B->stroke_cap ? B->stroke_cap * 2 : 256;
        if (cap > 8192)
            return;
        int16_t *grown = krealloc(B->stroke, sizeof(int16_t) * 2 * (size_t)cap);
        if (!grown)
            return;
        B->stroke = grown;
        B->stroke_cap = cap;
    }
    B->stroke[2 * B->stroke_n] = (int16_t)CLAMP(wx, -32000, 32000);
    B->stroke[2 * B->stroke_n + 1] = (int16_t)CLAMP(wy, -32000, 32000);
    B->stroke_n++;
}

static bool on_controls(int x, int y)
{
    return rect_contains(toolbar_rect(), x, y) || rect_contains(zoom_rect(), x, y) ||
           (B->map && rect_contains(map_rect(), x, y));
}

static void controls_click(int x, int y)
{
    for (int i = 0; i < T_TOOLS; i++)
        if (rect_contains(tool_rect(i), x, y)) {
            B->tool = (enum tool)i;
            B->edit = -1;
        }
    if (rect_contains(tool_rect(T_TOOLS), x, y))
        restore(B->undo, &B->undo_n, B->redo, &B->redo_n);
    if (rect_contains(tool_rect(T_TOOLS + 1), x, y))
        recolor((B->color + 1) % COLORS);
    struct rect z = zoom_rect();
    if (rect_contains(z, x, y)) {
        struct rect a = main_area();
        int cx = a.x + a.w / 2, cy = a.y + a.h / 2, dx = x - z.x;
        if (dx < 34)
            zoom_smooth(B->zoom_to * 4 / 5, cx, cy);
        else if (dx < 96)
            zoom_smooth(1024, cx, cy);
        else if (dx < 130)
            zoom_smooth(B->zoom_to * 5 / 4, cx, cy);
        else if (dx < 168)
            fit();
        else
            B->map = !B->map;
    }
    if (B->map && rect_contains(map_rect(), x, y)) {
        B->drag = D_MAP;
        int wx, wy;
        map_point(x, y, &wx, &wy);
        B->cx = ((int64_t)wx << 8) - ((int64_t)B->win->surface.w << 17) / B->zoom;
        B->cy = ((int64_t)wy << 8) - ((int64_t)B->win->surface.h << 17) / B->zoom;
    }
    redraw();
}

static void mouse_down(struct window *w, const struct gui_event *e)
{
    int x = e->x, y = e->y, mods = hal_key_modifiers();
    B->px = B->sx = x;
    B->py = B->sy = y;
    B->wx0 = to_wx(x);
    B->wy0 = to_wy(y);
    B->vx = B->vy = 0;
    B->last_x = B->cx;
    B->last_y = B->cy;
    B->last_t = hal_ticks_ms();
    if (on_controls(x, y) && e->button == BUTTON_LEFT) {
        controls_click(x, y);
        return;
    }
    if (e->button == BUTTON_MIDDLE || (e->button == BUTTON_LEFT && B->tool == T_HAND)) {
        B->drag = D_PAN;
        return;
    }
    int at = hit(x, y);
    if (e->button == BUTTON_RIGHT) {
        if (at >= 0) {
            if (!B->items[at].sel) {
                select_none();
                B->items[at].sel = true;
            }
            ui_menu(w, x, y, item_menu, (int)ARRAY_SIZE(item_menu), pick_item);
        } else {
            ui_menu(w, x, y, board_menu, (int)ARRAY_SIZE(board_menu), pick_board);
        }
        redraw();
        return;
    }
    if (B->edit >= 0 && at != B->edit)
        B->edit = -1;
    switch (B->tool) {
    case T_NOTE:
    case T_TEXT:
    case T_RECT:
    case T_OVAL:
    case T_FRAME:
        B->drag = D_CREATE;
        return;
    case T_PEN:
        B->drag = D_PEN;
        B->stroke_n = 0;
        stroke_add(B->wx0, B->wy0);
        return;
    case T_ERASER:
        B->drag = D_ERASE;
        before_change();
        if (at >= 0 && B->items[at].kind == K_PEN)
            remove_at(at);
        redraw();
        return;
    case T_LINK:
        B->drag = D_LINK;
        B->target = at >= 0 && has_box(&B->items[at]) && B->items[at].kind != K_PEN ? at : -1;
        return;
    default:
        break;
    }
    if (at < 0) {
        if (e->clicks >= 2) {
            new_note_at(x, y);
            return;
        }
        if (!(mods & KEY_MOD_SHIFT))
            select_none();
        B->drag = (mods & KEY_MOD_SHIFT) ? D_BAND : D_PAN;
        redraw();
        return;
    }
    struct item *it = &B->items[at];
    if (e->clicks >= 2) {
        if (it->kind == K_FILE || it->kind == K_IMAGE) {
            if (it->text)
                gui_open_file(it->text);
        } else if (it->kind != K_PEN) {
            select_none();
            it->sel = true;
            B->edit = at;
        }
        redraw();
        return;
    }
    if (it->sel && selected_count() == 1 && it->kind != K_PEN && it->kind != K_LINK) {
        struct rect r = on_screen(it);
        if (rect_contains((struct rect){r.x + r.w - 9, r.y + r.h - 9, 16, 16}, x, y)) {
            before_change();
            B->drag = D_RESIZE;
            B->target = at;
            return;
        }
    }
    if (!it->sel) {
        if (!(mods & KEY_MOD_SHIFT))
            select_none();
        it->sel = true;
    } else if (mods & KEY_MOD_SHIFT) {
        it->sel = false;
    }
    /* a frame carries what is inside it */
    for (int i = 0; i < B->count; i++) {
        struct item *f = &B->items[i];
        if (f->kind != K_FRAME || !f->sel)
            continue;
        for (int k = 0; k < B->count; k++)
            if (k != i && B->items[k].kind != K_LINK &&
                rect_inside((struct rect){B->items[k].x, B->items[k].y, B->items[k].w, B->items[k].h},
                            (struct rect){f->x, f->y, f->w, f->h}))
                B->items[k].sel = true;
    }
    before_change();
    B->drag = D_MOVE;
    redraw();
}

static void mouse_move(const struct gui_event *e)
{
    int x = e->x, y = e->y, dx = x - B->px, dy = y - B->py;
    bool hover_controls = on_controls(x, y) || on_controls(B->px, B->py);
    B->px = x;
    B->py = y;
    switch (B->drag) {
    case D_PAN: {
        B->cx -= ((int64_t)dx << 18) / B->zoom;
        B->cy -= ((int64_t)dy << 18) / B->zoom;
        uint64_t now = hal_ticks_ms();
        if (now - B->last_t >= 16) { /* how fast it goes, for the glide after */
            int64_t dt = (int64_t)(now - B->last_t);
            B->vx = (B->cx - B->last_x) * 16 / dt;
            B->vy = (B->cy - B->last_y) * 16 / dt;
            B->last_x = B->cx;
            B->last_y = B->cy;
            B->last_t = now;
        }
        B->moving = true;
        break;
    }
    case D_MOVE: {
        int wx = to_wx(x), wy = to_wy(y), mx = wx - B->wx0, my = wy - B->wy0;
        if (!mx && !my)
            return;
        for (int i = 0; i < B->count; i++)
            if (B->items[i].sel) {
                B->items[i].x += mx;
                B->items[i].y += my;
            }
        B->wx0 = wx;
        B->wy0 = wy;
        break;
    }
    case D_RESIZE: {
        struct item *it = &B->items[B->target];
        it->w = MAX(24, to_wx(x) - it->x);
        it->h = MAX(16, to_wy(y) - it->y);
        if (hal_key_modifiers() & KEY_MOD_SHIFT)
            it->h = it->w;
        break;
    }
    case D_PEN: {
        int wx = to_wx(x), wy = to_wy(y), n = B->stroke_n;
        int step = (int)(((int64_t)2 << 10) / B->zoom) + 1; /* a point every 2 screen pixels */
        if (!n || ABS(wx - B->stroke[2 * n - 2]) + ABS(wy - B->stroke[2 * n - 1]) >= step)
            stroke_add(wx, wy);
        break;
    }
    case D_ERASE: {
        int at = hit(x, y);
        if (at >= 0 && B->items[at].kind == K_PEN)
            remove_at(at);
        break;
    }
    case D_MAP: {
        int wx, wy;
        map_point(x, y, &wx, &wy);
        B->cx = ((int64_t)wx << 8) - ((int64_t)B->win->surface.w << 17) / B->zoom;
        B->cy = ((int64_t)wy << 8) - ((int64_t)B->win->surface.h << 17) / B->zoom;
        break;
    }
    case D_BAND: {
        struct rect r = {to_wx(MIN(B->sx, x)), to_wy(MIN(B->sy, y)), 0, 0};
        r.w = to_wx(MAX(B->sx, x)) - r.x;
        r.h = to_wy(MAX(B->sy, y)) - r.y;
        for (int i = 0; i < B->count; i++) {
            struct item *it = &B->items[i];
            it->sel = it->kind != K_LINK &&
                      !rect_empty(rect_intersect(r, (struct rect){it->x, it->y, it->w, it->h}));
        }
        break;
    }
    case D_NONE:
        if (!hover_controls && !(B->edit >= 0))
            return;
        break;
    default:
        break;
    }
    redraw();
}

static void mouse_up(const struct gui_event *e)
{
    int x = e->x, y = e->y;
    switch (B->drag) {
    case D_PAN:
        B->moving = false;
        if (hal_ticks_ms() - B->last_t > 80)
            B->vx = B->vy = 0;
        if (B->vx || B->vy)
            animate();
        break;
    case D_CREATE: {
        before_change();
        select_none();
        int x0 = to_wx(MIN(B->sx, x)), y0 = to_wy(MIN(B->sy, y));
        int w = to_wx(MAX(B->sx, x)) - x0, h = to_wy(MAX(B->sy, y)) - y0;
        bool tiny = ABS(x - B->sx) < 6 && ABS(y - B->sy) < 6;
        static const enum kind kinds[T_TOOLS] = {0, 0, K_NOTE, K_TEXT, K_RECT, K_OVAL, 0, 0, 0, K_FRAME};
        enum kind k = kinds[B->tool];
        if (tiny) {
            w = k == K_NOTE ? NOTE_SIZE : k == K_TEXT ? 360 : k == K_FRAME ? 800 : 200;
            h = k == K_NOTE ? NOTE_SIZE : k == K_TEXT ? 44 : k == K_FRAME ? 500 : 140;
            if (k != K_TEXT) {
                x0 -= w / 2;
                y0 -= h / 2;
            }
        }
        struct item *it = add(k, x0, y0, MAX(w, 24), MAX(h, 16), k == K_FRAME ? "Frame" : NULL);
        if (it) {
            it->sel = true;
            if (k == K_FRAME) { /* a frame goes under what is already there */
                struct item made = *it;
                memmove(&B->items[1], &B->items[0], sizeof(struct item) * (size_t)(B->count - 1));
                B->items[0] = made;
            }
            if (k != K_FRAME)
                B->edit = B->count - 1;
        }
        B->tool = T_SELECT;
        break;
    }
    case D_PEN:
        finish_pen();
        B->stroke_n = 0;
        break;
    case D_LINK: {
        int to = hit(x, y);
        if (to >= 0 && (B->items[to].kind == K_LINK || B->items[to].kind == K_PEN))
            to = -1;
        if (ABS(x - B->sx) + ABS(y - B->sy) > 8 && (to < 0 || to != B->target)) {
            before_change();
            const struct item *a = B->target >= 0 ? &B->items[B->target] : NULL;
            const struct item *b = to >= 0 ? &B->items[to] : NULL;
            uint32_t aid = a ? a->id : 0, bid = b ? b->id : 0;
            struct item *it = add(K_LINK, B->wx0, B->wy0, to_wx(x) - B->wx0, to_wy(y) - B->wy0, NULL);
            if (it) {
                it->a = aid;
                it->b = bid;
            }
        }
        break;
    }
    case D_MOVE: /* a drag that did not move anything was a click: nothing to undo */
        if (ABS(x - B->sx) + ABS(y - B->sy) < 3 && B->undo_n) {
            kfree(B->undo[--B->undo_n]);
            B->changed = B->changed && B->undo_n;
        }
        break;
    default:
        break;
    }
    B->drag = D_NONE;
    B->moving = false;
    redraw();
}

static void wheel(const struct gui_event *e)
{
    int mods = hal_key_modifiers();
    if (mods & (KEY_MOD_CTRL | KEY_MOD_SUPER)) {
        int z = B->zoom_to;
        for (int i = 0; i < ABS(e->wheel); i++)
            z = e->wheel > 0 ? z * 8 / 9 : z * 9 / 8 + 1;
        zoom_smooth(z, e->x, e->y);
        return;
    }
    int64_t d = ((int64_t)e->wheel * 30 << 18) / B->zoom;
    if (mods & KEY_MOD_SHIFT)
        B->cx += d;
    else
        B->cy += d;
    redraw();
}

static void key(int k)
{
    int base = KEY_BASE(k);
    bool ctrl = k & (KEY_MOD_CTRL | KEY_MOD_SUPER);
    if (B->edit >= 0) {
        if (base == KEY_ESC) {
            B->edit = -1;
            redraw();
            return;
        }
        if (!ctrl || KEY_IS_TEXT(k)) {
            type_key(k);
            return;
        }
    }
    if (k == KEY_CTRL('z') || (ctrl && (base == 'z' || base == 'Z'))) {
        if (k & KEY_MOD_SHIFT)
            restore(B->redo, &B->redo_n, B->undo, &B->undo_n);
        else
            restore(B->undo, &B->undo_n, B->redo, &B->redo_n);
        return;
    }
    if (k == KEY_CTRL('y')) {
        restore(B->redo, &B->redo_n, B->undo, &B->undo_n);
        return;
    }
    if (k == KEY_CTRL('a') || (ctrl && base == 'a')) {
        for (int i = 0; i < B->count; i++)
            B->items[i].sel = true;
    } else if (k == KEY_CTRL('c') || (ctrl && base == 'c')) {
        kfree(B->clip);
        B->clip = selected_count() ? serialize(true) : NULL;
    } else if (k == KEY_CTRL('v') || (ctrl && base == 'v')) {
        paste_at(30, 30);
    } else if (k == KEY_CTRL('d') || (ctrl && base == 'd')) {
        duplicate();
    } else if (ctrl && (base == '0')) {
        struct rect a = main_area();
        zoom_smooth(1024, a.x + a.w / 2, a.y + a.h / 2);
    } else if (ctrl && base == '1') {
        fit();
    } else if (ctrl && (base == '=' || base == '+' || base == '-')) {
        struct rect a = main_area();
        zoom_smooth(base == '-' ? B->zoom_to * 4 / 5 : B->zoom_to * 5 / 4, a.x + a.w / 2, a.y + a.h / 2);
    } else if (base == KEY_DELETE || k == KEY_BACKSPACE) {
        delete_selected();
    } else if (base == KEY_ESC) {
        select_none();
        B->tool = T_SELECT;
    } else if (base == KEY_HOME) {
        B->cx = B->cy = 0;
        B->zoom = B->zoom_to = 1024;
    } else if (base == KEY_LEFT || base == KEY_RIGHT || base == KEY_UP || base == KEY_DOWN) {
        int step = k & KEY_MOD_SHIFT ? 40 : 4;
        int mx = base == KEY_LEFT    ? -step
                 : base == KEY_RIGHT ? step
                                     : 0,
            my = base == KEY_UP     ? -step
                 : base == KEY_DOWN ? step
                                    : 0;
        if (selected_count()) {
            before_change();
            for (int i = 0; i < B->count; i++)
                if (B->items[i].sel) {
                    B->items[i].x += mx;
                    B->items[i].y += my;
                }
        } else {
            B->cx += ((int64_t)mx * 10 << 18) / B->zoom;
            B->cy += ((int64_t)my * 10 << 18) / B->zoom;
        }
    } else if ((k == KEY_ENTER || k == '\r') && selected_count() == 1) {
        for (int i = 0; i < B->count; i++)
            if (B->items[i].sel && B->items[i].kind != K_PEN && B->items[i].kind != K_FILE &&
                B->items[i].kind != K_IMAGE)
                B->edit = i;
    } else if (!ctrl && base >= '1' && base <= '8') {
        recolor(base - '1');
    } else if (!ctrl) {
        static const char letters[] = "vhntrolpef";
        int lower = base >= 'A' && base <= 'Z' ? base + 32 : base;
        for (int i = 0; i < T_TOOLS; i++)
            if (lower == letters[i])
                B->tool = (enum tool)i;
    }
    redraw();
}

/* the glide after a drag, the smooth zoom, the blinking caret; the board is kept a moment after a change */
static void tick(void)
{
    bool busy = false;
    if (B->zoom != B->zoom_to) {
        int d = (B->zoom_to - B->zoom) / 4;
        if (!d)
            d = B->zoom_to > B->zoom ? 1 : -1;
        zoom_at(ABS(B->zoom_to - B->zoom) < 4 ? B->zoom_to : B->zoom + d, B->zoom_ax, B->zoom_ay);
        B->moving = B->zoom != B->zoom_to;
        busy = true;
    }
    if (B->drag == D_NONE && (B->vx || B->vy)) {
        B->cx += B->vx;
        B->cy += B->vy;
        B->vx = B->vx * 9 / 10;
        B->vy = B->vy * 9 / 10;
        if (ABS(B->vx) < 32 && ABS(B->vy) < 32)
            B->vx = B->vy = 0;
        B->moving = B->vx || B->vy;
        busy = true;
    }
    uint64_t now = hal_ticks_ms();
    if (B->changed && now - B->changed_at > 1500 && B->drag == D_NONE)
        save();
    if (now - B->scanned_at > 3000 && B->drag == D_NONE) {
        B->scanned_at = now;
        desktop_files();
    }
    if (busy || B->edit >= 0)
        redraw();
    if (B->win)
        wm_set_timer(B->win, busy ? 16 : B->edit >= 0 ? 250 : 1000);
}

static void event(struct window *w, struct gui_event *e)
{
    if (!B)
        return;
    switch (e->type) {
    case EV_MOUSE_DOWN:
        mouse_down(w, e);
        break;
    case EV_MOUSE_MOVE:
        mouse_move(e);
        break;
    case EV_MOUSE_UP:
        mouse_up(e);
        break;
    case EV_WHEEL:
        wheel(e);
        break;
    case EV_KEY:
        key(e->key);
        break;
    case EV_TIMER:
        tick();
        return;
    case EV_RESIZE:
        redraw();
        break;
    case EV_BLUR:
        B->edit = -1;
        redraw();
        break;
    default:
        return;
    }
    e->handled = true;
}

/* files dropped from Files: pictures show themselves, the rest are files to open */
static void drop(struct window *w, int x, int y, const char *paths)
{
    UNUSED(w);
    before_change();
    select_none();
    int n = 0;
    for (const char *p = paths; *p;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char path[PATH_MAX_LEN];
        str_copy(path, p, MIN(len + 1, sizeof(path)));
        if (path[0]) {
            int wx = to_wx(x) + n * 30, wy = to_wy(y) + n * 30;
            struct item *it = picture_is_image(path) ? add(K_IMAGE, wx, wy, 320, 220, path)
                                                     : add(K_FILE, wx - 48, wy - 48, 96, 96, path);
            if (it && it->kind == K_IMAGE) {
                picture_of(it);
                if (it->pic.px) {
                    it->w = MIN(420, it->pic.w);
                    it->h = it->w * it->pic.h / MAX(it->pic.w, 1);
                }
            }
            if (it)
                it->sel = true;
            n++;
        }
        p += len + (nl ? 1 : 0);
    }
    redraw();
}

static void destroy(struct window *w)
{
    UNUSED(w);
    if (!B)
        return;
    save();
    clear_all();
    for (int i = 0; i < B->undo_n; i++)
        kfree(B->undo[i]);
    for (int i = 0; i < B->redo_n; i++)
        kfree(B->redo[i]);
    kfree(B->clip);
    kfree(B->stroke);
    kfree(B->items);
    canvas_free(&B->bg);
    kfree(B);
    B = NULL;
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void start(void)
{
    if (B)
        return;
    if (!(B = kzalloc(sizeof(*B))) || !(B->items = kzalloc(sizeof(struct item) * MAX_ITEMS))) {
        kfree(B);
        B = NULL;
        return;
    }
    B->zoom = B->zoom_to = 1024;
    B->edit = -1;
    B->menu_item = -1;
    struct rect all = wm_screen_rect(0);
    for (int i = 1; i < wm_screen_count(); i++)
        all = rect_union(all, wm_screen_rect(i));
    char path[PATH_MAX_LEN], *data;
    size_t len;
    board_path(path);
    if (vfs_read_all(path, &data, &len) == 0) {
        char *t = kmalloc(len + 1);
        if (t) {
            memcpy(t, data, len);
            t[len] = 0;
            parse(t, true, 0, 0, false);
            kfree(t);
        }
        kfree(data);
    } else { /* the board starts with the middle of the main display at its middle */
        B->cx = -((int64_t)all.w << 7);
        B->cy = -((int64_t)all.h << 7);
    }
    B->win =
        wm_open("Desktop", ICON_COMPUTER, all.w, all.h, &ops, NULL, WIN_BARE | WIN_NOSHADOW | WIN_DESKTOP);
    if (!B->win) {
        destroy(NULL);
        return;
    }
    B->win->app = NULL;
    B->win->drop = drop;
    wm_move(B->win, all.x, all.y);
    wm_resize_client(B->win, all.w, all.h);
    desktop_files();
    B->scanned_at = hal_ticks_ms();
    wm_set_timer(B->win, 1000);
    redraw();
}

static void stop(void)
{
    if (B && B->win)
        wm_destroy(B->win); /* destroy() keeps it and lets go of the rest */
}

static bool active(void)
{
    return B && B->win;
}

static const struct board_service service = {start, stop, active};
static const struct module_ext ext = {NULL, 0, NULL, NULL, NULL, NULL, NULL, "board", &service};
GUI_APP_FULL(NULL, NULL, &ext);
