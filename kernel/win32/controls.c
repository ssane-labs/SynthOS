#include <synth/config.h>
#if CONFIG_GUI
#include <synth/hal.h>
#include <synth/string.h>

#include "w32gui.h"

#define begin w32_ctl_begin
#define end w32_ctl_end
#define font_for w32_ctl_font
#define notify w32_ctl_notify

enum {
    BS_DEFPUSHBUTTON = 1,
    BS_CHECKBOX = 2,
    BS_AUTOCHECKBOX = 3,
    BS_RADIOBUTTON = 4,
    BS_3STATE = 5,
    BS_AUTO3STATE = 6,
    BS_GROUPBOX = 7,
    BS_AUTORADIOBUTTON = 9,
    BM_GETCHECK = 0xf0,
    BM_SETCHECK = 0xf1,
    BM_GETSTATE = 0xf2,
    BM_CLICK = 0xf5,
    WM_DRAWITEM = 0x2b,
    BM_GETIMAGE = 0xf6,
    BM_SETIMAGE = 0xf7,
    BS_OWNERDRAW = 0xb,
    BS_ICON = 0x40,
    BS_BITMAP = 0x80,
    SS_ICON = 0x3,
    SS_BITMAP = 0xe,
    SS_CENTERIMAGE = 0x200,
    STM_SETICON = 0x170,
    STM_GETICON = 0x171,
    STM_SETIMAGE = 0x172,
    STM_GETIMAGE = 0x173,
    ES_CENTER = 0x1,
    ES_RIGHT = 0x2,
    ES_MULTILINE = 0x4,
    ES_AUTOHSCROLL = 0x80,
    EM_SCROLL = 0xb5,
    EM_LINESCROLL = 0xb6,
    EM_GETLINECOUNT = 0xba,
    EM_GETFIRSTVISIBLELINE = 0xce,
    ES_PASSWORD = 0x20,
    ES_READONLY = 0x800,
    ES_NUMBER = 0x2000,
    EM_GETSEL = 0xb0,
    EM_SETSEL = 0xb1,
    EM_REPLACESEL = 0xc2,
    EM_LIMITTEXT = 0xc5,
    EM_SETREADONLY = 0xcf,
    EN_CHANGE = 0x300,
    SS_CENTER = 0x1,
    SS_RIGHT = 0x2,
    SS_BLACKRECT = 0x4,
    SS_GRAYRECT = 0x5,
    SS_WHITERECT = 0x6,
    SS_ETCHEDHORZ = 0x10,
    PBS_MARQUEE = 0x8,
    PBM_SETRANGE = 0x401,
    PBM_SETPOS = 0x402,
    PBM_DELTAPOS = 0x403,
    PBM_SETSTEP = 0x404,
    PBM_STEPIT = 0x405,
    PBM_SETRANGE32 = 0x406,
    PBM_GETRANGE = 0x407,
    PBM_GETPOS = 0x408,
    PBM_SETMARQUEE = 0x40a,
};

void w32_ctl_notify(struct w32_window *w, unsigned code)
{
    if (w->parent)
        w32_send(w->parent, WM_COMMAND, (WPARAM)((uint32_t)(uint16_t)w->id | code << 16), (LPARAM)w);
}

const struct ui_font *w32_ctl_font(struct w32_window *w)
{
    return w->font ? w32_font_of(w->font) : &font_sans;
}

#define paint_ctx w32_paint

static HANDLE print_dc;

/* WM_PRINT/WM_PRINTCLIENT: a built-in control paints into the caller's DC (buffered painting in subclasses) */
void w32_ctl_print(struct w32_window *w, HANDLE dc)
{
    HANDLE saved = print_dc;
    print_dc = dc;
    w->cls->proc(w, WM_PAINT, 0, 0);
    print_dc = saved;
}

static int luma(uint32_t rgb)
{
    return (int)(((rgb >> 16 & 255) * 299 + (rgb >> 8 & 255) * 587 + (rgb & 255) * 114) / 1000);
}

/* a program that paints its own background but leaves the text to the system colours (NSIS: white panels with
   COLOR_WINDOWTEXT) would get the dark theme's light text on it: switch to black or white when the two are
   close */
static void keep_readable(struct paint_ctx *p, uint32_t bg)
{
    uint32_t text = p->custom_text ? w32_rgb(p->text) : style.text;
    int lb = luma(bg), d = luma(text) - lb;
    if (d > -80 && d < 80) {
        p->custom_text = true;
        p->text = lb > 128 ? 0 : 0xffffffu;
        w32_dc_set_text_color(p->dc, p->text);
    }
}

