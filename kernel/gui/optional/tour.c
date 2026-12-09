#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/string.h>

#include "../internal.h"

/* Get Started: a short tour of the system, one page at a time, each with a drawing of the thing it explains
   and a button that shows it for real: the Dock and Launchpad, windows, trackpad gestures, Spotlight, the App
   Store, Windows programs and the Assistant. Left and Right (or Back and Next) turn the pages; they slide. */

#define TOUR_W 720
#define TOUR_H 540
#define STAGE_H 290
#define SLIDE_MS 320

enum page_kind {
    P_WELCOME,
    P_DOCK,
    P_WINDOWS,
    P_GESTURES,
    P_SPOTLIGHT,
    P_STORE,
    P_WIN32,
    P_ASSISTANT,
    P_DONE
};

struct page {
    const char *title;
    const char *lines[3];
    const char *action;
    uint32_t tint;
};

static const struct page pages[] = {
    [P_WELCOME] = {"Welcome to SynthOS",
                   {"A quick look at the things you will use every day.",
                    "Each page has a button that shows the real thing.",
                    "Use the arrow keys or Next to go on."},
                   NULL,
                   RGB(90, 120, 255)},
    [P_DOCK] = {"The Dock",
                {"Your favourite apps live in the Dock at the bottom of the screen.",
                 "A dot marks the apps that are open. Drag an icon to reorder it.",
                 "Launchpad shows every app: press the Win key, or swipe down."},
                "Open Launchpad",
                RGB(40, 170, 255)},
    [P_WINDOWS] = {"Windows",
                   {"Drag a window to the left or right edge to give it half the screen,",
                    "to a corner for a quarter. Double-click the title bar to fill the screen.",
                    "Mission Control (F3) shows all your windows side by side."},
                   "Show Mission Control",
                   RGB(120, 100, 240)},
    [P_GESTURES] = {"Trackpad Gestures",
                    {"Swipe up with three fingers for Mission Control, down for Launchpad.",
                     "Swipe left or right to move between desktops.",
                     "Two fingers scroll; pinch to zoom in Photos and Maps."},
                    "Show Mission Control",
                    RGB(255, 140, 60)},
    [P_SPOTLIGHT] = {"Spotlight",
                     {"Press Ctrl+Space and type: apps, files, settings and even the text",
                      "inside your documents come up as you type. Return opens the first one.",
                      "It also does sums: type 12*7 and see the answer."},
                     "Open Spotlight",
                     RGB(150, 150, 165)},
    [P_STORE] = {"The App Store",
                 {"Find more apps and games in the App Store and get them with one click.",
                  "What you download goes to Applications in Files,",
                  "and shows up in Launchpad and Spotlight."},
                 "Open the App Store",
                 RGB(30, 140, 255)},
    [P_WIN32] = {"Windows Programs",
                 {"SynthOS runs many Windows programs as they are: double-click an .exe",
                  "or a setup file in Files. Installed programs join Launchpad,",
                  "and their windows behave like every other window."},
                 "Open Files",
                 RGB(0, 160, 140)},
    [P_ASSISTANT] = {"The Assistant",
                     {"Ask a question, have a text summed up or a reply drafted.",
                      "Press Win+Shift+Space or Win+C to open it; Win+H dictates.",
                      "It runs on this computer: what you ask stays here."},
                     "Open the Assistant",
                     RGB(200, 80, 220)},
    [P_DONE] = {"You're All Set",
                {"That's the tour. Help has guides for everything else,",
                 "and a tip of the day comes after you log in.",
                 "You can take this tour again from Launchpad: Get Started."},
                "Open Help",
                RGB(50, 190, 100)},
};

#define PAGES ((int)ARRAY_SIZE(pages))

struct tour {
    struct ui_state st;
    int page, from;
    uint64_t t0;
    bool sliding;
};

static void act(int page)
{
    switch (page) {
    case P_DOCK:
        launchpad_toggle();
        break;
    case P_WINDOWS:
    case P_GESTURES:
        mission_toggle();
        break;
    case P_SPOTLIGHT:
        spotlight_toggle();
        break;
    case P_STORE:
        gui_app_launch(gui_app_find("App Store"), NULL);
        break;
    case P_WIN32:
        gui_app_launch(gui_app_find("Files"), NULL);
        break;
    case P_ASSISTANT:
        assistant_toggle();
        break;
    case P_DONE:
        gui_app_launch(gui_app_find("Help"), NULL);
        break;
    }
}

