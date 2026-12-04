#include <synth/codepage.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/module.h>
#include <synth/string.h>

#include "../internal.h"

/* Narrator (Accessibility), as Windows' Narrator and macOS's VoiceOver: with `config narrator on` or Ctrl+Win+Enter,
   a voice says which window comes to the front, which control has the keyboard (its name, what it is, whether it
   is on), what is typed, what lies under the mouse when it rests, and notifications; a caption panel over the Dock
   shows the same words. Controls describe themselves while their window is painted for it (gui_ax: the same
   channel the Assistant reads the screen through); the voice is the system's (speech_fp). */

#define NODES 320
#define DWELL_MS 600

struct node {
    uint8_t kind, flags;
    bool gone;
    struct rect r; /* in the window's client area */
    char name[80];
    char value[64];
};

static struct node *nodes;
static int count;

static struct {
    bool on;
    struct window *panel;
    char caption[200];
    struct window *last_win;
    char last_focus[200];      /* what was said of the focused control */
    char last_hover[200];
    uint64_t describe_at;      /* when to look at the focused control again (0: not wanted) */
    int mx, my;
    uint64_t moved_at;
    bool hover_done;
} nr;

static const struct speech_service *voice(void)
{
    return module_service("speech");
}

static void panel_redraw(void)
{
    if (nr.panel && wm_window_alive(nr.panel))
        wm_invalidate(nr.panel);
}

static void speak(const char *text, bool now)
{
    if (!text || !*text)
        return;
    str_copy(nr.caption, text, sizeof(nr.caption));
    panel_redraw();
    const struct speech_service *v = voice();
    if (v)
        v->say(text, now);
}

/* ---- what the windows show ---- */

static void copy_text(char *out, size_t cap, const char *s, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; i < n && s[i] && k + 1 < cap; i++)
        out[k++] = s[i] == '\n' || s[i] == '\t' || s[i] == '\r' ? ' ' : s[i];
    while (k && out[k - 1] == ' ')
        k--;
    out[k] = 0;
}

static void note(struct ax_sink *s, int kind, struct rect r, const char *name, size_t n, const char *value,
                 unsigned flags)
{
    UNUSED(s);
    if (count >= NODES || r.w <= 0 || r.h <= 0)
        return;
    struct node *a = &nodes[count];
    memset(a, 0, sizeof(*a));
    a->kind = (uint8_t)kind;
    a->flags = (uint8_t)flags;
    a->r = r;
    copy_text(a->name, sizeof(a->name), name, n);
    if (value)
        copy_text(a->value, sizeof(a->value), value, strlen(value));
    if (kind == AX_TEXT && !a->name[0])
        return;
    count++;
}

static bool inside(struct rect outer, struct rect in)
{
    return rect_contains(outer, in.x + in.w / 2, in.y + in.h / 2);
}

/* text drawn on a control names it; a switch, slider or field takes the words on its left */
static void tidy(void)
{
    for (int i = 0; i < count; i++) {
        struct node *t = &nodes[i];
        if (t->kind != AX_TEXT)
            continue;
        for (int k = 0; k < count; k++) {
            struct node *c = &nodes[k];
            if (c->kind == AX_TEXT || c->kind == AX_LIST || c->gone || !inside(c->r, t->r) || c->name[0])
                continue;
            str_copy(c->name, t->name, sizeof(c->name));
            t->gone = true;
            break;
        }
    }
    for (int k = 0; k < count; k++) {
        struct node *c = &nodes[k];
        if ((c->kind != AX_SWITCH && c->kind != AX_SLIDER && c->kind != AX_FIELD && c->kind != AX_CHECK) ||
            c->name[0])
            continue;
        int best = -1, dist = 1 << 30;
        for (int i = 0; i < count; i++) {
            struct node *t = &nodes[i];
            int cy = c->r.y + c->r.h / 2, ty = t->r.y + t->r.h / 2;
            if (t->kind != AX_TEXT || t->r.x + t->r.w > c->r.x + 4 || ABS(cy - ty) > c->r.h)
                continue;
            int d = c->r.x - (t->r.x + t->r.w);
            if (d < dist) {
                dist = d;
                best = i;
            }
        }
        if (best >= 0 && dist < 600)
            str_copy(c->name, nodes[best].name, sizeof(c->name));
    }
}