bool w32_ctl_begin(struct w32_window *w, struct paint_ctx *p, UINT color_msg)
{
    PAINTSTRUCT ps;
    extern HANDLE WINAPI w32_begin_paint(HANDLE, PAINTSTRUCT *);
    extern BOOL WINAPI w32_end_paint(HANDLE, const PAINTSTRUCT *);
    p->printing = print_dc != NULL;
    p->dc = p->printing ? print_dc : w32_begin_paint(w, &ps);
    if (!p->dc)
        return false;
    int ox, oy;
    p->c = w32_dc_canvas(p->dc, &ox, &oy);
    if (!p->c) {
        if (!p->printing)
            w32_end_paint(w, &ps);
        return false;
    }
    p->r = (struct rect){ox, oy, w->rect.w, w->rect.h};
    p->custom_text = false;
    if (w->parent && color_msg) {
        /* an unset colour stays the sentinel: black set by the program is a colour too */
        w32_dc_set_text_color(p->dc, 0xff000000u);
        HANDLE brush = (HANDLE)w32_send(w->parent, color_msg, (WPARAM)p->dc, (LPARAM)w);
        if (brush && color_msg == WM_CTLCOLORSTATIC) {
            RECT r = {0, 0, w->rect.w, w->rect.h};
            w32_fill_brush(p->dc, &r, brush);
        }
        p->text = w32_dc_text_color(p->dc);
        p->custom_text = p->text != 0xff000000u;
        if (!p->custom_text)
            w32_dc_set_text_color(p->dc, p->text = 0);
        uint32_t bg;
        if (brush && color_msg == WM_CTLCOLORSTATIC && w32_brush_rgb(p->dc, brush, &bg))
            keep_readable(p, bg);
    }
    return true;
}

void w32_ctl_end(struct w32_window *w, struct paint_ctx *p)
{
    w32_dc_damage(p->dc, p->r);
    if (p->printing)
        return;
    extern BOOL WINAPI w32_end_paint(HANDLE, const PAINTSTRUCT *);
    PAINTSTRUCT ps = {.hdc = p->dc};
    w32_end_paint(w, &ps);
}

static void strip(char *out, size_t cap, const char *in)
{
    size_t n = 0;
    for (const char *s = in; *s && n + 1 < cap; s++) {
        if (*s == '&' && s[1] != '&')
            continue;
        if (*s == '&')
            s++;
        out[n++] = *s;
    }
    out[n] = 0;
}

static uint32_t text_color(struct w32_window *w, struct paint_ctx *p)
{
    if (!w->enabled)
        return style.tertiary;
    return p->custom_text ? w32_rgb(p->text) : style.text;
}

static bool image_size(struct w32_window *w, int *iw, int *ih)
{
    return w->image && (w->image_icon ? w32_icon_size(w->image, iw, ih) : w32_bitmap_size(w->image, iw, ih));
}

/* a button's or static's image at (x, y); bitmaps without alpha are opaque */
static void paint_image(struct w32_window *w, struct paint_ctx *p, int x, int y)
{
    int iw, ih;
    if (!image_size(w, &iw, &ih))
        return;
    struct rect clip = p->c->clip;
    if (w->image_icon) {
        w32_icon_paint(w->image, p->c, clip, x, y, iw, ih, 3);
        return;
    }
    struct canvas *src = w32_bitmap_canvas(w->image);
    bool alpha = false;
    for (int n = 0; src && n < iw * ih && !alpha; n++)
        alpha = src->px[(n / iw) * src->stride + n % iw] >> 24 != 0;
    for (int yy = 0; yy < ih; yy++)
        for (int xx = 0; xx < iw; xx++) {
            int tx = x + xx, ty = y + yy;
            uint32_t px;
            if (tx < clip.x || ty < clip.y || tx >= clip.x + clip.w || ty >= clip.y + clip.h ||
                !w32_bitmap_pixel(w->image, xx, yy, &px))
                continue;
            if (!alpha)
                px |= 0xff000000u;
            gfx_pixel(p->c, tx, ty, px);
        }
}

static void paint_owner(struct w32_window *w, struct paint_ctx *p)
{
    DRAWITEMSTRUCT *d = w32_zalloc(sizeof(*d));
    if (!d)
        return;
    d->type = 4;
    d->id = (UINT)w->id;
    d->action = 1;
    d->state = (w->pressed ? 1 : 0) | (w->enabled ? 0 : 4) | (w32_focus() == w ? 0x10 : 0);
    d->hwnd = w;
    d->dc = p->dc;
    d->rect = (RECT){0, 0, w->rect.w, w->rect.h};
    w32_send(w->parent, WM_DRAWITEM, (WPARAM)w->id, (LPARAM)d);
    w32_free(d);
}