/* ---- the drawings: each fills the stage s with a sketch of its page ---- */

static void mini_window(struct canvas *c, struct rect r, uint32_t bar, bool front, bool lines)
{
    gfx_drop_shadow(c, r, 10, front ? 14 : 8, front ? 70 : 40, 4);
    gfx_round(c, r, 10, style.dark ? RGB(44, 44, 50) : RGB(250, 250, 252));
    gfx_round(c, (struct rect){r.x, r.y, r.w, 26}, 10, bar);
    gfx_fill(c, (struct rect){r.x, r.y + 16, r.w, 10}, bar);
    static const uint32_t lights[3] = {RGB(255, 95, 87), RGB(254, 188, 46), RGB(40, 200, 64)};
    for (int i = 0; i < 3; i++)
        gfx_circle(c, r.x + 14 + i * 16, r.y + 13, 5, front ? lights[i] : RGB(170, 170, 178));
    uint32_t line = style.dark ? RGB(70, 70, 78) : RGB(226, 226, 232);
    for (int i = 0; lines && i < 4 && 40 + i * 18 < r.h - 10; i++)
        gfx_round(c, (struct rect){r.x + 16, r.y + 40 + i * 18, (r.w - 32) * (i == 3 ? 3 : 5) / 6, 8}, 4,
                  line);
}

static void bubble(struct canvas *c, struct rect r, const char *text, bool mine, uint32_t tint)
{
    gfx_round(c, r, 14, mine ? tint : (style.dark ? RGB(58, 58, 64) : RGB(236, 236, 240)));
    gfx_text_box(c, rect_inset(r, 12), &font_sans, text, mine ? RGB(255, 255, 255) : style.text, ALIGN_LEFT);
}

