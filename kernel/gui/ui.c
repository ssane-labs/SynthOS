#include <synth/codepage.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/spell.h>
#include <synth/string.h>

#include "internal.h"
#include "lglass.h"

#define SCROLL_W 10

static bool list_focused;

struct ax_sink *gui_ax;

/* tells the agent's screen reader about a control (only while it asks: see gui_ax) */
static void ax(struct ui *ui, int kind, struct rect r, const char *name, const char *value, unsigned flags)
{
    if (gui_ax_on(ui->c))
        gui_ax->note(gui_ax, kind, r, name ? name : "", name ? strlen(name) : 0, value, flags);
}

static void ax_range(struct ui *ui, struct rect r, int value, int min, int max, unsigned flags)
{
    char v[40];
    if (!gui_ax_on(ui->c))
        return;
    ksnprintf(v, sizeof(v), "%d (%d..%d)", value, min, max);
    ax(ui, AX_SLIDER, r, NULL, v, flags);
}

void ui_run(struct window *w, struct ui_state *st, struct canvas *c, struct gui_event *e, ui_frame_fn frame,
            void *data)
{
    struct ui ui = {.win = w, .c = c, .e = e, .st = st, .id = 0, .hot = 0};
    if (e && e->type == EV_KEY && KEY_BASE(e->key) == KEY_TAB && !(e->key & (KEY_MOD_CTRL | KEY_MOD_ALT))) {
        ui.tab = e->key & KEY_MOD_SHIFT ? -1 : 1;
        ui.tab_seen = !st->focus;
    }
    frame(&ui, data);
    if (ui.tab && !ui.tab_done && !ui.consumed && ui.first_stop) { /* past the last control: round to the first */
        st->focus = ui.tab > 0 ? ui.first_stop : ui.last_stop;
        st->keyboard = true;
        ui.consumed = ui.changed = true;
    }
    if (e && ui.consumed)
        e->handled = true;
    if (!e || !ui.win)
        return;
    if (e->type == EV_MOUSE_MOVE || e->type == EV_LEAVE) {
        int hot = e->type == EV_LEAVE ? 0 : ui.hot;
        if (hot != st->hot) {
            st->hot = hot;
            ui.changed = true;
        }
    }
    if (e->type == EV_MOUSE_UP && st->active) {
        st->active = 0;
        ui.changed = true;
    }
    if (e->type == EV_MOUSE_DOWN && !ui.consumed && st->focus) {
        st->focus = 0;
        ui.changed = true;
    }
    if (e->type == EV_MOUSE_DOWN && st->keyboard) { /* the mouse is in use: no ring until Tab again */
        st->keyboard = false;
        ui.changed = true;
    }
    if (ui.changed || e->type == EV_KEY || e->type == EV_MOUSE_DOWN || e->type == EV_MOUSE_UP ||
        e->type == EV_RESIZE || e->type == EV_TIMER || e->type == EV_WHEEL || e->type == EV_FOCUS ||
        e->type == EV_BLUR)
        wm_invalidate(w);
}

int ui_next_id(struct ui *ui)
{
    return ++ui->id;
}

static bool mouse_in(struct ui *ui, struct rect r)
{
    return ui->e && (ui->e->type == EV_MOUSE_MOVE || ui->e->type == EV_MOUSE_DOWN || ui->e->type == EV_MOUSE_UP ||
                     ui->e->type == EV_WHEEL) &&
           rect_contains(r, ui->e->x, ui->e->y);
}

bool ui_hover(struct ui *ui, struct rect r)
{
    return mouse_in(ui, r);
}

#ifdef __x86_64__
/* ---- Liquid Glass motion (lglass.h): every glass control swells and lights as the kit's do ----
   A hover swells it with two wobbly springs, wider and taller apart (SPRINGS.hoverX, hoverY: 0.08 of its
   height each way); a press grows it by up to 8% (PRESS_SCALE, 12 px at most) on the press spring, deepens
   its bevel and lets light in where it landed (GLOW: 3.55, held 0.2 s, then fading at 5.5 a second while it
   spreads from 1.65 to 3 half heights) with white light under it (LIGHT: 0.3, 0.16 on dark glass). */
struct lg_anim {
    const void *win;
    int id;
    struct lg_spring press, gx, gy, slide;
    int glow, gpx, gpy, spread; /* ×1000 */
    uint64_t at, released;
    bool down, used, fresh;
};
#define LG_ANIMS 32
static struct lg_anim *lg_anims; /* from the heap at the first control */
static int lg_turn;

static struct lg_anim *lg_anim_for(struct ui *ui, int id)
{
    if (!lg_anims && !(lg_anims = kzalloc(sizeof(struct lg_anim) * LG_ANIMS)))
        return NULL;
    for (int i = 0; i < LG_ANIMS; i++)
        if (lg_anims[i].used && lg_anims[i].win == ui->win && lg_anims[i].id == id)
            return &lg_anims[i];
    /* a free one, or the one that has rested longest */
    struct lg_anim *best = &lg_anims[lg_turn++ % LG_ANIMS];
    for (int i = 0; i < LG_ANIMS; i++)
        if (!lg_anims[i].used || lg_anims[i].at < best->at)
            best = &lg_anims[i];
    memset(best, 0, sizeof(*best));
    best->used = true;
    best->win = ui->win;
    best->id = id;
    best->fresh = true;
    best->at = hal_ticks_ms();
    return best;
}

static void lg_pressed_at(struct ui *ui, int id, int x, int y)
{
    struct lg_anim *a = lg_anim_for(ui, id);
    if (!a)
        return;
    a->gpx = x;
    a->gpy = y;
    a->glow = 3550;
    a->spread = 1650;
}

/* Steps a control's springs to now and gives the rect it is drawn in and its press. true while it moves. */
static bool lg_motion(struct ui *ui, int id, struct rect *r, bool hot, bool down, struct lg_press *st)
{
    struct lg_anim *a = lg_anim_for(ui, id);
    memset(st, 0, sizeof(*st));
    if (!a)
        return false;
    uint64_t now = hal_ticks_ms();
    int dt = (int)MIN(now - a->at, 64);
    a->at = now;
    if (a->down && !down)
        a->released = now;
    a->down = down;
    bool moving = lg_spring_step(&a->press, down ? 65536 : 0, LG_PRESS, dt);
    moving |= lg_spring_step(&a->gx, hot || down ? 65536 : 0, LG_HOVER_X, dt);
    moving |= lg_spring_step(&a->gy, hot || down ? 65536 : 0, LG_HOVER_Y, dt);
    if (a->glow > 0 && !down && now - a->released > 200) {
        a->glow -= MAX(a->glow * 55 * dt / 10000, 1); /* GLOW.fadeSpeed */
        a->spread = MIN(3000, a->spread + 5 * dt);    /* GLOW.spreadSpeed */
        a->glow = MAX(a->glow, 0);
    }
    moving |= a->glow > 0;
    int p = (int)((int64_t)a->press.x * 1000 / 65536); /* may swing a little past 0 and 1 */
    int w = r->w, h = r->h;
    int most = 1000 + 12 * 1000 / MAX(w, 1); /* MAX_GROW_PX: 6 px each side at most */
    int k = 1000 + (MIN(1080, most) - 1000) * CLAMP(p, -120, 1150) / 1000;
    int grow = h * 8; /* HOVER_GROW ×100 */
    int hx = w * k / 2000 + grow * (int)((int64_t)a->gx.x * 100 / 65536) / 10000;
    int hy = h * k / 2000 + grow * (int)((int64_t)a->gy.x * 100 / 65536) / 10000;
    int cx = r->x * 2 + w, cy = r->y * 2 + h;
    *r = (struct rect){(cx - hx * 2) / 2, (cy - hy * 2) / 2, hx * 2, hy * 2};
    st->press = CLAMP(p, 0, 1000);
    st->glow = a->glow;
    st->gx = a->gpx + (r->w - w) / 2;
    st->gy = a->gpy + (r->h - h) / 2;
    st->light = (style.dark ? 160 : 300) * CLAMP(p, 0, 1000) / 1000;
    if (moving && ui->win)
        wm_invalidate(ui->win);
    return moving;
}

/* a control's glass, swollen and lit as its springs say */
static void lg_face(struct ui *ui, int id, struct rect r, int radius, uint32_t tint, bool hot, bool down)
{
    struct lg_press st;
    bool pill = radius * 2 >= MIN(r.w, r.h);
    lg_motion(ui, id, &r, hot, down, &st);
    if (pill)
        radius = MIN(r.w, r.h) / 2;
    glass_control_lg(ui->c, r, radius, GLASS_CONTROL, tint, 0, &st);
}
#endif