static void paint_button(struct w32_window *w)
{
    struct paint_ctx p;
    if (!begin(w, &p, WM_CTLCOLORBTN))
        return;
    unsigned kind = w->style & 0xf;
    if (kind == BS_OWNERDRAW) {
        if (w->parent)
            paint_owner(w, &p);
        end(w, &p);
        return;
    }
    char label[128];
    strip(label, sizeof(label), w->text);
    const struct ui_font *f = font_for(w);
    struct rect r = p.r;
    if (kind == BS_GROUPBOX) {
        gfx_round_frame(p.c, (struct rect){r.x, r.y + f->height / 2, r.w, r.h - f->height / 2}, 6, style.separator);
        int tw = gfx_text_width(f, label);
        if (tw) {
            gfx_clear(p.c, (struct rect){r.x + 8, r.y, tw + 8, f->height}, style.window);
            gfx_text(p.c, r.x + 12, r.y, f, label, text_color(w, &p));
        }
    } else if (kind == BS_CHECKBOX || kind == BS_AUTOCHECKBOX || kind == BS_3STATE || kind == BS_AUTO3STATE ||
               kind == BS_RADIOBUTTON || kind == BS_AUTORADIOBUTTON) {
        bool radio = kind == BS_RADIOBUTTON || kind == BS_AUTORADIOBUTTON;
        int size = 16, by = r.y + (r.h - size) / 2;
        struct rect box = {r.x, by, size, size};
        uint32_t fill = w->checked ? style.accent : (w->pressed ? style.control_pressed : style.field);
        gfx_round(p.c, box, radio ? size / 2 : 4, fill);
        if (!w->checked)
            gfx_round_frame(p.c, box, radio ? size / 2 : 4, style.control_border);
        else if (radio)
            gfx_circle(p.c, box.x + size / 2, box.y + size / 2, 3, style.accent_text);
        else
            gfx_symbol(p.c, box.x, box.y, SYM_CHECK, 16, style.accent_text);
        gfx_text(p.c, r.x + size + 6, r.y + (r.h - f->height) / 2, f, label, text_color(w, &p));
    } else {
        bool primary = kind == BS_DEFPUSHBUTTON;
        uint32_t bg = primary ? style.accent : w->pressed ? style.control_pressed : style.control;
        struct rect b = {r.x + 1, r.y + 1, r.w - 2, r.h - 2};
        gfx_round(p.c, (struct rect){b.x, b.y + 1, b.w, b.h}, 6, ALPHA(0, 40));
        gfx_round(p.c, b, 6, bg);
        if (!primary)
            gfx_round_frame(p.c, b, 6, style.control_border);
        if (w->pressed && primary)
            gfx_round(p.c, b, 6, ALPHA(0, 50));
        uint32_t color = primary ? style.accent_text : text_color(w, &p);
        int iw, ih;
        if (image_size(w, &iw, &ih)) {
            /* the image alone (BS_ICON/BS_BITMAP or no text), else the image left of the text */
            bool alone = (w->style & (BS_ICON | BS_BITMAP)) || !*label;
            int tw = alone ? 0 : gfx_text_width(f, label) + 4, x = b.x + (b.w - iw - tw) / 2;
            paint_image(w, &p, x + (w->pressed ? 1 : 0), b.y + (b.h - ih) / 2 + (w->pressed ? 1 : 0));
            if (!alone)
                gfx_text(p.c, x + iw + 4, b.y + (b.h - f->height) / 2, f, label, w->enabled ? color : style.tertiary);
        } else {
            gfx_text_box(p.c, b, f, label, w->enabled ? color : style.tertiary, ALIGN_CENTER);
        }
    }
    end(w, &p);
}

static bool next_line(const struct ui_font *f, int width, bool wrap, const char *s, size_t *pos, size_t *start,
                      size_t *len);
static int tab_text_n(struct canvas *c, int x, int y, const struct ui_font *f, const char *s, size_t len,
                      uint32_t color);