static void draw_stage(struct canvas *c, struct rect s, int page, int now)
{
    const struct page *p = &pages[page];
    gfx_round_gradient(c, s, 18, ALPHA(p->tint, style.dark ? 70 : 46), ALPHA(p->tint, style.dark ? 22 : 12));
    int cx = s.x + s.w / 2, cy = s.y + s.h / 2;
    int bob = (now / 40) % 40;
    bob = bob < 20 ? bob : 40 - bob; /* 0..20..0 */
    switch (page) {
    case P_WELCOME: {
        gfx_glow(c, (struct rect){cx - 60, cy - 60, 120, 120}, 30, 40, 90, p->tint);
        gfx_icon(c, cx - 64, cy - 64, ICON_LOGO, 128);
        static const int spark[4][2] = {{-170, -70}, {150, -90}, {-130, 80}, {180, 60}};
        for (int i = 0; i < 4; i++)
            gfx_symbol(c, cx + spark[i][0], cy + spark[i][1] + (i & 1 ? bob : -bob) / 4, SYM_SPARKLE,
                       22 + i * 3, ALPHA(p->tint, 200));
        break;
    }
    case P_DOCK: {
        static const enum icon_id icons[] = {ICON_FILES,  ICON_BROWSER, ICON_MAIL,    ICON_MUSIC,
                                             ICON_PHOTOS, ICON_STORE,   ICON_SETTINGS};
        int n = ARRAY_SIZE(icons), size = 52, gap = 10;
        int bw = n * size + (n + 1) * gap + 24, bx = cx - bw / 2, by = s.y + s.h - 96;
        ui_glass(c, (struct rect){bx, by, bw, size + 2 * gap}, 18, 0, 1);
        for (int i = 0; i < n; i++) {
            int big = i == 3 ? 12 : i == 2 || i == 4 ? 5 : 0, lift = i == 3 ? bob / 2 : 0;
            int x = bx + 12 + gap + i * (size + gap) - big / 2;
            gfx_icon(c, x, by + gap - big - lift, icons[i], size + big);
            if (i < 3)
                gfx_circle(c, x + (size + big) / 2, by + size + gap + 6, 2, style.text);
        }
        struct rect tip = {bx + 12 + gap + 3 * (size + gap) + size / 2 - 34, by - 50 - bob / 2, 68, 26};
        ui_glass(c, tip, 13, 0, 1);
        gfx_text_box(c, tip, &font_bold, "Music", style.text, ALIGN_CENTER);
        break;
    }
    case P_WINDOWS: {
        struct rect half = {s.x + 24, s.y + 24, s.w / 2 - 36, s.h - 48};
        gfx_round(c, half, 12, ALPHA(p->tint, 60));
        gfx_round_frame(c, half, 12, ALPHA(p->tint, 160));
        mini_window(c, (struct rect){s.x + s.w / 2 + 20, s.y + 40, s.w / 2 - 70, s.h - 110},
                    style.dark ? RGB(56, 56, 62) : RGB(232, 232, 238), false, true);
        int slide = bob * 3;
        mini_window(c, (struct rect){half.x + 30 + 60 - slide, half.y + 30, half.w - 40, half.h - 70},
                    style.dark ? RGB(64, 64, 72) : RGB(240, 240, 245), true, true);
        gfx_symbol(c, half.x + half.w - 40, half.y + half.h - 36, SYM_LEFT, 24, p->tint);
        break;
    }
    case P_GESTURES: {
        struct rect pad = {cx - 150, cy - 95, 300, 190};
        gfx_drop_shadow(c, pad, 18, 12, 50, 4);
        gfx_round_gradient(c, pad, 18, style.dark ? RGB(80, 80, 88) : RGB(246, 246, 248),
                           style.dark ? RGB(62, 62, 70) : RGB(226, 226, 232));
        int up = bob * 2;
        for (int i = 0; i < 3; i++) {
            int fx = cx - 40 + i * 40, fy = cy + 40 - up;
            gfx_circle(c, fx, fy, 15, ALPHA(p->tint, 120));
            gfx_circle(c, fx, fy, 10, ALPHA(p->tint, 230));
        }
        gfx_symbol(c, cx - 12, pad.y + 14, SYM_UP, 24, p->tint);
        gfx_text_box(c, (struct rect){pad.x, pad.y + pad.h + 12, pad.w, 20}, &font_small,
                     "Three fingers up: Mission Control", style.secondary, ALIGN_CENTER);
        break;
    }
    case P_SPOTLIGHT: {
        struct rect bar = {cx - 230, s.y + 50, 460, 52};
        ui_glass(c, bar, 14, 0, 2);
        gfx_symbol(c, bar.x + 16, bar.y + 14, SYM_SEARCH, 24, style.secondary);
        char typed[8] = "calc";
        typed[MIN(4, 1 + bob / 4)] = 0;
        int tw = gfx_text(c, bar.x + 52, bar.y + 14, &font_title, typed, style.text);
        if ((now / 500) & 1)
            gfx_fill(c, (struct rect){bar.x + 54 + tw, bar.y + 14, 2, 24}, style.accent);
        struct rect list = {bar.x, bar.y + bar.h + 10, bar.w, 120};
        ui_glass(c, list, 14, 0, 1);
        static const struct {
            enum icon_id icon;
            const char *name, *kind;
        } hits[] = {{ICON_CALC, "Calculator", "Application"},
                    {ICON_NOTES, "calculus notes.txt", "Document"},
                    {ICON_SETTINGS, "Date & Time", "System Settings"}};
        for (int i = 0; i < 3; i++) {
            struct rect row = {list.x + 8, list.y + 8 + i * 35, list.w - 16, 34};
            if (!i)
                gfx_round(c, row, 8, style.accent);
            uint32_t ink = i ? style.text : RGB(255, 255, 255);
            gfx_icon(c, row.x + 8, row.y + 4, hits[i].icon, 26);
            gfx_text_box(c, (struct rect){row.x + 44, row.y, 220, row.h}, &font_sans, hits[i].name, ink,
                         ALIGN_LEFT);
            gfx_text_box(c, (struct rect){row.x, row.y, row.w - 12, row.h}, &font_small, hits[i].kind,
                         i ? style.secondary : ALPHA(ink, 210), ALIGN_RIGHT);
        }
        break;
    }
    case P_STORE: {
        gfx_icon(c, s.x + 60, cy - 56, ICON_STORE, 112);
        static const struct {
            enum icon_id icon;
            const char *name, *what;
        } apps[] = {{ICON_GAMES, "Puzzle Quest", "Games"},
                    {ICON_PAINT, "Sketchbook", "Graphics"},
                    {ICON_MUSIC, "Beat Maker", "Music"}};
        for (int i = 0; i < 3; i++) {
            struct rect row = {s.x + 220, s.y + 40 + i * 74, s.w - 270, 62};
            gfx_drop_shadow(c, row, 12, 8, 30, 2);
            gfx_round(c, row, 12, style.dark ? RGB(50, 50, 56) : RGB(255, 255, 255));
            gfx_icon(c, row.x + 10, row.y + 7, apps[i].icon, 48);
            gfx_text(c, row.x + 70, row.y + 12, &font_bold, apps[i].name, style.text);
            gfx_text(c, row.x + 70, row.y + 34, &font_small, apps[i].what, style.secondary);
            struct rect get = {row.x + row.w - 84, row.y + 17, 70, 28};
            bool got = i == 0 && bob > 10;
            gfx_round(c, get, 14, got ? style.accent : ALPHA(style.accent, 40));
            gfx_text_box(c, get, &font_bold, got ? "Open" : "Get", got ? RGB(255, 255, 255) : style.accent,
                         ALIGN_CENTER);
        }
        break;
    }
    case P_WIN32: {
        mini_window(c, (struct rect){s.x + 40, s.y + 36, 300, s.h - 72},
                    style.dark ? RGB(56, 56, 62) : RGB(236, 236, 242), false, false);
        static const char *const files[] = {"setup.exe", "game.exe", "readme.txt"};
        static const enum icon_id kinds[] = {ICON_INSTALLER, ICON_APP, ICON_TEXT};
        for (int i = 0; i < 3; i++) {
            int x = s.x + 66 + i * 92, y = s.y + 90;
            if (i == 0)
                gfx_round(c, (struct rect){x - 8, y - 6, 80, 96}, 10, ALPHA(style.accent, 50));
            gfx_icon(c, x + 4, y, kinds[i], 56);
            gfx_text_box(c, (struct rect){x - 12, y + 62, 88, 20}, &font_small, files[i], style.text,
                         ALIGN_CENTER);
        }
        gfx_symbol(c, s.x + 360, cy - 12, SYM_RIGHT, 24, p->tint);
        mini_window(c, (struct rect){s.x + 400, s.y + 56 - bob / 2, s.w - 440, s.h - 112},
                    style.dark ? RGB(64, 64, 72) : RGB(240, 240, 245), true, false);
        gfx_icon(c, s.x + 400 + (s.w - 440) / 2 - 28, cy - 18 - bob / 2, ICON_APP, 56);
        break;
    }
    case P_ASSISTANT: {
        gfx_icon(c, s.x + 50, cy - 48, ICON_ASSISTANT, 96);
        int x = s.x + 190, w = s.w - 230;
        bubble(c, (struct rect){x + w - 300, s.y + 34, 300, 44}, "What's on my calendar today?", true,
               p->tint);
        bubble(c, (struct rect){x, s.y + 92, 330, 44}, "Two meetings: 10:00 and 15:30.", false, p->tint);
        bubble(c, (struct rect){x + w - 260, s.y + 150, 260, 44}, "Draft a note to Sam", true, p->tint);
        struct rect typing = {x, s.y + 208, 76, 40};
        gfx_round(c, typing, 14, style.dark ? RGB(58, 58, 64) : RGB(236, 236, 240));
        for (int i = 0; i < 3; i++)
            gfx_circle(c, typing.x + 22 + i * 16, typing.y + 20, (now / 200 + 3 - i) % 3 ? 3 : 5,
                       style.secondary);
        break;
    }
    case P_DONE:
        gfx_glow(c, (struct rect){cx - 50, cy - 50, 100, 100}, 50, 40, 80, p->tint);
        gfx_circle(c, cx, cy, 58, p->tint);
        gfx_symbol(c, cx - 30, cy - 30, SYM_CHECK, 60, RGB(255, 255, 255));
        break;
    }
}