static int track(struct ui *ui, struct rect r, bool *clicked)
{
    int id = ui_next_id(ui);
    *clicked = false;
    if (!ui->e)
        return id;
    bool in = mouse_in(ui, r);
    if (in)
        ui->hot = id;
    if (ui->e->type == EV_MOUSE_DOWN && in && ui->e->button == BUTTON_LEFT) {
#ifdef __x86_64__
        lg_pressed_at(ui, id, ui->e->x - r.x, ui->e->y - r.y);
#endif
        ui->st->active = id;
        ui->consumed = true;
        ui->changed = true;
    } else if (ui->e->type == EV_MOUSE_UP && ui->st->active == id) {
        *clicked = in;
        ui->consumed = true;
    }
    return id;
}

static bool is_hot(struct ui *ui, int id)
{
    return ui->st->hot == id;
}

static bool is_active(struct ui *ui, int id)
{
    return ui->st->active == id;
}

static bool window_active(struct ui *ui)
{
    return ui->win && (ui->win == wm_focused() || (ui->win->flags & (WIN_POPUP | WIN_OVERLAY)));
}

static void focus_ring(struct canvas *c, struct rect r, int radius);

/* A control the keyboard can reach: Tab and Shift+Tab go from one to the next in the order they are drawn (Full
   Keyboard Access). True when it has the focus; Space or Enter then works it (see pressed). */
static bool focusable(struct ui *ui, int id)
{
    struct ui_state *st = ui->st;
    if (!ui->first_stop)
        ui->first_stop = id;
    if (ui->tab > 0 && !ui->tab_done && !ui->consumed) {
        if (ui->tab_seen) {
            st->focus = id;
            st->keyboard = true;
            ui->tab_done = ui->consumed = ui->changed = true;
        } else if (st->focus == id) {
            ui->tab_seen = true;
        }
    } else if (ui->tab < 0 && !ui->tab_done && !ui->consumed && st->focus == id && ui->last_stop) {
        st->focus = ui->last_stop;
        st->keyboard = true;
        ui->tab_done = ui->consumed = ui->changed = true;
    }
    ui->last_stop = id;
    return st->focus == id;
}

/* Space or Enter on the focused control */
static bool pressed(struct ui *ui, bool focused)
{
    int key = focused ? ui_key(ui) : KEY_NONE;
    if (key == ' ' || key == KEY_ENTER || key == '\r') {
        ui->consumed = ui->changed = true;
        return true;
    }
    return false;
}

static void ring(struct ui *ui, bool focused, struct rect r, int radius)
{
    if (ui->c && focused && ui->st->keyboard && window_active(ui))
        focus_ring(ui->c, r, radius);
}

void ui_panel(struct ui *ui, struct rect r, uint32_t color)
{
    if (ui->c)
        gfx_clear(ui->c, rect_intersect(r, ui->c->clip), color);
}

void ui_separator(struct ui *ui, int x, int y, int w)
{
    if (ui->c)
        gfx_fill(ui->c, (struct rect){x, y, w, 1}, style.separator);
}

void ui_label(struct ui *ui, struct rect r, const char *text, const struct ui_font *f, uint32_t color,
              enum text_align align)
{
    if (ui->c)
        gfx_text_box(ui->c, r, f ? f : &font_sans, text, color, align);
}


/* Every control is made of the system's glass (glass.c): the same lens, rim and effect as the widgets, the dock and
   the panels, so it changes with the glass level and effect chosen in Appearance. */
void ui_glass(struct canvas *c, struct rect r, int radius, uint32_t tint, int lift)
{
    glass_control(c, r, radius, GLASS_CONTROL, tint, lift);
}

void ui_glass_face(struct canvas *c, struct rect r, uint32_t tint, bool hot, bool pressed)
{
    ui_glass(c, r, MIN(r.h / 2, r.w / 2), tint, pressed ? -22 : hot ? 12 : 0);
}

/* where a capsule's label goes: clear of the round ends */
static struct rect glass_label(struct rect r)
{
    int pad = MIN(r.h / 3, 10);
    return (struct rect){r.x + pad, r.y, MAX(r.w - 2 * pad, 0), r.h};
}

bool ui_button(struct ui *ui, struct rect r, const char *label)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    ax(ui, AX_BUTTON, r, label, NULL, focused ? AX_FOCUS : 0);
    if (ui->c) {
#ifdef __x86_64__
        lg_face(ui, id, r, MIN(r.h / 2, r.w / 2), 0, is_hot(ui, id), is_active(ui, id) && is_hot(ui, id));
#else
        ui_glass_face(ui->c, r, 0, is_hot(ui, id), is_active(ui, id) && is_hot(ui, id));
#endif
        gfx_text_box(ui->c, glass_label(r), &font_sans, label, style.text, ALIGN_CENTER);
        ring(ui, focused, r, MIN(r.h / 2, r.w / 2));
    }
    return clicked;
}

bool ui_button_primary(struct ui *ui, struct rect r, const char *label)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    ax(ui, AX_BUTTON, r, label, NULL, focused ? AX_FOCUS : 0);
    if (ui->c) {
        bool down = is_active(ui, id) && is_hot(ui, id);
#ifdef __x86_64__
        lg_face(ui, id, r, MIN(r.h / 2, r.w / 2), window_active(ui) ? style.accent : 0, is_hot(ui, id), down);
#else
        ui_glass_face(ui->c, r, window_active(ui) ? style.accent : 0, is_hot(ui, id), down);
#endif
        gfx_text_box(ui->c, glass_label(r), &font_sans, label,
                     window_active(ui) ? RGB(255, 255, 255) : style.text, ALIGN_CENTER);
        ring(ui, focused, r, MIN(r.h / 2, r.w / 2));
    }
    return clicked;
}

/* tool and symbol buttons: a pane of glass, lit when the pointer is on it */
static void tool_back(struct ui *ui, int id, struct rect r, bool toggled)
{
#ifdef __x86_64__
    lg_face(ui, id, r, MIN(r.h / 2, 10), toggled ? style.accent : 0, is_hot(ui, id),
            is_active(ui, id) && is_hot(ui, id));
    return;
#endif
    ui_glass(ui->c, r, MIN(r.h / 2, 10), toggled ? style.accent : 0,
             is_active(ui, id) && is_hot(ui, id) ? -22 : is_hot(ui, id) ? 12 : 0);
}

bool ui_tool(struct ui *ui, struct rect r, enum icon_id icon, const char *label, bool toggled)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    ax(ui, AX_BUTTON, r, label, NULL, (toggled ? AX_ON : 0) | (focused ? AX_FOCUS : 0));
    if (ui->c) {
        tool_back(ui, id, r, toggled);
        ring(ui, focused, r, MIN(r.h / 2, 10));
        if (label && *label) {
            gfx_icon(ui->c, r.x + 8, r.y + (r.h - 16) / 2, icon, 16);
            gfx_text_box(ui->c, (struct rect){r.x + 30, r.y, r.w - 36, r.h}, &font_sans, label, style.text, ALIGN_LEFT);
        } else {
            gfx_icon(ui->c, r.x + (r.w - 16) / 2, r.y + (r.h - 16) / 2, icon, 16);
        }
    }
    return clicked;
}

bool ui_symbol_button(struct ui *ui, struct rect r, enum symbol_id sym, bool toggled)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    ax(ui, AX_BUTTON, r, NULL, NULL, (toggled ? AX_ON : 0) | (focused ? AX_FOCUS : 0));
    if (ui->c) {
        tool_back(ui, id, r, toggled);
        ring(ui, focused, r, MIN(r.h / 2, 10));
        gfx_symbol(ui->c, r.x + (r.w - 16) / 2, r.y + (r.h - 16) / 2, sym, 16,
                   toggled ? RGB(255, 255, 255) : ALPHA(style.text, 210));
    }
    return clicked;
}

bool ui_checkbox(struct ui *ui, struct rect r, const char *label, bool *value)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    if (clicked)
        *value = !*value;
    ax(ui, AX_CHECK, r, label, NULL, (*value ? AX_ON : 0) | (focused ? AX_FOCUS : 0));
    if (ui->c) {
        struct rect box = {r.x, r.y + (r.h - 16) / 2, 16, 16};
        ring(ui, focused, box, 5);
        ui_glass(ui->c, box, 5, *value ? style.accent : 0, is_active(ui, id) ? -22 : is_hot(ui, id) ? 12 : 0);
        if (*value)
            gfx_symbol(ui->c, box.x + 2, box.y + 2, SYM_CHECK, 12, RGB(255, 255, 255));
        gfx_text_box(ui->c, (struct rect){r.x + 24, r.y, r.w - 24, r.h}, &font_sans, label, style.text, ALIGN_LEFT);
    }
    return clicked;
}