static void paint_static(struct w32_window *w)
{
    struct paint_ctx p;
    if (!begin(w, &p, WM_CTLCOLORSTATIC))
        return;
    unsigned kind = w->style & 0x1f;
    int iw, ih;
    if ((kind == SS_ICON || kind == SS_BITMAP) && image_size(w, &iw, &ih)) {
        bool center = w->style & SS_CENTERIMAGE;
        paint_image(w, &p, p.r.x + (center ? (p.r.w - iw) / 2 : 0), p.r.y + (center ? (p.r.h - ih) / 2 : 0));
    } else if (kind == SS_ICON || kind == SS_BITMAP) {
    } else if (kind == SS_BLACKRECT || kind == SS_GRAYRECT || kind == SS_WHITERECT) {
        gfx_fill(p.c, p.r, kind == SS_BLACKRECT ? style.text : kind == SS_GRAYRECT ? style.secondary : style.content);
    } else if (kind == SS_ETCHEDHORZ) {
        gfx_fill(p.c, (struct rect){p.r.x, p.r.y, p.r.w, 1}, style.separator);
    } else {
        const struct ui_font *f = font_for(w);
        char *text = w32_alloc(strlen(w->text) + 1);
        if (text) {
            if (w->style & 0x80)
                memcpy(text, w->text, strlen(w->text) + 1);
            else
                strip(text, strlen(w->text) + 1, w->text);
            bool wrap = kind <= SS_RIGHT;
            enum text_align align = kind == SS_CENTER ? ALIGN_CENTER : kind == SS_RIGHT ? ALIGN_RIGHT : ALIGN_LEFT;
            int y = p.r.y;
            size_t pos = 0, start, len;
            while (y < p.r.y + p.r.h && next_line(f, p.r.w, wrap, text, &pos, &start, &len)) {
                char saved = text[start + len];
                text[start + len] = 0;
                gfx_text_box(p.c, (struct rect){p.r.x, y, p.r.w, f->height}, f, text + start, text_color(w, &p),
                             align);
                text[start + len] = saved;
                y += f->height;
            }
            w32_free(text);
        }
    }
    end(w, &p);
}

/* the width of a piece of a line as edit controls draw it, tabs taken to the next stop */
static int line_width(const struct ui_font *f, const char *s, size_t n)
{
    return memchr(s, '\t', n) ? tab_text_n(NULL, 0, 0, f, s, n, 0) : gfx_text_width_n(f, s, n);
}

/* one display line from *pos (its bytes, without the line break); false after the last one */
static bool next_line(const struct ui_font *f, int width, bool wrap, const char *s, size_t *pos, size_t *start,
                      size_t *len)
{
    size_t p = *pos;
    if (p == (size_t)-1)
        return false;
    size_t e = p;
    while (s[e] && s[e] != '\n' && s[e] != '\r')
        e++;
    *start = p;
    if (wrap && width > 0 && line_width(f, s + p, e - p) > width) {
        size_t fit = p, i = p;
        while (i < e) {
            size_t j = i;
            while (j < e && s[j] != ' ')
                j++;
            if (line_width(f, s + p, j - p) > width)
                break;
            fit = j;
            while (j < e && s[j] == ' ')
                j++;
            i = j;
        }
        if (fit == p) {
            fit = p + 1;
            while (fit < e && line_width(f, s + p, fit + 1 - p) <= width)
                fit++;
            while (fit < e && ((uint8_t)s[fit] & 0xc0) == 0x80)
                fit++;
        }
        *len = fit - p;
        while (fit < e && s[fit] == ' ')
            fit++;
        *pos = fit;
        return true;
    }
    *len = e - p;
    if (!s[e]) {
        *pos = (size_t)-1;
    } else {
        if (s[e] == '\r')
            e++;
        if (s[e] == '\n')
            e++;
        *pos = e;
    }
    return true;
}

static bool edit_wraps(struct w32_window *w)
{
    return !(w->style & (ES_AUTOHSCROLL | WS_HSCROLL));
}

static int edit_line_count(struct w32_window *w)
{
    const struct ui_font *f = font_for(w);
    size_t pos = 0, start, len;
    int n = 0;
    while (next_line(f, w->rect.w - 12, edit_wraps(w), w->text, &pos, &start, &len))
        n++;
    return n;
}

static LRESULT edit_scroll(struct w32_window *w, int lines)
{
    const struct ui_font *f = font_for(w);
    int visible = MAX(1, (w->rect.h - 6) / f->height);
    int old = w->scroll;
    w->scroll = MAX(0, MIN(w->scroll + lines, edit_line_count(w) - visible));
    if (w->scroll != old)
        w32_invalidate(w, NULL, true);
    return TRUE;
}

static LRESULT edit_scroll_code(struct w32_window *w, unsigned code)
{
    int page = MAX(1, (w->rect.h - 6) / font_for(w)->height - 1);
    switch (code) {
    case 0: return edit_scroll(w, -1);
    case 1: return edit_scroll(w, 1);
    case 2: return edit_scroll(w, -page);
    case 3: return edit_scroll(w, page);
    case 6: return edit_scroll(w, -w->scroll);
    case 7: return edit_scroll(w, 1 << 20);
    default: return 0;
    }
}

