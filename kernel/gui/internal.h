#ifndef SYNTH_GUI_INTERNAL_H
#define SYNTH_GUI_INTERNAL_H

#include <synth/gui.h>
#include <synth/hal.h>

#ifdef __x86_64__
#define MAX_SCREENS 8 /* as many monitors as the cards light */
#else
#define MAX_SCREENS 4
#endif
#define Z_DESKTOP 1
#define Z_MENUBAR 1000
#define Z_DOCK 1001
#define Z_CURSOR 0x40000000

struct framebuffer;

enum dock_kind {
    DOCK_CENTER,
    DOCK_CORNER,
    DOCK_RAIL,
};

enum status_kind {
    STATUS_MENUBAR,
    STATUS_PILL,
    STATUS_ISLANDS,
};

struct gui_look {
    const char *name;
    const char *title;
    const char *description;
    bool dark;
    uint32_t tint, accent;
    enum dock_kind dock;
    enum status_kind status;
    unsigned widgets;
    const char *wallpaper;
};

const struct gui_look *look_current(void);
const struct gui_look *look_get(int index);
int look_count(void);
void look_user_changed(void);
void look_reset(void);
int menubar_height(void);
void gui_look_changed(void);

struct spring {
    int pos, vel, target;
    int64_t x, v;
};

void spring_set(struct spring *s, int value);
bool spring_step(struct spring *s, int stiffness, int damping, int dt);
bool spring_busy(const struct spring *s);

extern int mouse_x, mouse_y;
extern bool gfx_parallel;


enum glass_kind {
    GLASS_MENUBAR,
    GLASS_DOCK,
    GLASS_MENU,
    GLASS_PANEL,
    GLASS_WINDOW,
    GLASS_OVERLAY,
    GLASS_CONTROL,
};

struct glass_look {
    uint32_t tint;
    uint32_t solid_color;
    uint32_t outline;
    int radius;
    int blur;
    int saturation;
    int band;
    int rim;
    int scale;
    int refract;
    int brightness;
    int pointer_light;
    bool dispersion;
    bool edge_line;
    bool liquid;
    bool solid;
    bool halo;
    bool soft; /* a shape that fades out (a blur around a panel): no lit edge along it */
    gfx_cover_fn shape;
    const void *shape_ctx;
    bool (*shape_span)(int y, const void *ctx, int *x0, int *x1);
    int (*shape_sdf)(int x, int y, const void *ctx, int *nx, int *ny);
    int shape_key;
#ifdef __x86_64__
    /* Liquid Glass (lglass.h): which glass of the kit, and the state of a press: how far it went (0..1000),
       the light it let in (GLOW, ×1000) where (in the frame) and how far it reaches, the white light under it
       (LIGHT) */
    uint8_t lg;
    int16_t lg_press, lg_glow, lg_glow_x, lg_glow_y, lg_glow_r, lg_light;
    uint32_t lg_color;
#endif
};

struct lg_params;

struct glass {
    struct rect frame;
    int z;
    bool valid;
    bool registered;
    struct canvas small, sharp;
    struct rect src;
    int scale;
    void *geo;
    int geo_w, geo_h, geo_r;
    unsigned stamp, out_stamp;
    int luma;
    struct canvas out;
    struct glass_look out_look;
    int out_x, out_y, out_mx, out_my;
    bool out_near;
    bool stale;
    int retries;
#ifdef __x86_64__
    struct lg_params *lg;
#endif
    struct glass *next;
};

extern uint64_t glass_stat_renders, glass_stat_pixels;
void glass_register(struct glass *g);
void glass_unregister(struct glass *g);
void glass_set_frame(struct glass *g, struct rect frame);
void glass_invalidate(struct glass *g);
void glass_damage(struct rect r, int z);
void glass_draw(struct canvas *c, struct glass *g, const struct glass_look *look);
void glass_freeze(bool on);
void glass_defer(bool on);
void glass_prepare(struct canvas *c, struct glass *g, const struct glass_look *look);
void glass_look_for(struct glass_look *look, enum glass_kind kind, int radius);
void glass_draw_alpha(struct canvas *c, struct glass *g, const struct glass_look *look, int alpha);
bool glass_ready(struct canvas *c, struct glass *g, const struct glass_look *look);
void glass_halo_edge(struct canvas *c, struct rect f, int radius, int alpha);
void glass_lit_edge(struct canvas *c, struct rect r, int radius, enum glass_kind kind);
void glass_control(struct canvas *c, struct rect r, int radius, enum glass_kind kind, uint32_t tint, int lift);
#ifdef __x86_64__
/* a control's glass with the state of its press (ui.c animates it): press 0..1000, the light of the press
   (glow ×1000, at gx, gy in the rect), the white light under the pointer (light ×1000) */