bool ui_switch(struct ui *ui, struct rect r, bool *value)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    if (clicked)
        *value = !*value;
    ax(ui, AX_SWITCH, r, NULL, NULL, (*value ? AX_ON : 0) | (focused ? AX_FOCUS : 0));
    if (ui->c) {
        int h = r.h, radius = h / 2;
        ring(ui, focused, r, radius);
#ifdef __x86_64__
        /* The kit's Switch: the knob slides on a spring and swells into clear glass as it crosses (lens scale
           1.55), then settles white; the track takes the colour as the knob passes its middle. */
        struct lg_anim *a = lg_anim_for(ui, id);
        if (a) {
            uint64_t now = hal_ticks_ms();
            int dt = (int)MIN(now - a->at, 64);
            if (a->fresh) /* first seen: where it is, no slide */
                a->slide.x = *value ? 65536 : 0;
            a->fresh = false;
            a->at = now;
            bool moving = lg_spring_step(&a->slide, *value ? 65536 : 0, 1400, 700, dt);
            int t = CLAMP((int)((int64_t)a->slide.x * 1000 / 65536), -100, 1100), tc = CLAMP(t, 0, 1000);
            int swell = 4 * tc * (1000 - tc) / 1000; /* 0..1000, most at the middle */
            ui_glass(ui->c, r, radius, t > 500 ? style.accent : 0, t > 500 ? 26 : -10); /* the groove */
            int knob = h - 4, kw = knob * 3 / 2;
            int x0 = r.x + 2, x1 = r.x + r.w - kw - 2;
            int kx = x0 + (x1 - x0) * t / 1000;
            int grow = 550 * swell / 1000; /* ×1000 of its size */
            struct rect k = {kx - kw * grow / 2000, r.y + 2 - knob * grow / 2000, kw + kw * grow / 1000,
                             knob + knob * grow / 1000};
            struct lg_press st = {is_active(ui, id) ? 1000 : 0, 0, 0, 0, 0};
            glass_control_lg(ui->c, k, k.h / 2, GLASS_CONTROL, swell > 250 ? 0 : RGB(255, 255, 255), 0, &st);
            if (moving && ui->win)
                wm_invalidate(ui->win);
            return clicked;
        }
#endif
        ui_glass(ui->c, r, radius, *value ? style.accent : 0, *value ? 26 : -10); /* the groove, lit when on */
        int knob = h - 4, kw = knob * 3 / 2, kx = *value ? r.x + r.w - kw - 2 : r.x + 2;
        struct rect k = {kx, r.y + 2, kw, knob}; /* a drop of clear glass sliding in it */
        gfx_drop_shadow(ui->c, k, knob / 2, 4, 60, 1);
        ui_glass(ui->c, k, knob / 2, RGB(255, 255, 255), is_active(ui, id) ? -10 : 18);
    }
    return clicked;
}

bool ui_radio(struct ui *ui, struct rect r, const char *label, bool selected)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    ax(ui, AX_RADIO, r, label, NULL, (selected ? AX_ON : 0) | (focused ? AX_FOCUS : 0));
    if (ui->c) {
        int cx = r.x + 8, cy = r.y + r.h / 2;
        ring(ui, focused, (struct rect){cx - 8, cy - 8, 16, 16}, 8);
        ui_glass(ui->c, (struct rect){cx - 8, cy - 8, 16, 16}, 8, selected ? style.accent : 0,
                 is_active(ui, id) ? -22 : is_hot(ui, id) ? 12 : 0);
        if (selected)
            gfx_circle(ui->c, cx, cy, 3, RGB(255, 255, 255));
        gfx_text_box(ui->c, (struct rect){r.x + 24, r.y, r.w - 24, r.h}, &font_sans, label, style.text, ALIGN_LEFT);
    }
    return clicked;
}

/* the arrow keys on a focused slider: a twentieth of its range a press */
static bool arrows(struct ui *ui, bool focused, int *value, int min, int max)
{
    int key = focused ? KEY_BASE(ui_key(ui)) : KEY_NONE, step = MAX(1, (max - min) / 20), v = *value;
    if (key == KEY_LEFT || key == KEY_DOWN)
        v -= step;
    else if (key == KEY_RIGHT || key == KEY_UP)
        v += step;
    else if (key == KEY_HOME)
        v = min;
    else if (key == KEY_END)
        v = max;
    else
        return false;
    ui->consumed = ui->changed = true;
    v = CLAMP(v, min, max);
    if (v == *value)
        return false;
    *value = v;
    return true;
}

bool ui_slider(struct ui *ui, struct rect r, int *value, int min, int max)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    bool changed = arrows(ui, focused, value, min, max);
    if (ui->e && is_active(ui, id) && (ui->e->type == EV_MOUSE_DOWN || ui->e->type == EV_MOUSE_MOVE)) {
        int v = min + (ui->e->x - r.x) * (max - min) / MAX(r.w, 1);
        v = CLAMP(v, min, max);
        if (v != *value) {
            *value = v;
            changed = true;
            ui->changed = true;
        }
    }
    ax_range(ui, r, *value, min, max, focused ? AX_FOCUS : 0);
    if (ui->c) {
        int cy = r.y + r.h / 2;
        ring(ui, focused, (struct rect){r.x, cy - 9, r.w, 18}, 9);
        int pos = r.x + (*value - min) * r.w / MAX(max - min, 1);
        ui_glass(ui->c, (struct rect){r.x, cy - 4, r.w, 8}, 4, 0, -6); /* a glass groove */
        if (pos - r.x > 2)
            gfx_round(ui->c, (struct rect){r.x + 2, cy - 2, pos - r.x - 2, 4}, 2, style.accent);
        struct rect knob = {pos - 13, cy - 9, 26, 18}; /* a lens riding on it */
        gfx_drop_shadow(ui->c, knob, 9, 5, 70, 1);
        ui_glass(ui->c, knob, 9, RGB(255, 255, 255), is_active(ui, id) ? -10 : 18);
    }
    return changed;
}

/* The wide slider of Control Center: a capsule that fills from the left, with its symbol inside. */
bool ui_capsule_slider(struct ui *ui, struct rect r, enum symbol_id sym, int *value, int min, int max)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    bool changed = arrows(ui, focused, value, min, max);
    int rad = r.h / 2, span = MAX(r.w - r.h, 1);
    if (ui->e && is_active(ui, id) && (ui->e->type == EV_MOUSE_DOWN || ui->e->type == EV_MOUSE_MOVE)) {
        int v = min + ((ui->e->x - r.x - rad) * (max - min) + span / 2) / span;
        v = CLAMP(v, min, max);
        if (v != *value) {
            *value = v;
            changed = true;
            ui->changed = true;
        }
    }
    ax_range(ui, r, *value, min, max, focused ? AX_FOCUS : 0);
    if (ui->c) {
        int fill = r.h + (*value - min) * span / MAX(max - min, 1);
        ring(ui, focused, r, rad);
        ui_glass(ui->c, r, rad, 0, -6);
        uint32_t knob = style.dark ? RGB(236, 236, 240) : RGB(255, 255, 255);
        gfx_round(ui->c, (struct rect){r.x, r.y, fill, r.h}, rad, ALPHA(knob, 220));
        struct rect k = {r.x + fill - r.h, r.y, r.h, r.h};
        gfx_drop_shadow(ui->c, k, rad, 4, 60, 1);
        ui_glass(ui->c, k, rad, knob, is_active(ui, id) ? -10 : 18);
        gfx_symbol(ui->c, r.x + (r.h - 16) / 2 + 1, r.y + (r.h - 16) / 2, sym, 16, RGB(118, 118, 124));
    }
    return changed;
}