/* text with tabs: each one moves to the next stop, 8 average characters apart */
static int tab_text_n(struct canvas *c, int x, int y, const struct ui_font *f, const char *s, size_t len,
                      uint32_t color)
{
    int stop = MAX(gfx_text_width(f, "n") * 8, 8), at = 0;
    while (len) {
        const char *tab = memchr(s, '\t', len);
        size_t n = tab ? (size_t)(tab - s) : len;
        if (c)
            gfx_text_n(c, x + at, y, f, s, n, color);
        at += gfx_text_width_n(f, s, n);
        if (!tab)
            break;
        at = (at / stop + 1) * stop;
        s += n + 1;
        len -= n + 1;
    }
    return at;
}

static void paint_edit(struct w32_window *w)
{
    struct paint_ctx p;
    if (!begin(w, &p, WM_CTLCOLOREDIT))
        return;
    const struct ui_font *f = font_for(w);
    bool focused = w32_focus() == w;
    struct rect r = p.r;
    gfx_round(p.c, r, 5, w->enabled && !(w->style & ES_READONLY) ? style.field : style.window);
    gfx_round_frame(p.c, r, 5, focused ? style.accent : style.field_border);
    struct rect inner = {r.x + 6, r.y + 3, r.w - 12, r.h - 6};
    p.c->clip = rect_intersect(p.c->clip, inner);
    uint32_t color = text_color(w, &p);
    if (w->style & ES_MULTILINE) {
        const char *s = w->text;
        bool wrap = edit_wraps(w);
        int visible = MAX(1, inner.h / f->height), total = 0;
        size_t pos = 0, start, len;
        while (next_line(f, inner.w, wrap, s, &pos, &start, &len))
            total++;
        w->scroll = MAX(0, MIN(w->scroll, total - visible));
        int y = inner.y - w->scroll * f->height, caret_x = -1, caret_y = 0;
        pos = 0;
        while (next_line(f, inner.w, wrap, s, &pos, &start, &len)) {
            if (y + f->height > inner.y && y < inner.y + inner.h)
                tab_text_n(p.c, inner.x, y, f, s + start, len, color);
            if (w->caret >= start && w->caret <= start + len && caret_x < 0) {
                caret_x = inner.x + tab_text_n(NULL, 0, 0, f, s + start, w->caret - start, 0);
                caret_y = y;
            }
            y += f->height;
        }
        if (total > visible) {
            int track = inner.h, knob = MAX(12, track * visible / total);
            int at = (track - knob) * w->scroll / MAX(1, total - visible);
            p.c->clip = rect_intersect(p.c->clip, r);
            gfx_round(p.c, (struct rect){r.x + r.w - 6, inner.y + at, 3, knob}, 1, style.tertiary);
        }
        if (focused && caret_x >= 0 && !(w->style & ES_READONLY))
            gfx_fill(p.c, (struct rect){caret_x, caret_y, 1, f->height}, style.accent);
    } else {
        char shown[1024];
        size_t len = strlen(w->text);
        if (w->style & ES_PASSWORD) {
            size_t n = 0;
            for (size_t i = 0; i < len && n + 4 < sizeof(shown); i++) {
                memcpy(shown + n, "•", 3);
                n += 3;
            }
            shown[n] = 0;
        } else {
            str_copy(shown, w->text, sizeof(shown));
        }
        int y = inner.y + (inner.h - f->height) / 2;
        size_t caret = w->style & ES_PASSWORD ? w->caret * 3 : w->caret;
        int caret_px = gfx_text_width_n(f, shown, MIN(caret, strlen(shown)));
        int shift = MAX(0, caret_px - inner.w + 2);
        gfx_text(p.c, inner.x - shift, y, f, shown, color);
        if (focused)
            gfx_fill(p.c, (struct rect){inner.x + caret_px - shift, y, 1, f->height}, style.accent);
    }
    end(w, &p);
}

static void paint_progress(struct w32_window *w)
{
    struct paint_ctx p;
    if (!begin(w, &p, 0))
        return;
    struct rect r = p.r;
    int radius = MIN(r.h / 2, 4);
    gfx_round(p.c, r, radius, style.field);
    gfx_round_frame(p.c, r, radius, style.field_border);
    int span = w->range_max - w->range_min, done;
    if (w->style & PBS_MARQUEE) {
        int seg = r.w / 4, at = (int)(hal_ticks_ms() / 8 % (uint64_t)(r.w + seg)) - seg;
        struct rect bar = rect_intersect((struct rect){r.x + at, r.y, seg, r.h}, r);
        if (bar.w > 0)
            gfx_round(p.c, bar, radius, style.accent);
    } else if (span > 0 && (done = (int)((int64_t)(MIN(MAX(w->pos, w->range_min), w->range_max) - w->range_min) *
                                         r.w / span)) > 0) {
        gfx_round(p.c, (struct rect){r.x, r.y, done, r.h}, radius, style.accent);
    }
    end(w, &p);
}