struct lg_press {
    int press, glow, gx, gy, light;
};
void glass_control_lg(struct canvas *c, struct rect r, int radius, enum glass_kind kind, uint32_t tint,
                      int lift, const struct lg_press *st);
#endif
int glass_margin(void);
int gfx_corner_coverage(struct rect r, int radius, int x, int y);

bool wm_start(const struct framebuffer *fbs, const struct rect *origins, int count);
void wm_move_to_screen(struct window *w, int screen);
void wm_move_to_next_screen(struct window *w, int step);
void wm_set_anchor(struct window *w, struct rect anchor);
#ifdef __x86_64__
void wm_launch_from(struct rect r);
#endif
bool wm_reconfigure(const struct framebuffer *fbs, const struct rect *origins, int count);
void gui_displays_changed(void);
void wm_display_size(const struct framebuffer *fb, int index, int *w, int *h, int *scale, int *turn);
int gui_display_hal(int screen);
void wm_stop(void);
void wm_render(void);
void wm_recover(void);
bool gui_quitting(void);
void glass_canvas(struct canvas *c, struct rect r, const struct glass_look *look);
void widgets_lock_board(bool on);
bool widgets_on_lock(void);
void widgets_paint_lock(struct canvas *c);
void lock_widgets_damaged(void);
bool lock_allows(const char *what);
uint32_t lock_ink(void);
void wm_pointer(const struct pointer_event *ev);
void wm_key(int key);
void wm_cycle(void);
void wm_timers(void);
void wm_close_popups(void);
int wm_timer_wait(int cap);
bool gui_keys_windows(void);
void wm_close_popups_except(struct window *keep);
struct window *wm_top_popup(void);
void wm_damage_all(void);
void wm_set_tint(int brightness, int warmth);
void wm_set_filter(int filter);
int gui_glass_strength(void);
enum glass_effect { GLASS_FX_REGULAR, GLASS_FX_CLEAR, GLASS_FX_TINTED, GLASS_FX_SMOKY, GLASS_FX_PRISM, GLASS_FX_HALO };
int gui_glass_effect(void);
int obscura_page(const char *address, const char *js, bool changes, char **out, uint32_t timeout_ms);

struct glass_preview {
    int effect, strength, edge, frost;
};
extern const struct glass_preview *glass_preview;

/* the Settings previews (module preview.c): a picture of this computer showing what a pane or a setting does */
/* the infinite desktop (the board module): started and stopped by the desktopmode setting */
struct board_service {
    void (*start)(void);
    void (*stop)(void);
    bool (*active)(void);
};

struct settings_preview {
    void (*hero)(struct canvas *c, struct rect r, const char *pane, uint32_t ms);
    bool (*shows)(const char *key);
    void (*setting)(struct canvas *c, struct rect r, const char *key, const char *before, const char *after,
                    uint32_t ms);
    /* the first-start assistant's pages that only the module has ("effects", "ai"): drawn into the card's body */
    void (*setup_page)(struct ui *ui, struct rect r, const char *page);
};
int gui_glass_edge(void);
bool gui_glass_frame(void);
int gui_glass_frost(void);
#ifndef ABS
#define ABS(v) ((v) < 0 ? -(v) : (v))
#endif
void glass_invalidate_all(void);
const char *app_state(const char *app, const char *key, const char *fallback);
long app_state_number(const char *app, const char *key, long fallback);
bool app_state_on(const char *app, const char *key, bool fallback);
void app_state_set(const char *app, const char *key, const char *value);
void app_state_set_number(const char *app, const char *key, long value);
void app_state_set_on(const char *app, const char *key, bool on);
bool gui_app_builtin(const struct gui_app *app);
void display_tick(void);
int display_brightness(void);
/* the screen off (a closed lid) or back on */
void display_screen(bool on);
bool display_night(void);
void wm_damage_z(struct rect r, int z);
void wm_set_cursor_visible(bool on);
int wm_window_list(struct window **out, int max);
bool wm_capture(struct rect r, struct canvas *out);
bool wm_settled(void);
void wm_activate_space(int space);
void wm_spaces_merge(int from, int into);
uint32_t wm_top_color(int screen);
bool wm_animating(void);
bool wm_dragging(void);
bool wm_animations(void);
unsigned wm_mouse_buttons(void);
void hotcorner_tick(void);
void screenshot_tick(void);
bool wm_window_image(struct window *w, struct canvas *out);
struct window *wm_window_at_point(int x, int y);
struct rect wm_compose_screen(void);
void wm_restore(struct window *w);
void wm_set_app(const struct gui_app *app);
struct window *wm_app_window(const struct gui_app *app);
int wm_app_window_count(const struct gui_app *app);
void wm_focus_app(const struct gui_app *app);
void wm_bring_all(void);
void wm_reflow(void);
void wm_crossfade(void);
void wm_window_menu(struct window *w, int x, int y);
void wm_window_controls(struct window *w, int x, int y);
int shell_left_reserved(void);
struct rect dock_obstacle(void);
struct rect dock_bounds(void);