/* the controls of a window, as it paints itself */
static bool describe(struct window *w)
{
    if (!w || !wm_window_alive(w))
        return false;
    if (!nodes)
        nodes = kmalloc(sizeof(*nodes) * NODES);
    if (!nodes)
        return false;
    count = 0;
    struct ax_sink sink = {note, w->surface.px};
    gui_ax = &sink;
    w->dirty = true;
    wm_render();
    gui_ax = NULL;
    w32_describe(w, &sink);
    tidy();
    return true;
}

/* "Save, button", "Wi-Fi, switch, on" */
static void phrase(const struct node *a, char *out, size_t cap)
{
    static const char *const roles[AX_KINDS] = {"",       "button", "check box", "switch", "radio button",
                                                "slider", "edit",   "tab",       "",       "list"};
    out[0] = 0;
    if (a->name[0])
        str_append(out, a->name, cap);
    if (roles[a->kind][0]) {
        if (out[0])
            str_append(out, ", ", cap);
        str_append(out, roles[a->kind], cap);
    }
    const char *state = NULL;
    if (a->kind == AX_CHECK)
        state = a->flags & AX_ON ? "checked" : "not checked";
    else if (a->kind == AX_SWITCH)
        state = a->flags & AX_ON ? "on" : "off";
    else if ((a->kind == AX_RADIO || a->kind == AX_TAB || a->kind == AX_ITEM) && (a->flags & AX_ON))
        state = "selected";
    if (state) {
        str_append(out, ", ", cap);
        str_append(out, state, cap);
    }
    if ((a->kind == AX_SLIDER || a->kind == AX_FIELD) && a->value[0]) {
        str_append(out, ", ", cap);
        str_append(out, a->value, cap);
    }
    if (a->flags & AX_OFF)
        str_append(out, ", dimmed", cap);
}

/* the control with the keyboard, if it changed since it was last said */
static void read_focus(void)
{
    struct window *w = wm_focused();
    if (!describe(w))
        return;
    const struct node *best = NULL;
    for (int i = 0; i < count && !best; i++)
        if ((nodes[i].flags & AX_FOCUS) && nodes[i].kind != AX_TEXT)
            best = &nodes[i];
    if (!best)
        return;
    char text[200];
    phrase(best, text, sizeof(text));
    if (best->kind == AX_FIELD) { /* typing is echoed key by key, not the whole field again */
        char head[200];
        str_copy(head, text, sizeof(head));
        char *comma = strstr(head, ", edit");
        if (comma && !strncmp(nr.last_focus, head, (size_t)(comma - head) + 6)) {
            str_copy(nr.last_focus, text, sizeof(nr.last_focus));
            return;
        }
    }
    if (!strcmp(text, nr.last_focus))
        return;
    str_copy(nr.last_focus, text, sizeof(nr.last_focus));
    speak(text, true);
}

/* what the mouse rests on */
static void read_hover(void)
{
    struct window *w = wm_window_at(mouse_x, mouse_y);
    if (!w || w == nr.panel || !describe(w))
        return;
    struct rect cr = wm_client_rect(w);
    int x = mouse_x - cr.x, y = mouse_y - cr.y;
    const struct node *best = NULL;
    for (int i = 0; i < count; i++) {
        const struct node *a = &nodes[i];
        if (a->gone || !rect_contains(a->r, x, y))
            continue;
        /* a control before plain text, the smallest of them */
        if (!best || (best->kind == AX_TEXT && a->kind != AX_TEXT) ||
            ((best->kind == AX_TEXT) == (a->kind == AX_TEXT) && a->r.w * a->r.h < best->r.w * best->r.h))
            best = a;
    }
    if (!best)
        return;
    char text[200];
    phrase(best, text, sizeof(text));
    if (!strcmp(text, nr.last_hover))
        return;
    str_copy(nr.last_hover, text, sizeof(nr.last_hover));
    speak(text, true);
}

/* ---- the desktop tells it of keys and notifications ---- */

static const char *spoken_key(int key)
{
    switch (KEY_BASE(key)) {
    case KEY_ENTER: return "enter";
    case KEY_BACKSPACE: return "backspace";
    case KEY_TAB: return NULL; /* the new focus is said */
    case KEY_ESC: return "escape";
    case KEY_DELETE: return "delete";
    case ' ': return "space";
    case '.': return "dot";
    case ',': return "comma";
    case '/': return "slash";
    case '\\': return "backslash";
    case '-': return "dash";
    case '_': return "underscore";
    case ':': return "colon";
    case ';': return "semicolon";
    case '\'': return "quote";
    case '"': return "double quote";
    case '(': return "left paren";
    case ')': return "right paren";
    case '!': return "bang";
    case '?': return "question";
    case '#': return "number";
    case '*': return "star";
    case '~': return "tilde";
    case '|': return "bar";
    case '<': return "less";
    case '>': return "greater";
    case '[': return "left bracket";
    case ']': return "right bracket";
    }
    return NULL;
}