static LRESULT set_pos(struct w32_window *w, int pos)
{
    int old = w->pos;
    w->pos = MIN(MAX(pos, w->range_min), w->range_max);
    if (w->pos != old)
        w32_invalidate(w, NULL, true);
    return old;
}

static LRESULT progress_msg(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!w->range_max && !w->range_min && !w->step) {
        w->range_max = 100;
        w->step = 10;
    }
    LRESULT old_range = (LRESULT)((uint32_t)(uint16_t)w->range_min | (uint32_t)(uint16_t)w->range_max << 16);
    switch (msg) {
    case PBM_SETRANGE:
        w->range_min = (int16_t)(lp & 0xffff);
        w->range_max = (int16_t)((uint32_t)lp >> 16);
        set_pos(w, w->pos);
        w32_invalidate(w, NULL, true);
        return old_range;
    case PBM_SETRANGE32:
        w->range_min = (int)wp;
        w->range_max = (int)lp;
        set_pos(w, w->pos);
        w32_invalidate(w, NULL, true);
        return old_range;
    case PBM_GETRANGE:
        if (lp) {
            ((int *)lp)[0] = w->range_min;
            ((int *)lp)[1] = w->range_max;
        }
        return wp ? w->range_min : w->range_max;
    case PBM_SETPOS: return set_pos(w, (int)wp);
    case PBM_DELTAPOS: return set_pos(w, w->pos + (int)wp);
    case PBM_SETSTEP: {
        int old = w->step;
        w->step = (int)wp;
        return old;
    }
    case PBM_STEPIT: {
        int old = w->pos, next = w->pos + w->step;
        if (next > w->range_max)
            next = w->range_min + (next - w->range_max);
        w->pos = MIN(MAX(next, w->range_min), w->range_max);
        w32_invalidate(w, NULL, true);
        return old;
    }
    case PBM_GETPOS: return w->pos;
    case PBM_SETMARQUEE:
        w32_invalidate(w, NULL, true);
        return TRUE;
    default: return 0;
    }
}

bool w32_edit_selection(struct w32_window *w, size_t *from, size_t *to)
{
    size_t len = w->text ? strlen(w->text) : 0;
    if (!w->has_sel || w->sel_at != w->caret || w->caret > len || w->sel_anchor == w->caret) {
        *from = *to = MIN(w->caret, len);
        return false;
    }
    *from = MIN(MIN(w->sel_anchor, w->caret), len);
    *to = MIN(MAX(w->sel_anchor, w->caret), len);
    return *from < *to;
}

void w32_edit_select(struct w32_window *w, size_t anchor, size_t caret)
{
    size_t len = w->text ? strlen(w->text) : 0;
    w->caret = MIN(caret, len);
    w->sel_anchor = MIN(anchor, len);
    w->sel_at = w->caret;
    w->has_sel = true;
}

static void edit_insert(struct w32_window *w, const char *s)
{
    size_t from, to;
    if (w32_edit_selection(w, &from, &to)) {
        memmove(w->text + from, w->text + to, strlen(w->text + to) + 1);
        w->caret = from;
    }
    w->has_sel = false;
    size_t len = strlen(w->text), add = strlen(s);
    size_t limit = w->edit_cap ? w->edit_cap : 32767;
    if (len + add > limit)
        add = limit > len ? limit - len : 0;
    if (!add)
        return;
    char *text = w32_alloc(len + add + 1);
    if (!text)
        return;
    size_t at = MIN(w->caret, len);
    memcpy(text, w->text, at);
    memcpy(text + at, s, add);
    memcpy(text + at + add, w->text + at, len - at + 1);
    w32_free(w->text);
    w->text = text;
    w->caret = at + add;
}

static void edit_changed(struct w32_window *w)
{
    w32_invalidate(w, NULL, true);
    notify(w, EN_CHANGE);
}