bool ui_segmented(struct ui *ui, struct rect r, const char *const *labels, int count, int *selected)
{
    bool changed = false;
    int sw = r.w / MAX(count, 1);
    if (ui->c) /* a groove of glass the selected piece floats in */
        ui_glass(ui->c, r, r.h / 2, 0, -8);
    for (int i = 0; i < count; i++) {
        struct rect s = {r.x + i * sw, r.y, i == count - 1 ? r.w - i * sw : sw, r.h};
        bool clicked;
        int id = track(ui, s, &clicked);
        bool focused = focusable(ui, id);
        clicked |= pressed(ui, focused);
        if (clicked && *selected != i) {
            *selected = i;
            changed = true;
        }
        ax(ui, AX_TAB, s, labels[i], NULL, (i == *selected ? AX_ON : 0) | (focused ? AX_FOCUS : 0));
        if (!ui->c)
            continue;
        ring(ui, focused, rect_inset(s, 2), (s.h - 4) / 2);
        if (i == *selected) {
            ui_glass(ui->c, rect_inset(s, 2), (s.h - 4) / 2, 0, 20);
        } else if (is_active(ui, id)) {
            gfx_round(ui->c, rect_inset(s, 2), (s.h - 4) / 2, style.hover);
        } else if (i > 0 && i - 1 != *selected) {
            gfx_fill(ui->c, (struct rect){s.x, s.y + 6, 1, s.h - 12}, style.separator);
        }
        gfx_text_box(ui->c, rect_inset(s, 4), i == *selected ? &font_bold : &font_sans, labels[i], style.text,
                     ALIGN_CENTER);
    }
    return changed;
}

void ui_text_set(struct ui_text *t, const char *s)
{
    str_copy(t->buf, s, sizeof(t->buf));
    t->len = (int)strlen(t->buf);
    t->cursor = t->len;
    t->scroll = 0;
}

int ui_key(struct ui *ui)
{
    if (!ui->e || ui->e->type != EV_KEY || ui->consumed)
        return KEY_NONE;
    return ui->e->key;
}

static int text_back(const char *s, int i)
{
    while (i > 0 && ((uint8_t)s[--i] & 0xc0) == 0x80)
        ;
    return i;
}

static int text_next(const char *s, int i, int len)
{
    while (i < len && ((uint8_t)s[++i] & 0xc0) == 0x80)
        ;
    return MIN(i, len);
}

static void text_insert(struct ui_text *t, const char *p, int n)
{
    if (t->len + n >= (int)sizeof(t->buf))
        return;
    memmove(t->buf + t->cursor + n, t->buf + t->cursor, (size_t)(t->len - t->cursor + 1));
    memcpy(t->buf + t->cursor, p, (size_t)n);
    t->cursor += n;
    t->len += n;
}

bool ui_text_edit(struct ui_text *t, int key)
{
    int base = KEY_BASE(key);
    if (KEY_IS_TEXT(key)) {
        char enc[4];
        text_insert(t, enc, (int)utf8_encode((uint32_t)KEY_TEXT_CP(key), enc));
    } else if (base == KEY_LEFT && t->cursor > 0)
        t->cursor = text_back(t->buf, t->cursor);
    else if (base == KEY_RIGHT && t->cursor < t->len)
        t->cursor = text_next(t->buf, t->cursor, t->len);
    else if (base == KEY_HOME)
        t->cursor = 0;
    else if (base == KEY_END)
        t->cursor = t->len;
    else if (key == KEY_BACKSPACE && t->cursor > 0) {
        int from = text_back(t->buf, t->cursor);
        memmove(t->buf + from, t->buf + t->cursor, (size_t)(t->len - t->cursor + 1));
        t->len -= t->cursor - from;
        t->cursor = from;
    } else if (base == KEY_DELETE && t->cursor < t->len) {
        int to = text_next(t->buf, t->cursor, t->len);
        memmove(t->buf + t->cursor, t->buf + to, (size_t)(t->len - to + 1));
        t->len -= to - t->cursor;
    } else if (key == KEY_CTRL('u')) {
        t->buf[0] = 0;
        t->len = t->cursor = 0;
    } else if (key == KEY_CTRL('v')) {
        const char *clip = gui_clipboard();
        int n = 0;
        while (clip[n] && clip[n] != '\n')
            n++;
        text_insert(t, clip, MIN(n, (int)sizeof(t->buf) - 1 - t->len));
    } else if (key >= 0x20 && key < 0x100 && key != 0x7f) {
        char enc[4];
        text_insert(t, enc, (int)utf8_encode((uint32_t)key, enc));
    } else {
        return false;
    }
    return true;
}

struct gui_hint gui_hint;
void (*gui_complete_ask)(const void *owner, struct window *win, int kind, const char *before, const char *after);

/* puts the waiting completion into t */
void gui_hint_take(struct ui_text *t)
{
    int back = MIN(gui_hint.erase, t->cursor);
    memmove(t->buf + t->cursor - back, t->buf + t->cursor, (size_t)(t->len - t->cursor + 1));
    t->len -= back;
    t->cursor -= back;
    text_insert(t, gui_hint.text, MIN((int)strlen(gui_hint.text), (int)sizeof(t->buf) - 1 - t->len));
    gui_hint.owner = NULL;
}

void gui_spell_marks(struct canvas *c, int x, int y, const struct ui_font *f, const char *s, size_t n, size_t caret)
{
    if (!spell_enabled())
        return;
    size_t at = 0, start, len;
    while (spell_next_word(s, n, &at, &start, &len)) {
        if ((caret >= start && caret <= start + len) || spell_ok(s + start, len))
            continue;
        int x0 = x + gfx_text_width_n(f, s, start), w = gfx_text_width_n(f, s + start, len);
        int base = y + f->height - 1;
        for (int i = 0; i < w; i++)
            gfx_fill(c, (struct rect){x0 + i, base + ((i / 2) & 1), 1, 1}, RGB(235, 60, 50));
    }
}

/* the waiting completion in grey at x; a correction of the last word shows as "→ word" */
void gui_hint_draw(struct canvas *c, int x, int y, const struct ui_font *f)
{
    char s[sizeof(gui_hint.text) + 8];
    str_copy(s, gui_hint.erase ? "  → " : "", sizeof(s));
    str_append(s, gui_hint.text, sizeof(s));
    gfx_text(c, x, y, f, s, gui_hint.erase ? style.accent : style.secondary);
}

static void shown_text(const struct ui_text *t, char *out, size_t cap, int *caret_chars)
{
    if (!t->password) {
        str_copy(out, t->buf, cap);
        *caret_chars = t->cursor;
        return;
    }
    size_t n = 0;
    *caret_chars = 0;
    for (int i = 0; i < t->len && n + 4 < cap; i = text_next(t->buf, i, t->len)) {
        if (i < t->cursor)
            *caret_chars += 3;
        memcpy(out + n, "•", 3);
        n += 3;
    }
    out[n] = 0;
}

static void focus_ring(struct canvas *c, struct rect r, int radius)
{
    gfx_round_frame(c, (struct rect){r.x - 3, r.y - 3, r.w + 6, r.h + 6}, radius + 3, ALPHA(style.accent, 70));
    gfx_round_frame(c, (struct rect){r.x - 2, r.y - 2, r.w + 4, r.h + 4}, radius + 2, ALPHA(style.accent, 140));
    gfx_round_frame(c, (struct rect){r.x - 1, r.y - 1, r.w + 2, r.h + 2}, radius + 1, ALPHA(style.accent, 200));
}