/* drawer.c: a panel that flows out of the menu bar or the Dock over the blurred screen (64-bit only) */
enum drawer_from { DRAWER_MENUBAR, DRAWER_DOCK };
struct drawer;
struct drawer_spec {
    enum drawer_from from;
    int w, h;      /* the panel; w 0 from the Dock: as wide as the Dock */
    int max_h;     /* the most it will grow to with drawer_resize (0: h) */
    bool modal;    /* the whole screen blurred; a click outside or Esc closes it */
    int linger_ms; /* closes by itself this long after it opened or was last poked (0: never) */
    /* the content, in the panel's full-size rectangle, which moves with the panel as it flows out */
    void (*paint)(struct drawer *d, struct canvas *c, struct rect r);
    void (*event)(struct drawer *d, struct gui_event *e, struct rect r);
    bool (*tick)(struct drawer *d); /* every frame while it is open, when set: true to draw it again */
    void (*closed)(struct drawer *d);
    void *data;
};
struct drawer *drawer_open(const struct drawer_spec *spec);
void drawer_close(struct drawer *d);
void drawer_poke(struct drawer *d);
void drawer_resize(struct drawer *d, int h);
bool drawer_closing(const struct drawer *d);
struct rect drawer_panel(const struct drawer *d);
void *drawer_data(const struct drawer *d);
struct window *drawer_window(const struct drawer *d);
struct window *wm_layer(struct rect r, const struct window_ops *ops, void *data, unsigned flags);
/* what is drawn under a layer before its own pixels: drawer.c's glass */
void wm_set_backdrop(struct window *w, void (*fn)(struct canvas *c, struct window *w));
bool wm_capture_below(struct window *w, struct rect r, struct canvas *out);
/* the Windows key: the start menu (startmenu.c) or Launchpad, as the winmenu setting says */
void start_menu_toggle(void);
int dock_rail_reserved(void);
void dock_extend(int w, int h);
struct rect dock_extension(void);

#define PANEL_RADIUS 44

void panel_paint(struct canvas *c, int screen);
bool panel_hit(int x, int y);
void panel_mouse(int x, int y, unsigned button, bool down);
void panel_hover(int x, int y);
void panel_changed(void);
void panel_start(void);
void panel_stop(void);
bool panel_animate(void);
int status_bottom(void);
int panel_weekday(int y, int m, int d);
const char *panel_day_name(int i);
const char *panel_month_name(int i);
void calendar_toggle(int right, int y);
void calendar_draw(struct canvas *c, struct rect at);
bool calendar_click(struct rect at, int x, int y);
void notify_record(const char *title, const char *text);
int notify_icon_for(const char *title);
int notify_history_icon(int i);
int notify_unseen(void);
bool notify_history(int i, const char **title, const char **text, uint64_t *when);
void notification_center_toggle(void);
enum shot_mode {
    SHOT_PANEL,
    SHOT_SCREEN,
    SHOT_WINDOW,
    SHOT_REGION,
    SHOT_TEXT, /* an area whose text goes on the clipboard */
};
void screenshot_start(enum shot_mode mode);
void mission_toggle(void);
void quicklook_toggle(const char *path);
bool quicklook_open(void);
bool mission_active(void);
void switcher_next(int held, bool back);
void desktop_show_toggle(void);
void shell_system_menu(int x, int y);
void shell_power_menu(bool restart);
void dock_empty_trash(void);

#define MEDIA_BANDS 12

