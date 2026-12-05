#include <synth/codepage.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/string.h>

#include "../internal.h"

/* The on-screen keyboard (Accessibility), as Windows' osk and macOS's Accessibility Keyboard: a window that never
   takes the focus, so what is clicked on it goes to the window that has it, through the same way as a key typed on
   the keyboard (the input language, shortcuts, Windows programs). Shift, Ctrl, Alt and Win hold for the next key;
   the keys show the letters of the current input language. */

#define ROWS 5
#define UNITS 15 /* a row is fifteen keys wide */

enum special {
    K_CHAR,
    K_BACK,
    K_TAB,
    K_CAPS,
    K_ENTER,
    K_SHIFT,
    K_CTRL,
    K_WIN,
    K_ALT,
    K_SPACE,
    K_LANG,
    K_ESC,
    K_LEFT,
    K_RIGHT,
    K_UP,
    K_DOWN,
};

struct key {
    uint8_t kind;
    char normal, shifted;
    uint8_t width; /* tenths of a key */
};

#define C(a, b) {K_CHAR, a, b, 10}
static const struct key row0[] = {C('`', '~'), C('1', '!'), C('2', '@'), C('3', '#'), C('4', '$'), C('5', '%'),
                                  C('6', '^'), C('7', '&'), C('8', '*'), C('9', '('), C('0', ')'), C('-', '_'),
                                  C('=', '+'), {K_BACK, 0, 0, 20}};
static const struct key row1[] = {{K_TAB, 0, 0, 15}, C('q', 'Q'), C('w', 'W'), C('e', 'E'), C('r', 'R'),
                                  C('t', 'T'),       C('y', 'Y'), C('u', 'U'), C('i', 'I'), C('o', 'O'),
                                  C('p', 'P'),       C('[', '{'), C(']', '}'), {K_CHAR, '\\', '|', 15}};
static const struct key row2[] = {{K_CAPS, 0, 0, 18}, C('a', 'A'), C('s', 'S'), C('d', 'D'), C('f', 'F'),
                                  C('g', 'G'),        C('h', 'H'), C('j', 'J'), C('k', 'K'), C('l', 'L'),
                                  C(';', ':'),        C('\'', '"'), {K_ENTER, 0, 0, 22}};
static const struct key row3[] = {{K_SHIFT, 0, 0, 23}, C('z', 'Z'), C('x', 'X'), C('c', 'C'), C('v', 'V'),
                                  C('b', 'B'),         C('n', 'N'), C('m', 'M'), C(',', '<'), C('.', '>'),
                                  C('/', '?'),         {K_SHIFT, 0, 0, 27}};
static const struct key row4[] = {{K_ESC, 0, 0, 12},   {K_CTRL, 0, 0, 12}, {K_WIN, 0, 0, 12}, {K_ALT, 0, 0, 12},
                                  {K_SPACE, 0, 0, 52}, {K_LANG, 0, 0, 12}, {K_LEFT, 0, 0, 10}, {K_UP, 0, 0, 10},
                                  {K_DOWN, 0, 0, 10},  {K_RIGHT, 0, 0, 8}};
#undef C

static const struct {
    const struct key *keys;
    int count;
} rows[ROWS] = {{row0, ARRAY_SIZE(row0)},
                {row1, ARRAY_SIZE(row1)},
                {row2, ARRAY_SIZE(row2)},
                {row3, ARRAY_SIZE(row3)},
                {row4, ARRAY_SIZE(row4)}};

static struct {
    struct window *win;
    struct ui_state st;
    bool shift, ctrl, alt, super, caps;
    int pressed_row, pressed_key;
    uint64_t pressed_at;
} osk = {.pressed_row = -1};

static const char *special_label(int kind)
{
    static const char *const names[] = {"",      "Delete", "Tab",  "Caps", "Return", "Shift", "Ctrl", "Win",
                                        "Alt",   "",       "",     "Esc",  "<",      ">",     "^",    "v"};
    return kind < (int)ARRAY_SIZE(names) ? names[kind] : "";
}

/* what a character key shows: its letter in the current input language */
static void char_label(const struct key *k, char *out)
{
    bool letter = (k->normal >= 'a' && k->normal <= 'z');
    bool up = osk.shift ^ (letter && osk.caps);
    int key = keymap_translate((uint8_t)(up ? k->shifted : k->normal));
    uint32_t cp = KEY_IS_TEXT(key) ? KEY_TEXT_CP(key) : (uint32_t)KEY_BASE(key);
    size_t n = utf8_encode(cp, out);
    out[n] = 0;
}