static bool text_field(struct ui *ui, struct rect r, struct ui_text *t, const char *hint, int radius, int inset,
                       bool search)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    if (!(gui_hint.owner == t && ui->st->focus == id)) /* Tab takes a hint first */
        focusable(ui, id);
    bool enter = false;
    const struct ui_font *f = &font_sans;
    char shown[sizeof(t->buf) * 3];
    int caret_chars;
    shown_text(t, shown, sizeof(shown), &caret_chars);
    if (ui->e && ui->e->type == EV_MOUSE_DOWN && mouse_in(ui, r)) {
        ui->st->focus = id;
        int x = ui->e->x - r.x - inset + t->scroll;
        t->cursor = 0;
        while (t->cursor < t->len && gfx_text_width_n(f, t->buf, (size_t)text_next(t->buf, t->cursor, t->len)) <= x)
            t->cursor = text_next(t->buf, t->cursor, t->len);
    }
    bool hinted = gui_hint.owner == t;
    if (ui->st->focus == id) {
        int key = ui_key(ui), len = t->len;
        if (key == KEY_TAB && hinted) {
            gui_hint_take(t);
            ui->consumed = ui->changed = true;
        } else if (key == KEY_ENTER || key == '\r') {
            enter = true;
            ui->consumed = true;
        } else if (key != KEY_NONE && ui_text_edit(t, key)) {
            ui->consumed = true;
            if (t->len != len && t->cursor == t->len && gui_complete_ask && !t->password && !search &&
                t->complete != COMPLETE_OFF)
                gui_complete_ask(t, ui->win, t->complete, t->buf, "");
        }
        if (key != KEY_NONE && hinted)
            gui_hint.owner = NULL;
        shown_text(t, shown, sizeof(shown), &caret_chars);
    }
    int caret = gfx_text_width_n(f, shown, (size_t)caret_chars);
    int room = r.w - inset - 8;
    if (caret - t->scroll > room)
        t->scroll = caret - room;
    if (caret < t->scroll)
        t->scroll = caret;
    ax(ui, AX_FIELD, r, hint, t->password ? "(hidden)" : t->buf, ui->st->focus == id ? AX_FOCUS : 0);
    if (ui->c) {
        bool focused = ui->st->focus == id;
        if (search) {
            gfx_round(ui->c, r, radius, style.dark ? ALPHA(0xffffffffu, 26) : ALPHA(0, 14));
            gfx_symbol(ui->c, r.x + 8, r.y + (r.h - 14) / 2, SYM_SEARCH, 14, style.secondary);
        } else {
            gfx_round(ui->c, r, radius, style.field);
            gfx_round_frame(ui->c, r, radius, style.field_border);
        }
        if (focused)
            focus_ring(ui->c, r, radius);
        struct canvas inner = *ui->c;
        inner.clip = rect_intersect(ui->c->clip, (struct rect){r.x + inset - 2, r.y + 2, r.w - inset - 2, r.h - 4});
        int ty = r.y + (r.h - f->height) / 2;
        if (!t->len && hint)
            gfx_text(&inner, r.x + inset, ty, f, hint, style.secondary);
        else
            gfx_text(&inner, r.x + inset - t->scroll, ty, f, shown, style.text);
        if (t->len && !t->password && !search)
            gui_spell_marks(&inner, r.x + inset - t->scroll, ty, f, shown, strlen(shown), focused ? (size_t)t->cursor
                                                                                                 : (size_t)-1);
        if (focused)
            gfx_fill(&inner, (struct rect){r.x + inset - t->scroll + caret, ty + 2, 1, f->height - 3}, style.accent);
        if (focused && gui_hint.owner == t)
            gui_hint_draw(&inner, r.x + inset - t->scroll + caret + 1, ty, f);
    }
    return enter;
}

bool ui_textbox(struct ui *ui, struct rect r, struct ui_text *t)
{
    return text_field(ui, r, t, NULL, 6, 8, false);
}

bool ui_textbox_hint(struct ui *ui, struct rect r, struct ui_text *t, const char *hint)
{
    return text_field(ui, r, t, hint, 6, 8, false);
}

bool ui_search(struct ui *ui, struct rect r, struct ui_text *t, const char *hint)
{
    return text_field(ui, r, t, hint ? hint : "Search", r.h / 2, 28, true);
}

bool ui_scrollbar(struct ui *ui, struct rect r, int *pos, int content, int view)
{
    int max = MAX(0, content - view);
    *pos = CLAMP(*pos, 0, max);
    bool clicked;
    int id = track(ui, r, &clicked);
    bool changed = false;
    int thumb_h = content > 0 ? MAX(28, r.h * view / MAX(content, 1)) : r.h;
    thumb_h = MIN(thumb_h, r.h);
    int travel = r.h - thumb_h;
    if (ui->e && is_active(ui, id) && max > 0 && (ui->e->type == EV_MOUSE_DOWN || ui->e->type == EV_MOUSE_MOVE)) {
        int y = ui->e->y - r.y - thumb_h / 2;
        int v = travel > 0 ? CLAMP(y, 0, travel) * max / travel : 0;
        if (v != *pos) {
            *pos = v;
            changed = true;
            ui->changed = true;
        }
    }
    if (ui->c && max > 0) {
        int ty = r.y + (travel > 0 ? *pos * travel / max : 0);
        bool strong = is_active(ui, id) || is_hot(ui, id);
        int w = strong ? 8 : 6;
        gfx_round(ui->c, (struct rect){r.x + r.w - w - 2, ty + 2, w, thumb_h - 4}, w / 2,
                  ALPHA(style.dark ? 0xffffffffu : 0, strong ? 130 : 90));
    }
    return changed;
}

uint32_t ui_row_text(bool selected)
{
    return selected && list_focused ? RGB(255, 255, 255) : style.text;
}

int ui_list(struct ui *ui, struct rect r, struct ui_list *l, ui_list_draw_fn draw, void *ctx)
{
    int row_h = l->row_h ? l->row_h : 24;
    int content = l->count * row_h;
    struct rect area = r;
    int result = LIST_NONE;
    int id = ui_next_id(ui);
    bool focused = focusable(ui, id);
    if (ui->e) {
        bool in = mouse_in(ui, area) && ui->e->x < r.x + r.w - SCROLL_W;
        if (in)
            ui->hot = id;
        if (ui->e->type == EV_WHEEL && rect_contains(r, ui->e->x, ui->e->y)) {
            l->scroll += ui->e->wheel * row_h * 3;
            ui->changed = true;
        } else if (ui->e->type == EV_MOUSE_DOWN && in) {
            int index = (ui->e->y - r.y + l->scroll) / row_h;
            ui->st->focus = id;
            ui->consumed = true;
            if (index >= 0 && index < l->count) {
                l->selected = index;
                result = ui->e->button == BUTTON_RIGHT ? LIST_CONTEXT : ui->e->clicks >= 2 ? LIST_ACTIVATE : LIST_SELECT;
            } else if (ui->e->button == BUTTON_RIGHT) {
                l->selected = -1;
                result = LIST_CONTEXT;
            } else {
                l->selected = -1;
                result = LIST_SELECT;
            }
        } else if (ui->st->focus == id && ui->e->type == EV_KEY && !ui->consumed && l->count) {
            int key = KEY_BASE(ui->e->key);
            int page = MAX(1, r.h / row_h - 1);
            int old = l->selected;
            if (key == KEY_DOWN)
                l->selected = MIN(l->count - 1, l->selected + 1);
            else if (key == KEY_UP)
                l->selected = MAX(0, l->selected - 1);
            else if (key == KEY_PGDN)
                l->selected = MIN(l->count - 1, l->selected + page);
            else if (key == KEY_PGUP)
                l->selected = MAX(0, l->selected - page);
            else if (key == KEY_HOME)
                l->selected = 0;
            else if (key == KEY_END)
                l->selected = l->count - 1;
            else if (key == KEY_ENTER || key == '\r')
                result = LIST_ACTIVATE;
            if (old != l->selected) {
                result = LIST_SELECT;
                if (l->selected * row_h < l->scroll)
                    l->scroll = l->selected * row_h;
                if ((l->selected + 1) * row_h > l->scroll + r.h)
                    l->scroll = (l->selected + 1) * row_h - r.h;
            }
            if (result != LIST_NONE)
                ui->consumed = true;
        }
    }
    l->scroll = CLAMP(l->scroll, 0, MAX(0, content - r.h));
    if (ui->c) {
        struct canvas inner = *ui->c;
        inner.clip = rect_intersect(ui->c->clip, area);
        list_focused = ui->st->focus == id && window_active(ui);
        int first = l->scroll / row_h;
        for (int i = first; i < l->count; i++) {
            struct rect row = {area.x, area.y + i * row_h - l->scroll, area.w, row_h};
            if (row.y >= area.y + area.h)
                break;
            bool sel = i == l->selected;
            ax(ui, AX_ITEM, rect_intersect(row, area), NULL, NULL,
               (sel ? AX_ON : 0) | (sel && focused ? AX_FOCUS : 0));
            if (sel)
                gfx_round(&inner, (struct rect){row.x + 6, row.y, row.w - 12, row.h}, 6,
                          list_focused ? style.selection : style.selection_inactive);
            else if (l->zebra && (i & 1))
                gfx_round(&inner, (struct rect){row.x + 6, row.y, row.w - 12, row.h}, 6, style.zebra);
            draw(&inner, row, i, sel, ctx);
        }
        list_focused = false;
    }
    ui_scrollbar(ui, (struct rect){r.x + r.w - SCROLL_W, r.y, SCROLL_W, r.h}, &l->scroll, content, r.h);
    return result;
}

bool ui_sidebar_item(struct ui *ui, struct rect r, enum symbol_id sym, const char *label, bool selected)
{
    bool clicked;
    int id = track(ui, r, &clicked);
    bool focused = focusable(ui, id);
    clicked |= pressed(ui, focused);
    ax(ui, AX_ITEM, r, label, NULL, (selected ? AX_ON : 0) | (focused ? AX_FOCUS : 0));
    if (ui->c) {
        ring(ui, focused, r, MIN(10, r.h / 2));
        if (selected || is_active(ui, id))
            ui_glass(ui->c, r, MIN(10, r.h / 2), 0, selected ? 14 : -10);
        gfx_symbol(ui->c, r.x + 8, r.y + (r.h - 16) / 2, sym, 16, style.accent);
        gfx_text_box(ui->c, (struct rect){r.x + 32, r.y, r.w - 36, r.h}, &font_sans, label, style.text, ALIGN_LEFT);
    }
    return clicked;
}

