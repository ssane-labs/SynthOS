#include <synth/gui.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/string.h>

#include "internal.h"

/* Choosing an app (Open With, Open at Login): a window with a search field and the apps as icons, the matches
   of what is typed first. A click picks one; Return picks the first match. 64-bit only: the 32-bit kernel
   falls back to a plain menu of names. */

#ifdef __x86_64__

#define CH_W 480
#define CH_H 430
#define CH_COLS 5
#define CH_CELL_H 92
#define CH_TOP 96
#define CH_MAX 96

struct chooser {
    struct ui_state st;
    char title[64], subtitle[96];
    struct ui_text query;
    const struct gui_app *apps[CH_MAX];
    int count, scroll;
    gui_app_chosen_fn done;
    void *ctx;
    struct window *owner;
};

static bool has_text(const char *text, const char *query)
{
    size_t n = strlen(query);
    if (!n)
        return true;
    for (const char *p = text; *p; p++)
        if (!str_ncasecmp(p, query, n))
            return true;
    return false;
}

static void pick(struct ui *ui, struct chooser *ch, const struct gui_app *app)
{
    struct window *w = ui->win;
    gui_app_chosen_fn done = ch->done;
    void *ctx = ch->ctx;
    struct window *owner = ch->owner;
    ui->win = NULL;
    wm_destroy(w);
    if (done && (!owner || wm_window_alive(owner)))
        done(ctx, app);
}

static void chooser_frame(struct ui *ui, void *data)
{
    struct chooser *ch = data;
    int W = ui->win->surface.w, H = ui->win->surface.h;
    if (ui->c) {
        gfx_clear(ui->c, (struct rect){0, 0, W, H},
                  ALPHA(style.window, style.glass == GLASS_SOLID ? 255 : 210));
        gfx_text_box(ui->c, (struct rect){20, 16, W - 40, 22}, &font_title, ch->title, style.text,
                     ALIGN_LEFT);
        if (ch->subtitle[0])
            gfx_text_box(ui->c, (struct rect){20, 40, W - 40, 16}, &font_small, ch->subtitle, style.secondary,
                         ALIGN_LEFT);
    }
    if (!ui->st->focus)
        ui->st->focus = ui->id + 1;
    bool submit = ui_textbox_hint(ui, (struct rect){20, 60, W - 40, 28}, &ch->query, "Search");
    const struct gui_app *shown[CH_MAX];
    int n = 0;
    for (int i = 0; i < ch->count; i++)
        if (has_text(ch->apps[i]->name, ch->query.buf))
            shown[n++] = ch->apps[i];
    struct rect grid = {12, CH_TOP, W - 24, H - CH_TOP - 56};
    int cell_w = grid.w / CH_COLS, rows = (n + CH_COLS - 1) / CH_COLS;
    int content = rows * CH_CELL_H, most = MAX(0, content - grid.h);
    if (ui->e && ui->e->type == EV_WHEEL && rect_contains(grid, ui->e->x, ui->e->y)) {
        ch->scroll = CLAMP(ch->scroll + ui->e->wheel * CH_CELL_H / 2, 0, most);
        wm_invalidate(ui->win);
    }
    ch->scroll = CLAMP(ch->scroll, 0, most);
    struct canvas *saved = ui->c, clipped;
    if (ui->c) {
        clipped = *ui->c;
        clipped.clip = rect_intersect(clipped.clip, grid);
        ui->c = &clipped;
    }
    const struct gui_app *chosen = NULL;
    for (int i = 0; i < n; i++) {
        struct rect r = {grid.x + (i % CH_COLS) * cell_w, grid.y + (i / CH_COLS) * CH_CELL_H - ch->scroll,
                         cell_w, CH_CELL_H - 4};
        if (r.y + r.h < grid.y || r.y > grid.y + grid.h)
            continue;
        bool hot = ui_hover(ui, r);
        if (ui->c) {
            if (hot || (i == 0 && ch->query.len))
                gfx_round(ui->c, (struct rect){r.x + 4, r.y, r.w - 8, r.h}, 12,
                          hot ? style.hover : ALPHA(style.accent, 40));
            gfx_icon(ui->c, r.x + (r.w - 48) / 2, r.y + 8, shown[i]->icon, 48);
            gfx_text_box(ui->c, (struct rect){r.x + 2, r.y + 60, r.w - 4, 18}, &font_small, shown[i]->name,
                         style.text, ALIGN_CENTER);
        }
        if (ui->e && ui->e->type == EV_MOUSE_UP && ui->e->button == BUTTON_LEFT &&
            rect_contains(r, ui->e->x, ui->e->y) && rect_contains(grid, ui->e->x, ui->e->y))
            chosen = shown[i];
    }
    ui->c = saved;
    if (ui->c && !n)
        gfx_text_box(ui->c, grid, &font_sans, "No Apps Found", style.secondary, ALIGN_CENTER);
    if (ui->c && most)
        gfx_round(ui->c,
                  (struct rect){W - 16, grid.y + ch->scroll * (grid.h - grid.h * grid.h / content) / most, 4,
                                grid.h * grid.h / content},
                  2, style.tertiary);
    bool cancel = ui_button(ui, (struct rect){W - 120, H - 44, 100, 28}, "Cancel");
    int key = ui_key(ui);
    if (key == KEY_ESC)
        cancel = true;
    if ((submit || key == KEY_ENTER || key == '\r') && n)
        chosen = shown[0];
    if (chosen) {
        pick(ui, ch, chosen);
        return;
    }
    if (cancel) {
        struct window *w = ui->win;
        ui->win = NULL;
        wm_destroy(w);
    }
}