static void edit_key(struct w32_window *w, WPARAM vk)
{
    size_t len = strlen(w->text);
    switch (vk) {
    case 0x25:
        if (w->caret)
            w->caret--;
        break;
    case 0x27:
        if (w->caret < len)
            w->caret++;
        break;
    case 0x24: w->caret = 0; break;
    case 0x23: w->caret = len; break;
    case 0x21:
    case 0x22:
    case 0x26:
    case 0x28:
        if (w->style & ES_MULTILINE)
            edit_scroll_code(w, vk == 0x26 ? 0 : vk == 0x28 ? 1 : vk == 0x21 ? 2 : 3);
        return;
    case 0x2e:
        if (w->caret < len && !(w->style & ES_READONLY)) {
            memmove(w->text + w->caret, w->text + w->caret + 1, len - w->caret);
            edit_changed(w);
            return;
        }
        break;
    default: return;
    }
    w32_invalidate(w, NULL, true);
}

static void edit_char(struct w32_window *w, WPARAM ch)
{
    if (w->style & ES_READONLY)
        return;
    size_t len = strlen(w->text);
    if (ch == 8) {
        if (w->caret) {
            size_t from = w->caret - 1;
            while (from && ((uint8_t)w->text[from] & 0xc0) == 0x80)
                from--;
            memmove(w->text + from, w->text + w->caret, len - w->caret + 1);
            w->caret = from;
            edit_changed(w);
        }
        return;
    }
    if (ch == '\r') {
        if (w->style & ES_MULTILINE) {
            edit_insert(w, "\r\n");
            edit_changed(w);
        }
        return;
    }
    if (ch < 32 || ((w->style & ES_NUMBER) && (ch < '0' || ch > '9')))
        return;
    char buf[4] = {0};
    if (ch < 0x80) {
        buf[0] = (char)ch;
    } else if (ch < 0x800) {
        buf[0] = (char)(0xc0 | ch >> 6);
        buf[1] = (char)(0x80 | (ch & 0x3f));
    } else {
        buf[0] = (char)(0xe0 | ch >> 12);
        buf[1] = (char)(0x80 | (ch >> 6 & 0x3f));
        buf[2] = (char)(0x80 | (ch & 0x3f));
    }
    edit_insert(w, buf);
    edit_changed(w);
}

static bool toggles(unsigned kind)
{
    return kind == BS_AUTOCHECKBOX || kind == BS_AUTO3STATE || kind == BS_AUTORADIOBUTTON;
}

static void click(struct w32_window *w)
{
    unsigned kind = w->style & 0xf;
    if (kind == BS_AUTORADIOBUTTON && w->parent) {
        for (struct w32_window *s = w->parent->child; s; s = s->sibling)
            if (s != w && s->control == CK_BUTTON && (s->style & 0xf) == BS_AUTORADIOBUTTON && s->checked) {
                s->checked = false;
                w32_invalidate(s, NULL, true);
            }
        w->checked = true;
    } else if (toggles(kind)) {
        w->checked = !w->checked;
    }
    w32_invalidate(w, NULL, true);
    notify(w, 0);
}