struct media_track {
    const char *title, *artist;
    int length_ms, position_ms, index;
    bool playing;
};

const struct media_track *media_track(void);
int media_count(void);
const char *media_song_title(int i);
const char *media_song_artist(int i);
void media_play(int index);
int media_volume(void);
int media_open(const char *path);
void media_toggle(void);
void media_next(void);
void media_prev(void);
void media_stop(void);
void media_resume(void);
void media_seek(int ms);
bool media_is_file(void);
int media_play_pcm(int16_t *frames, uint32_t count, uint32_t rate, const char *title, const char *artist);
int media_levels(int *out, int n);
bool media_tick(void);

void session_launched(const struct gui_app *app, const char *arg);
void session_tick(void);
int session_restore(void);
#ifdef __x86_64__
void session_workspaces(void (*fn)(const char *name, void *ctx), void *ctx);
#endif

void widgets_paint(struct canvas *c, struct rect area);
bool widgets_mouse(int x, int y, unsigned button, bool down, int clicks);
void widgets_hover(int x, int y);
bool widgets_animate(void);
void widgets_start(void);
void widgets_stop(void);
void widgets_user_changed(void);
int widgets_right_reserved(void);
void widgets_edit(bool on);
#ifdef __x86_64__
void widgets_edit_bare(bool on);
void widgets_gallery(void);
#endif
void wm_animate_ghosts(void);
int wallpaper_download(const char *source, char *saved, size_t cap, char *title, size_t title_cap,
                       void (*progress)(void *ctx, const char *stage, size_t done, size_t total), void *ctx);
void wallpaper_fetch(const char *source);
void wallpaper_fetch_run(void);
enum { SYSUPDATE_IDLE, SYSUPDATE_BUSY, SYSUPDATE_CURRENT, SYSUPDATE_AVAILABLE, SYSUPDATE_INSTALLED, SYSUPDATE_FAILED };
void sysupdate_request(bool install);
void sysupdate_run(void);
void progress_open(const char *title, const char *stage);
void progress_update(void *ctx, const char *stage, size_t done, size_t total);
void progress_close(void);
void store_run(void);
int sysupdate_state(void);
const char *sysupdate_note(void);
void gui_wallpaper_use(const char *path);
void gui_draw_file_icon(struct canvas *c, const char *path, struct rect r, int alpha);
void gui_file_label(const char *path, char *out, size_t cap);
void gui_make_app_shortcut(const char *name);
void gui_make_app_shortcut_at(const char *name, int x, int y);
bool gui_start_program(const char *path, const char *args);
void chrome_install_run(void);
void chrome_auto_arm(void);
const struct gui_app *chrome_app_for(const char *path);
int chrome_app_progress(const struct gui_app *app);
void chromium_auto_arm(void);
void chromium_run(void);
bool gui_bundle_has(const struct gui_app *app);
void gui_bundle_unpack(const char *arg);
struct w32_link;
int gui_link_start(const char *path, int argc, char **argv, struct w32_link **out);
int gui_app_progress(const struct gui_app *app);
void dock_redraw(void);
void dock_drag_move(const char *entry, int x, int y);
bool dock_drag_drop(int x, int y);
bool dock_dragging(void);
bool desktop_icon_drag(int x, int y);
void desktop_icon_hover(int x, int y);
bool desktop_animate(void);
void dock_paint_drag(struct canvas *c);
bool widgets_editing(void);
int widgets_obstacles(struct rect *out, int max);
void gui_desktop_changed(void);
void desktop_hover(int x, int y, bool over);
bool viewer_is_binary(const char *path);

#define AUTOSTART_MAX 16
#define AUTOSTART_LEN 128

int autostart_items(char (*out)[AUTOSTART_LEN], int max);
int autostart_add(const char *item);
int autostart_remove(int index);
void autostart_run(void);

void desktop_paint(struct canvas *c, int screen, struct rect area);
void desktop_mouse(int x, int y, unsigned button, bool down, int clicks);