static void press(const struct key *k)
{
    int key = KEY_NONE;
    switch (k->kind) {
    case K_CHAR: {
        bool letter = (k->normal >= 'a' && k->normal <= 'z');
        bool up = osk.shift ^ (letter && osk.caps);
        char c = up ? k->shifted : k->normal;
        key = (uint8_t)c;
        if (osk.ctrl && letter)
            key = KEY_CTRL(c);
        break;
    }
    case K_BACK: key = KEY_BACKSPACE; break;
    case K_TAB: key = KEY_TAB | (osk.shift ? KEY_MOD_SHIFT : 0); break;
    case K_ENTER: key = KEY_ENTER; break;
    case K_SPACE: key = ' '; break;
    case K_ESC: key = KEY_ESC; break;
    case K_LEFT: key = KEY_LEFT; break;
    case K_RIGHT: key = KEY_RIGHT; break;
    case K_UP: key = KEY_UP; break;
    case K_DOWN: key = KEY_DOWN; break;
    case K_CAPS: osk.caps = !osk.caps; return;
    case K_SHIFT: osk.shift = !osk.shift; return;
    case K_CTRL: osk.ctrl = !osk.ctrl; return;
    case K_ALT: osk.alt = !osk.alt; return;
    case K_WIN:
        if (osk.super) { /* Win twice: the key on its own (Launchpad) */
            osk.super = false;
            hal_key_inject(KEY_SUPER);
        } else {
            osk.super = true;
        }
        return;
    case K_LANG:
        keymap_next();
        chrome_changed();
        return;
    }
    if (key >= KEY_UP && key < KEY_SUPER)
        key |= (osk.shift ? KEY_MOD_SHIFT : 0) | (osk.ctrl ? KEY_MOD_CTRL : 0);
    if (osk.alt)
        key |= KEY_MOD_ALT;
    if (osk.super)
        key |= KEY_MOD_SUPER;
    if (osk.ctrl && (key == ' ' || key == KEY_BACKSPACE))
        key |= KEY_MOD_CTRL;
    hal_key_inject(key);
    osk.shift = osk.ctrl = osk.alt = osk.super = false; /* held for one key */
}

static bool held(int kind)
{
    return (kind == K_SHIFT && osk.shift) || (kind == K_CTRL && osk.ctrl) || (kind == K_ALT && osk.alt) ||
           (kind == K_WIN && osk.super) || (kind == K_CAPS && osk.caps);
}

static void frame(struct ui *ui, void *data)
{
    UNUSED(data);
    int W = ui->win->surface.w, H = ui->win->surface.h, pad = 8, gap = 5;
    int kh = (H - 2 * pad - gap * (ROWS - 1)) / ROWS;
    if (ui->c)
        gfx_clear(ui->c, (struct rect){0, 0, W, H}, style.window);
    for (int r = 0; r < ROWS; r++) {
        int x = pad, y = pad + r * (kh + gap);
        for (int i = 0; i < rows[r].count; i++) {
            const struct key *k = &rows[r].keys[i];
            int kw = (W - 2 * pad) * k->width / (UNITS * 10) - gap;
            struct rect kr = {x, y, kw, kh};
            x += kw + gap;
            bool hot = ui_hover(ui, kr), down = osk.pressed_row == r && osk.pressed_key == i &&
                                                  hal_ticks_ms() - osk.pressed_at < 150;
            if (ui->c) {
                uint32_t face = held(k->kind)  ? style.accent
                                : down         ? color_shade(style.control, -30)
                                : hot          ? color_shade(style.control, 12)
                                               : style.control;
                gfx_round(ui->c, kr, 7, face);
                char label[8];
                const char *text = label;
                if (k->kind == K_CHAR)
                    char_label(k, label);
                else if (k->kind == K_LANG)
                    text = keymap_label();
                else
                    text = special_label(k->kind);
                uint32_t ink = held(k->kind) ? RGB(255, 255, 255) : style.text;
                gfx_text_box(ui->c, kr, k->kind == K_CHAR ? &font_bold : &font_small, text, ink, ALIGN_CENTER);
            }
            if (ui->e && ui->e->type == EV_MOUSE_DOWN && hot) {
                ui->consumed = true;
                osk.pressed_row = r;
                osk.pressed_key = i;
                osk.pressed_at = hal_ticks_ms();
                press(k);
                ui->changed = true;
                wm_set_timer(ui->win, 160); /* the key's pressed look goes */
            }
        }
    }
}

static void paint(struct window *w, struct canvas *c)
{
    ui_run(w, &osk.st, c, NULL, frame, NULL);
}

static void event(struct window *w, struct gui_event *e)
{
    if (e->type == EV_TIMER) {
        wm_set_timer(w, 0);
        wm_invalidate(w);
        return;
    }
    ui_run(w, &osk.st, NULL, e, frame, NULL);
}

static void destroy(struct window *w)
{
    if (osk.win == w)
        osk.win = NULL;
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    UNUSED(arg);
    if (osk.win && wm_window_alive(osk.win)) {
        wm_close(osk.win);
        return;
    }
    struct window *before = wm_focused();
    struct rect s = wm_screen_rect(0);
    int w = MIN(780, s.w - 40), h = w * 30 / 100;
    osk.win = wm_open("Keyboard", ICON_SETTINGS, w, h, &ops, NULL, 0);
    if (!osk.win)
        return;
    osk.win->flags |= WIN_NOACTIVATE;
    wm_set_pinned(osk.win, true); /* above the window being typed into */
    wm_move(osk.win, s.x + (s.w - osk.win->frame.w) / 2, s.y + s.h - osk.win->frame.h - 96);
    if (before && wm_window_alive(before))
        wm_focus(before); /* typing goes where it went */
}

static const struct gui_app keyboard_app = {.name = "Keyboard",
                                            .description = "On-screen keyboard: type with the mouse or a touch screen",
                                            .icon = ICON_SETTINGS,
                                            .launch = launch};
GUI_APP(keyboard_app);