LRESULT WINAPI w32_control_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    extern LRESULT WINAPI w32_def_window_proc(HANDLE, UINT, WPARAM, LPARAM);
    struct w32_window *w = w32_win(h);
    if (!w)
        return 0;
    switch (msg) {
    case WM_PAINT:
        if (w->control == CK_BUTTON)
            paint_button(w);
        else if (w->control == CK_STATIC)
            paint_static(w);
        else if (w->control == CK_PROGRESS)
            paint_progress(w);
        else
            paint_edit(w);
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SETTEXT: {
        LRESULT r = w32_def_window_proc(h, msg, wp, lp);
        w->caret = strlen(w->text);
        w32_invalidate(w, NULL, true);
        return r;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (w->control == CK_BUTTON && (w->style & 0xf) != BS_GROUPBOX) {
            w->pressed = true;
            extern HANDLE WINAPI w32_set_capture_internal(struct w32_window *);
            w32_set_capture_internal(w);
            w32_invalidate(w, NULL, true);
        } else if (w->control == CK_EDIT) {
            w32_set_focus(w);
            if (!(w->style & ES_READONLY))
                w->caret = strlen(w->text);
            w32_invalidate(w, NULL, true);
        }
        return 0;
    case WM_LBUTTONUP:
        if (w->control == CK_BUTTON && w->pressed) {
            extern HANDLE WINAPI w32_set_capture_internal(struct w32_window *);
            w32_set_capture_internal(NULL);
            w->pressed = false;
            int x = (int16_t)(lp & 0xffff), y = (int16_t)(lp >> 16);
            w32_invalidate(w, NULL, true);
            if (x >= 0 && y >= 0 && x < w->rect.w && y < w->rect.h)
                click(w);
        } else if (w->control == CK_STATIC && (w->style & 0x100)) {
            notify(w, 0);
        }
        return 0;
    case WM_CHAR:
        if (w->control == CK_EDIT)
            edit_char(w, wp);
        else if (w->control == CK_BUTTON && (wp == ' ' || wp == '\r'))
            click(w);
        return 0;
    case WM_KEYDOWN:
        if (w->control == CK_EDIT)
            edit_key(w, wp);
        return 0;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        if (w->control == CK_EDIT)
            w32_invalidate(w, NULL, true);
        return 0;
    case WM_ENABLE: w32_invalidate(w, NULL, true); return 0;
    case BM_GETCHECK: return w->checked;
    case BM_SETCHECK:
        w->checked = wp != 0;
        w32_invalidate(w, NULL, true);
        return 0;
    case BM_GETSTATE: return (w->checked ? 1 : 0) | (w->pressed ? 4 : 0);
    case BM_CLICK: click(w); return 0;
    case BM_GETIMAGE:
    case STM_GETICON:
    case STM_GETIMAGE: return (LRESULT)w->image;
    case BM_SETIMAGE:
    case STM_SETICON:
    case STM_SETIMAGE: {
        HANDLE old = w->image;
        w->image = (HANDLE)(msg == STM_SETICON ? wp : (WPARAM)lp);
        w->image_icon = msg == STM_SETICON || wp == 1 || wp == 2;
        w32_invalidate(w, NULL, true);
        return (LRESULT)old;
    }
    case EM_GETSEL: {
        size_t from, to;
        w32_edit_selection(w, &from, &to);
        if (wp)
            *(DWORD *)wp = (DWORD)from;
        if (lp)
            *(DWORD *)lp = (DWORD)to;
        return (LRESULT)(MIN(from, 0xffffu) | MIN(to, 0xffffu) << 16);
    }
    case EM_SETSEL:
        if ((int)wp == -1)
            w->has_sel = false;
        else
            w32_edit_select(w, (int)wp < 0 ? 0 : (size_t)wp, lp == -1 ? strlen(w->text) : (size_t)lp);
        w32_invalidate(w, NULL, true);
        return 0;
    case EM_REPLACESEL:
        if (lp) {
            edit_insert(w, (const char *)lp);
            edit_changed(w);
        }
        return 0;
    case EM_LIMITTEXT: w->edit_cap = wp; return 0;
    case EM_SETREADONLY:
        w->style = wp ? w->style | ES_READONLY : w->style & ~(uint32_t)ES_READONLY;
        w32_invalidate(w, NULL, true);
        return TRUE;
    case WM_GETDLGCODE: return w->control == CK_EDIT ? 0x85 : 0;
    case WM_MOUSEWHEEL:
        if (w->control == CK_EDIT && (w->style & ES_MULTILINE))
            return edit_scroll(w, -(int16_t)(wp >> 16) / 40);
        return w32_def_window_proc(h, msg, wp, lp);
    case WM_VSCROLL:
    case EM_SCROLL:
        if (w->control == CK_EDIT && (w->style & ES_MULTILINE))
            return edit_scroll_code(w, wp & 0xffff);
        return 0;
    case EM_LINESCROLL:
        if (w->control == CK_EDIT && (w->style & ES_MULTILINE))
            return edit_scroll(w, (int)lp);
        return FALSE;
    case EM_GETLINECOUNT: return w->control == CK_EDIT && (w->style & ES_MULTILINE) ? edit_line_count(w) : 1;
    case EM_GETFIRSTVISIBLELINE: return w->scroll;
    default:
        if (w->control == CK_PROGRESS && msg >= PBM_SETRANGE && msg <= 0x410)
            return progress_msg(w, msg, wp, lp);
        return w32_def_window_proc(h, msg, wp, lp);
    }
}

/* classes subclassed from the built-in ones (GetClassInfo + CallWindowProc) keep the right kind */
static LRESULT kind_proc(enum control_kind kind, HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct w32_window *w = w32_win(h);
    if (w && w->control == CK_NONE)
        w->control = kind;
    return w32_control_proc(h, msg, wp, lp);
}

LRESULT WINAPI w32_button_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{ return kind_proc(CK_BUTTON, h, msg, wp, lp); }
LRESULT WINAPI w32_static_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{ return kind_proc(CK_STATIC, h, msg, wp, lp); }
LRESULT WINAPI w32_edit_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{ return kind_proc(CK_EDIT, h, msg, wp, lp); }
LRESULT WINAPI w32_progress_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{ return kind_proc(CK_PROGRESS, h, msg, wp, lp); }
#endif