void ui_sidebar_panel(struct ui *ui, int width, int height, uint32_t back)
{
    if (!ui->c)
        return;
    struct canvas *c = ui->c;
    gfx_clear(c, (struct rect){0, 0, width, height}, back);
    struct rect r = {8, 8, width - 8, height - 16};
    int radius = 12;
    uint32_t panel = style.sidebar;
    unsigned pa = panel >> 24;
    struct rect area = rect_intersect(r, c->clip);
    for (int y = area.y; y < area.y + area.h; y++) {
        uint32_t *row = c->px + y * c->stride;
        bool corner_row = y < r.y + radius || y >= r.y + r.h - radius;
        for (int x = area.x; x < area.x + area.w; x++) {
            int cov = corner_row && (x < r.x + radius || x >= r.x + r.w - radius) ? gfx_corner_coverage(r, radius, x, y)
                                                                                 : 256;
            if (cov >= 256) {
                row[x] = panel;
            } else if (cov > 0) {
                unsigned a = (pa * (unsigned)cov + 255u * (256u - (unsigned)cov)) >> 8;
                uint32_t mix = color_mix(back | 0xff000000u, panel | 0xff000000u, cov * 255 / 256);
                row[x] = (mix & 0x00ffffffu) | a << 24;
            }
        }
    }
    glass_lit_edge(c, r, radius, GLASS_PANEL); /* the lit edge of the panels' glass */
    gfx_round_frame(c, (struct rect){r.x - 1, r.y - 1, r.w + 2, r.h + 2}, radius + 1,
                    style.dark ? ALPHA(0, 120) : ALPHA(0, 22));
}

void ui_sidebar_header(struct ui *ui, struct rect r, const char *label)
{
    if (ui->c)
        gfx_text_box(ui->c, r, &font_small, label, style.secondary, ALIGN_LEFT);
}

struct rect ui_group(struct ui *ui, int x, int y, int w, int rows, int row_h)
{
    struct rect r = {x, y, w, rows * row_h};
    if (ui->c) {
        gfx_round(ui->c, r, 10, style.group);
        gfx_round_frame(ui->c, r, 10, style.dark ? ALPHA(0xffffffffu, 16) : ALPHA(0, 18));
    }
    return r;
}

void ui_group_label(struct ui *ui, struct rect row, const char *label, const char *detail, bool last)
{
    if (!ui->c)
        return;
    gfx_text_box(ui->c, (struct rect){row.x + 14, row.y, row.w / 2, row.h}, &font_sans, label, style.text, ALIGN_LEFT);
    if (detail)
        gfx_text_box(ui->c, (struct rect){row.x + row.w / 2, row.y, row.w / 2 - 14, row.h}, &font_sans, detail,
                     style.secondary, ALIGN_RIGHT);
    if (!last)
        gfx_fill(ui->c, (struct rect){row.x + 14, row.y + row.h - 1, row.w - 28, 1}, style.separator);
}

void ui_settings_icon(struct canvas *c, int x, int y, int size, enum symbol_id sym, uint32_t color)
{
    struct rect r = {x, y, size, size};
    gfx_round_gradient(c, r, size * 2 / 9, color_shade(color, 30), color);
    int s = size * 5 / 8;
    gfx_symbol(c, x + (size - s) / 2, y + (size - s) / 2, sym, s, RGB(255, 255, 255));
}

int ui_wrap_text(struct canvas *c, struct rect r, const struct ui_font *f, const char *s, uint32_t color)
{
    return ui_wrap_text_align(c, r, f, s, color, ALIGN_LEFT);
}

/* the same, each line placed by align */
int ui_wrap_text_align(struct canvas *c, struct rect r, const struct ui_font *f, const char *s,
                       uint32_t color, enum text_align align)
{
    int y = r.y;
    const char *p = s;
    while (*p) {
        const char *line_end = p, *last_space = NULL;
        while (*line_end && *line_end != '\n') {
            const char *next = line_end;
            utf8_next(&next);
            if (gfx_text_width_n(f, p, (size_t)(next - p)) > r.w)
                break;
            if (*line_end == ' ')
                last_space = line_end;
            line_end = next;
        }
        if (*line_end && *line_end != '\n' && last_space)
            line_end = last_space;
        if (line_end == p && *p && *p != '\n')
            utf8_next(&line_end);
        if (c) {
            int x = r.x;
            if (align != ALIGN_LEFT) {
                int w = gfx_text_width_n(f, p, (size_t)(line_end - p));
                x += align == ALIGN_CENTER ? (r.w - w) / 2 : r.w - w;
            }
            gfx_text_n(c, x, y, f, p, (size_t)(line_end - p), color);
        }
        y += f->height + 2;
        p = line_end;
        while (*p == ' ')
            p++;
        if (*p == '\n')
            p++;
    }
    return y - r.y;
}

static int wrap_lines(struct canvas *c, struct rect r, const struct ui_font *f, const char *s, uint32_t color,
                      bool center)
{
    int y = r.y;
    const char *p = s;
    while (*p) {
        const char *line_end = p, *last_space = NULL;
        while (*line_end && *line_end != '\n') {
            const char *next = line_end;
            utf8_next(&next);
            if (gfx_text_width_n(f, p, (size_t)(next - p)) > r.w)
                break;
            if (*line_end == ' ')
                last_space = line_end;
            line_end = next;
        }
        if (*line_end && *line_end != '\n' && last_space)
            line_end = last_space;
        if (line_end == p && *p && *p != '\n')
            utf8_next(&line_end);
        if (c) {
            int w = center ? gfx_text_width_n(f, p, (size_t)(line_end - p)) : r.w;
            gfx_text_n(c, r.x + (r.w - w) / 2, y, f, p, (size_t)(line_end - p), color);
        }
        y += f->height + 2;
        p = line_end;
        while (*p == ' ')
            p++;
        if (*p == '\n')
            p++;
    }
    return y - r.y;
}

static int wrap_centered(struct canvas *c, struct rect r, const struct ui_font *f, const char *s,
                         uint32_t color)
{
    return wrap_lines(c, r, f, s, color, true);
}

static bool bullet_line(const char *p)
{
    return (p[0] == '-' || p[0] == '*') && p[1] == ' ' ? true : !strncmp(p, "\xe2\x80\xa2 ", 4);
}

/* A message longer than a sentence or two reads as a small document: paragraphs from blank lines, a line
   ending in
   ':' as a heading, "- " lines as a list, all from the left. A short one stays centered under the icon. */
static bool rich_text(const char *s)
{
    if (strlen(s) > 160)
        return true;
    for (const char *p = s; *p; p++)
        if (*p == '\n' && (bullet_line(p + 1) || p[1] == '\n'))
            return true;
    return bullet_line(s);
}

static int dialog_body(struct canvas *c, struct rect r, const char *s, uint32_t color)
{
    if (!rich_text(s))
        return wrap_lines(c, r, &font_small, s, color, true);
    int y = r.y;
    char line[512];
    for (const char *p = s; *p;) {
        const char *end = strchr(p, '\n');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (!n) {
            y += 6;
        } else if (bullet_line(p)) {
            size_t skip = p[0] == '-' || p[0] == '*' ? 2 : 4;
            str_copy(line, p + skip, MIN(n - skip + 1, sizeof(line)));
            if (c)
                gfx_circle(c, r.x + 5, y + font_small.height / 2 + 1, 2, style.secondary);
            y +=
                wrap_lines(c, (struct rect){r.x + 14, y, r.w - 14, r.h}, &font_small, line, color, false) + 2;
        } else {
            str_copy(line, p, MIN(n + 1, sizeof(line)));
            bool head = p[n - 1] == ':' && n < 60;
            y += wrap_lines(c, (struct rect){r.x, y, r.w, r.h}, head ? &font_bold : &font_small, line, color,
                            false) +
                 (head ? 2 : 0);
        }
        p = end ? end + 1 : p + n;
    }
    return y - r.y;
}

#define MENU_PAD 6
#define MENU_ITEM_H 26
#define MENU_SEP_H 11
#define MENU_MAX 48

struct menu {
    struct menu_item items[MENU_MAX];
    int count;
    int hover;
    ui_pick_fn pick;
    struct window *owner;
    struct spring hl, fade;
    uint64_t tick;
};