static void on_key(int key)
{
    nr.describe_at = hal_ticks_ms() + 80; /* the focus may move: look once the window has handled the key */
    if (key & (KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER))
        return;
    char text[24];
    const char *name = spoken_key(key);
    int base = KEY_BASE(key);
    if (name) {
        str_copy(text, name, sizeof(text));
    } else if (KEY_IS_TEXT(key) || (base > ' ' && base < 0x7f)) {
        uint32_t cp = KEY_IS_TEXT(key) ? KEY_TEXT_CP(key) : (uint32_t)base;
        size_t n = utf8_encode(cp, text);
        text[n] = 0;
        if (cp >= 'A' && cp <= 'Z') { /* "cap B" */
            char upper[24] = "cap ";
            str_append(upper, text, sizeof(upper));
            str_copy(text, upper, sizeof(text));
        }
    } else {
        return;
    }
    speak(text, true);
}

static void on_notify(const char *title, const char *text)
{
    char line[200];
    str_copy(line, title, sizeof(line));
    if (*text) {
        str_append(line, ": ", sizeof(line));
        str_append(line, text, sizeof(line));
    }
    speak(line, false);
}

static const struct narrator_hooks hooks = {on_key, on_notify};

/* ---- the caption panel ---- */

#define PANEL_W 560
#define PANEL_H 52

static void caption_paint(struct window *w, struct canvas *c)
{
    struct rect r = {0, 0, w->surface.w, w->surface.h};
    gfx_clear(c, r, RGBA(20, 20, 24, 210));
    gfx_text_box(c, (struct rect){16, 0, r.w - 32, r.h}, &font_bold, nr.caption[0] ? nr.caption : "Narrator",
                 RGB(255, 255, 255), ALIGN_LEFT);
}

static const struct window_ops panel_ops = {caption_paint, NULL, NULL, NULL};

static void panel_show(bool show)
{
    if (!show) {
        if (nr.panel && wm_window_alive(nr.panel))
            wm_destroy(nr.panel);
        nr.panel = NULL;
        return;
    }
    if (nr.panel && wm_window_alive(nr.panel))
        return;
    struct rect s = wm_screen_rect(0);
    nr.panel = wm_popup(s.x + (s.w - PANEL_W) / 2, s.y + s.h - PANEL_H - 110, PANEL_W, PANEL_H, &panel_ops, NULL,
                        NULL);
    if (nr.panel) {
        nr.panel->radius = 14;
        nr.panel->flags |= WIN_PASSIVE;
    }
}

/* ---- every tick ---- */

static void tick(void)
{
    if (gui_narrator_on != nr.on) {
        nr.on = gui_narrator_on;
        nr.last_win = NULL;
        nr.last_focus[0] = nr.last_hover[0] = 0;
        if (nr.on) {
            gui_narrator_hooks = &hooks;
            panel_show(true);
            speak("Narrator on", true);
            nr.describe_at = hal_ticks_ms() + 400;
        } else {
            gui_narrator_hooks = NULL;
            speak("Narrator off", true);
            panel_show(false);
        }
        return;
    }
    if (!nr.on)
        return;
    uint64_t now = hal_ticks_ms();
    struct window *f = wm_focused();
    if (f != nr.last_win) {
        nr.last_win = f;
        nr.last_focus[0] = 0;
        if (f && f != nr.panel) {
            char text[160];
            str_copy(text, f->title[0] ? f->title : "Untitled", sizeof(text));
            str_append(text, ", window", sizeof(text));
            speak(text, true);
        }
        nr.describe_at = now + 300;
    }
    if (nr.describe_at && now >= nr.describe_at) {
        nr.describe_at = 0;
        read_focus();
    }
    if (mouse_x != nr.mx || mouse_y != nr.my) {
        nr.mx = mouse_x;
        nr.my = mouse_y;
        nr.moved_at = now;
        nr.hover_done = false;
    } else if (!nr.hover_done && nr.moved_at && now - nr.moved_at >= DWELL_MS) {
        nr.hover_done = true;
        read_hover();
    }
}

GUI_APP_FULL(NULL, tick, NULL);