static void chooser_paint(struct window *w, struct canvas *c)
{
    struct chooser *ch = w->data;
    ui_run(w, &ch->st, c, NULL, chooser_frame, ch);
}

static void chooser_event(struct window *w, struct gui_event *e)
{
    struct chooser *ch = w->data;
    ui_run(w, &ch->st, NULL, e, chooser_frame, ch);
    if (wm_window_alive(w) && (e->type == EV_MOUSE_MOVE || e->type == EV_KEY))
        wm_invalidate(w);
}

static void chooser_destroy(struct window *w)
{
    kfree(w->data);
}

static const struct window_ops chooser_ops = {chooser_paint, chooser_event, NULL, chooser_destroy};

struct collect {
    struct chooser *ch;
    bool (*skip)(const struct gui_app *app, void *ctx);
};

static void collect(const struct gui_app *app, void *ctx)
{
    struct collect *c = ctx;
    struct chooser *ch = c->ch;
    if (ch->count >= CH_MAX || (c->skip && c->skip(app, ch->ctx)))
        return;
    int at = ch->count++;
    while (at > 0 && str_casecmp(ch->apps[at - 1]->name, app->name) > 0) {
        ch->apps[at] = ch->apps[at - 1];
        at--;
    }
    ch->apps[at] = app;
}

bool gui_choose_app(struct window *owner, const char *title, const char *subtitle,
                    bool (*skip)(const struct gui_app *app, void *ctx), gui_app_chosen_fn done, void *ctx)
{
    struct chooser *ch = kzalloc(sizeof(*ch));
    if (!ch)
        return false;
    str_copy(ch->title, title, sizeof(ch->title));
    str_copy(ch->subtitle, subtitle ? subtitle : "", sizeof(ch->subtitle));
    ch->done = done;
    ch->ctx = ctx;
    ch->owner = owner;
    struct collect c = {ch, skip};
    gui_app_foreach(collect, &c);
    struct window *w = wm_open(title, ICON_LAUNCHPAD, CH_W, CH_H, &chooser_ops, ch, WIN_DIALOG | WIN_GLASS);
    if (!w) {
        kfree(ch);
        return false;
    }
    w->owner = owner;
    if (owner)
        w->app = owner->app;
    return true;
}

#endif