void menubar_paint(struct canvas *c, int screen);
void menubar_sticky_tick(void);
void dock_paint(struct canvas *c, int screen);
bool chrome_hit(int x, int y);
void chrome_mouse(int x, int y, unsigned button, bool down, int clicks);
void chrome_hover(int x, int y);
void chrome_changed(void);
void gui_clock_time(const struct rtc_time *t, char *buf, size_t cap, bool seconds, bool suffix);
void gui_clock_text(char *buf, size_t cap, bool date);
bool gui_clock_seconds(void);
const struct gui_app *gui_default_browser(void);
void chrome_start(void);
void chrome_stop(void);
int dock_reserved(void);
void dock_peek_hover(const struct gui_app *app, struct rect icon, bool beside);
void dock_peek_tick(void);
void dock_peek_cancel(void);
bool dock_hit(int x, int y);
void dock_mouse(int x, int y, unsigned button, bool down, int clicks);
void dock_hover(int x, int y);
void dock_changed(void);
void dock_start(void);
void dock_stop(void);
bool dock_hidden(void);
void menubar_open_app_menu(void);

void spotlight_toggle(void);
void spotlight_search(const char *text);
void settings_foreach_pane(void (*fn)(const char *name, const char *key, void *ctx), void *ctx);
void launchpad_toggle(void);
void control_center_toggle(int right);
void control_center_edit(void);
enum control_module {
    CONTROL_FULL,
    CONTROL_SOUND,
    CONTROL_NETWORK,
    CONTROL_DISPLAY,
    CONTROL_FOCUS,
};
void control_module_toggle(enum control_module m, int right, int top);
int gui_setting(const char *name, const char *value);
void gui_setting_get(const char *name, char *buf, size_t cap);
bool gui_setting_on(const char *name);
#ifdef __x86_64__
bool remote_tick(void); /* Remote Management, the VNC server (remote.c) */
bool remote_active(void);
bool remote_has_password(void);
int gui_virtual_screen(void); /* the Virtual Display's screen, or -1 */
#endif
long gui_setting_number(const char *name, long fallback);
void notify_tick(void);
void notify_relayout(void);

int anim_progress(uint64_t start, int ms);
int ease_out(int t);
int ease_in_out(int t);
int ease_spring(int t);
int lerp_i(int a, int b, int t);
bool dock_animate(void);
struct rect dock_window_rect(struct window *w);
void dock_bounce(const struct gui_app *app);

int focus_minutes_left(void);
void focus_start(int minutes, const char *block);
void focus_tick(void);
bool focus_blocks(const char *app);
void wallpaper_paint(struct canvas *c, const char *kind, bool dark);

struct window *terminal_open(bool hidden);
void terminal_close(void);
void terminal_flush(void);
struct window *terminal_window(void);
void terminal_retitle(void);

void gui_lock(void);
#ifdef __x86_64__
void gui_lock_edit(void);
#endif
void gui_sleep(void);
void gui_login(void);
void gui_blurred_wallpaper(struct canvas *out);
bool gui_setup_needed(void);
bool gui_setup_active(void);
void gui_setup(void);
bool gui_locked(void);
void gui_session_login(const char *name);
const struct canvas *desktop_wallpaper(int screen);
#ifdef __x86_64__
bool desktop_board_shown(void);
#endif
void desktop_dir(char *out, size_t cap);

/* the Assistant module (assistant_fp), found as the service "assistant" */
struct assistant_service {
    void (*toggle)(void);
    /* a conversation about what an app shows: title and text of a page or a selection; question NULL only opens */
    void (*ask)(const char *title, const char *context, const char *question);
    void (*dictate)(void); /* Win+H: dictation into the focused window starts or stops */
};
const struct assistant_service *assistant(void); /* NULL until it is installed */
void assistant_toggle(void);
void assistant_dictate(void);

/* the system's voice (speech_fp), found as the service "speech" */
struct speech_service {
    void (*say)(const char *text, bool now); /* now: what was being said stops; else it comes after */
    void (*stop)(void);
    bool (*busy)(void);
    void (*set_speed)(int percent); /* 100 is normal */
};

/* Zoom (Accessibility): the main display made bigger around the pointer, in percent (100: off) */
void wm_set_zoom(int percent);
int wm_zoom(void);

/* the screen reader (the narrator module): on or off (config narrator, Ctrl+Win+Enter); it sets the hooks */
struct narrator_hooks {
    void (*key)(int key); /* before the desktop handles it */
    void (*notify)(const char *title, const char *text);
};
extern bool gui_narrator_on;
extern const struct narrator_hooks *gui_narrator_hooks;

/* the OCR module (ocr), found as the service "ocr" */
struct ocr_service {
    /* the text in a picture, a line of it to each line of out; returns the number of lines, or an error */
    int (*read)(const uint32_t *px, int w, int h, int stride, char *out, size_t cap);
};

#endif