static int menu_item_y(struct menu *m, int index)
{
    int y = MENU_PAD;
    for (int i = 0; i < index; i++)
        y += m->items[i].label[0] ? MENU_ITEM_H : MENU_SEP_H;
    return y;
}

static int menu_index_at(struct menu *m, int y)
{
    int top = MENU_PAD;
    for (int i = 0; i < m->count; i++) {
        int h = m->items[i].label[0] ? MENU_ITEM_H : MENU_SEP_H;
        if (y >= top && y < top + h)
            return m->items[i].label[0] && m->items[i].key >= 0 ? i : -1;
        top += h;
    }
    return -1;
}

static bool menu_on_separator(struct menu *m, int y)
{
    int top = MENU_PAD;
    for (int i = 0; i < m->count; i++) {
        int h = m->items[i].label[0] ? MENU_ITEM_H : MENU_SEP_H;
        if (y >= top && y < top + h)
            return !m->items[i].label[0];
        top += h;
    }
    return false;
}

/* A menu's shortcut as the key set in use writes it: "⇧⌘5" stays as is for macOS, and with only the Windows
   shortcuts on it reads "Ctrl+Shift+5", as the Command key's letters reach the apps with Ctrl there. */
static const char *shortcut_text(const char *s, char *buf, size_t cap)
{
#ifndef __x86_64__ /* no room below 3.5 MiB in the 32-bit kernel */
    UNUSED(buf);
    UNUSED(cap);
    return s;
#else
    if (!s || !gui_keys_windows())
        return s;
    static const struct {
        const char *glyph, *name;
    } mods[] = {{"\u2303", "Ctrl+"}, {"\u2325", "Alt+"}, {"\u21e7", "Shift+"}, {"\u2318", "Ctrl+"}};
    char pre[32] = "";
    const char *p = s;
    for (bool more = true; more;) {
        more = false;
        for (size_t i = 0; i < ARRAY_SIZE(mods); i++) {
            size_t n = strlen(mods[i].glyph);
            if (!strncmp(p, mods[i].glyph, n)) {
                if (!strstr(pre, mods[i].name))
                    str_append(pre, mods[i].name, sizeof(pre));
                p += n;
                more = true;
            }
        }
    }
    if (p == s)
        return s;
    str_copy(buf, pre, cap);
    str_append(buf, p, cap);
    return buf;
#endif
}

static void menu_paint(struct window *w, struct canvas *c)
{
    struct menu *m = w->data;
    gfx_clear(c, (struct rect){0, 0, c->w, c->h}, 0);
    if (m->fade.pos > 8) {
        struct rect row = {MENU_PAD, m->hl.pos, c->w - 2 * MENU_PAD, MENU_ITEM_H};
        gfx_round(c, row, 9, ALPHA(style.accent, CLAMP(m->fade.pos, 0, 1024) * 255 / 1024));
    }
    for (int i = 0; i < m->count; i++) {
        int y = menu_item_y(m, i);
        if (!m->items[i].label[0]) {
            gfx_fill(c, (struct rect){MENU_PAD + 10, y + MENU_SEP_H / 2, c->w - 2 * MENU_PAD - 20, 1}, style.separator);
            continue;
        }
        struct rect row = {MENU_PAD, y, c->w - 2 * MENU_PAD, MENU_ITEM_H};
        if (m->items[i].key == MENU_HEADER) {
            gfx_text_box(c, (struct rect){row.x + 12, row.y + 4, row.w - 24, row.h - 4}, &font_small, m->items[i].label,
                         style.secondary, ALIGN_LEFT);
            continue;
        }
        bool hot = i == m->hover && m->fade.pos > 512;
        bool disabled = m->items[i].key < 0;
        uint32_t ink = disabled ? style.tertiary : hot ? style.accent_text : style.text;
        int push = i == m->hover ? 2 : 0;
        gfx_text_box(c, (struct rect){row.x + 12 + push, row.y, row.w - 24, row.h}, &font_sans, m->items[i].label, ink,
                     ALIGN_LEFT);
        char keys[40];
        if (m->items[i].shortcut)
            gfx_text_box(c, (struct rect){row.x + 12, row.y, row.w - 24, row.h}, &font_sans,
                         shortcut_text(m->items[i].shortcut, keys, sizeof(keys)),
                         hot ? ALPHA(style.accent_text, 200) : style.tertiary, ALIGN_RIGHT);
    }
}

static void menu_event(struct window *w, struct gui_event *e)
{
    struct menu *m = w->data;
    int old = m->hover;
    int index = menu_index_at(m, e->y);
    if (e->type == EV_TIMER) {
        uint64_t now = hal_ticks_ms();
        int dt = (int)MIN(now - m->tick, 64u);
        m->tick = now;
        bool busy = spring_step(&m->hl, 700, 46, dt);
        busy |= spring_step(&m->fade, 600, 50, dt);
        if (busy)
            wm_invalidate(w);
        return;
    }
    if (e->type == EV_MOUSE_MOVE) {
        /* a separator between two rows keeps the highlight, so it glides across instead of blinking out */
        if (index >= 0 || !menu_on_separator(m, e->y))
            m->hover = index;
    } else if (e->type == EV_LEAVE)
        m->hover = -1;
    else if (e->type == EV_MOUSE_DOWN)
        e->handled = true;
    else if (e->type == EV_KEY) {
        int key = KEY_BASE(e->key);
        if (key == KEY_ESC) {
            wm_destroy(w);
            return;
        }
        if (key == KEY_DOWN || key == KEY_UP) {
            int step = key == KEY_DOWN ? 1 : -1;
            int h = m->hover < 0 && step < 0 ? 0 : m->hover;
            for (int n = 0; n < m->count; n++) {
                h = (h + step + m->count) % m->count;
                if (m->items[h].label[0] && m->items[h].key >= 0)
                    break;
            }
            m->hover = h;
        } else if ((key == KEY_ENTER || key == '\r') && m->hover >= 0) {
            index = m->hover;
            e->type = EV_MOUSE_UP;
            e->button = BUTTON_LEFT;
        }
    }
    if (e->type == EV_MOUSE_UP && e->button == BUTTON_LEFT && index >= 0) {
        ui_pick_fn pick = m->pick;
        struct window *owner = m->owner;
        bool owned = owner != NULL;
        wm_destroy(w);
        if (pick && (!owned || wm_window_alive(owner)))
            pick(owner, index);
        return;
    }
    if (old != m->hover) {
        if (m->hover >= 0) {
            int y = menu_item_y(m, m->hover);
            if (m->fade.pos < 64)
                spring_set(&m->hl, y);
            m->hl.target = y;
        }
        m->fade.target = m->hover >= 0 ? 1024 : 0;
        wm_invalidate(w);
    }
}

static void menu_destroy(struct window *w)
{
    kfree(w->data);
}

static const struct window_ops menu_ops = {menu_paint, menu_event, NULL, menu_destroy};

struct window *ui_menu_items(struct window *owner, int x, int y, const struct menu_item *items, int count,
                             ui_pick_fn pick)
{
    wm_close_popups_except(owner);
    struct menu *m = kzalloc(sizeof(*m));
    if (!m)
        return NULL;
    m->count = MIN(count, MENU_MAX);
    memcpy(m->items, items, sizeof(*items) * (size_t)m->count);
    m->hover = -1;
    m->pick = pick;
    m->owner = owner;
    int width = 200, height = 2 * MENU_PAD;
    for (int i = 0; i < m->count; i++) {
        int w = gfx_text_width(&font_sans, items[i].label) + 40;
        char keys[40];
        if (items[i].shortcut)
            w += gfx_text_width(&font_sans, shortcut_text(items[i].shortcut, keys, sizeof(keys))) + 30;
        width = MAX(width, w);
        height += items[i].label[0] ? MENU_ITEM_H : MENU_SEP_H;
    }
    if (owner) {
        struct rect cr = wm_client_rect(owner);
        x += cr.x;
        y += cr.y;
    }
    m->tick = hal_ticks_ms();
    struct window *w = wm_popup(x, y, width, height, &menu_ops, m, owner);
    if (!w)
        kfree(m);
    else {
        w->radius = 14;
        wm_set_timer(w, 16);
    }
    return w;
}

void ui_menu(struct window *owner, int x, int y, const char *const *items, int count, ui_pick_fn pick)
{
    struct menu_item list[MENU_MAX];
    count = MIN(count, MENU_MAX);
    for (int i = 0; i < count; i++)
        list[i] = (struct menu_item){items[i], 0, NULL};
    ui_menu_items(owner, x, y, list, count, pick);
}