static void turn(struct tour *t, int to)
{
    to = CLAMP(to, 0, PAGES - 1);
    if (to == t->page)
        return;
    t->from = t->page;
    t->page = to;
    t->t0 = hal_ticks_ms();
    t->sliding = true;
}

static void draw_page(struct canvas *c, struct rect area, int page, int now)
{
    const struct page *p = &pages[page];
    struct rect stage = {area.x + 24, area.y + 20, area.w - 48, STAGE_H};
    draw_stage(c, stage, page, now);
    int y = stage.y + stage.h + 22;
    gfx_text_box(c, (struct rect){area.x, y, area.w, 34}, &font_title, p->title, style.text, ALIGN_CENTER);
    for (int i = 0; i < 3 && p->lines[i]; i++)
        gfx_text_box(c, (struct rect){area.x + 24, y + 42 + i * 22, area.w - 48, 20}, &font_sans, p->lines[i],
                     style.secondary, ALIGN_CENTER);
}

static void frame(struct ui *ui, void *data)
{
    struct tour *t = data;
    struct rect cr = wm_client_rect(ui->win);
    struct rect area = {0, 0, cr.w, cr.h};
    int now = (int)(hal_ticks_ms() & 0x7fffffff);
    if (ui->c) {
        gfx_fill(ui->c, area, style.content);
        int prog = t->sliding ? ease_out(anim_progress(t->t0, SLIDE_MS)) : 1024;
        if (prog >= 1024)
            t->sliding = false;
        if (t->sliding) {
            int dir = t->page > t->from ? 1 : -1, shift = area.w * (1024 - prog) / 1024 * dir;
            draw_page(ui->c, (struct rect){area.x + shift - dir * area.w, area.y, area.w, area.h}, t->from,
                      now);
            draw_page(ui->c, (struct rect){area.x + shift, area.y, area.w, area.h}, t->page, now);
        } else {
            draw_page(ui->c, area, t->page, now);
        }
        for (int i = 0; i < PAGES; i++)
            gfx_circle(ui->c, area.w / 2 - (PAGES - 1) * 9 + i * 18, area.h - 76, i == t->page ? 4 : 3,
                       i == t->page ? style.text : style.tertiary);
    }
    int by = area.h - 52;
    if (t->page > 0 && ui_button(ui, (struct rect){24, by, 100, 32}, "Back"))
        turn(t, t->page - 1);
    const char *action = pages[t->page].action;
    if (action) {
        int w = gfx_text_width(&font_sans, action) + 40;
        if (ui_button(ui, (struct rect){(area.w - w) / 2, by, w, 32}, action))
            act(t->page);
    }
    bool last = t->page == PAGES - 1;
    if (ui_button_primary(ui, (struct rect){area.w - 124, by, 100, 32}, last ? "Done" : "Next")) {
        if (last)
            wm_close(ui->win);
        else
            turn(t, t->page + 1);
    }
    int key = ui_key(ui);
    if (key == KEY_ENTER && last)
        wm_close(ui->win);
    else if (key == KEY_RIGHT || key == KEY_ENTER)
        turn(t, t->page + 1);
    else if (key == KEY_LEFT)
        turn(t, t->page - 1);
    else if (key == KEY_ESC)
        wm_close(ui->win);
}

static void paint(struct window *w, struct canvas *c)
{
    struct tour *t = w->data;
    ui_run(w, &t->st, c, NULL, frame, t);
}

static void event(struct window *w, struct gui_event *e)
{
    struct tour *t = w->data;
    if (e->type == EV_TIMER) { /* the drawings move a little, and the pages slide */
        wm_invalidate(w);
        return;
    }
    ui_run(w, &t->st, NULL, e, frame, t);
}

static void destroy(struct window *w)
{
    kfree(w->data);
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    UNUSED(arg);
    struct tour *t = kzalloc(sizeof(*t));
    if (!t)
        return;
    struct window *w = wm_open("Get Started", ICON_INFO, TOUR_W, TOUR_H, &ops, t, 0);
    if (!w) {
        kfree(t);
        return;
    }
    wm_set_timer(w, 33);
}

static const struct gui_app tour_app = {
    "Get Started", "A short tour of SynthOS: the Dock, windows, gestures and more", ICON_INFO, launch, NULL,
    NULL};
GUI_APP(tour_app);