struct dialog {
    struct ui_state st;
    char title[64];
    char text[512];
    struct ui_text input;
    bool has_input;
    ui_prompt_fn done;
    struct window *owner;
    enum icon_id icon;
    char buttons[3][16];
    int button_count;
    ui_pick_fn pick;
    uint64_t deadline; /* ui_alert_timed: when timeout_pick is chosen by itself */
    int timeout_pick, shown_secs;
    char *lead;
    const char *phrase; /* "Going back in", "Closing in" */
};

#define DIALOG_W 300
#define DIALOG_W_RICH 420

static void dialog_frame(struct ui *ui, void *data)
{
    struct dialog *d = data;
    struct rect area = {0, 0, ui->win->surface.w, ui->win->surface.h};
    bool expired = false;
    if (d->deadline) {
        uint64_t now = hal_ticks_ms();
        int secs = now >= d->deadline ? 0 : (int)((d->deadline - now + 999) / 1000);
        if (secs != d->shown_secs) {
            d->shown_secs = secs;
            ksnprintf(d->text, sizeof(d->text), "%s\n\n%s %d second%s.", d->lead, d->phrase, secs,
                      secs == 1 ? "" : "s");
            wm_invalidate(ui->win);
        }
        expired = !secs && ui->e && ui->e->type == EV_TIMER;
    }
    if (ui->c)
        gfx_clear(ui->c, area, ALPHA(style.window, style.glass == GLASS_SOLID ? 255 : 200));
    int y = 22;
    if (ui->c)
        gfx_icon(ui->c, (area.w - 64) / 2, y, d->icon, 64);
    y += 76;
    y += wrap_centered(ui->c, (struct rect){20, y, area.w - 40, 200}, &font_bold, d->title, style.text) + 4;
    y += dialog_body(ui->c, (struct rect){20, y, area.w - 40, 400}, d->text, style.text) + 8;
    bool submit = false;
    if (d->has_input) {
        if (!ui->st->focus)
            ui->st->focus = ui->id + 1;
        submit = ui_textbox(ui, (struct rect){20, y, area.w - 40, 26}, &d->input);
    }
    if (d->button_count) {
        int n = d->button_count, bw = (area.w - 40 - 10 * (n - 1)) / n, chosen = -2;
        for (int i = 0; i < n; i++) {
            struct rect r = {20 + i * (bw + 10), area.h - 46, bw, 28};
            if (i == n - 1 ? ui_button_primary(ui, r, d->buttons[i]) : ui_button(ui, r, d->buttons[i]))
                chosen = i;
        }
        int key = ui_key(ui);
        if (key == KEY_ENTER || key == '\r')
            chosen = n - 1;
        else if (key == KEY_ESC)
            chosen = n > 1 ? 0 : n - 1;
        if (expired)
            chosen = d->timeout_pick;
        if (chosen >= 0) {
            struct window *w = ui->win;
            ui_pick_fn pick = d->pick;
            struct window *owner = d->owner;
            ui->win = NULL;
            wm_destroy(w);
            if (pick)
                pick(owner, chosen);
        }
        return;
    }
    bool two = d->has_input || d->done;
    int bw = two ? (area.w - 50) / 2 : area.w - 40;
    bool cancel = false;
    if (two && ui_button(ui, (struct rect){20, area.h - 46, bw, 28}, "Cancel"))
        cancel = true;
    if (ui_button_primary(ui, (struct rect){two ? 30 + bw : 20, area.h - 46, bw, 28}, "OK"))
        submit = true;
    int key = ui_key(ui);
    if (key == KEY_ESC)
        cancel = true;
    if (!d->has_input && (key == KEY_ENTER || key == '\r'))
        submit = true;
    if (submit || cancel) {
        struct window *w = ui->win;
        ui_prompt_fn done = d->done;
        struct window *owner = d->owner;
        char value[256];
        str_copy(value, d->input.buf, sizeof(value));
        ui->win = NULL;
        wm_destroy(w);
        if (submit && done && (!owner || wm_window_alive(owner)))
            done(owner, value);
    }
}

static void dialog_paint(struct window *w, struct canvas *c)
{
    struct dialog *d = w->data;
    ui_run(w, &d->st, c, NULL, dialog_frame, d);
}

static void dialog_event(struct window *w, struct gui_event *e)
{
    struct dialog *d = w->data;
    ui_run(w, &d->st, NULL, e, dialog_frame, d);
}

static void dialog_destroy(struct window *w)
{
    struct dialog *d = w->data;
    kfree(d->lead);
    kfree(d);
}

static const struct window_ops dialog_ops = {dialog_paint, dialog_event, NULL, dialog_destroy};

static struct dialog *open_dialog(struct window *owner, const char *title, const char *text, const char *initial,
                                  ui_prompt_fn done, enum icon_id icon)
{
    struct dialog *d = kzalloc(sizeof(*d));
    if (!d)
        return NULL;
    str_copy(d->title, title, sizeof(d->title));
    str_copy(d->text, text, sizeof(d->text));
    d->has_input = initial != NULL;
    if (initial)
        ui_text_set(&d->input, initial);
    d->done = done;
    d->owner = owner;
    d->icon = icon;
    int dw = rich_text(text) ? DIALOG_W_RICH : DIALOG_W;
    int h = 22 + 76 + wrap_centered(NULL, (struct rect){0, 0, dw - 40, 200}, &font_bold, title, 0) + 4 +
            dialog_body(NULL, (struct rect){0, 0, dw - 40, 400}, text, 0) + 8 + (initial ? 40 : 6) + 52;
    if (owner)
        wm_focus(owner);
    struct window *w = wm_open(title, icon, dw, h, &dialog_ops, d, WIN_DIALOG | WIN_GLASS);
    if (!w) {
        kfree(d);
        return NULL;
    }
    w->owner = owner;
    if (owner)
        w->app = owner->app;
    return d;
}

void gui_message(const char *title, const char *text)
{
    open_dialog(NULL, title, text, NULL, NULL, ICON_INFO);
}

bool ui_alert(struct window *owner, const char *title, const char *text, enum icon_id icon,
              const char *const *buttons, int count, ui_pick_fn pick)
{
    struct dialog *d = open_dialog(owner, title, text, NULL, NULL, icon);
    if (!d)
        return false;
    d->button_count = MIN(count, 3);
    for (int i = 0; i < d->button_count; i++)
        str_copy(d->buttons[i], buttons[i], sizeof(d->buttons[i]));
    d->pick = pick;
    return true;
}

/* an alert that picks timeout_pick by itself after the given seconds, counting down under its text */
bool ui_alert_countdown(struct window *owner, const char *title, const char *text, enum icon_id icon,
                        const char *const *buttons, int count, ui_pick_fn pick, int seconds, int timeout_pick,
                        const char *phrase)
{
    char full[512];
    ksnprintf(full, sizeof(full), "%s\n\n%s %d seconds.", text, phrase, seconds);
    char *lead = kstrdup(text);
    if (!lead || !ui_alert(owner, title, full, icon, buttons, count, pick)) {
        kfree(lead);
        return false;
    }
    struct window *w = wm_focused();
    struct dialog *d = w && w->ops == &dialog_ops ? w->data : NULL;
    if (!d) {
        kfree(lead);
        return true;
    }
    d->lead = lead;
    d->phrase = phrase;
    d->deadline = hal_ticks_ms() + (uint64_t)seconds * 1000;
    d->shown_secs = seconds;
    d->timeout_pick = timeout_pick;
    wm_set_timer(w, 250);
    return true;
}

bool ui_alert_timed(struct window *owner, const char *title, const char *text, enum icon_id icon,
                    const char *const *buttons, int count, ui_pick_fn pick, int seconds, int timeout_pick)
{
    return ui_alert_countdown(owner, title, text, icon, buttons, count, pick, seconds, timeout_pick,
                              "Going back in");
}

void ui_confirm(struct window *owner, const char *title, const char *text, ui_prompt_fn done)
{
    open_dialog(owner, title, text, NULL, done, ICON_WARNING);
}

void ui_prompt(struct window *owner, const char *title, const char *label, const char *initial, ui_prompt_fn done)
{
    open_dialog(owner, title, label, initial ? initial : "", done, owner ? owner->icon : ICON_TEXT);
}

void ui_prompt_secret(struct window *owner, const char *title, const char *label, ui_prompt_fn done)
{
    struct dialog *d = open_dialog(owner, title, label, "", done, ICON_USER);
    if (d)
        d->input.password = true;
}
