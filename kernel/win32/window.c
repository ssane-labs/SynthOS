#include <synth/config.h>
#if CONFIG_GUI
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/log.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vfs.h>

#include "w32gui.h"

#define QUEUE_SIZE 512
#define MAX_TIMERS 64
#define MAX_MENU_ITEMS 64
#define MAX_MENUS 8
#define DEFAULT_W 640
#define DEFAULT_H 480
#define MENU_MAGIC 0x554e454du

enum {
    MK_LBUTTON = 0x01,
    MK_RBUTTON = 0x02,
    MK_SHIFT = 0x04,
    MK_CONTROL = 0x08,
    MK_MBUTTON = 0x10,
};

enum {
    SW_HIDE = 0,
    SW_SHOWMINIMIZED = 2,
    SW_SHOWMAXIMIZED = 3,
    SW_MINIMIZE = 6,
    SW_SHOWNOACTIVATE = 4,
    SW_SHOWMINNOACTIVE = 7,
    SW_SHOWNA = 8,
    SW_SHOWNORMAL = 1,
    SW_FORCEMINIMIZE = 11,
};

enum {
    SC_SIZE = 0xf000,
    SC_MOVE = 0xf010,
    SC_MINIMIZE = 0xf020,
    SC_MAXIMIZE = 0xf030,
    SC_CLOSE = 0xf060,
    SC_RESTORE = 0xf120,
};

enum {
    MF_GRAYED = 0x0001,
    MF_DISABLED = 0x0002,
    MF_CHECKED = 0x0008,
    MF_POPUP = 0x0010,
    MF_OWNERDRAW = 0x0100,
    MF_SEPARATOR = 0x0800,
};

struct queued {
    MSG msg;
    uint32_t thread;
    unsigned mods;
};

struct timer {
    struct w32_window *win;
    uintptr_t id;
    uint32_t interval;
    uint64_t due;
    void *proc;
    bool used;
};

struct w32_menu_item {
    char text[64];
    uintptr_t id;
    struct w32_menu *sub;
    unsigned flags;
    uint32_t data;
};

struct w32_menu {
    uint32_t magic;
    int count;
    struct w32_menu_item items[MAX_MENU_ITEMS];
};

struct menu_bar {
    struct app_menu menus[MAX_MENUS];
    struct menu_item items[MAX_MENUS][MAX_MENU_ITEMS];
    char labels[MAX_MENUS][MAX_MENU_ITEMS][64];
    char shortcuts[MAX_MENUS][MAX_MENU_ITEMS][24];
};

static W32_STATE struct w32_class *classes;
static W32_STATE struct w32_window *windows;
/* Big tables live on the program's heap, not in the state copied at every switch between processes. */
static W32_STATE struct queued *queue;
static W32_STATE unsigned queue_head, queue_tail;
static W32_STATE struct timer *timers;
static W32_STATE uint32_t quit_thread;
static W32_STATE int quit_code;
static W32_STATE bool quit_posted;
static W32_STATE struct w32_window *capture;
static W32_STATE struct w32_window *active;
/* focus given before any window of the program is active (a child of a hidden main window) */
static W32_STATE struct w32_window *loose_focus;
static W32_STATE uint16_t next_atom;
static W32_STATE int mouse_x, mouse_y;
static W32_STATE unsigned key_mods;
static W32_STATE unsigned mouse_buttons;
static W32_STATE struct w32_window *hover;
static W32_STATE struct w32_window *track_leave, *track_hover;
static W32_STATE uint32_t hover_time;
static W32_STATE uint64_t hover_due;
static W32_STATE int hover_x, hover_y;
static W32_STATE struct gui_app *process_app;

struct process_app {
    struct gui_app app;
    char name[48];
    struct canvas picture;
};

static const struct gui_app *app_of_process(void)
{
    if (process_app)
        return process_app;
    const struct gui_app *known = gui_app_for_program(w32->ctx->path);
    if (known)
        return known;
    struct process_app *p = kzalloc(sizeof(*p));
    if (!p)
        return NULL;
    str_copy(p->name, path_basename(w32->ctx->path), sizeof(p->name));
    char *dot = strrchr(p->name, '.');
    if (dot && dot != p->name)
        *dot = 0;
    p->app = (struct gui_app){p->name, "Windows program", ICON_APP, NULL, NULL, NULL};
    if (gui_program_icon(w32->ctx->path, 64, &p->picture))
        p->app.picture = &p->picture;
    process_app = &p->app;
    return process_app;
}

static const struct window_ops bridge_ops;
static void bridge_drop(struct window *wm, int x, int y, const char *paths);

/* Programs place their windows by Windows' rules; on SynthOS they stay out of the shell's panels and docks. */
/* a window without borders asked to be exactly a screen covers it, menu bar and Dock too (a borderless game) */
static void cover_check(struct window *wm, int x, int y, int w, int h)
{
    bool cover = false;
    for (int i = 0; i < wm_screen_count() && !cover; i++) {
        struct rect s = wm_screen_rect(i);
        cover = x == s.x && y == s.y && w == s.w && h == s.h;
    }
    wm_cover_screen(wm, cover);
}

static void move_into_work(struct window *wm, int x, int y)
{
    struct rect work = wm_work_area(0);
    if (!(wm->flags & WIN_MAXIMIZED)) {
        x = MAX(x, work.x);
        if (x + wm->frame.w > work.x + work.w)
            x = MAX(work.x, work.x + work.w - wm->frame.w);
    }
    wm_move(wm, x, MAX(y, work.y));
}

static struct w32_class *find_class(const char *name);

struct w32_window *w32_windows(void)
{
    return windows;
}

static void builtin_classes(void);

struct w32_class *w32_find_class(const char *name)
{
    builtin_classes();
    return find_class(name);
}

struct w32_window *w32_win(HANDLE h)
{
    struct w32_window *w = h;
    for (struct w32_window *it = windows; it; it = it->next_all)
        if (it == w)
            return w->magic == W32_WINDOW_MAGIC && !w->destroyed ? w : NULL;
    return NULL;
}

/* Windows are seen by every process, as on Windows: another process can ask whether one exists, how big it is and
   whose it is (Firefox's GPU process sizes the frames it draws by the browser's window). One table for all. */
#define SHARED_WINDOWS 256

struct shared_window {
    HANDLE hwnd;
    struct w32_process *owner;
    uint32_t pid, thread;
    struct rect area;
    struct window *wm;
};

static struct shared_window *shared_windows;

static void share(struct w32_window *w)
{
    struct shared_window *slot = NULL;
    if (!shared_windows && !(shared_windows = kzalloc(sizeof(*shared_windows) * SHARED_WINDOWS)))
        return;
    for (int i = 0; i < SHARED_WINDOWS; i++) {
        struct shared_window *s = &shared_windows[i];
        if (s->owner == w32 && s->hwnd == w) {
            slot = s;
            break;
        }
        if (!slot && !s->owner)
            slot = s;
    }
    if (slot)
        *slot = (struct shared_window){w, w32, w32_current_pid(), w->thread, w->rect, w->wm};
}

static void unshare(struct w32_window *w)
{
    for (int i = 0; shared_windows && i < SHARED_WINDOWS; i++)
        if (shared_windows[i].owner == w32 && shared_windows[i].hwnd == w)
            shared_windows[i].owner = NULL;
}

/* a window of another process (NULL for this process's own and for unknown handles) */
static const struct shared_window *foreign(HANDLE h)
{
    if (!h)
        return NULL;
    for (struct w32_window *it = windows; it; it = it->next_all)
        if (it == h)
            return NULL;
    for (int i = 0; shared_windows && i < SHARED_WINDOWS; i++)
        if (shared_windows[i].owner && shared_windows[i].owner != w32 && shared_windows[i].hwnd == h)
            return &shared_windows[i];
    return NULL;
}

static struct rect foreign_client(const struct shared_window *s)
{
    struct rect r = s->wm ? wm_client_rect(s->wm) : s->area;
    return s->wm ? r : (struct rect){0, 0, r.w, r.h};
}

bool w32_foreign_window(HANDLE h, uint32_t *pid, uint32_t *thread)
{
    const struct shared_window *s = foreign(h);
    if (s && pid)
        *pid = s->pid;
    if (s && thread)
        *thread = s->thread;
    return s != NULL;
}

/* the desktop window of another process's top-level window: a GPU process draws the browser's frames into it */
struct window *w32_foreign_wm(HANDLE h)
{
    const struct shared_window *s = foreign(h);
    return s ? s->wm : NULL;
}

struct w32_window *w32_top(struct w32_window *w)
{
    while (w && w->parent && (w->style & WS_CHILD))
        w = w->parent;
    return w;
}

static bool is_child(const struct w32_window *w)
{
    return w->parent && (w->style & WS_CHILD);
}

struct rect w32_area(struct w32_window *w)
{
    if (!is_child(w))
        return w->rect;
    struct rect p = w32_area(w->parent);
    return (struct rect){p.x + w->rect.x, p.y + w->rect.y, w->rect.w, w->rect.h};
}

struct rect w32_visible_area(struct w32_window *w)
{
    struct rect r = w32_area(w);
    for (struct w32_window *p = w; is_child(p); p = p->parent)
        r = rect_intersect(r, w32_area(p->parent));
    return r;
}

static bool shown(struct w32_window *w)
{
    for (; w; w = is_child(w) ? w->parent : NULL)
        if (!w->visible)
            return false;
    return true;
}

/* Programs that draw their own minimize/maximize/close buttons get them covered: the title bar has the real ones. */
static void cover_caption(struct w32_window *top)
{
    struct rect b = top->caption;
    struct canvas *c = &top->wm->surface;
    if (rect_empty(b) || b.x < 1 || b.x + b.w > c->w || b.y + b.h > c->h)
        return;
    struct rect clip = c->clip;
    c->clip = (struct rect){0, 0, c->w, c->h};
    for (int y = b.y; y < b.y + b.h; y++)
        gfx_fill(c, (struct rect){b.x, y, b.w, 1}, c->px[y * c->stride + b.x - 1]);
    c->clip = clip;
}

void w32_damage(struct w32_window *w, struct rect r)
{
    struct w32_window *top = w32_top(w);
    if (!top || !top->wm || rect_empty(r))
        return;
    struct rect cr = wm_client_rect(top->wm);
    r = rect_intersect(r, (struct rect){0, 0, cr.w, cr.h});
    if (!rect_empty(rect_intersect(r, top->caption)))
        cover_caption(top);
    if (!rect_empty(r))
        wm_damage_client(top->wm, r);
}

static uint32_t message_time(void)
{
    return (uint32_t)hal_ticks_ms();
}

static void enqueue(HANDLE hwnd, uint32_t thread, UINT msg, WPARAM wp, LPARAM lp)
{
    w32_kick(w32);
    if (queue_tail - queue_head >= QUEUE_SIZE || (!queue && !(queue = w32_zalloc(sizeof(*queue) * QUEUE_SIZE))))
        return;
    struct queued *q = &queue[queue_tail++ % QUEUE_SIZE];
    q->msg = (MSG){hwnd, msg, wp, lp, message_time(), {mouse_x, mouse_y}};
    q->thread = thread;
    q->mods = key_mods;
}

void w32_post(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (w)
        enqueue(w, w->thread, msg, wp, lp);
}

LRESULT w32_send(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!w || w->destroyed || !w->proc)
        return 0;
    return W32_CALL(WNDPROC, w->proc, w, msg, wp, lp);
}

void w32_invalidate(struct w32_window *w, const struct rect *r, bool erase)
{
    struct rect full = {0, 0, w->rect.w, w->rect.h};
    struct rect add = r ? rect_intersect(*r, full) : full;
    if (rect_empty(add))
        return;
    w->update = w->need_paint ? rect_union(w->update, add) : add;
    w->need_paint = true;
    w32_kick(w32);
    w->erase |= erase;
    struct rect area = w32_area(w);
    struct rect abs = {area.x + add.x, area.y + add.y, add.w, add.h};
    for (struct w32_window *c = w->child; c; c = c->sibling) {
        struct rect ca = w32_area(c);
        struct rect o = rect_intersect(abs, ca);
        if (!rect_empty(o) && c->visible) {
            struct rect local = {o.x - ca.x, o.y - ca.y, o.w, o.h};
            w32_invalidate(c, &local, true);
        }
    }
}

void w32_set_text(struct w32_window *w, const char *text)
{
    char *copy = w32_strdup(text ? text : "");
    if (!copy)
        return;
    w32_free(w->text);
    w->text = copy;
    if (w->wm)
        wm_set_title(w->wm, copy);
}

#define WS_EX_NOACTIVATE 0x08000000u

struct w32_window *w32_focus(void)
{
    struct w32_window *top = active;
    if (!top)
        return loose_focus && w32_win(loose_focus) ? loose_focus : NULL;
    return top->focus && w32_win(top->focus) ? top->focus : top;
}

void w32_set_focus(struct w32_window *w)
{
    struct w32_window *old = w32_focus();
    if (old == w)
        return;
    struct w32_window *top = w32_top(w);
    if (top)
        top->focus = w;
    loose_focus = active ? NULL : w;
    if (old)
        w32_send(old, WM_KILLFOCUS, (WPARAM)w, 0);
    if (w)
        w32_send(w, WM_SETFOCUS, (WPARAM)old, 0);
    if (top && top->wm && wm_focused() != top->wm)
        wm_focus(top->wm);
}

static struct w32_class *find_class(const char *name)
{
    if ((uintptr_t)name < 0x10000) {
        for (struct w32_class *c = classes; c; c = c->next)
            if (c->atom == (uint16_t)(uintptr_t)name)
                return c;
        return NULL;
    }
    for (struct w32_class *c = classes; c; c = c->next)
        if (!str_casecmp(c->name, name))
            return c;
    return NULL;
}

static struct w32_class *add_class(const char *name, WNDPROC proc, uint32_t style, HANDLE background, int class_extra,
                                   int window_extra, bool unicode, HANDLE instance)
{
    if (find_class(name)) {
        w32_set_error(1410);
        return NULL;
    }
    struct w32_class *c = w32_zalloc(sizeof(*c));
    if (!c)
        return NULL;
    str_copy(c->name, name, sizeof(c->name));
    c->proc = proc;
    c->style = style;
    c->background = background;
    c->class_extra = class_extra;
    c->window_extra = window_extra;
    c->unicode = unicode;
    c->instance = instance;
    c->atom = (uint16_t)(0xc000 + next_atom++);
    c->next = classes;
    classes = c;
    return c;
}

static void builtin_classes(void)
{
    static const struct {
        const char *name;
        enum control_kind kind;
        int background;
        WNDPROC proc;
    } list[] = {{"Button", CK_BUTTON, 16, w32_button_proc}, {"Static", CK_STATIC, 16, w32_static_proc},
                {"Edit", CK_EDIT, 6, w32_edit_proc}, {"msctls_progress32", CK_PROGRESS, 16, w32_progress_proc},
                {"RichEdit20W", CK_EDIT, 6, w32_richedit_proc}, {"RichEdit20A", CK_EDIT, 6, w32_richedit_proc},
                {"RICHEDIT50W", CK_EDIT, 6, w32_richedit_proc}, {"RICHEDIT60W", CK_EDIT, 6, w32_richedit_proc},
                {"RichEdit", CK_EDIT, 6, w32_richedit_proc}, {"ListBox", CK_LISTBOX, 6, w32_listbox_proc},
                {"ComboBox", CK_COMBOBOX, 6, w32_combobox_proc}, {"ComboLBox", CK_LISTBOX, 6, w32_listbox_proc},
                {"SysTabControl32", CK_TAB, 16, w32_tab_proc}, {"SysListView32", CK_LISTVIEW, 6, w32_listview_proc},
                {"SysTreeView32", CK_LISTVIEW, 6, w32_treeview_proc}, {"MDIClient", CK_NONE, 13, w32_mdiclient_proc}, {"ScrollBar", CK_NONE, 16, w32_scrollbar_proc},
                {"ToolbarWindow32", CK_TOOLBAR, 16, w32_toolbar_proc},
                {"msctls_statusbar32", CK_STATUS, 16, w32_status_proc},
                {"tooltips_class32", CK_NONE, 0, w32_tooltip_proc},
                {"ReBarWindow32", CK_NONE, 16, w32_rebar_proc}, {"SysHeader32", CK_NONE, 16, w32_header_proc}, {"ComboBoxEx32", CK_NONE, 6, w32_comboex_proc},
                {"SysDateTimePick32", CK_NONE, 6, w32_datetime_proc}};
    if (!find_class("#32770")) {
        struct w32_class *c = add_class("#32770", w32_dialog_proc, 8, (HANDLE)16, 0, 0, false, NULL);
        if (c)
            c->dialog = true;
    }
    for (size_t i = 0; i < ARRAY_SIZE(list); i++)
        if (!find_class(list[i].name)) {
            struct w32_class *c = add_class(list[i].name, list[i].proc, 8, (HANDLE)(intptr_t)list[i].background,
                                            0, 0, false, NULL);
            if (c)
                c->control = list[i].kind;
        }
}

typedef struct {
    UINT cbSize;
    UINT style;
    WNDPROC lpfnWndProc;
    int cbClsExtra;
    int cbWndExtra;
    HANDLE hInstance;
    HANDLE hIcon;
    HANDLE hCursor;
    HANDLE hbrBackground;
    const void *lpszMenuName;
    const void *lpszClassName;
    HANDLE hIconSm;
} WNDCLASSEX;

static uint16_t register_class(const WNDCLASSEX *wc, bool unicode)
{
    builtin_classes();
    char *name = NULL;
    char atom_name[16];
    if ((uintptr_t)wc->lpszClassName < 0x10000) {
        ksnprintf(atom_name, sizeof(atom_name), "#%u", (unsigned)(uintptr_t)wc->lpszClassName);
    } else if (unicode) {
        name = w32_narrow(wc->lpszClassName);
    }
    const char *n = name ? name : (uintptr_t)wc->lpszClassName < 0x10000 ? atom_name : wc->lpszClassName;
    struct w32_class *c = add_class(n, wc->lpfnWndProc, wc->style, wc->hbrBackground, wc->cbClsExtra, wc->cbWndExtra,
                                    unicode, wc->hInstance);
    w32_free(name);
    if (!c)
        return 0;
    c->icon = wc->hIcon;
    c->cursor = wc->hCursor;
    if ((uintptr_t)wc->lpszMenuName >= 0x10000)
        c->menu_name = unicode ? w32_narrow(wc->lpszMenuName) : w32_strdup(wc->lpszMenuName);
    else
        c->menu_ord = (uintptr_t)wc->lpszMenuName;
    return c->atom;
}

static uint16_t WINAPI RegisterClassExA(const WNDCLASSEX *wc)
{
    return register_class(wc, false);
}

static uint16_t WINAPI RegisterClassExW(const WNDCLASSEX *wc)
{
    return register_class(wc, true);
}

static uint16_t WINAPI RegisterClassA(const UINT *wc)
{
    WNDCLASSEX ex;
    memset(&ex, 0, sizeof(ex));
    ex.cbSize = sizeof(ex);
    memcpy(&ex.style, wc, 40);
    return register_class(&ex, false);
}

static uint16_t WINAPI RegisterClassW(const UINT *wc)
{
    WNDCLASSEX ex;
    memset(&ex, 0, sizeof(ex));
    ex.cbSize = sizeof(ex);
    memcpy(&ex.style, wc, 40);
    return register_class(&ex, true);
}

static BOOL WINAPI UnregisterClassA(LPCSTR name, HANDLE instance)
{
    UNUSED(instance);
    for (struct w32_class **link = &classes; *link; link = &(*link)->next)
        if (*link == find_class(name)) {
            *link = (*link)->next;
            return TRUE;
        }
    return FALSE;
}

static BOOL WINAPI UnregisterClassW(LPCWSTR name, HANDLE instance)
{
    if ((uintptr_t)name < 0x10000)
        return UnregisterClassA((LPCSTR)name, instance);
    char *n = w32_narrow(name);
    BOOL ok = UnregisterClassA(n, instance);
    w32_free(n);
    return ok;
}

static BOOL get_class_info(const char *name, WNDCLASSEX *out)
{
    builtin_classes();
    struct w32_class *c = find_class(name);
    if (!c) {
        w32_set_error(1411);
        return FALSE;
    }
    out->style = c->style;
    out->lpfnWndProc = c->proc;
    out->cbClsExtra = c->class_extra;
    out->cbWndExtra = c->window_extra;
    out->hInstance = c->instance;
    out->hIcon = c->icon;
    out->hCursor = c->cursor;
    out->hbrBackground = c->background;
    out->lpszMenuName = NULL;
    out->lpszClassName = name;
    return TRUE;
}

static BOOL WINAPI GetClassInfoExA(HANDLE inst, LPCSTR name, WNDCLASSEX *out)
{
    UNUSED(inst);
    return get_class_info(name, out);
}

static BOOL WINAPI GetClassInfoExW(HANDLE inst, LPCWSTR name, WNDCLASSEX *out)
{
    UNUSED(inst);
    char *n = (uintptr_t)name < 0x10000 ? NULL : w32_narrow(name);
    BOOL ok = get_class_info(n ? n : (const char *)name, out);
    w32_free(n);
    return ok;
}

static void link_child(struct w32_window *parent, struct w32_window *w)
{
    struct w32_window **link = &parent->child;
    while (*link) {
        if (*link == w)
            return;
        link = &(*link)->sibling;
    }
    w->sibling = NULL;
    *link = w;
}

static void unlink_child(struct w32_window *w)
{
    if (!w->parent)
        return;
    for (struct w32_window **link = &w->parent->child; *link; link = &(*link)->sibling)
        if (*link == w) {
            *link = w->sibling;
            w->sibling = NULL;
            return;
        }
}

static uint32_t mods_to_mk(void)
{
    return (key_mods & KEY_MOD_SHIFT ? MK_SHIFT : 0) | (key_mods & KEY_MOD_CTRL ? MK_CONTROL : 0) |
           (mouse_buttons & BUTTON_LEFT ? MK_LBUTTON : 0) | (mouse_buttons & BUTTON_RIGHT ? MK_RBUTTON : 0) |
           (mouse_buttons & 4 ? MK_MBUTTON : 0);
}

/* the pointer left w: controls always hear it, other windows when they asked with TrackMouseEvent */
static void frame_calc(struct w32_window *w);

static void mouse_left(struct w32_window *w, bool always)
{
    if (!w || !w32_win(w))
        return;
    if (always || w->control || track_leave == w)
        w32_post(w, WM_MOUSELEAVE, 0, 0);
    if (track_leave == w)
        track_leave = NULL;
    if (track_hover == w)
        track_hover = NULL;
}

typedef struct {
    void *lpCreateParams;
    HANDLE hInstance;
    HANDLE hMenu;
    HANDLE hwndParent;
    int cy, cx, y, x;
    LONG style;
    const void *lpszName;
    const void *lpszClass;
    DWORD dwExStyle;
} CREATESTRUCT;

static void apply_menu(struct w32_window *w);

static HANDLE class_menu(struct w32_class *c, HANDLE inst)
{
    if (!c->menu_name && !c->menu_ord)
        return NULL;
    typedef HANDLE WINAPI (*menu_fn)(HANDLE, LPCSTR);
    struct w32_image *u = w32_find_module("user32.dll");
    menu_fn load = u ? (menu_fn)w32_get_proc(u, "LoadMenuA", 0) : NULL;
    return load ? W32_CALL(menu_fn, load, inst ? inst : c->instance,
                           c->menu_name ? c->menu_name : (LPCSTR)c->menu_ord) : NULL;
}

static void send_size_move(struct w32_window *w);

static HANDLE create_window(DWORD ex, const char *class_name, const char *title, const void *raw_title,
                            const void *raw_class, DWORD style, int x, int y, int width, int height, HANDLE parent_h,
                            HANDLE menu, HANDLE instance, void *param, bool unicode)
{
    builtin_classes();
    struct w32_class *cls = find_class(class_name);
    if (!cls) {
        if (w32_logging_errors())
            klog("win32: no window class %s", class_name);
        w32_set_error(1407);
        return NULL;
    }
    bool message_only = parent_h == (HANDLE)(intptr_t)-3;
    if (message_only)
        style &= ~(DWORD)(WS_CHILD | WS_VISIBLE);
    struct w32_window *parent = parent_h && !message_only ? w32_win(parent_h) : NULL;
    if ((style & WS_CHILD) && !parent) {
        w32_set_error(1406);
        return NULL;
    }
    bool headless = !(style & WS_CHILD) && !message_only && !gui_active();
    if (headless && !w32_headless) {
        w32_set_error(1400);
        return NULL;
    }
    struct w32_window *w = w32_zalloc(sizeof(*w));
    if (!w)
        return NULL;
    w->magic = W32_WINDOW_MAGIC;
    w->cls = cls;
    w->proc = cls->proc;
    w->unicode = cls->unicode;
    w->style = style;
    w->exstyle = ex;
    w->enabled = !(style & WS_DISABLED);
    w->thread = w32_thread_id();
    w->control = cls->control;
    w->rich = cls->proc == w32_richedit_proc;
    w->text = w32_strdup(title ? title : "");
    w->extra = cls->window_extra > 0 ? w32_zalloc((size_t)cls->window_extra) : NULL;
    w->parent = parent;
    w->owner = (style & WS_CHILD) ? NULL : parent;
    w->next_all = windows;
    windows = w;

    if (style & WS_CHILD) {
        w->id = (intptr_t)menu;
        w->rect = (struct rect){x == W32_CW_USEDEFAULT ? 0 : x, y == W32_CW_USEDEFAULT ? 0 : y,
                                width == W32_CW_USEDEFAULT ? 100 : MAX(width, 0),
                                height == W32_CW_USEDEFAULT ? 30 : MAX(height, 0)};
        link_child(parent, w);
        w->font = parent->font;
        if (w->control == CK_COMBOBOX)
            w->rect.h = w32_combo_field_height(w);
    } else if (message_only || headless) {
        w->message_only = message_only;
        w->rect = (struct rect){0, 0, width == W32_CW_USEDEFAULT ? 0 : MAX(width, 0),
                                height == W32_CW_USEDEFAULT ? 0 : MAX(height, 0)};
    } else {
        struct rect work = wm_work_area(0);
        klog("win32: window %s style %08x ex %08x at %d,%d %dx%d", (uintptr_t)class_name < 0x10000 ? "#atom" : class_name,
             (unsigned)style, (unsigned)ex, x, y, width, height);
        bool caption = (style & WS_CAPTION) == WS_CAPTION || !(style & WS_POPUP);
        int cw = width == W32_CW_USEDEFAULT ? MIN(DEFAULT_W, work.w * 3 / 4) : width;
        int ch = height == W32_CW_USEDEFAULT ? MIN(DEFAULT_H, work.h * 3 / 4) : height;
        if (caption && height != W32_CW_USEDEFAULT)
            ch -= TITLE_HEIGHT;
        cw = MAX(cw, caption ? 120 : 1);
        ch = MAX(ch, caption ? 40 : 1);
        unsigned flags = WIN_HIDDEN | ((style & WS_THICKFRAME) ? WIN_RESIZABLE : 0);
        if (!caption)
            flags |= WIN_FULLSIZE | WIN_NOTITLE | WIN_NOSHADOW | WIN_BARE;
        if (ex & WS_EX_NOACTIVATE)
            flags |= WIN_NOACTIVATE;
        w->bridge = kzalloc(sizeof(*w->bridge));
        if (!w->bridge)
            return NULL;
        w->bridge->process = w32;
        w->bridge->win = w;
        w->wm = wm_open(w->text, ICON_APP, cw, ch, &bridge_ops, w->bridge, flags);
        if (!w->wm) {
            kfree(w->bridge);
            w->destroyed = true;
            return NULL;
        }
        w->wm->drop = bridge_drop;
        w->wm->app = app_of_process();
        if (caption)
            w->caption_due = hal_ticks_ms() + 500;
        if (x != W32_CW_USEDEFAULT && caption)
            move_into_work(w->wm, x, y);
        else if (x != W32_CW_USEDEFAULT)
            wm_move(w->wm, x, y);
        if (!caption && x != W32_CW_USEDEFAULT)
            cover_check(w->wm, x, y, cw, ch);
        struct rect cr = wm_client_rect(w->wm);
        w->rect = (struct rect){0, 0, cr.w, cr.h};
        w->menu = menu ? menu : class_menu(cls, instance);
    }

    share(w);
    /* the window procedure gets the strings in its own character set (a STATIC made by CreateWindowExW sees text) */
    const void *cs_title = raw_title, *cs_class = raw_class;
    WCHAR *wide_title = NULL, *wide_class = NULL;
    bool named_class = (uintptr_t)raw_class >= 0x10000;
    if (unicode && !w->unicode) {
        cs_title = raw_title ? title : NULL;
        cs_class = named_class ? class_name : raw_class;
    } else if (!unicode && w->unicode) {
        cs_title = wide_title = raw_title && title ? w32_widen(title) : NULL;
        if (named_class)
            cs_class = wide_class = w32_widen(class_name);
    }
    CREATESTRUCT cs = {param, instance, menu, parent_h, height, width, y, x, (LONG)style, cs_title, cs_class, ex};
    struct {
        CREATESTRUCT *cs;
        HANDLE after;
    } cbt = {&cs, NULL};
    bool created = !w32_call_hooks(WH_CBT, HCBT_CREATEWND, (WPARAM)(uintptr_t)w, (LPARAM)&cbt) &&
                   w32_send(w, WM_NCCREATE, 0, (LPARAM)&cs) && (frame_calc(w), true) &&
                   w32_send(w, WM_CREATE, 0, (LPARAM)&cs) != -1;
    w32_free(wide_title);
    w32_free(wide_class);
    if (!created) {
        extern BOOL WINAPI w32_destroy_window(HANDLE);
        w32_destroy_window(w);
        return NULL;
    }
    if (w->destroyed)
        return NULL;
    /* Windows tells an overlapped window its size when it is first shown (the program may not have its handle yet
       while it is being created); child, pop-up and already visible windows hear it now */
    w->need_size = !(style & (WS_CHILD | WS_POPUP | WS_VISIBLE));
    if (!w->need_size)
        send_size_move(w);
    if (w->menu)
        apply_menu(w);
    if (style & WS_VISIBLE) {
        w->visible = true;
        if (w->wm) {
            wm_show_passive(w->wm);
            if (!(w->exstyle & WS_EX_NOACTIVATE))
                wm_focus(w->wm);
        }
        w32_invalidate(w, NULL, true);
    }
    return w;
}

HANDLE w32_create_window(DWORD ex, const char *cls, const char *title, DWORD style, int x, int y, int w, int h,
                         HANDLE parent, HANDLE menu, HANDLE inst, void *param)
{
    return create_window(ex, cls, title, title, cls, style, x, y, w, h, parent, menu, inst, param, false);
}

static HANDLE WINAPI CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h,
                                     HANDLE parent, HANDLE menu, HANDLE inst, void *param)
{
    return create_window(ex, cls, title, title, cls, style, x, y, w, h, parent, menu, inst, param, false);
}

static HANDLE WINAPI CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR title, DWORD style, int x, int y, int w, int h,
                                     HANDLE parent, HANDLE menu, HANDLE inst, void *param)
{
    char *c = (uintptr_t)cls < 0x10000 ? NULL : w32_narrow(cls);
    char *t = title ? w32_narrow(title) : NULL;
    HANDLE r = create_window(ex, c ? c : (const char *)cls, t, title, cls, style, x, y, w, h, parent, menu, inst,
                             param, true);
    w32_free(c);
    w32_free(t);
    return r;
}

static void kill_timers(struct w32_window *w)
{
    for (int i = 0; timers && i < MAX_TIMERS; i++)
        if (timers[i].used && timers[i].win == w)
            timers[i].used = false;
}

static void destroy_tree(struct w32_window *w)
{
    w32_send(w, WM_DESTROY, 0, 0);
    while (w->child) {
        struct w32_window *c = w->child;
        w->child = c->sibling;
        destroy_tree(c);
    }
    w32_send(w, WM_NCDESTROY, 0, 0);
    kill_timers(w);
    unshare(w);
    w->destroyed = true;
    w->visible = false;
    if (capture == w)
        capture = NULL;
    if (hover == w)
        hover = NULL;
    if (track_leave == w)
        track_leave = NULL;
    if (track_hover == w)
        track_hover = NULL;
    if (active == w)
        active = NULL;
    for (struct w32_window *it = windows; it; it = it->next_all)
        if (it->focus == w)
            it->focus = NULL;
}

BOOL WINAPI w32_destroy_window(HANDLE h)
{
    struct w32_window *w = h;
    bool known = false;
    for (struct w32_window *it = windows; it; it = it->next_all)
        known |= it == w;
    if (!known || w->magic != W32_WINDOW_MAGIC || w->destroyed) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (w32_call_hooks(WH_CBT, HCBT_DESTROYWND, (WPARAM)(uintptr_t)w, 0))
        return FALSE;
    for (struct w32_window *it = windows; it; it = it->next_all)
        if (it->owner == w && !it->destroyed)
            w32_destroy_window(it);
    struct rect area = w32_area(w);
    struct w32_window *parent = is_child(w) ? w->parent : NULL;
    unlink_child(w);
    destroy_tree(w);
    if (w->wm) {
        struct window *wm = w->wm;
        w->wm = NULL;
        w->bridge->win = NULL;
        wm_destroy(wm);
    }
    kfree(w->bar);
    w->bar = NULL;
    if (parent) {
        struct rect pa = w32_area(parent);
        struct rect local = {area.x - pa.x, area.y - pa.y, area.w, area.h};
        w32_invalidate(parent, &local, true);
    }
    return TRUE;
}

static BOOL WINAPI DestroyWindow(HANDLE h)
{
    return w32_destroy_window(h);
}

static void send_size_move(struct w32_window *w)
{
    w->need_size = false;
    frame_calc(w);
    WPARAM how = w->wm && (w->wm->flags & WIN_MAXIMIZED) ? 2 /* SIZE_MAXIMIZED */ : 0;
    w32_send(w, WM_SIZE, how, (LPARAM)((uint32_t)w->rect.w | (uint32_t)w->rect.h << 16));
    w32_send(w, WM_MOVE, 0, (LPARAM)((uint32_t)(uint16_t)w->rect.x | (uint32_t)(uint16_t)w->rect.y << 16));
}

static void show(struct w32_window *w, int cmd)
{
    bool visible = cmd != SW_HIDE;
    if (w->wm) {
        if (!visible) {
            wm_hide(w->wm);
        } else if (cmd == SW_MINIMIZE || cmd == SW_SHOWMINIMIZED || cmd == SW_SHOWMINNOACTIVE ||
                   cmd == SW_FORCEMINIMIZE) {
            wm_show(w->wm);
            wm_minimize(w->wm);
        } else {
            wm_show_passive(w->wm);
            if (cmd == SW_SHOWMAXIMIZED && !(w->wm->flags & WIN_MAXIMIZED))
                wm_toggle_maximize(w->wm);
            if (cmd != SW_SHOWNOACTIVATE && cmd != SW_SHOWNA && !(w->exstyle & WS_EX_NOACTIVATE))
                wm_focus(w->wm);
        }
    }
    if (visible == w->visible)
        return;
    w->visible = visible;
    w32_send(w, WM_SHOWWINDOW, visible, 0);
    if (visible && w->need_size && !w->destroyed)
        send_size_move(w);
    if (visible) {
        w32_invalidate(w, NULL, true);
    } else if (is_child(w)) {
        struct rect pa = w32_area(w->parent), a = w32_area(w);
        struct rect local = {a.x - pa.x, a.y - pa.y, a.w, a.h};
        w32_invalidate(w->parent, &local, true);
    }
}

static BOOL WINAPI ShowWindow(HANDLE h, int cmd)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    bool was = w->visible;
    show(w, cmd);
    return was;
}

static BOOL WINAPI UpdateWindow(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    if (w && w->need_paint && shown(w))
        w32_send(w, WM_PAINT, 0, 0);
    return w != NULL;
}

static BOOL WINAPI IsWindow(HANDLE h)
{
    return w32_win(h) != NULL || foreign(h) != NULL;
}

static BOOL WINAPI IsWindowVisible(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    const struct shared_window *s = w ? NULL : foreign(h);
    if (s)
        return !s->wm || !(s->wm->flags & WIN_HIDDEN);
    return w && shown(w);
}

static BOOL WINAPI IsWindowEnabled(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    return w && w->enabled;
}

static BOOL WINAPI EnableWindow(HANDLE h, BOOL enable)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    bool was_disabled = !w->enabled;
    if (w->enabled != !!enable) {
        w->enabled = enable;
        w32_send(w, WM_ENABLE, enable, 0);
        w32_invalidate(w, NULL, true);
    }
    return was_disabled;
}

static struct window *wm_of(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    const struct shared_window *s = w ? NULL : foreign(h);
    return w ? w->wm : s ? s->wm : NULL;
}

static BOOL WINAPI IsIconic(HANDLE h)
{
    struct window *wm = wm_of(h);
    return wm && (wm->flags & WIN_MINIMIZED);
}

static BOOL WINAPI IsZoomed(HANDLE h)
{
    struct window *wm = wm_of(h);
    return wm && (wm->flags & WIN_MAXIMIZED);
}

static void to_rect(RECT *out, struct rect r)
{
    *out = (RECT){r.x, r.y, r.x + r.w, r.y + r.h};
}

static struct rect from_rect(const RECT *r)
{
    return (struct rect){r->left, r->top, r->right - r->left, r->bottom - r->top};
}

static BOOL WINAPI GetClientRect(HANDLE h, RECT *out)
{
    struct w32_window *w = w32_win(h);
    const struct shared_window *s = w || !out ? NULL : foreign(h);
    if (s) {
        struct rect r = foreign_client(s);
        to_rect(out, (struct rect){0, 0, r.w, r.h});
        return TRUE;
    }
    if (!w || !out)
        return FALSE;
    to_rect(out, (struct rect){0, 0, w->rect.w, w->rect.h});
    return TRUE;
}

static struct rect screen_rect(struct w32_window *w)
{
    struct w32_window *top = w32_top(w);
    if (!top->wm)
        return w32_area(w);
    struct rect cr = wm_client_rect(top->wm), a = w32_area(w);
    if (w == top)
        return top->wm->frame;
    return (struct rect){cr.x + a.x, cr.y + a.y, a.w, a.h};
}

static BOOL WINAPI GetWindowRect(HANDLE h, RECT *out)
{
    struct w32_window *w = w32_win(h);
    const struct shared_window *s = w || !out ? NULL : foreign(h);
    if (s) {
        to_rect(out, foreign_client(s));
        return TRUE;
    }
    if (!w || !out)
        return FALSE;
    to_rect(out, screen_rect(w));
    return TRUE;
}

static void client_origin(struct w32_window *w, int *x, int *y)
{
    struct w32_window *top = w32_top(w);
    struct rect a = w32_area(w);
    struct rect cr = top->wm ? wm_client_rect(top->wm) : (struct rect){0, 0, 0, 0};
    *x = cr.x + a.x;
    *y = cr.y + a.y;
}

void w32_client_origin(struct w32_window *w, int *x, int *y)
{
    client_origin(w, x, y);
}

static BOOL WINAPI ClientToScreen(HANDLE h, POINT *p)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    int x, y;
    client_origin(w, &x, &y);
    p->x += x;
    p->y += y;
    return TRUE;
}

static BOOL WINAPI ScreenToClient(HANDLE h, POINT *p)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    int x, y;
    client_origin(w, &x, &y);
    p->x -= x;
    p->y -= y;
    return TRUE;
}

static int WINAPI MapWindowPoints(HANDLE from, HANDLE to, POINT *points, UINT count)
{
    int fx = 0, fy = 0, tx = 0, ty = 0;
    struct w32_window *f = w32_win(from), *t = w32_win(to);
    if (f)
        client_origin(f, &fx, &fy);
    if (t)
        client_origin(t, &tx, &ty);
    for (UINT i = 0; i < count; i++) {
        points[i].x += fx - tx;
        points[i].y += fy - ty;
    }
    return (int)((uint32_t)(uint16_t)(fx - tx) | (uint32_t)(uint16_t)(fy - ty) << 16);
}

static BOOL WINAPI AdjustWindowRectEx(RECT *r, DWORD style, BOOL menu, DWORD ex)
{
    UNUSED(menu);
    UNUSED(ex);
    if ((style & WS_CAPTION) == WS_CAPTION || !(style & (WS_POPUP | WS_CHILD)))
        r->top -= TITLE_HEIGHT;
    return TRUE;
}

static BOOL WINAPI AdjustWindowRect(RECT *r, DWORD style, BOOL menu)
{
    return AdjustWindowRectEx(r, style, menu, 0);
}

/* WM_NCCALCSIZE: a titled top-level window whose program keeps the title band for itself (its client area
   starts at the top of the window) gets a full-size window manager window, the window controls over its top
   left corner */
static void frame_calc(struct w32_window *w)
{
    if (!w->wm || is_child(w) || (w->wm->flags & WIN_BARE) || w->destroyed)
        return;
    struct rect f = w->wm->frame;
    struct {
        HANDLE hwnd, after;
        int x, y, cx, cy;
        UINT flags;
    } pos = {w, NULL, f.x, f.y, f.w, f.h, 0x20};
    struct {
        RECT r[3];
        void *pos;
    } p = {{{f.x, f.y, f.x + f.w, f.y + f.h},
            {f.x, f.y, f.x + f.w, f.y + f.h},
            {f.x, f.y, f.x + f.w, f.y + f.h}},
           &pos};
    w32_send(w, WM_NCCALCSIZE, TRUE, (LPARAM)&p);
    bool own = p.r[0].top < f.y + TITLE_HEIGHT / 2;
    if (own == w->own_frame)
        return;
    w->own_frame = own;
    /* a whole title bar of its own has its own buttons: they take the place of the window controls */
    if (own)
        w->wm->flags |= WIN_OWNCONTROLS;
    else
        w->wm->flags &= ~WIN_OWNCONTROLS;
    w->caption = (struct rect){0, 0, 0, 0};
    w->caption_due = own ? 0 : hal_ticks_ms() + 200;
    w->caption_tries = 0;
    wm_set_fullsize(w->wm, own);
    struct rect cr = wm_client_rect(w->wm);
    w->rect = (struct rect){0, 0, cr.w, cr.h};
}

static void send_pos_changed(struct w32_window *w, bool move, bool size)
{
    struct rect r = screen_rect(w);
    struct {
        HANDLE hwnd, after;
        int x, y, cx, cy;
        UINT flags;
    } pos = {w, NULL, r.x, r.y, r.w, r.h, 0x4 | 0x10 | (move ? 0 : 0x2) | (size ? 0 : 0x1)};
    w32_send(w, WM_WINDOWPOSCHANGED, 0, (LPARAM)&pos);
}

static void move_window(struct w32_window *w, int x, int y, int width, int height, bool move, bool size)
{
    if (size && w->cls && w->cls->proc == w32_rebar_proc && w32_rebar_height(w) >= 0)
        height = w32_rebar_height(w);
    if (size && w->cls && w->cls->proc == w32_comboex_proc && w32_comboex_height(w) >= 0)
        height = w32_comboex_height(w);
    if (w->wm) {
        bool bare = w->wm->flags & WIN_BARE;
        if (move && bare)
            wm_move(w->wm, x, y);
        else if (move)
            move_into_work(w->wm, x, y);
        if (bare && (move || size)) {
            struct rect f = w->wm->frame;
            cover_check(w->wm, move ? x : f.x, move ? y : f.y, size ? width : f.w, size ? height : f.h);
        }
        if (size && !bare)
            frame_calc(w);
        if (size && !(w->wm->flags & WIN_FULLSCREEN && bare)) {
            int ch = height - (w->wm->flags & WIN_FULLSIZE ? 0 : TITLE_HEIGHT);
            wm_resize_client(w->wm, MAX(width, bare ? 1 : 120), MAX(ch, bare ? 1 : 40));
            struct rect cr = wm_client_rect(w->wm);
            w->rect.w = cr.w;
            w->rect.h = cr.h;
        }
    } else {
        struct rect old = w32_area(w);
        if (move) {
            w->rect.x = x;
            w->rect.y = y;
        }
        if (size) {
            w->rect.w = MAX(width, 0);
            w->rect.h = w->control == CK_COMBOBOX ? w32_combo_field_height(w) : MAX(height, 0);
        }
        if (w->parent) {
            struct rect pa = w32_area(w->parent);
            struct rect local = {old.x - pa.x, old.y - pa.y, old.w, old.h};
            w32_invalidate(w->parent, &local, true);
        }
    }
    share(w);
    send_pos_changed(w, move, size);
    if (size)
        w32_send(w, WM_SIZE, 0, (LPARAM)((uint32_t)w->rect.w | (uint32_t)w->rect.h << 16));
    if (move)
        w32_send(w, WM_MOVE, 0, (LPARAM)((uint32_t)(uint16_t)x | (uint32_t)(uint16_t)y << 16));
    w32_invalidate(w, NULL, true);
}

typedef struct {
    BYTE op, flags, alpha, format;
} BLENDFUNCTION;

/* Layered windows (menus, bubbles with soft shadows) hand over a whole premultiplied-alpha picture; the window takes
   its position and size from it and is composited by its alpha. */
static BOOL WINAPI UpdateLayeredWindow(HANDLE h, HANDLE dst, const POINT *pos, const SIZE *size, HANDLE src,
                                       const POINT *src_pos, COLORREF key, const BLENDFUNCTION *blend, DWORD flags)
{
    UNUSED(dst);
    struct w32_window *w = w32_win(h);
    if (!w || is_child(w))
        return FALSE;
    if (!w->wm)
        return TRUE;
    struct rect r = screen_rect(w);
    if ((pos && (pos->x != r.x || pos->y != r.y)) || (size && (size->cx != r.w || size->cy != r.h)))
        move_window(w, pos ? pos->x : r.x, pos ? pos->y : r.y, size ? size->cx : r.w, size ? size->cy : r.h, pos != NULL,
                    size != NULL);
    int ox, oy;
    struct canvas *from = src ? w32_dc_canvas(src, &ox, &oy) : NULL;
    if (!from)
        return TRUE;
    struct canvas *to = &w->wm->surface;
    struct rect cr = wm_client_rect(w->wm);
    int sx = ox + (src_pos ? src_pos->x : 0), sy = oy + (src_pos ? src_pos->y : 0);
    bool alpha = (flags & 2) && blend && (blend->format & 1);
    unsigned constant = flags & 2 && blend ? blend->alpha : 255;
    uint32_t transparent = w32_rgb(key) & 0xffffff;
    for (int y = 0; y < MIN(cr.h, to->h); y++) {
        int fy = sy + y;
        uint32_t *d = to->px + (size_t)y * to->stride;
        for (int x = 0; x < MIN(cr.w, to->w); x++) {
            int fx = sx + x;
            uint32_t p = fy >= 0 && fy < from->h && fx >= 0 && fx < from->w ? from->px[(size_t)fy * from->stride + fx] : 0;
            unsigned a = alpha ? p >> 24 : 255;
            if ((flags & 1) && (p & 0xffffff) == transparent)
                a = 0;
            if (alpha && a && a < 255)
                p = RGB(MIN(255u, ((p >> 16) & 0xff) * 255 / a), MIN(255u, ((p >> 8) & 0xff) * 255 / a),
                        MIN(255u, (p & 0xff) * 255 / a));
            a = a * constant / 255;
            d[x] = (p & 0xffffff) | a << 24;
        }
    }
    w->wm->flags |= WIN_TRANSLUCENT;
    wm_damage_client(w->wm, (struct rect){0, 0, cr.w, cr.h});
    return TRUE;
}

static BOOL WINAPI MoveWindow(HANDLE h, int x, int y, int width, int height, BOOL repaint)
{
    UNUSED(repaint);
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    move_window(w, x, y, width, height, true, true);
    return TRUE;
}

static BOOL WINAPI SetWindowPos(HANDLE h, HANDLE after, int x, int y, int cx, int cy, UINT flags)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    struct w32_window *top = w32_top(w);
    if (!(flags & 0x4) && top && top->wm && (after == (HANDLE)-1 || after == (HANDLE)-2))
        wm_set_pinned(top->wm, after == (HANDLE)-1);
    bool move = !(flags & 0x2), size = !(flags & 0x1);
    if (move || size) {
        struct rect r = screen_rect(w);
        if (!move && w->wm) {
            x = r.x;
            y = r.y;
        }
        move_window(w, x, y, cx, cy, move, size);
    }
    if (flags & 0x20) /* SWP_FRAMECHANGED */
        frame_calc(w);
    if (flags & 0x40)
        show(w, flags & 0x10 ? SW_SHOWNA : 5);
    if (flags & 0x80)
        show(w, SW_HIDE);
    return TRUE;
}

static BOOL WINAPI BringWindowToTop(HANDLE h)
{
    struct w32_window *w = w32_top(w32_win(h));
    if (w && w->wm)
        wm_focus(w->wm);
    return w != NULL;
}

static BOOL WINAPI SetForegroundWindow(HANDLE h)
{
    return BringWindowToTop(h);
}

static HANDLE WINAPI GetForegroundWindow(void)
{
    return active;
}

static HANDLE WINAPI SetActiveWindow(HANDLE h)
{
    HANDLE old = active;
    BringWindowToTop(h);
    return old;
}

static HANDLE WINAPI GetParent(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    return w ? (is_child(w) ? w->parent : w->owner) : NULL;
}

static HANDLE WINAPI SetParent(HANDLE h, HANDLE parent_h)
{
    struct w32_window *w = w32_win(h), *p = w32_win(parent_h);
    if (!w || !p || !is_child(w))
        return NULL;
    for (struct w32_window *a = p; a; a = a->parent)
        if (a == w) {
            w32_set_error(ERROR_INVALID_PARAMETER);
            return NULL;
        }
    HANDLE old = w->parent;
    unlink_child(w);
    w->parent = p;
    link_child(p, w);
    w32_invalidate(p, NULL, true);
    return old;
}

static HANDLE WINAPI GetDlgItem(HANDLE h, int id)
{
    struct w32_window *w = w32_win(h);
    for (struct w32_window *c = w ? w->child : NULL; c; c = c->sibling)
        if (c->id == id)
            return c;
    return NULL;
}

static int WINAPI GetDlgCtrlID(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    return w ? (int)w->id : 0;
}

static HANDLE WINAPI GetWindow(HANDLE h, UINT cmd)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return NULL;
    struct w32_window *first = is_child(w) ? w->parent->child : NULL, *c = first;
    switch (cmd) {
    case 0: return first;
    case 1:
        while (c && c->sibling)
            c = c->sibling;
        return c;
    case 2: return w->sibling;
    case 3:
        while (c && c->sibling != w)
            c = c->sibling;
        return c;
    case 4: return w->owner;
    case 5: return w->child;
    default: return NULL;
    }
}

static HANDLE WINAPI GetTopWindow(HANDLE h)
{
    if (h)
        return GetWindow(h, 5);
    if (active)
        return active;
    for (struct w32_window *w = windows; w; w = w->next_all)
        if (!w->destroyed && !is_child(w) && w->visible)
            return w;
    return NULL;
}

static HANDLE WINAPI GetDesktopWindow(void)
{
    return (HANDLE)(uintptr_t)0x10010;
}

static BOOL WINAPI EnumChildWindows(HANDLE parent, void *fn, LPARAM lp)
{
    struct w32_window *p = w32_win(parent);
    typedef BOOL WINAPI (*enum_fn)(HANDLE, LPARAM);
    for (struct w32_window *c = p ? p->child : NULL; c; c = c->sibling)
        if (!W32_CALL(enum_fn, fn, c, lp))
            break;
    return TRUE;
}

static BOOL WINAPI EnumWindows(void *fn, LPARAM lp)
{
    typedef BOOL WINAPI (*enum_fn)(HANDLE, LPARAM);
    for (struct w32_window *w = windows; w; w = w->next_all)
        if (!w->destroyed && !is_child(w) && !W32_CALL(enum_fn, fn, w, lp))
            break;
    return TRUE;
}

static HANDLE find_window(const char *cls, const char *title)
{
    for (struct w32_window *w = windows; w; w = w->next_all) {
        if (w->destroyed || is_child(w))
            continue;
        if (cls && (uintptr_t)cls >= 0x10000 && str_casecmp(w->cls->name, cls))
            continue;
        if (title && strcmp(w->text, title))
            continue;
        return w;
    }
    return NULL;
}

static HANDLE WINAPI FindWindowA(LPCSTR cls, LPCSTR title)
{
    return find_window(cls, title);
}

static HANDLE WINAPI FindWindowW(LPCWSTR cls, LPCWSTR title)
{
    char *c = cls && (uintptr_t)cls >= 0x10000 ? w32_narrow(cls) : NULL;
    char *t = title ? w32_narrow(title) : NULL;
    HANDLE r = find_window(c, t);
    w32_free(c);
    w32_free(t);
    return r;
}

static int text_length(struct w32_window *w, bool unicode)
{
    w = w32_text_owner(w);
    if (!unicode)
        return (int)strlen(w->text);
    WCHAR *wide = w32_widen(w->text);
    int n = wide ? (int)w32_wcslen(wide) : 0;
    w32_free(wide);
    return n;
}

static int copy_text(struct w32_window *w, void *out, int cap, bool unicode)
{
    w = w32_text_owner(w);
    if (cap <= 0 || !out)
        return 0;
    if (!unicode) {
        str_copy(out, w->text, (size_t)cap);
        return (int)strlen(out);
    }
    size_t n = w32_cp_to_wide(w->text, (int)strlen(w->text), out, (size_t)cap - 1, 65001);
    n = MIN(n, (size_t)cap - 1);
    ((WCHAR *)out)[n] = 0;
    return (int)n;
}

static LRESULT text_message(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp, bool unicode)
{
    if (msg == WM_SETTEXT) {
        if (unicode) {
            char *n = lp ? w32_narrow((LPCWSTR)lp) : NULL;
            w32_set_text(w, n ? n : "");
            w32_free(n);
        } else {
            w32_set_text(w, (const char *)lp);
        }
        if (is_child(w))
            w32_invalidate(w, NULL, true);
        return TRUE;
    }
    if (msg == WM_GETTEXT)
        return copy_text(w, (void *)lp, (int)wp, unicode);
    return text_length(w, unicode);
}

static void system_menu(struct w32_window *w, int x, int y);
enum { HT_CAPTION = 2, HT_MIN = 8, HT_MAX = 9, HT_LEFT = 10, HT_BOTTOMRIGHT = 17, HT_CLOSEBOX = 20 };

/* the left button on the parts of a title bar a program draws itself (what WM_NCHITTEST said is there) */
static LRESULT nc_button(struct w32_window *w, UINT msg, int hit)
{
    /* HTLEFT, HTRIGHT, HTTOP, HTTOPLEFT, HTTOPRIGHT, HTBOTTOM, HTBOTTOMLEFT, HTBOTTOMRIGHT as window manager
     * edges */
    static const uint8_t edges[] = {4, 1, 8, 12, 9, 2, 6, 3};
    w = w32_top(w);
    if (!w || !w->wm)
        return 0;
    bool max = w->wm->flags & WIN_MAXIMIZED;
    if (msg == WM_NCLBUTTONDBLCLK && hit == HT_CAPTION && (w->style & WS_MAXIMIZEBOX))
        w32_send(w, WM_SYSCOMMAND, max ? SC_RESTORE : SC_MAXIMIZE, 0);
    else if (msg == WM_NCLBUTTONDOWN && hit == HT_CAPTION)
        wm_begin_move(w->wm);
    else if (msg == WM_NCLBUTTONDOWN && hit >= HT_LEFT && hit <= HT_BOTTOMRIGHT)
        wm_begin_resize(w->wm, edges[hit - HT_LEFT]);
    else if (msg == WM_NCLBUTTONDOWN)
        w->nc_press = (int8_t)(hit == HT_MIN || hit == HT_MAX || hit == HT_CLOSEBOX ? hit : 0);
    else if (msg == WM_NCLBUTTONUP && hit && hit == w->nc_press) {
        w->nc_press = 0;
        w32_send(w, WM_SYSCOMMAND,
                 hit == HT_MIN        ? SC_MINIMIZE
                 : hit == HT_CLOSEBOX ? SC_CLOSE
                 : max                ? SC_RESTORE
                                      : SC_MAXIMIZE,
                 0);
    }
    return 0;
}

static LRESULT def_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp, bool unicode)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return 0;
    switch (msg) {
    case WM_NCCREATE: {
        const CREATESTRUCT *cs = (const CREATESTRUCT *)lp;
        if (cs && cs->lpszName && (uintptr_t)cs->lpszName >= 0x10000)
            text_message(w, WM_SETTEXT, 0, (LPARAM)cs->lpszName, unicode);
        return TRUE;
    }
    case WM_CLOSE: w32_destroy_window(w); return 0;
    case WM_PAINT: {
        extern HANDLE WINAPI w32_begin_paint(HANDLE, PAINTSTRUCT *);
        extern BOOL WINAPI w32_end_paint(HANDLE, const PAINTSTRUCT *);
        PAINTSTRUCT ps;
        w32_begin_paint(w, &ps);
        w32_end_paint(w, &ps);
        return 0;
    }
    case WM_ERASEBKGND: {
        HANDLE brush = w->cls->background;
        if (!brush)
            return 0;
        RECT r = {0, 0, w->rect.w, w->rect.h};
        w32_fill_brush((HANDLE)wp, &r, brush);
        return 1;
    }
    case WM_SETTEXT:
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH: return text_message(w, msg, wp, lp, unicode);
    case WM_SETFONT:
        w->font = (HANDLE)wp;
        if (lp)
            w32_invalidate(w, NULL, true);
        return 0;
    case WM_GETFONT: return (LRESULT)w->font;
    case WM_NCHITTEST: return 1;
    case WM_NCCALCSIZE: {
        RECT *r =
            (RECT *)lp; /* NCCALCSIZE_PARAMS starts with the proposed window rectangle, as does a RECT */
        struct w32_window *top = w32_top(w);
        if (r && top == w && w->wm && !(w->wm->flags & WIN_BARE))
            r->top += TITLE_HEIGHT;
        return 0;
    }
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONUP:
    case WM_NCLBUTTONDBLCLK:
        return nc_button(w, msg, (int)wp);
    case WM_MOUSEACTIVATE: return 1;
    case WM_RBUTTONUP: {
        int sx, sy;
        client_origin(w, &sx, &sy);
        int x = (short)(lp & 0xffff) + sx, y = (short)(lp >> 16 & 0xffff) + sy;
        w32_send(w, WM_CONTEXTMENU, (WPARAM)w, (LPARAM)((uint32_t)(uint16_t)x | (uint32_t)(uint16_t)y << 16));
        return 0;
    }
    case WM_KEYUP:
        if (wp == 0x5d)
            w32_send(w, WM_CONTEXTMENU, (WPARAM)w, (LPARAM)-1);
        return 0;
    case WM_CONTEXTMENU: return is_child(w) && w->parent ? w32_send(w->parent, WM_CONTEXTMENU, wp, lp) : 0;
    case WM_SYSCOMMAND:
        switch (wp & 0xfff0) {
        case SC_CLOSE: w32_post(w, WM_CLOSE, 0, 0); break;
        case SC_MINIMIZE: show(w, SW_MINIMIZE); break;
        case SC_MAXIMIZE: show(w, SW_SHOWMAXIMIZED); break;
        case SC_RESTORE:
            if (w->wm && (w->wm->flags & WIN_MAXIMIZED))
                wm_toggle_maximize(w->wm);
            else
                show(w, SW_SHOWNORMAL);
            break;
        }
        return 0;
    case WM_NCRBUTTONUP:
        if (wp == 2)
            system_menu(w, (int16_t)(lp & 0xffff), (int16_t)((uint32_t)lp >> 16));
        return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORDLG: return (LRESULT)w32_syscolor_brush(15);
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: return (LRESULT)w32_syscolor_brush(5);
    default: return 0;
    }
}

static LRESULT WINAPI DefWindowProcA(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    return def_proc(h, msg, wp, lp, false);
}

static LRESULT WINAPI DefWindowProcW(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    return def_proc(h, msg, wp, lp, true);
}

static LRESULT WINAPI CallWindowProcA(WNDPROC proc, HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    return proc ? W32_CALL(WNDPROC, proc, h, msg, wp, lp) : 0;
}

/* comctl32 window subclassing: the newest subclass runs first, DefSubclassProc passes to the next one. */
#define MAX_SUBCLASSES 8

typedef LRESULT(WINAPI *SUBCLASSPROC)(HANDLE, UINT, WPARAM, LPARAM, uintptr_t, uintptr_t);

struct subclasses {
    WNDPROC original;
    int count, level;
    struct {
        SUBCLASSPROC proc;
        uintptr_t id, data;
    } entry[MAX_SUBCLASSES];
};

static LRESULT subclass_chain(struct w32_window *w, int i, UINT msg, WPARAM wp, LPARAM lp)
{
    struct subclasses *s = w->subs;
    if (i >= s->count)
        return s->original ? W32_CALL(WNDPROC, s->original, w, msg, wp, lp) : 0;
    s->level = i + 1;
    int at = s->count - 1 - i;
    return W32_CALL(SUBCLASSPROC, s->entry[at].proc, w, msg, wp, lp, s->entry[at].id, s->entry[at].data);
}

static LRESULT WINAPI subclass_thunk(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct w32_window *w = w32_win(h);
    if (!w || !w->subs)
        return 0;
    int saved = w->subs->level;
    LRESULT r = subclass_chain(w, 0, msg, wp, lp);
    if (w->subs)
        w->subs->level = saved;
    return r;
}

static LRESULT WINAPI DefSubclassProc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return 0;
    if (!w->subs)
        return w->proc ? W32_CALL(WNDPROC, w->proc, h, msg, wp, lp) : 0;
    int saved = w->subs->level;
    LRESULT r = subclass_chain(w, saved, msg, wp, lp);
    w->subs->level = saved;
    return r;
}

static BOOL WINAPI SetWindowSubclass(HANDLE h, SUBCLASSPROC proc, uintptr_t id, uintptr_t data)
{
    struct w32_window *w = w32_win(h);
    if (!w || !proc)
        return FALSE;
    if (!w->subs) {
        w->subs = w32_zalloc(sizeof(*w->subs));
        if (!w->subs)
            return FALSE;
        w->subs->original = w->proc;
        w->proc = subclass_thunk;
    }
    struct subclasses *s = w->subs;
    for (int i = 0; i < s->count; i++)
        if (s->entry[i].proc == proc && s->entry[i].id == id) {
            s->entry[i].data = data;
            return TRUE;
        }
    if (s->count >= MAX_SUBCLASSES)
        return FALSE;
    s->entry[s->count].proc = proc;
    s->entry[s->count].id = id;
    s->entry[s->count].data = data;
    s->count++;
    return TRUE;
}

static BOOL WINAPI GetWindowSubclass(HANDLE h, SUBCLASSPROC proc, uintptr_t id, uintptr_t *data)
{
    struct w32_window *w = w32_win(h);
    for (int i = 0; w && w->subs && i < w->subs->count; i++)
        if (w->subs->entry[i].proc == proc && w->subs->entry[i].id == id) {
            if (data)
                *data = w->subs->entry[i].data;
            return TRUE;
        }
    return FALSE;
}

static BOOL WINAPI RemoveWindowSubclass(HANDLE h, SUBCLASSPROC proc, uintptr_t id)
{
    struct w32_window *w = w32_win(h);
    if (!w || !w->subs)
        return FALSE;
    struct subclasses *s = w->subs;
    for (int i = 0; i < s->count; i++)
        if (s->entry[i].proc == proc && s->entry[i].id == id) {
            memmove(&s->entry[i], &s->entry[i + 1], (size_t)(s->count - i - 1) * sizeof(s->entry[0]));
            s->count--;
            if (s->level > i)
                s->level--;
            return TRUE;
        }
    return FALSE;
}

/* for the built-in classes: text arrives the way the window takes it, wide once a W procedure subclassed it */
LRESULT WINAPI w32_def_window_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct w32_window *w = w32_win(h);
    if ((msg == 0x317 || msg == 0x318) && w && w->cls && wp &&
        (w->cls->control || w->cls->proc == w32_rebar_proc)) {
        w32_ctl_print(w, (HANDLE)wp);
        return 0;
    }
    return def_proc(h, msg, wp, lp, w && w->unicode);
}

W32_STATE bool w32_caller_wide;

static LRESULT send_as(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp, bool unicode);

/* the built-in controls see through w32_caller_wide whether the sender used the W API, for structures with text */
static LRESULT send_converted(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp, bool unicode)
{
    bool saved = w32_caller_wide;
    w32_caller_wide = unicode;
    LRESULT r = send_as(w, msg, wp, lp, unicode);
    w32_caller_wide = saved;
    return r;
}

static LRESULT send_as(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp, bool unicode)
{
    if (!w)
        return 0;
    if (w->unicode == unicode)
        return w32_send(w, msg, wp, lp);
    int kind = w32_string_message(w, msg);
    if (kind == 1 && lp) {
        void *conv = unicode ? (void *)w32_narrow((LPCWSTR)lp) : (void *)w32_widen((LPCSTR)lp);
        LRESULT r = w32_send(w, msg, wp, (LPARAM)conv);
        w32_free(conv);
        return r;
    }
    if (kind == 2 && lp) {
        LRESULT len = w32_send(w, msg == 0x189 ? 0x18a : 0x149, wp, 0);
        if (len < 0)
            return len;
        void *tmp = w32_zalloc(((size_t)len + 1) * 4);
        if (!tmp)
            return -1;
        w32_send(w, msg, wp, (LPARAM)tmp);
        LRESULT n;
        if (unicode) {
            n = (LRESULT)w32_cp_to_wide(tmp, (int)strlen(tmp), (WCHAR *)lp, (size_t)len * 2 + 1, 65001);
            ((WCHAR *)lp)[n] = 0;
        } else {
            char *nar = w32_narrow(tmp);
            n = nar ? (LRESULT)strlen(nar) : 0;
            memcpy((char *)lp, nar ? nar : "", (size_t)n + 1);
            w32_free(nar);
        }
        w32_free(tmp);
        return n;
    }
    if (msg != WM_SETTEXT && msg != WM_GETTEXT)
        return w32_send(w, msg, wp, lp);
    if (msg == WM_SETTEXT) {
        if (unicode) {
            char *n = lp ? w32_narrow((LPCWSTR)lp) : NULL;
            LRESULT r = w32_send(w, msg, wp, (LPARAM)n);
            w32_free(n);
            return r;
        }
        WCHAR *wide = lp ? w32_widen((LPCSTR)lp) : NULL;
        LRESULT r = w32_send(w, msg, wp, (LPARAM)wide);
        w32_free(wide);
        return r;
    }
    int cap = (int)wp;
    if (cap <= 0)
        return 0;
    if (unicode) {
        char *tmp = w32_zalloc((size_t)cap * 3 + 1);
        w32_send(w, msg, (WPARAM)cap * 3, (LPARAM)tmp);
        size_t n = w32_cp_to_wide(tmp, (int)strlen(tmp), (WCHAR *)lp, (size_t)cap - 1, 65001);
        n = MIN(n, (size_t)cap - 1);
        ((WCHAR *)lp)[n] = 0;
        w32_free(tmp);
        return (LRESULT)n;
    }
    WCHAR *tmp = w32_zalloc(((size_t)cap + 1) * 2);
    w32_send(w, msg, (WPARAM)cap, (LPARAM)tmp);
    char *n = w32_narrow(tmp);
    str_copy((char *)lp, n ? n : "", (size_t)cap);
    w32_free(n);
    w32_free(tmp);
    return (LRESULT)strlen((char *)lp);
}

LRESULT w32_send_as(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp, bool unicode)
{
    return send_converted(w, msg, wp, lp, unicode);
}

static LRESULT WINAPI SendMessageA(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    return send_converted(w32_win(h), msg, wp, lp, false);
}

static LRESULT WINAPI SendMessageW(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    return send_converted(w32_win(h), msg, wp, lp, true);
}

static BOOL WINAPI PostMessageA(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!h) {
        enqueue(NULL, w32_thread_id(), msg, wp, lp);
        return TRUE;
    }
    struct w32_window *w = w32_win(h);
    if (!w) {
        w32_set_error(1400);
        return FALSE;
    }
    w32_post(w, msg, wp, lp);
    return TRUE;
}

static BOOL WINAPI PostThreadMessageA(DWORD thread, UINT msg, WPARAM wp, LPARAM lp)
{
    enqueue(NULL, thread, msg, wp, lp);
    return TRUE;
}

static void WINAPI PostQuitMessage(int code)
{
    quit_posted = true;
    quit_thread = w32_thread_id();
    quit_code = code;
}

static BOOL WINAPI SetWindowTextA(HANDLE h, LPCSTR text)
{
    return (BOOL)send_converted(w32_win(h), WM_SETTEXT, 0, (LPARAM)text, false);
}

static BOOL WINAPI SetWindowTextW(HANDLE h, LPCWSTR text)
{
    return (BOOL)send_converted(w32_win(h), WM_SETTEXT, 0, (LPARAM)text, true);
}

static int WINAPI GetWindowTextA(HANDLE h, LPSTR out, int cap)
{
    struct w32_window *w = w32_win(h);
    return w ? copy_text(w, out, cap, false) : 0;
}

static int WINAPI GetWindowTextW(HANDLE h, LPWSTR out, int cap)
{
    struct w32_window *w = w32_win(h);
    return w ? copy_text(w, out, cap, true) : 0;
}

static int WINAPI GetWindowTextLengthA(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    return w ? text_length(w, false) : 0;
}

static int WINAPI GetWindowTextLengthW(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    return w ? text_length(w, true) : 0;
}

static BOOL WINAPI SetDlgItemTextA(HANDLE dlg, int id, LPCSTR text)
{
    return SetWindowTextA(GetDlgItem(dlg, id), text);
}

static BOOL WINAPI SetDlgItemTextW(HANDLE dlg, int id, LPCWSTR text)
{
    return SetWindowTextW(GetDlgItem(dlg, id), text);
}

static UINT WINAPI GetDlgItemTextA(HANDLE dlg, int id, LPSTR out, int cap)
{
    return (UINT)GetWindowTextA(GetDlgItem(dlg, id), out, cap);
}

static UINT WINAPI GetDlgItemTextW(HANDLE dlg, int id, LPWSTR out, int cap)
{
    return (UINT)GetWindowTextW(GetDlgItem(dlg, id), out, cap);
}

static UINT WINAPI GetDlgItemInt(HANDLE dlg, int id, BOOL *ok, BOOL is_signed)
{
    struct w32_window *w = w32_win(GetDlgItem(dlg, id));
    if (ok)
        *ok = w != NULL;
    if (!w)
        return 0;
    long v = 0;
    const char *p = w->text;
    bool neg = is_signed && *p == '-';
    if (neg)
        p++;
    while (*p >= '0' && *p <= '9')
        v = v * 10 + (*p++ - '0');
    return (UINT)(neg ? -v : v);
}

static BOOL WINAPI SetDlgItemInt(HANDLE dlg, int id, UINT value, BOOL is_signed)
{
    char buf[16];
    ksnprintf(buf, sizeof(buf), is_signed ? "%d" : "%u", value);
    return SetDlgItemTextA(dlg, id, buf);
}

static LRESULT WINAPI SendDlgItemMessageA(HANDLE dlg, int id, UINT msg, WPARAM wp, LPARAM lp)
{
    return SendMessageA(GetDlgItem(dlg, id), msg, wp, lp);
}

static LRESULT WINAPI SendDlgItemMessageW(HANDLE dlg, int id, UINT msg, WPARAM wp, LPARAM lp)
{
    return SendMessageW(GetDlgItem(dlg, id), msg, wp, lp);
}

static BOOL WINAPI CheckDlgButton(HANDLE dlg, int id, UINT check)
{
    return SendMessageA(GetDlgItem(dlg, id), 0xf1, check, 0) == 0;
}

static BOOL WINAPI CheckRadioButton(HANDLE dlg, int first, int last, int check)
{
    for (int id = first; id <= last; id++)
        SendMessageA(GetDlgItem(dlg, id), 0xf1, id == check, 0);
    return TRUE;
}

static BOOL WINAPI GetWindowInfo(HANDLE h, uint8_t *info)
{
    struct w32_window *w = w32_win(h);
    if (!w || !info)
        return FALSE;
    RECT wr, cr;
    GetWindowRect(h, &wr);
    GetClientRect(h, &cr);
    POINT o = {0, 0};
    ClientToScreen(h, &o);
    cr.left += o.x;
    cr.right += o.x;
    cr.top += o.y;
    cr.bottom += o.y;
    uint32_t v[5] = {w->style, w->exstyle, 0, 1, 1};
    memcpy(info + 4, &wr, 16);
    memcpy(info + 20, &cr, 16);
    memcpy(info + 36, v, 20);
    uint16_t atom = 0, ver = 0x0500;
    memcpy(info + 56, &atom, 2);
    memcpy(info + 58, &ver, 2);
    return TRUE;
}

static UINT WINAPI IsDlgButtonChecked(HANDLE dlg, int id)
{
    return (UINT)SendMessageA(GetDlgItem(dlg, id), 0xf0, 0, 0);
}

/* a dialog keeps DWLP_MSGRESULT, DWLP_DLGPROC and DWLP_USER at 0, 4 and 8 (NSIS plugins swap the procedure) */
static bool dialog_slot(const struct w32_window *w, int index)
{
    return (w->cls->dialog || w->is_dialog || w->dlgproc) && (index == 0 || index == 4 || index == 8);
}

static intptr_t get_long(struct w32_window *w, int index)
{
    if (dialog_slot(w, index))
        return index == 0 ? w->dlg_msgresult : index == 4 ? (intptr_t)w->dlgproc : w->dlg_user;
    if (index >= 0)
        return w->extra && index + 4 <= w->cls->window_extra ? *(int32_t *)(w->extra + index) : 0;
    switch (index) {
    case -4: return (intptr_t)w->proc;
    case -6: return (intptr_t)w->cls->instance;
    case -8: return (intptr_t)w->parent;
    case -12: return (intptr_t)w->id;
    case -16: return (intptr_t)(w->style | (w->visible ? WS_VISIBLE : 0));
    case -20: return (intptr_t)w->exstyle;
    case -21: return (intptr_t)w->userdata;
    default: return 0;
    }
}

static intptr_t set_long(struct w32_window *w, int index, intptr_t value)
{
    intptr_t old = get_long(w, index);
    if (dialog_slot(w, index)) {
        if (index == 0)
            w->dlg_msgresult = value;
        else if (index == 4)
            w->dlgproc = (void *)value;
        else
            w->dlg_user = value;
        return old;
    }
    if (index >= 0) {
        if (w->extra && index + 4 <= w->cls->window_extra)
            *(int32_t *)(w->extra + index) = (int32_t)value;
        return old;
    }
    switch (index) {
    case -4: w->proc = (WNDPROC)value; break;
    case -12: w->id = value; break;
    case -16: w->style = (uint32_t)value & ~WS_VISIBLE; break;
    case -20:
        w->exstyle = (uint32_t)value;
        if (w->wm)
            w->wm->flags = (w->wm->flags & ~WIN_NOACTIVATE) | (value & WS_EX_NOACTIVATE ? WIN_NOACTIVATE : 0);
        break;
    case -21: w->userdata = value; break;
    }
    return old;
}

static intptr_t WINAPI GetWindowLongA(HANDLE h, int index)
{
    struct w32_window *w = w32_win(h);
    return w ? get_long(w, index) : 0;
}

static intptr_t WINAPI SetWindowLongA(HANDLE h, int index, intptr_t value)
{
    struct w32_window *w = w32_win(h);
    return w ? set_long(w, index, value) : 0;
}

static intptr_t WINAPI GetWindowLongW(HANDLE h, int index)
{
    return GetWindowLongA(h, index);
}

static intptr_t WINAPI SetWindowLongW(HANDLE h, int index, intptr_t value)
{
    struct w32_window *w = w32_win(h);
    if (w && index == -4)
        w->unicode = true;
    return SetWindowLongA(h, index, value);
}

static uintptr_t WINAPI GetClassLongA(HANDLE h, int index)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return 0;
    switch (index) {
    case -10: return (uintptr_t)w->cls->background;
    case -12: return (uintptr_t)w->cls->cursor;
    case -14: return (uintptr_t)w->cls->icon;
    case -24: return (uintptr_t)w->cls->proc;
    case -26: return w->cls->style;
    case -32: return w->cls->atom;
    default: return index >= 0 && index / 4 < 8 ? w->cls->extra[index / 4] : 0;
    }
}

static uintptr_t WINAPI SetClassLongA(HANDLE h, int index, uintptr_t value)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return 0;
    uintptr_t old = GetClassLongA(h, index);
    switch (index) {
    case -10: w->cls->background = (HANDLE)value; break;
    case -12: w->cls->cursor = (HANDLE)value; break;
    case -14: w->cls->icon = (HANDLE)value; break;
    case -26: w->cls->style = (uint32_t)value; break;
    default:
        if (index >= 0 && index / 4 < 8)
            w->cls->extra[index / 4] = value;
    }
    return old;
}

static int WINAPI GetClassNameA(HANDLE h, LPSTR out, int cap)
{
    struct w32_window *w = w32_win(h);
    if (!w || cap <= 0)
        return 0;
    str_copy(out, w->cls->name, (size_t)cap);
    return (int)strlen(out);
}

static BOOL WINAPI InvalidateRect(HANDLE h, const RECT *r, BOOL erase)
{
    struct w32_window *w = w32_win(h);
    if (!w) {
        for (struct w32_window *it = windows; it; it = it->next_all)
            if (!it->destroyed && !is_child(it))
                w32_invalidate(it, NULL, true);
        return TRUE;
    }
    struct rect area = r ? from_rect(r) : (struct rect){0, 0, w->rect.w, w->rect.h};
    w32_invalidate(w, &area, erase);
    return TRUE;
}

static BOOL WINAPI InvalidateRgn(HANDLE h, HANDLE rgn, BOOL erase)
{
    UNUSED(rgn);
    return InvalidateRect(h, NULL, erase);
}

static BOOL WINAPI ValidateRect(HANDLE h, const RECT *r)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    w->validated++;
    struct rect u = w->update;
    if (!r || (r->left <= u.x && r->top <= u.y && r->right >= u.x + u.w && r->bottom >= u.y + u.h)) {
        w->need_paint = false;
    } else if (r->left <= u.x && r->right >= u.x + u.w) {
        int top = MAX(u.y, r->top), bottom = MIN(u.y + u.h, r->bottom);
        if (top == u.y && bottom > top)
            w->update = (struct rect){u.x, bottom, u.w, u.y + u.h - bottom};
        else if (bottom == u.y + u.h && top < bottom)
            w->update.h = top - u.y;
    }
    return TRUE;
}

static BOOL WINAPI GetUpdateRect(HANDLE h, RECT *out, BOOL erase)
{
    UNUSED(erase);
    struct w32_window *w = w32_win(h);
    if (!w || !w->need_paint) {
        if (out)
            *out = (RECT){0, 0, 0, 0};
        return FALSE;
    }
    if (out)
        to_rect(out, w->update);
    return TRUE;
}

static int WINAPI GetUpdateRgn(HANDLE h, HANDLE rgn, BOOL erase)
{
    BOOL(WINAPI * set)(HANDLE, int, int, int, int) =
        (BOOL(WINAPI *)(HANDLE, int, int, int, int))w32_builtin_lookup("gdi32.dll", "SetRectRgn");
    RECT r;
    if (!w32_win(h) || !set)
        return 0;
    bool any = GetUpdateRect(h, &r, erase);
    set(rgn, r.left, r.top, r.right, r.bottom);
    return any ? 2 : 1;
}

static BOOL WINAPI RedrawWindow(HANDLE h, const RECT *r, HANDLE rgn, UINT flags)
{
    UNUSED(rgn);
    InvalidateRect(h, r, (flags & 4) != 0);
    if (flags & 0x100)
        UpdateWindow(h);
    return TRUE;
}

HANDLE WINAPI w32_begin_paint(HANDLE h, PAINTSTRUCT *ps)
{
    struct w32_window *w = w32_win(h);
    memset(ps, 0, sizeof(*ps));
    if (!w)
        return NULL;
    struct rect update = w->need_paint ? w->update : (struct rect){0, 0, 0, 0};
    struct rect area = w32_area(w);
    struct rect clip = rect_intersect(w32_visible_area(w), (struct rect){area.x + update.x, area.y + update.y,
                                                                          update.w, update.h});
    bool erase = w->erase;
    w->need_paint = false;
    w->erase = false;
    w->validated++;
    w->painted = update;
    ps->hdc = w32_window_dc(w, clip);
    to_rect(&ps->rcPaint, update);
    ps->fErase = !erase;
    if (erase && ps->hdc)
        ps->fErase = !w32_send(w, WM_ERASEBKGND, (WPARAM)ps->hdc, 0);
    return ps->hdc;
}

/* siblings made earlier are above in the z-order: what a lower sibling just painted over them is painted again */
BOOL WINAPI w32_end_paint(HANDLE h, const PAINTSTRUCT *ps)
{
    struct w32_window *w = w32_win(h);
    if (ps->hdc)
        w32_free_dc(ps->hdc);
    if (!w || !is_child(w) || rect_empty(w->painted))
        return TRUE;
    struct rect a = w32_area(w);
    struct rect abs = {a.x + w->painted.x, a.y + w->painted.y, w->painted.w, w->painted.h};
    w->painted = (struct rect){0, 0, 0, 0};
    for (struct w32_window *s = w->parent->child; s && s != w; s = s->sibling) {
        if (!s->visible || s->destroyed)
            continue;
        struct rect sa = w32_area(s), o = rect_intersect(abs, sa);
        if (!rect_empty(o)) {
            struct rect local = {o.x - sa.x, o.y - sa.y, o.w, o.h};
            w32_invalidate(s, &local, false);
        }
    }
    return TRUE;
}

static HANDLE WINAPI GetDC(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    if (!w) {
        extern HANDLE w32_screen_dc(void);
        return w32_foreign_wm(h) ? w32_foreign_dc(h) : w32_screen_dc();
    }
    return w32_window_dc_live(w);
}

static HANDLE WINAPI GetDCEx(HANDLE h, HANDLE rgn, DWORD flags)
{
    UNUSED(rgn);
    UNUSED(flags);
    return GetDC(h);
}

static int WINAPI ReleaseDC(HANDLE h, HANDLE dc)
{
    UNUSED(h);
    w32_free_dc(dc);
    return 1;
}

static uintptr_t WINAPI SetTimer(HANDLE h, uintptr_t id, UINT ms, void *proc)
{
    struct w32_window *w = h ? w32_win(h) : NULL;
    if (h && !w)
        return 0;
    if (!w)
        id = 0;
    struct timer *slot = NULL;
    if (!timers && !(timers = w32_zalloc(sizeof(*timers) * MAX_TIMERS)))
        return 0;
    for (int i = 0; i < MAX_TIMERS && !slot; i++)
        if (timers[i].used && timers[i].win == w && w && timers[i].id == id)
            slot = &timers[i];
    for (int i = 0; i < MAX_TIMERS && !slot; i++)
        if (!timers[i].used)
            slot = &timers[i];
    if (!slot)
        return 0;
    if (!w && !id)
        id = 0x7000 + (uintptr_t)(slot - timers);
    *slot = (struct timer){w, id, MAX(ms, 10u), hal_ticks_ms() + MAX(ms, 10u), proc, true};
    return id;
}

static uintptr_t WINAPI SetCoalescableTimer(HANDLE h, uintptr_t id, UINT ms, void *proc, ULONG tolerance)
{
    UNUSED(tolerance);
    return SetTimer(h, id, ms, proc);
}

static BOOL WINAPI KillTimer(HANDLE h, uintptr_t id)
{
    struct w32_window *w = h ? w32_win(h) : NULL;
    for (int i = 0; timers && i < MAX_TIMERS; i++)
        if (timers[i].used && timers[i].win == w && timers[i].id == id) {
            timers[i].used = false;
            return TRUE;
        }
    return FALSE;
}

bool w32_next_message(MSG *msg);

static bool in_filter(const MSG *m, HANDLE hwnd, UINT lo, UINT hi)
{
    if (hwnd && hwnd != (HANDLE)-1 && m->hwnd != hwnd) {
        struct w32_window *target = w32_win(m->hwnd), *want = w32_win(hwnd);
        bool descendant = false;
        for (struct w32_window *p = target; p && !descendant; p = is_child(p) ? p->parent : NULL)
            descendant = p == want;
        if (!descendant)
            return false;
    }
    if (hwnd == (HANDLE)-1 && m->hwnd)
        return false;
    return (!lo && !hi) || (m->message >= lo && m->message <= hi);
}

static struct w32_window *paint_candidate(struct w32_window *w, uint32_t thread)
{
    if (w->destroyed || !w->visible)
        return NULL;
    if (w->need_paint && w->thread == thread)
        return w;
    for (struct w32_window *c = w->child; c; c = c->sibling) {
        struct w32_window *p = paint_candidate(c, thread);
        if (p)
            return p;
    }
    return NULL;
}

static void gui_replay(void);

enum { HT_MINBUTTON = 8, HT_MAXBUTTON = 9, HT_CLOSE = 20 };

static bool caption_hit(struct w32_window *w, int x, int y)
{
    int sx, sy;
    client_origin(w, &sx, &sy);
    LRESULT r = w32_send(w, WM_NCHITTEST, 0, (LPARAM)((uint32_t)(uint16_t)(sx + x) | (uint32_t)(uint16_t)(sy + y) << 16));
    return r == HT_MINBUTTON || r == HT_MAXBUTTON || r == HT_CLOSE;
}

static bool probe_caption(struct w32_window *w)
{
    int cw = w->rect.w, y = 10, right = -1;
    for (int x = cw - 2; x > cw - 12 && x > 0 && right < 0; x -= 2)
        if (caption_hit(w, x, y))
            right = x;
    if (right < 0)
        return false;
    int left = right, bottom = y;
    while (left > 4 && caption_hit(w, left - 4, y))
        left -= 4;
    while (left > 1 && caption_hit(w, left - 1, y))
        left--;
    while (bottom < 80 && caption_hit(w, right, bottom + 4))
        bottom += 4;
    while (bottom < 84 && caption_hit(w, right, bottom + 1))
        bottom++;
    w->caption = (struct rect){left, 0, cw - left, bottom + 1};
    return true;
}

static void probe_captions(uint32_t me)
{
    uint64_t now = hal_ticks_ms();
    for (struct w32_window *w = windows; w; w = w->next_all) {
        if (!w->caption_due || now < w->caption_due || w->thread != me || !w->wm || !w->visible || w->destroyed)
            continue;
        w->caption = (struct rect){0, 0, 0, 0};
        if (w->own_frame) {
            w->caption_due = 0;
        } else if (probe_caption(w)) {
            w->caption_due = 0;
            cover_caption(w);
            w32_damage(w, w->caption);
        } else {
            w->caption_due = ++w->caption_tries < 120 ? now + 1000 : 0;
        }
    }
}

/* ---- raw input: a program that registered the mouse (usage page 1, usage 2) gets WM_INPUT at its target window
   (or the focused one) while that window is in front, or always with RIDEV_INPUTSINK; a program without windows (no
   desktop) gets it as thread messages of the thread that registered. The motion is the window manager's numbered
   record; a message's handle is its number + 1. */
#define WM_INPUT 0x00ff
#define RAW_MOUSE ((HANDLE)(uintptr_t)0x10001)
static W32_STATE struct {
    HANDLE target;
    uint32_t flags, seen, thread;
    bool on;
} raw_mouse;

static struct w32_window *raw_target(void)
{
    struct w32_window *t = raw_mouse.target ? w32_win(raw_mouse.target) : NULL;
    return t ? t : w32_focus();
}

/* ClipCursor: this program keeps the pointer in a rectangle; let go when it leaves the front or exits */
static W32_STATE bool clip_mine;
static void clip_release(void);
/* ShowCursor's display count: below zero hides the pointer while this program is in front */
static W32_STATE int cursor_count;
static W32_STATE bool cursor_hid;

static bool program_in_front(void)
{
    struct w32_window *front = w32_focus() ? w32_top(w32_focus()) : NULL;
    return front && front->wm && front->wm == wm_focused();
}

/* the pointer as this program wants it, while it is in front; given back when it is not */
static void pointer_follow_front(void)
{
    if (!gui_active() || (!clip_mine && !cursor_hid && cursor_count >= 0))
        return;
    bool front = program_in_front();
    if (clip_mine && !front)
        clip_release();
    bool hide = cursor_count < 0 && front;
    if (hide != cursor_hid)
        wm_pointer_hide(hide);
    cursor_hid = hide;
}

/* the program's top-level windows */
static int top_windows(void)
{
    int n = 0;
    for (struct w32_window *w = windows; w; w = w->next_all)
        n += !is_child(w) && !w->destroyed;
    return n;
}

static bool raw_for_us(struct w32_window *t)
{
    struct w32_window *top = t ? w32_top(t) : NULL;
    return top && (raw_mouse.flags & 0x100 /* RIDEV_INPUTSINK */ || (top->wm && top->wm == wm_focused()));
}

/* the next WM_INPUT for this thread, or false (motion meant for no window of this program is dropped) */
static bool raw_message(MSG *msg, HANDLE hwnd, UINT lo, UINT hi, bool remove, uint32_t me)
{
    uint32_t n = wm_raw_count();
    if (!raw_mouse.on || raw_mouse.seen == n || (lo | hi && (WM_INPUT < lo || WM_INPUT > hi)))
        return false;
    struct w32_window *t = raw_target();
    if (!raw_for_us(t) && (t || top_windows())) {
        raw_mouse.seen = n;
        return false;
    }
    if (n - raw_mouse.seen > 256)
        raw_mouse.seen = n - 256;
    MSG m = {t, WM_INPUT, 0 /* RIM_INPUT */, (LPARAM)(raw_mouse.seen + 1), message_time(), {mouse_x, mouse_y}};
    if ((t ? t->thread : raw_mouse.thread) != me || !in_filter(&m, hwnd, lo, hi))
        return false;
    if (remove)
        raw_mouse.seen++;
    *msg = m;
    return true;
}

static bool raw_moved(const void *seen)
{
    return wm_raw_count() != (uint32_t)(uintptr_t)seen;
}

/* RAWINPUTDEVICE: usage page, usage, flags, target window; 12 bytes, 16 for 64-bit programs */
static BOOL WINAPI RegisterRawInputDevices(const uint8_t *devs, UINT count, UINT size)
{
    if (!devs || size < 12)
        return FALSE;
    for (UINT i = 0; i < count; i++) {
        const uint8_t *d = devs + (size_t)i * size;
        uint16_t page, usage;
        uint32_t flags, target;
        memcpy(&page, d, 2), memcpy(&usage, d + 2, 2), memcpy(&flags, d + 4, 4), memcpy(&target, d + 8, 4);
        if (page != 1 || usage != 2) /* keyboards and others: accepted, their keys keep coming as messages */
            continue;
        raw_mouse.on = !(flags & 1 /* RIDEV_REMOVE */);
        raw_mouse.flags = flags;
        raw_mouse.target = (HANDLE)(uintptr_t)target;
        raw_mouse.seen = wm_raw_count();
        raw_mouse.thread = w32_thread_id();
    }
    return TRUE;
}

static UINT WINAPI GetRegisteredRawInputDevices(uint8_t *devs, UINT *count, UINT size)
{
    UINT n = raw_mouse.on ? 1 : 0;
    if (!count)
        return (UINT)-1;
    if (!devs || *count < n) {
        *count = n;
        return devs && n ? (UINT)-1 : 0;
    }
    if (n) {
        memset(devs, 0, size);
        uint16_t page = 1, usage = 2;
        uint32_t target = (uint32_t)(uintptr_t)raw_mouse.target;
        memcpy(devs, &page, 2), memcpy(devs + 2, &usage, 2), memcpy(devs + 4, &raw_mouse.flags, 4);
        memcpy(devs + 8, &target, 4);
    }
    return n;
}

/* RAWINPUTHEADER (type, size, device, wParam: 16 bytes, 24 for 64-bit programs) and RAWMOUSE (24 bytes) */
static UINT raw_header_size(void)
{
    return w32->win64 ? 24 : 16;
}

static void raw_fill(uint8_t *out, const struct wm_raw *r)
{
    UINT hs = raw_header_size();
    memset(out, 0, hs + 24);
    uint32_t type = 0 /* RIM_TYPEMOUSE */, size = hs + 24, dev = (uint32_t)(uintptr_t)RAW_MOUSE;
    memcpy(out, &type, 4), memcpy(out + 4, &size, 4), memcpy(out + 8, &dev, 4);
    uint8_t *m = out + hs;
    uint16_t flags = 0, data = 0;
    static const uint16_t down[3] = {1, 4, 0x10}, up[3] = {2, 8, 0x20}; /* left, right, middle */
    static const unsigned bit[3] = {BUTTON_LEFT, BUTTON_RIGHT, 4};
    for (int i = 0; i < 3; i++)
        if (r->changed & bit[i])
            flags |= r->buttons & bit[i] ? down[i] : up[i];
    if (r->wheel) {
        flags |= 0x400; /* RI_MOUSE_WHEEL: away from the user is positive */
        data = (uint16_t)(int16_t)(-r->wheel * 120);
    }
    int32_t dx = r->dx, dy = r->dy;
    memcpy(m + 4, &flags, 2), memcpy(m + 6, &data, 2), memcpy(m + 12, &dx, 4), memcpy(m + 16, &dy, 4);
}

static UINT WINAPI GetRawInputData(HANDLE h, UINT command, void *data, UINT *size, UINT header_size)
{
    struct wm_raw r;
    UINT hs = raw_header_size();
    if (!size || header_size != hs || !h || !wm_raw_get((uint32_t)(uintptr_t)h - 1, &r))
        return (UINT)-1;
    UINT need = command == 0x10000005 /* RID_HEADER */ ? hs : hs + 24;
    if (!data) {
        *size = need;
        return 0;
    }
    if (*size < need) {
        *size = need;
        return (UINT)-1;
    }
    uint8_t full[48];
    raw_fill(full, &r);
    memcpy(data, full, need);
    return need;
}

/* the motion waiting for this program, as RAWINPUT records one after another (8-byte aligned): it no longer comes as
   WM_INPUT */
static UINT WINAPI GetRawInputBuffer(void *data, UINT *size, UINT header_size)
{
    UINT hs = raw_header_size(), one = (hs + 24 + 7) & ~7u;
    if (!size || header_size != hs)
        return (UINT)-1;
    uint32_t n = wm_raw_count();
    struct w32_window *t = raw_target();
    if (!raw_mouse.on || (!raw_for_us(t) && (t || top_windows())))
        raw_mouse.seen = n;
    if (n - raw_mouse.seen > 256)
        raw_mouse.seen = n - 256;
    if (!data) {
        *size = raw_mouse.seen != n ? one : 0;
        return 0;
    }
    UINT got = 0;
    struct wm_raw r;
    while (raw_mouse.seen != n && (got + 1) * one <= *size && wm_raw_get(raw_mouse.seen, &r)) {
        raw_fill((uint8_t *)data + got * one, &r);
        raw_mouse.seen++, got++;
    }
    return got;
}

/* RAWINPUTDEVICELIST: one mouse */
static UINT WINAPI GetRawInputDeviceList(uint8_t *list, UINT *count, UINT size)
{
    if (!count || size < 8)
        return (UINT)-1;
    if (!list || *count < 1) {
        *count = 1;
        return list ? (UINT)-1 : 0;
    }
    memset(list, 0, size);
    uint32_t dev = (uint32_t)(uintptr_t)RAW_MOUSE;
    memcpy(list, &dev, 4); /* type 0 (RIM_TYPEMOUSE) after the handle */
    return 1;
}

/* RIDI_DEVICENAME: a name; RIDI_DEVICEINFO: RID_DEVICE_INFO of a mouse with three buttons and a wheel */
static UINT raw_device_info(HANDLE dev, UINT command, uint8_t *data, UINT *size, bool wide)
{
    static const char name[] = "\\\\?\\HID#VID_0000&PID_0000#1#{378de44c-56ef-11d1-bc8c-00a0c91405dd}";
    if (dev != RAW_MOUSE || !size)
        return (UINT)-1;
    if (command == 0x20000007) {
        UINT chars = (UINT)sizeof(name);
        if (!data || *size < chars) {
            *size = chars;
            return data ? (UINT)-1 : 0;
        }
        for (UINT i = 0; i < chars; i++)
            if (wide)
                ((uint16_t *)data)[i] = (uint8_t)name[i];
            else
                data[i] = (uint8_t)name[i];
        return chars;
    }
    if (command == 0x2000000b) {
        if (!data || *size < 32) {
            *size = 32;
            return data ? (UINT)-1 : 0;
        }
        uint32_t info[8] = {32, 0 /* RIM_TYPEMOUSE */, 1, 3, 100, 0, 0, 0};
        memcpy(data, info, 32);
        return 32;
    }
    return (UINT)-1;
}

static UINT WINAPI GetRawInputDeviceInfoA(HANDLE dev, UINT command, void *data, UINT *size)
{
    return raw_device_info(dev, command, data, size, false);
}

static UINT WINAPI GetRawInputDeviceInfoW(HANDLE dev, UINT command, void *data, UINT *size)
{
    return raw_device_info(dev, command, data, size, true);
}

static bool next_message(MSG *msg, HANDLE hwnd, UINT lo, UINT hi, bool remove)
{
    gui_replay();
    uint32_t me = w32_thread_id();
    probe_captions(me);
    for (unsigned i = queue_head; i != queue_tail; i++) {
        struct queued *q = &queue[i % QUEUE_SIZE];
        if (q->thread != me || !in_filter(&q->msg, hwnd, lo, hi))
            continue;
        *msg = q->msg;
        if (remove) {
            key_mods = q->mods;
            for (unsigned k = i; k != queue_head; k--)
                queue[k % QUEUE_SIZE] = queue[(k - 1) % QUEUE_SIZE];
            queue_head++;
        }
        return true;
    }
    pointer_follow_front();
    if (raw_message(msg, hwnd, lo, hi, remove, me))
        return true;
    if (quit_posted && quit_thread == me && (!lo || WM_QUIT >= lo)) {
        *msg = (MSG){NULL, WM_QUIT, (WPARAM)quit_code, 0, message_time(), {mouse_x, mouse_y}};
        if (remove)
            quit_posted = false;
        return true;
    }
    if ((!lo && !hi) || (WM_PAINT >= lo && WM_PAINT <= hi))
        for (struct w32_window *w = windows; w; w = w->next_all) {
            if (is_child(w))
                continue;
            struct w32_window *p = paint_candidate(w, me);
            if (p && in_filter(&(MSG){p, WM_PAINT, 0, 0, 0, {0, 0}}, hwnd, lo, hi)) {
                *msg = (MSG){p, WM_PAINT, 0, 0, message_time(), {mouse_x, mouse_y}};
                return true;
            }
        }
    if (track_hover && track_hover->thread == me && hal_ticks_ms() >= hover_due) {
        struct w32_window *w = track_hover;
        int x, y;
        client_origin(w, &x, &y);
        MSG m = {w, WM_MOUSEHOVER, mods_to_mk(),
                 (LPARAM)((uint32_t)(uint16_t)(mouse_x - x) | (uint32_t)(uint16_t)(mouse_y - y) << 16), message_time(),
                 {mouse_x, mouse_y}};
        if (in_filter(&m, hwnd, lo, hi)) {
            if (remove)
                track_hover = NULL;
            *msg = m;
            return true;
        }
    }
    if ((!lo && !hi) || (WM_TIMER >= lo && WM_TIMER <= hi)) {
        uint64_t now = hal_ticks_ms();
        for (int i = 0; timers && i < MAX_TIMERS; i++) {
            struct timer *t = &timers[i];
            if (!t->used || now < t->due || (t->win && t->win->thread != me))
                continue;
            MSG m = {t->win, WM_TIMER, t->id, (LPARAM)t->proc, (DWORD)now, {mouse_x, mouse_y}};
            if (!in_filter(&m, hwnd, lo, hi))
                continue;
            if (remove)
                t->due = now + t->interval;
            *msg = m;
            return true;
        }
    }
    return false;
}

bool w32_next_message(MSG *msg)
{
    return next_message(msg, NULL, 0, 0, true);
}

/* Messages come from this process, from the desktop (it kicks the process) or from timers: wait for those. */
static void wait_messages(uint64_t deadline)
{
    uint32_t me = w32_thread_id();
    for (int i = 0; timers && i < MAX_TIMERS; i++) {
        struct timer *t = &timers[i];
        if (t->used && (!t->win || t->win->thread == me) && (!deadline || t->due < deadline))
            deadline = MAX(t->due, (uint64_t)1);
    }
    if (track_hover && track_hover->thread == me && (!deadline || hover_due < deadline))
        deadline = MAX(hover_due, (uint64_t)1);
    if (raw_mouse.on) /* raw motion wakes it even where the pointer does not move */
        w32_wait_process(deadline, false, raw_moved, (const void *)(uintptr_t)raw_mouse.seen);
    else
        w32_wait_process(deadline, false, NULL, NULL);
}

static BOOL get_message(MSG *msg, HANDLE hwnd, UINT lo, UINT hi)
{
    for (;;) {
        if (next_message(msg, hwnd, lo, hi, true)) {
            w32_wait_done();
            return msg->message != WM_QUIT;
        }
        wait_messages(0);
    }
}

static W32_STATE POINT message_pos;

static BOOL WINAPI GetMessageA(MSG *msg, HANDLE hwnd, UINT lo, UINT hi)
{
    BOOL r = get_message(msg, hwnd, lo, hi);
    message_pos = msg->pt;
    return r;
}

static BOOL WINAPI PeekMessageA(MSG *msg, HANDLE hwnd, UINT lo, UINT hi, UINT flags)
{
    if (next_message(msg, hwnd, lo, hi, flags & 1) || (w32_idle(0), w32_yield(), next_message(msg, hwnd, lo, hi, flags & 1))) {
        if (flags & 1)
            message_pos = msg->pt;
        return TRUE;
    }
    return FALSE;
}

static BOOL WINAPI WaitMessage(void)
{
    MSG m;
    while (!next_message(&m, NULL, 0, 0, false))
        wait_messages(0);
    return TRUE;
}

static DWORD WINAPI MsgWaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL all, DWORD ms, DWORD mask)
{
    UNUSED(mask);
    uint64_t deadline = hal_ticks_ms() + ms;
    for (;;) {
        MSG m;
        if (next_message(&m, NULL, 0, 0, false)) {
            w32_wait_done();
            return count;
        }
        if (count) {
            typedef DWORD WINAPI (*wait_fn)(DWORD, const HANDLE *, BOOL, DWORD);
            struct w32_image *k = w32_find_module("kernel32.dll");
            wait_fn wait = k ? (wait_fn)w32_get_proc(k, "WaitForMultipleObjects", 0) : NULL;
            DWORD r = wait ? W32_CALL(wait_fn, wait, count, handles, all, 0) : 0x102;
            if (r != 0x102) {
                w32_wait_done();
                return r;
            }
        }
        if (ms != 0xffffffffu && hal_ticks_ms() >= deadline)
            return 0x102;
        if (count > ARRAY_SIZE(w32->current->wait.objects)) {
            w32_block();
            continue;
        }
        struct w32_wait *w = &w32->current->wait;
        w->count = 0;
        for (DWORD i = 0; i < count; i++) {
            struct w32_object *o = w32_handle_get(handles[i]);
            if (o)
                w->objects[w->count++] = o;
        }
        w->kind = W32_WAIT_OBJECTS;
        wait_messages(ms == 0xffffffffu ? 0 : deadline);
    }
}

static BOOL WINAPI TranslateMessage(const MSG *msg)
{
    UNUSED(msg);
    return FALSE;
}

LRESULT WINAPI w32_dispatch(const MSG *msg)
{
    if (msg->message == WM_TIMER && msg->lParam) {
        typedef void WINAPI (*timer_fn)(HANDLE, UINT, uintptr_t, DWORD);
        W32_CALL(timer_fn, msg->lParam, msg->hwnd, WM_TIMER, msg->wParam, msg->time);
        return 0;
    }
    struct w32_window *w = w32_win(msg->hwnd);
    if (!w)
        return 0;
    uint32_t validated = w->validated;
    LRESULT r = w32_send(w, msg->message, msg->wParam, msg->lParam);
    if (msg->message == WM_PAINT && w32_win(msg->hwnd) && w->need_paint && w->validated == validated) {
        w->need_paint = false;
        w->erase = false;
    }
    return r;
}



static HANDLE WINAPI SetCapture(HANDLE h)
{
    HANDLE old = capture;
    capture = w32_win(h);
    return old;
}

HANDLE WINAPI w32_set_capture_internal(struct w32_window *w)
{
    HANDLE old = capture;
    capture = w;
    return old;
}

static BOOL WINAPI ReleaseCapture(void)
{
    capture = NULL;
    return TRUE;
}

static HANDLE WINAPI GetCapture(void)
{
    return capture;
}

static HANDLE WINAPI SetFocus(HANDLE h)
{
    HANDLE old = w32_focus();
    struct w32_window *w = w32_win(h);
    if (w)
        w32_set_focus(w);
    return old;
}

static HANDLE WINAPI GetFocus(void)
{
    return w32_focus();
}

static HANDLE WINAPI GetActiveWindow(void)
{
    return active;
}

static BOOL WINAPI GetCursorPos(POINT *p)
{
    p->x = mouse_x;
    p->y = mouse_y;
    return TRUE;
}

static BOOL WINAPI SetCursorPos(int x, int y)
{
    if (gui_active())
        wm_pointer_warp(x, y);
    return TRUE;
}

static BOOL WINAPI ClipCursor(const RECT *r)
{
    if (!gui_active())
        return TRUE;
    if (r && r->right > r->left && r->bottom > r->top) {
        struct rect c = {r->left, r->top, r->right - r->left, r->bottom - r->top};
        wm_pointer_clip(&c);
        clip_mine = true;
    } else {
        wm_pointer_clip(NULL);
        clip_mine = false;
    }
    return TRUE;
}

static BOOL WINAPI GetClipCursor(RECT *r)
{
    struct rect c;
    if (!r)
        return FALSE;
    if (!gui_active() || !wm_pointer_clipped(&c)) {
        int n = gui_active() ? wm_screen_count() : 0;
        *r = (RECT){0, 0, 0, 0};
        for (int i = 0; i < n; i++) {
            struct rect a = wm_screen_rect(i);
            r->left = MIN(r->left, a.x), r->top = MIN(r->top, a.y);
            r->right = MAX(r->right, a.x + a.w), r->bottom = MAX(r->bottom, a.y + a.h);
        }
        return TRUE;
    }
    *r = (RECT){c.x, c.y, c.x + c.w, c.y + c.h};
    return TRUE;
}

static void clip_release(void)
{
    if (clip_mine)
        wm_pointer_clip(NULL);
    clip_mine = false;
}

static short WINAPI GetKeyState(int vk)
{
    bool down = false;
    switch (vk) {
    case 0x10: down = key_mods & KEY_MOD_SHIFT; break;
    case 0x11: down = key_mods & KEY_MOD_CTRL; break;
    case 0x12: down = key_mods & KEY_MOD_ALT; break;
    case 0x01: down = mouse_buttons & BUTTON_LEFT; break;
    case 0x02: down = mouse_buttons & BUTTON_RIGHT; break;
    case 0x04: down = mouse_buttons & 4; break;
    }
    return down ? (short)0x8000 : 0;
}

short w32_get_key_state(int vk)
{
    return GetKeyState(vk);
}

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the signature tool looks at the i386 build of it too */
bool w32_program_in_front(void)
{
    return program_in_front();
}

/* virtual key -> DirectInput code (the set 1 scancode, + 0x80 for an extended one); the ones of two keys (Shift,
   Ctrl, Alt) give the left one here and the right one in w32_vk_dik's second answer */
static const uint8_t vk_dik[256] = {
    [0x08] = 0x0e, [0x09] = 0x0f, [0x0d] = 0x1c, [0x10] = 0x2a, [0x11] = 0x1d, [0x12] = 0x38, [0x13] = 0xc5,
    [0x14] = 0x3a, [0x1b] = 0x01, [0x20] = 0x39, [0x21] = 0xc9, [0x22] = 0xd1, [0x23] = 0xcf, [0x24] = 0xc7,
    [0x25] = 0xcb, [0x26] = 0xc8, [0x27] = 0xcd, [0x28] = 0xd0, [0x2c] = 0xb7, [0x2d] = 0xd2, [0x2e] = 0xd3,
    ['0'] = 0x0b, ['1'] = 0x02, ['2'] = 0x03, ['3'] = 0x04, ['4'] = 0x05, ['5'] = 0x06, ['6'] = 0x07,
    ['7'] = 0x08, ['8'] = 0x09, ['9'] = 0x0a, ['A'] = 0x1e, ['B'] = 0x30, ['C'] = 0x2e, ['D'] = 0x20,
    ['E'] = 0x12, ['F'] = 0x21, ['G'] = 0x22, ['H'] = 0x23, ['I'] = 0x17, ['J'] = 0x24, ['K'] = 0x25,
    ['L'] = 0x26, ['M'] = 0x32, ['N'] = 0x31, ['O'] = 0x18, ['P'] = 0x19, ['Q'] = 0x10, ['R'] = 0x13,
    ['S'] = 0x1f, ['T'] = 0x14, ['U'] = 0x16, ['V'] = 0x2f, ['W'] = 0x11, ['X'] = 0x2d, ['Y'] = 0x15,
    ['Z'] = 0x2c, [0x5b] = 0xdb, [0x5c] = 0xdc, [0x5d] = 0xdd, [0x60] = 0x52, [0x61] = 0x4f, [0x62] = 0x50,
    [0x63] = 0x51, [0x64] = 0x4b, [0x65] = 0x4c, [0x66] = 0x4d, [0x67] = 0x47, [0x68] = 0x48, [0x69] = 0x49,
    [0x6a] = 0x37, [0x6b] = 0x4e, [0x6d] = 0x4a, [0x6e] = 0x53, [0x6f] = 0xb5, [0x70] = 0x3b, [0x71] = 0x3c,
    [0x72] = 0x3d, [0x73] = 0x3e, [0x74] = 0x3f, [0x75] = 0x40, [0x76] = 0x41, [0x77] = 0x42, [0x78] = 0x43,
    [0x79] = 0x44, [0x7a] = 0x57, [0x7b] = 0x58, [0x90] = 0x45, [0x91] = 0x46, [0xa0] = 0x2a, [0xa1] = 0x36,
    [0xa2] = 0x1d, [0xa3] = 0x9d, [0xa4] = 0x38, [0xa5] = 0xb8, [0xba] = 0x27, [0xbb] = 0x0d, [0xbc] = 0x33,
    [0xbd] = 0x0c, [0xbe] = 0x34, [0xbf] = 0x35, [0xc0] = 0x29, [0xdb] = 0x1a, [0xdc] = 0x2b, [0xdd] = 0x1b,
    [0xde] = 0x28,
};

/* whether the key of a virtual key is held now (either one of Shift, Ctrl and Alt) */
bool w32_vk_held(int vk)
{
    if (vk < 0 || vk > 255 || !vk_dik[vk])
        return false;
    int other = vk == 0x10 ? 0x36 : vk == 0x11 ? 0x9d : vk == 0x12 ? 0xb8 : 0;
    return hal_key_held(vk_dik[vk]) || (other && hal_key_held(other));
}

/* GetAsyncKeyState: the keys held on the keyboard now, while this program is in front (the mouse buttons always) */
static short WINAPI GetAsyncKeyState(int vk)
{
    if (vk >= 1 && vk <= 6 && vk != 3)
        return GetKeyState(vk);
    return program_in_front() && w32_vk_held(vk) ? (short)0x8000 : 0;
}
#endif

static int WINAPI GetSystemMetrics(int index)
{
    int sw = 1024, sh = 768;
    if (gui_active()) {
        struct rect s = wm_screen_rect(0);
        sw = s.w;
        sh = s.h;
    }
    switch (index) {
    case 0:
    case 16:
    case 78: return sw;
    case 1:
    case 79: return sh;
    case 17: return wm_work_area(0).h - TITLE_HEIGHT;
    case 2:
    case 3:
    case 20:
    case 21: return 15;
    case 4: return TITLE_HEIGHT;
    case 5:
    case 6: return 1;
    case 7:
    case 8:
    case 32:
    case 33: return 0;
    case 11:
    case 12:
    case 13:
    case 14: return 32;
    case 15: return 0;
    case 28:
    case 29: return 120;
    case 36:
    case 37: return 4;
    case 43: return 3;
    case 49:
    case 50: return 16;
    case 80: return gui_active() ? wm_screen_count() : 1;
    case 9:
    case 10: return 15;
    case 19:
    case 75:
    case 81:
    case 83:
    case 84:
    case 91: return 1;
    case 30:
    case 31:
    case 51:
    case 52:
    case 53: return 22;
    case 34: return 136;
    case 35: return 39;
    case 38:
    case 39: return 75;
    case 45:
    case 46: return 2;
    case 47:
    case 57: return 160;
    case 48:
    case 58: return 24;
    case 54:
    case 55: return 19;
    case 56: return 8;
    case 59:
    case 61: return sw + 16;
    case 60:
    case 62: return sh + 16;
    case 63: return 3;
    case 68:
    case 69: return 4;
    case 71:
    case 72: return 13;
    default: return 0;
    }
}

static void ui_logfont(uint8_t *lf, bool wide, LONG weight)
{
    w32_logfont(lf, wide, -12, weight, 0, 0, "Segoe UI");
}

/* SPI_SETDESKWALLPAPER: a picture file becomes the desktop background, an empty name the theme's own */
static BOOL set_wallpaper(const void *name, bool wide)
{
    char *win = wide ? w32_narrow(name) : NULL, vfs[PATH_MAX_LEN];
    const char *path = wide ? win : name;
    int err = !path || !path[0] ? 0 : w32_path(path, vfs, sizeof(vfs));
    if (!err)
        err = setting_apply(NULL, "wallpaper", path && path[0] ? vfs : "auto");
    w32_free(win);
    if (err) {
        w32_set_error(w32_error_from_vfs(err));
        return FALSE;
    }
    return TRUE;
}

static BOOL system_parameters(UINT action, UINT param, void *out, bool wide)
{
    uint8_t *b = out;
    DWORD *d = out;
    int lf = wide ? 92 : 60;
    if (!out)
        return FALSE;
    switch (action) {
    case 0x30: {
        struct rect a = gui_active() ? wm_work_area(0) : (struct rect){0, 0, 1024, 768};
        to_rect(out, a);
        return TRUE;
    }
    case 0x29: {
        DWORD size = d[0] ? d[0] : (DWORD)(wide ? 504 : 344);
        memset(b, 0, size);
        d[0] = size;
        LONG head[5] = {1, 17, 17, 22, 22};
        memcpy(b + 4, head, sizeof(head));
        uint8_t *p = b + 24;
        ui_logfont(p, wide, 400);
        p += lf;
        LONG sm[2] = {17, 17};
        memcpy(p, sm, 8);
        ui_logfont(p + 8, wide, 400);
        p += 8 + lf;
        LONG menu[2] = {19, 19};
        memcpy(p, menu, 8);
        p += 8;
        for (int i = 0; i < 3; i++, p += lf)
            ui_logfont(p, wide, 400);
        if ((DWORD)(p - b) + 4 <= size)
            memset(p, 0, 4);
        return TRUE;
    }
    case 0x1f: ui_logfont(b, wide, 400); return TRUE;
    case 0x42: d[1] = 0; if (d[0] >= 12) d[2] = 0; return TRUE;
    case 0x48: if (d[0] >= 8) d[1] = 1; return TRUE;
    case 0x4a: *d = 1; return TRUE;
    case 0x200a: *d = 2; return TRUE;
    case 0x200c: *d = 1400; return TRUE;
    case 0x2006:
    case 0x200e:
    case 0x2010: *d = 1; return TRUE;
    case 0x68:
    case 0x6c: *d = 3; return TRUE;
    case 0x62:
    case 0x64: *d = 4; return TRUE;
    case 0x66: *d = 400; return TRUE;
    case 0x6a: *d = 400; return TRUE;
    case 0x16: *d = 1; return TRUE;
    case 0x0a: *d = 31; return TRUE;
    case 0x46:
    case 0x5f: *d = 0; return TRUE;
    case 0x0d:
    case 0x18: *d = 75; return TRUE;
    case 0x14: return set_wallpaper(out, wide);
    case 0x73: {
        char cur[PATH_MAX_LEN] = "", win[PATH_MAX_LEN] = "";
        const struct setting *st = setting_find("wallpaper");
        if (st)
            st->get(cur, sizeof(cur));
        if (cur[0] == '/')
            w32_path_to_win(cur, win, sizeof(win));
        size_t cap = param ? param : 260;
        if (wide)
            w32_cp_to_wide(win, -1, (WCHAR *)b, cap, 1), ((WCHAR *)b)[MIN(strlen(win), cap - 1)] = 0;
        else
            str_copy((char *)b, win, cap);
        return TRUE;
    }
    default:
        if (action >= 0x1000 && action < 0x2000 && !(action & 1)) {
            *d = action == 0x1002 || action == 0x1004 || action == 0x1042 || action == 0x1024 || action == 0x1012 ||
                 action == 0x101a || action == 0x1022;
            return TRUE;
        }
        return FALSE;
    }
}

static BOOL WINAPI SystemParametersInfoA(UINT action, UINT param, void *out, UINT ini)
{
    UNUSED(ini);
    return system_parameters(action, param, out, false);
}

static BOOL WINAPI SystemParametersInfoW(UINT action, UINT param, void *out, UINT ini)
{
    UNUSED(ini);
    return system_parameters(action, param, out, true);
}

static BOOL WINAPI SystemParametersInfoForDpi(UINT action, UINT param, void *out, UINT ini, UINT dpi)
{
    UNUSED(ini);
    UNUSED(dpi);
    return system_parameters(action, param, out, true);
}

static HANDLE WINAPI LoadCursorA(HANDLE inst, LPCSTR name)
{
    UNUSED(inst);
    return (HANDLE)(0x20000u | ((uintptr_t)name & 0xffff));
}

static HANDLE load_icon(HANDLE inst, const void *name, bool wide)
{
    HANDLE h = w32_icon_load(inst, name, wide, true, 32, 32);
    return h ? h : (HANDLE)(0x30000u | ((uintptr_t)name & 0xffff));
}

static HANDLE WINAPI LoadIconA(HANDLE inst, LPCSTR name)
{
    return load_icon(inst, name, false);
}

static HANDLE WINAPI LoadIconW(HANDLE inst, LPCWSTR name)
{
    return load_icon(inst, name, true);
}

static HANDLE load_bitmap(HANDLE inst, const void *name, bool section)
{
    uint32_t size = 0;
    const void *dib = w32_find_resource(inst, (const void *)2, name, &size);
    HANDLE h = dib ? (section ? w32_dib_section_from_dib : w32_bitmap_from_dib)(dib, size) : NULL;
    if (!h)
        w32_set_error(1814);
    return h;
}

static HANDLE named_bitmap(HANDLE inst, const void *name, bool wide, bool section)
{
    if ((uintptr_t)name < 0x10000 || !wide)
        return load_bitmap(inst, name, section);
    char *n = w32_narrow(name);
    HANDLE h = n ? load_bitmap(inst, n, section) : NULL;
    w32_free(n);
    return h;
}

/* LR_LOADFROMFILE: a .bmp, or an .ico or .cur file */
static HANDLE image_file(const void *name, UINT type, int cx, int cy, UINT flags, bool wide)
{
    char *n = wide ? w32_narrow(name) : NULL, path[256];
    const char *win = wide ? n : name;
    char *data = NULL;
    size_t size = 0;
    HANDLE h = NULL;
    if (win && w32_path(win, path, sizeof(path)) == 0 && vfs_read_all(path, &data, &size) == 0) {
        if (type == 0 && size > 14 + 40 && data[0] == 'B' && data[1] == 'M')
            h = (flags & 0x2000 ? w32_dib_section_from_dib : w32_bitmap_from_dib)(data + 14,
                                                                                  (uint32_t)size - 14);
        else if (type != 0)
            h = w32_icon_from_file((const uint8_t *)data, size, type == 1, cx, cy);
        kfree(data);
    }
    w32_free(n);
    if (!h)
        w32_set_error(2);
    return h;
}

static HANDLE load_image(HANDLE inst, const void *name, UINT type, int cx, int cy, UINT flags, bool wide)
{
    if (flags & 0x10)
        return (uintptr_t)name >= 0x10000 ? image_file(name, type, cx, cy, flags, wide) : NULL;
    if (type == 0)
        return named_bitmap(inst, name, wide, flags & 0x2000);
    if (type == 1 && !(flags & 0x10)) {
        if ((flags & 0x40) && !cx)
            cx = cy = 32;
        HANDLE h = w32_icon_load(inst, name, wide, true, cx ? cx : 32, cy ? cy : cx ? cx : 32);
        if (h || inst)
            return h;
    }
    return (HANDLE)(0x30000u | ((uintptr_t)name & 0xffff));
}

static HANDLE WINAPI LoadImageA(HANDLE inst, LPCSTR name, UINT type, int cx, int cy, UINT flags)
{
    return load_image(inst, name, type, cx, cy, flags, false);
}

static HANDLE WINAPI LoadImageW(HANDLE inst, LPCWSTR name, UINT type, int cx, int cy, UINT flags)
{
    return load_image(inst, name, type, cx, cy, flags, true);
}

static HANDLE WINAPI LoadBitmapA(HANDLE inst, LPCSTR name)
{
    if (!inst && (uintptr_t)name == 32759)
        return w32_check_sheet();
    return named_bitmap(inst, name, false, false);
}

static HANDLE WINAPI LoadBitmapW(HANDLE inst, LPCWSTR name)
{
    if (!inst && (uintptr_t)name == 32759)
        return w32_check_sheet();
    return named_bitmap(inst, name, true, false);
}

/* Scroll bars keep their range, page and position for the program; the frame does not draw them. */
struct scroll_info {
    UINT size, mask;
    int min, max;
    UINT page;
    int pos, track;
};

static struct w32_scroll *bar_of(HANDLE h, int bar)
{
    struct w32_window *w = w32_win(h);
    if (!w || bar < 0 || bar > 2) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return &w->bars[bar];
}

static int clamp_pos(const struct w32_scroll *b, int pos)
{
    int top = b->max - MAX((int)b->page - 1, 0);
    return MAX(MIN(pos, top), b->min);
}

static int WINAPI SetScrollInfo(HANDLE h, int bar, const struct scroll_info *si, BOOL redraw)
{
    struct w32_scroll *b = bar_of(h, bar);
    if (!b || !si)
        return 0;
    if (si->mask & 1) {
        b->min = si->min;
        b->max = si->max;
    }
    if (si->mask & 2)
        b->page = MIN(si->page, (UINT)(b->max - b->min + 1));
    if (si->mask & 4)
        b->pos = si->pos;
    b->pos = clamp_pos(b, b->pos);
    if (bar == 2 && redraw)
        w32_invalidate(w32_win(h), NULL, true);
    return b->pos;
}

static BOOL WINAPI GetScrollInfo(HANDLE h, int bar, struct scroll_info *si)
{
    struct w32_scroll *b = bar_of(h, bar);
    if (!b || !si)
        return FALSE;
    if (si->mask & 1) {
        si->min = b->min;
        si->max = b->max;
    }
    if (si->mask & 2)
        si->page = b->page;
    if (si->mask & 4)
        si->pos = b->pos;
    if (si->mask & 0x10)
        si->track = b->pos;
    return TRUE;
}

static int WINAPI SetScrollPos(HANDLE h, int bar, int pos, BOOL redraw)
{
    struct w32_scroll *b = bar_of(h, bar);
    if (!b)
        return 0;
    int old = b->pos;
    b->pos = clamp_pos(b, pos);
    if (bar == 2 && redraw)
        w32_invalidate(w32_win(h), NULL, true);
    return old;
}

static int WINAPI GetScrollPos(HANDLE h, int bar)
{
    struct w32_scroll *b = bar_of(h, bar);
    return b ? b->pos : 0;
}

static BOOL WINAPI SetScrollRange(HANDLE h, int bar, int min, int max, BOOL redraw)
{
    UNUSED(redraw);
    struct w32_scroll *b = bar_of(h, bar);
    if (!b)
        return FALSE;
    b->min = min;
    b->max = max;
    b->pos = clamp_pos(b, b->pos);
    return TRUE;
}

static BOOL WINAPI GetScrollRange(HANDLE h, int bar, int *min, int *max)
{
    struct w32_scroll *b = bar_of(h, bar);
    if (!b)
        return FALSE;
    if (min)
        *min = b->min;
    if (max)
        *max = b->max;
    return TRUE;
}

static BOOL WINAPI ShowScrollBar(HANDLE h, int bar, BOOL show)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    uint32_t bits = bar == 0 ? WS_HSCROLL : bar == 1 ? WS_VSCROLL : bar == 3 ? WS_HSCROLL | WS_VSCROLL : 0;
    if (bar == 2)
        return ShowWindow(h, show ? 5 : 0) || TRUE;
    w->style = show ? w->style | bits : w->style & ~bits;
    return TRUE;
}

static BOOL WINAPI EnableScrollBar(HANDLE h, UINT bar, UINT arrows)
{
    struct w32_window *w = w32_win(h);
    if (!w || bar > 3)
        return FALSE;
    for (UINT i = 0; i < 3; i++)
        if (bar == i || (bar == 3 && i < 2))
            w->bars[i].disabled = arrows == 3;
    return TRUE;
}

static BOOL WINAPI GetScrollBarInfo(HANDLE h, LONG object, void *info)
{
    UNUSED(object);
    if (!w32_win(h) || !info)
        return FALSE;
    memset((uint8_t *)info + 4, 0, 56);
    return TRUE;
}

/* The program repaints what moved: the area is invalidated and, when asked, the children move with it. */
static int WINAPI ScrollWindowEx(HANDLE h, int dx, int dy, const RECT *scroll, const RECT *clip, HANDLE rgn,
                                 RECT *update, UINT flags)
{
    UNUSED(rgn);
    struct w32_window *w = w32_win(h);
    if (!w)
        return 0;
    RECT area = {0, 0, w->rect.w, w->rect.h};
    if (scroll)
        area = *scroll;
    if (clip) {
        area.left = MAX(area.left, clip->left);
        area.top = MAX(area.top, clip->top);
        area.right = MIN(area.right, clip->right);
        area.bottom = MIN(area.bottom, clip->bottom);
    }
    if (flags & 1)
        for (struct w32_window *c = w->child; c; c = c->sibling)
            if (!c->destroyed)
                move_window(c, c->rect.x + dx, c->rect.y + dy, c->rect.w, c->rect.h, true, false);
    if (flags & 2 || !(flags & ~1u))
        InvalidateRect(h, &area, (flags & 4) != 0);
    if (update)
        *update = area;
    return area.right > area.left && area.bottom > area.top ? 2 : 1;
}

static BOOL WINAPI ScrollWindow(HANDLE h, int dx, int dy, const RECT *scroll, const RECT *clip)
{
    return ScrollWindowEx(h, dx, dy, scroll, clip, NULL, NULL, scroll ? 2 : 3) != 0;
}

static BOOL WINAPI ScrollDC(HANDLE dc, int dx, int dy, const RECT *scroll, const RECT *clip, HANDLE rgn, RECT *update)
{
    UNUSED(dc);
    UNUSED(dx);
    UNUSED(dy);
    UNUSED(clip);
    UNUSED(rgn);
    if (update)
        *update = scroll ? *scroll : (RECT){0, 0, 0, 0};
    return TRUE;
}

static BOOL WINAPI IsWindowUnicode(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    return w && w->unicode;
}

static BOOL WINAPI ShowOwnedPopups(HANDLE h, BOOL show)
{
    struct w32_window *owner = w32_win(h);
    if (!owner)
        return FALSE;
    for (struct w32_window *it = windows; it; it = it->next_all)
        if (!it->destroyed && it->owner == owner && (it->style & WS_POPUP))
            ShowWindow(it, show ? 4 : 0);
    return TRUE;
}

/* MDI: the client keeps its children maximized, one shown at a time (programs show them as tabs), and tells them
   about activation; the frame's menu follows the active document */
enum {
    WS_EX_MDICHILD = 0x40,
    WM_MDICREATE = 0x220,
    WM_MDIDESTROY,
    WM_MDIACTIVATE,
    WM_MDIRESTORE,
    WM_MDINEXT,
    WM_MDIMAXIMIZE,
    WM_MDITILE,
    WM_MDICASCADE,
    WM_MDIICONARRANGE,
    WM_MDIGETACTIVE,
    WM_MDISETMENU = 0x230,
    WM_MDIREFRESHMENU = 0x234,
    WM_CHILDACTIVATE_ = 0x22,
};

struct mdi {
    HANDLE window_menu;
    UINT first;
    unsigned made;
    struct w32_window *active;
};

static struct mdi *mdi_of(struct w32_window *client)
{
    return client && client->proc == w32_mdiclient_proc ? client->list : NULL;
}

static bool mdi_child(struct w32_window *client, struct w32_window *c)
{
    return c && w32_win(c) && c->parent == client && (c->exstyle & WS_EX_MDICHILD);
}

static struct w32_window *mdi_active(struct w32_window *client)
{
    struct mdi *m = mdi_of(client);
    if (!m)
        return NULL;
    if (!mdi_child(client, m->active))
        m->active = NULL;
    return m->active;
}

static void mdi_fit(struct w32_window *client, struct w32_window *c)
{
    move_window(c, 0, 0, client->rect.w, client->rect.h, true, true);
}

static void mdi_activate(struct w32_window *client, struct w32_window *c)
{
    struct mdi *m = mdi_of(client);
    struct w32_window *old = mdi_active(client);
    if (!m || old == c || (c && !mdi_child(client, c)))
        return;
    m->active = c;
    bool visible = !old || old->visible;
    if (c) {
        mdi_fit(client, c);
        if (visible)
            show(c, SW_SHOWNA);
    }
    if (old) {
        show(old, SW_HIDE);
        w32_send(old, WM_MDIACTIVATE, (WPARAM)(uintptr_t)old, (LPARAM)(uintptr_t)c);
    }
    if (c) {
        w32_send(c, WM_CHILDACTIVATE_, 0, 0);
        w32_send(c, WM_MDIACTIVATE, (WPARAM)(uintptr_t)old, (LPARAM)(uintptr_t)c);
        if (c->visible)
            w32_set_focus(c);
    }
}

static struct w32_window *mdi_next(struct w32_window *client, struct w32_window *from, bool back)
{
    struct w32_window *first = NULL, *prev = NULL, *after = NULL, *last = NULL;
    bool seen = false;
    for (struct w32_window *c = client->child; c; c = c->sibling) {
        if (!mdi_child(client, c))
            continue;
        if (!first)
            first = c;
        if (c == from) {
            seen = true;
            prev = last;
        } else if (seen && !after) {
            after = c;
        }
        last = c;
    }
    struct w32_window *to = back ? (prev ? prev : last) : (after ? after : first);
    return to == from ? NULL : to;
}

static bool wide_text(const void *p)
{
    const uint8_t *b = p;
    return (uintptr_t)p >= 0x10000 && b[0] && !b[1];
}

static struct w32_window *mdi_create(struct w32_window *client, const uint32_t *mcs)
{
    struct mdi *m = mdi_of(client);
    if (!m || !mcs)
        return NULL;
    const void *cls = (const void *)(uintptr_t)mcs[0], *title = (const void *)(uintptr_t)mcs[1];
    bool unicode = wide_text(cls);
    char *c = unicode ? w32_narrow(cls) : NULL, *t = unicode && title ? w32_narrow(title) : NULL;
    DWORD style = (mcs[7] | WS_CHILD | WS_MAXIMIZE) & ~(DWORD)(0x00c00000u | 0x00040000u);
    HANDLE h = create_window(WS_EX_MDICHILD, c ? c : cls, unicode ? t : title, title, cls, style, 0, 0, client->rect.w,
                             client->rect.h, client, (HANDLE)(uintptr_t)(m->first + m->made++),
                             (HANDLE)(uintptr_t)mcs[2], (void *)mcs, unicode);
    w32_free(c);
    w32_free(t);
    struct w32_window *w = w32_win(h);
    if (w)
        mdi_activate(client, w);
    return w;
}

LRESULT WINAPI w32_mdiclient_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return 0;
    struct mdi *m = w->list;
    switch (msg) {
    case WM_CREATE: {
        const CREATESTRUCT *cs = (const CREATESTRUCT *)lp;
        const uint32_t *ccs = cs ? cs->lpCreateParams : NULL;
        if (!m && !(m = w->list = w32_zalloc(sizeof(*m))))
            return -1;
        if (ccs) {
            m->window_menu = (HANDLE)(uintptr_t)ccs[0];
            m->first = ccs[1];
        }
        return 0;
    }
    case WM_MDICREATE: return (LRESULT)(uintptr_t)mdi_create(w, (const uint32_t *)lp);
    case WM_MDIDESTROY: {
        struct w32_window *c = w32_win((HANDLE)wp);
        if (!mdi_child(w, c))
            return 0;
        if (c == mdi_active(w))
            mdi_activate(w, mdi_next(w, c, false));
        w32_destroy_window(c);
        return 0;
    }
    case WM_MDIACTIVATE: mdi_activate(w, w32_win((HANDLE)wp)); return 0;
    case WM_MDINEXT: {
        struct w32_window *from = wp ? w32_win((HANDLE)wp) : mdi_active(w);
        if (from)
            mdi_activate(w, mdi_next(w, from, lp != 0));
        return 0;
    }
    case WM_MDIGETACTIVE:
        if (lp)
            *(BOOL *)lp = FALSE;
        return (LRESULT)(uintptr_t)mdi_active(w);
    case WM_MDIRESTORE:
    case WM_MDIMAXIMIZE: return 0;
    case WM_MDITILE:
    case WM_MDICASCADE:
    case WM_MDIICONARRANGE: return TRUE;
    case WM_MDISETMENU: {
        struct w32_window *frame = w->parent;
        HANDLE old = frame ? frame->menu : NULL;
        if (frame && wp) {
            frame->menu = (HANDLE)wp;
            apply_menu(frame);
        }
        if (m && lp)
            m->window_menu = (HANDLE)lp;
        return (LRESULT)(uintptr_t)old;
    }
    case WM_MDIREFRESHMENU: return (LRESULT)(uintptr_t)(w->parent ? w->parent->menu : NULL);
    case WM_SIZE:
        for (struct w32_window *c = w->child; c; c = c->sibling)
            if (mdi_child(w, c))
                mdi_fit(w, c);
        return 0;
    case 0x82: /* WM_NCDESTROY */
        w32_free(w->list);
        w->list = NULL;
        break;
    }
    return w32_def_window_proc(h, msg, wp, lp);
}

static LRESULT WINAPI DefFrameProcW(HANDLE h, HANDLE client_h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct w32_window *client = w32_win(client_h);
    struct mdi *m = mdi_of(client);
    if (m && msg == WM_SIZE) {
        struct w32_window *w = w32_win(h);
        if (w)
            move_window(client, 0, 0, w->rect.w, w->rect.h, true, true);
        return DefWindowProcW(h, msg, wp, lp);
    }
    if (m && msg == WM_COMMAND && !lp && (UINT)(uint16_t)wp >= m->first && (UINT)(uint16_t)wp < m->first + m->made) {
        for (struct w32_window *c = client->child; c; c = c->sibling)
            if (mdi_child(client, c) && c->id == (intptr_t)(uint16_t)wp)
                mdi_activate(client, c);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT WINAPI DefMDIChildProcW(HANDLE h, UINT msg, WPARAM wp, LPARAM lp)
{
    struct w32_window *w = w32_win(h), *client = w ? w->parent : NULL;
    if (mdi_of(client) && mdi_child(client, w)) {
        switch (msg) {
        case WM_SETFOCUS:
        case WM_CHILDACTIVATE_:
            if (mdi_active(client) != w)
                mdi_activate(client, w);
            break;
        case WM_SHOWWINDOW:
            if (wp && mdi_active(client) != w)
                mdi_activate(client, w);
            break;
        case WM_CLOSE: w32_send(client, WM_MDIDESTROY, (WPARAM)(uintptr_t)w, 0); return 0;
        }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static HANDLE WINAPI CreateMDIWindowW(const void *cls, const void *title, DWORD style, int x, int y, int cx, int cy,
                                      HANDLE parent, HANDLE inst, LPARAM lp)
{
    uint32_t mcs[9] = {(uint32_t)(uintptr_t)cls, (uint32_t)(uintptr_t)title, (uint32_t)(uintptr_t)inst, (uint32_t)x,
                       (uint32_t)y, (uint32_t)cx, (uint32_t)cy, style, (uint32_t)lp};
    return mdi_create(w32_win(parent), mcs);
}

static BOOL WINAPI TranslateMDISysAccel(HANDLE client, MSG *msg)
{
    UNUSED(client);
    UNUSED(msg);
    return FALSE;
}

static W32_STATE HANDLE current_cursor;

static HANDLE WINAPI SetCursor(HANDLE cursor)
{
    HANDLE old = current_cursor;
    current_cursor = cursor;
    return old;
}

static HANDLE WINAPI GetCursor(void)
{
    return current_cursor ? current_cursor : LoadCursorA(NULL, (LPCSTR)32512);
}

static BOOL WINAPI DestroyCursor(HANDLE cursor)
{
    if (cursor == current_cursor)
        current_cursor = NULL;
    return TRUE;
}

static const struct {
    uint8_t scan;
    const char *name;
} key_names[] = {
    {0x01, "Esc"}, {0x0e, "Backspace"}, {0x0f, "Tab"}, {0x1c, "Enter"}, {0x1d, "Ctrl"}, {0x2a, "Shift"},
    {0x36, "Right Shift"}, {0x38, "Alt"}, {0x39, "Space"}, {0x3a, "Caps Lock"}, {0x45, "Num Lock"},
    {0x46, "Scroll Lock"}, {0x47, "Home"}, {0x48, "Up"}, {0x49, "Page Up"}, {0x4b, "Left"}, {0x4d, "Right"},
    {0x4f, "End"}, {0x50, "Down"}, {0x51, "Page Down"}, {0x52, "Insert"}, {0x53, "Delete"},
};

static int key_name_text(LONG lp, char *out, int cap)
{
    unsigned scan = (unsigned)lp >> 16 & 0xff;
    const char *name = NULL;
    char buf[8];
    for (size_t i = 0; i < ARRAY_SIZE(key_names); i++)
        if (key_names[i].scan == scan)
            name = key_names[i].name;
    static const char row1[] = "1234567890-=", row2[] = "QWERTYUIOP[]", row3[] = "ASDFGHJKL;'`", row4[] = "\\ZXCVBNM,./";
    if (!name && scan >= 0x3b && scan <= 0x44) {
        buf[0] = 'F';
        buf[1] = (char)('1' + scan - 0x3b);
        buf[2] = 0;
        if (scan == 0x44)
            str_copy(buf, "F10", sizeof(buf));
        name = buf;
    } else if (!name && (scan == 0x57 || scan == 0x58)) {
        name = scan == 0x57 ? "F11" : "F12";
    } else if (!name) {
        char c = scan >= 0x02 && scan <= 0x0d ? row1[scan - 0x02]
                 : scan >= 0x10 && scan <= 0x1b ? row2[scan - 0x10]
                 : scan >= 0x1e && scan <= 0x29 ? row3[scan - 0x1e]
                 : scan >= 0x2b && scan <= 0x35 ? row4[scan - 0x2b]
                                                : 0;
        if (!c)
            return 0;
        buf[0] = c;
        buf[1] = 0;
        name = buf;
    }
    str_copy(out, name, (size_t)cap);
    return (int)strlen(out);
}

static int WINAPI GetKeyNameTextA(LONG lp, LPSTR out, int cap)
{
    return out && cap > 0 ? key_name_text(lp, out, cap) : 0;
}

static int WINAPI GetKeyNameTextW(LONG lp, LPWSTR out, int cap)
{
    char name[32];
    int n = out && cap > 0 ? key_name_text(lp, name, sizeof(name)) : 0;
    if (!n)
        return 0;
    n = MIN(n, cap - 1);
    for (int i = 0; i < n; i++)
        out[i] = (WCHAR)(uint8_t)name[i];
    out[n] = 0;
    return n;
}

static HANDLE WINAPI LoadKeyboardLayoutW(LPCWSTR id, UINT flags)
{
    UNUSED(flags);
    unsigned v = 0;
    for (int i = 0; id && id[i] && i < 8; i++) {
        WCHAR c = id[i];
        v = v << 4 | (unsigned)(c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
    }
    v &= 0xffff;
    return (HANDLE)(uintptr_t)(v ? (v << 16 | v) : 0x04090409u);
}

static int WINAPI ShowCursor(BOOL show)
{
    cursor_count += show ? 1 : -1;
    pointer_follow_front();
    return cursor_count;
}


static struct w32_menu *menu_of(HANDLE h)
{
    struct w32_menu *m = h;
    return m && m->magic == MENU_MAGIC ? m : NULL;
}

static HANDLE WINAPI CreateMenu(void)
{
    struct w32_menu *m = w32_zalloc(sizeof(*m));
    if (m)
        m->magic = MENU_MAGIC;
    return m;
}

static BOOL WINAPI DestroyMenu(HANDLE h)
{
    struct w32_menu *m = menu_of(h);
    if (m)
        m->magic = 0;
    return m != NULL;
}

static BOOL insert_item(struct w32_menu *m, int at, UINT flags, uintptr_t id, const char *text)
{
    if (!m || m->count >= MAX_MENU_ITEMS)
        return FALSE;
    if (at < 0 || at > m->count)
        at = m->count;
    memmove(&m->items[at + 1], &m->items[at], sizeof(m->items[0]) * (size_t)(m->count - at));
    struct w32_menu_item *it = &m->items[at];
    memset(it, 0, sizeof(*it));
    it->flags = flags;
    if (flags & MF_POPUP)
        it->sub = menu_of((HANDLE)id);
    else
        it->id = id;
    if (flags & MF_OWNERDRAW)
        it->data = (uint32_t)(uintptr_t)text;
    else if (!(flags & MF_SEPARATOR) && text && (uintptr_t)text >= 0x10000)
        str_copy(it->text, text, sizeof(it->text));
    m->count++;
    return TRUE;
}

HANDLE w32_menu_new(void)
{
    struct w32_menu *m = w32_zalloc(sizeof(*m));
    if (m)
        m->magic = MENU_MAGIC;
    return m;
}

bool w32_menu_append(HANDLE h, UINT flags, uintptr_t id, const char *text)
{
    return insert_item(menu_of(h), -1, flags, id, text);
}

static BOOL WINAPI AppendMenuA(HANDLE h, UINT flags, uintptr_t id, LPCSTR text)
{
    return insert_item(menu_of(h), -1, flags, id, text);
}

/* the string of a W call, or for an owner-drawn item its data as it came */
static char *menu_text(LPCWSTR text, UINT flags, const char **pass)
{
    char *n = text && (uintptr_t)text >= 0x10000 && !(flags & (MF_SEPARATOR | 0x0104)) ? w32_narrow(text) : NULL;
    *pass = flags & MF_OWNERDRAW ? (const char *)text : n;
    return n;
}

static BOOL WINAPI AppendMenuW(HANDLE h, UINT flags, uintptr_t id, LPCWSTR text)
{
    const char *pass;
    char *n = menu_text(text, flags, &pass);
    BOOL ok = insert_item(menu_of(h), -1, flags, id, pass);
    w32_free(n);
    return ok;
}

static BOOL WINAPI InsertMenuA(HANDLE h, UINT pos, UINT flags, uintptr_t id, LPCSTR text)
{
    return insert_item(menu_of(h), (flags & 0x400) ? (int)pos : -1, flags & ~0x400u, id, text);
}

static void label_of(const char *text, char *label, size_t cap, char *shortcut, size_t scap)
{
    size_t n = 0;
    shortcut[0] = 0;
    for (const char *p = text; *p && n + 1 < cap; p++) {
        if (*p == '\t') {
            str_copy(shortcut, p + 1, scap);
            break;
        }
        if (*p == '&' && p[1] != '&')
            continue;
        label[n++] = *p;
    }
    label[n] = 0;
}

/* a wide string of letters at p, as owner-drawn menus keep their captions */
static bool caption_at(const void *p, char *out, size_t cap)
{
    if ((uintptr_t)p < 0x10000 || !w32_readable(p, 4))
        return false;
    const uint16_t *s = p;
    size_t n = 0;
    for (; n + 1 < cap; n++) {
        if (((uintptr_t)(s + n) & 4095) == 0 && !w32_readable(s + n, 2))
            return false;
        if (!s[n])
            break;
        /* text, not the halves of a pointer: ASCII, Latin and Cyrillic letters only */
        if ((s[n] < 0x20 && s[n] != '\t') || (s[n] >= 0x7f && s[n] < 0xa0) || s[n] > 0x52f)
            return false;
        out[n] = s[n] < 0x80 ? (char)s[n] : '?';
    }
    out[n] = 0;
    return n > 0 && n + 1 < cap;
}

/* the text of an item; an owner-drawn one without text shows the caption its data points at (BCMenu and other menu
   classes keep a wide string first in the item data) */
static const char *item_label(struct w32_menu_item *it)
{
    if (it->text[0] || !(it->flags & MF_OWNERDRAW) || !it->data)
        return it->text;
    const void *data = (const void *)(uintptr_t)it->data;
    if ((caption_at(data, it->text, sizeof(it->text))) ||
        (w32_readable(data, 4) && caption_at((const void *)(uintptr_t) * (const uint32_t *)data, it->text, sizeof(it->text))))
        return it->text;
    it->text[0] = 0;
    return it->text;
}

static void apply_menu(struct w32_window *w)
{
    struct w32_menu *m = menu_of(w->menu);
    if (!w->wm)
        return;
    if (!m) {
        wm_set_menus(w->wm, NULL, 0);
        return;
    }
    /* in kernel memory: the desktop paints the menu bar while another program's memory is mapped */
    if (!w->bar && !(w->bar = kzalloc(sizeof(struct menu_bar))))
        return;
    struct menu_bar *bar = w->bar;
    int count = 0;
    for (int i = 0; i < m->count && count < MAX_MENUS; i++) {
        struct w32_menu_item *top = &m->items[i];
        if (!top->sub)
            continue;
        int n = 0;
        for (int k = 0; k < top->sub->count && n < MAX_MENU_ITEMS; k++, n++) {
            struct w32_menu_item *it = &top->sub->items[k];
            struct menu_item *out = &bar->items[count][n];
            if (it->flags & MF_SEPARATOR) {
                *out = (struct menu_item){"", 0, NULL};
                continue;
            }
            label_of(item_label(it), bar->labels[count][n], sizeof(bar->labels[count][n]), bar->shortcuts[count][n],
                     sizeof(bar->shortcuts[count][n]));
            out->label = bar->labels[count][n];
            out->key = (it->flags & (MF_GRAYED | MF_DISABLED)) || it->sub ? -1 : KEY_COMMAND((int)(it->id & 0xffff));
            out->shortcut = bar->shortcuts[count][n][0] ? bar->shortcuts[count][n] : NULL;
        }
        char dummy[4];
        label_of(item_label(top), bar->labels[count][MAX_MENU_ITEMS - 1], sizeof(bar->labels[0][0]), dummy, sizeof(dummy));
        bar->menus[count] = (struct app_menu){bar->labels[count][MAX_MENU_ITEMS - 1], bar->items[count], n};
        count++;
    }
    wm_set_menus(w->wm, bar->menus, count);
}

static BOOL WINAPI SetMenu(HANDLE h, HANDLE menu)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    w->menu = menu;
    apply_menu(w);
    return TRUE;
}

static HANDLE WINAPI GetMenu(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    return w ? w->menu : NULL;
}

static BOOL WINAPI DrawMenuBar(HANDLE h)
{
    struct w32_window *w = w32_win(h);
    if (w)
        apply_menu(w);
    return w != NULL;
}

static HANDLE WINAPI GetSubMenu(HANDLE h, int pos)
{
    struct w32_menu *m = menu_of(h);
    return m && pos >= 0 && pos < m->count ? m->items[pos].sub : NULL;
}

static struct w32_menu_item *find_item(struct w32_menu *m, UINT id, UINT flags)
{
    if (!m)
        return NULL;
    if (flags & 0x400)
        return id < (UINT)m->count ? &m->items[id] : NULL;
    for (int i = 0; i < m->count; i++) {
        if (!m->items[i].sub && m->items[i].id == id)
            return &m->items[i];
        struct w32_menu_item *it = m->items[i].sub ? find_item(m->items[i].sub, id, flags) : NULL;
        if (it)
            return it;
    }
    return NULL;
}

static DWORD WINAPI CheckMenuItem(HANDLE h, UINT id, UINT flags)
{
    struct w32_menu_item *it = find_item(menu_of(h), id, flags);
    if (!it)
        return 0xffffffffu;
    DWORD old = it->flags & MF_CHECKED;
    it->flags = (it->flags & ~(unsigned)MF_CHECKED) | (flags & MF_CHECKED);
    return old;
}

static BOOL WINAPI EnableMenuItem(HANDLE h, UINT id, UINT flags)
{
    struct w32_menu_item *it = find_item(menu_of(h), id, flags);
    if (!it)
        return -1;
    BOOL old = (BOOL)(it->flags & (MF_GRAYED | MF_DISABLED));
    it->flags = (it->flags & ~(unsigned)(MF_GRAYED | MF_DISABLED)) | (flags & (MF_GRAYED | MF_DISABLED));
    for (struct w32_window *w = windows; w; w = w->next_all)
        if (!w->destroyed && w->menu == h)
            apply_menu(w);
    return old;
}

static UINT WINAPI GetMenuState(HANDLE h, UINT id, UINT flags)
{
    struct w32_menu_item *it = find_item(menu_of(h), id, flags);
    if (!it)
        return 0xffffffffu;
    return (it->flags & (MF_CHECKED | MF_GRAYED | MF_DISABLED)) | (it->sub ? 0x10 | (UINT)it->sub->count << 8 : 0);
}

static BOOL WINAPI IsMenu(HANDLE h)
{
    return menu_of(h) != NULL;
}

static HANDLE WINAPI CopyImage(HANDLE h, UINT type, int cx, int cy, UINT flags)
{
    UNUSED(flags);
    return type == 1 || type == 2 ? w32_icon_copy(h, cx, cy) : h;
}

static int WINAPI GetMenuItemCount(HANDLE h)
{
    struct w32_menu *m = menu_of(h);
    return m ? m->count : -1;
}

#define MF_BYPOSITION 0x0400
#define MF_DEFAULT 0x1000
#define MENU_TYPE_BITS (MF_SEPARATOR | 0x0200 | 0x0100 | 0x0004 | 0x0020 | 0x0040)
#define MENU_STATE_BITS (MF_GRAYED | MF_DISABLED | MF_CHECKED | MF_DEFAULT | 0x0080)

static struct w32_menu *locate(struct w32_menu *m, UINT item, UINT flags, int *at)
{
    if (!m)
        return NULL;
    if (flags & MF_BYPOSITION) {
        *at = (int)item;
        return item < (UINT)m->count ? m : NULL;
    }
    for (int i = 0; i < m->count; i++) {
        if (!m->items[i].sub && m->items[i].id == item) {
            *at = i;
            return m;
        }
        struct w32_menu *in = locate(m->items[i].sub, item, flags, at);
        if (in)
            return in;
    }
    return NULL;
}

/* like SetMenuItemInfo underneath: without MF_POPUP the item keeps its submenu (BCMenu relabels its menu bar so) */
static void set_item(struct w32_menu_item *it, UINT flags, uintptr_t id, const char *text)
{
    struct w32_menu *keep = (flags & MF_POPUP) ? NULL : it->sub;
    it->flags = (flags & ~(unsigned)MF_BYPOSITION) | (keep ? MF_POPUP : 0);
    it->sub = (flags & MF_POPUP) ? menu_of((HANDLE)id) : keep;
    it->id = (flags & MF_POPUP) ? 0 : id;
    if (flags & MF_OWNERDRAW)
        it->data = (uint32_t)(uintptr_t)text;
    else if (flags & MF_SEPARATOR)
        it->text[0] = 0;
    else if (text && (uintptr_t)text >= 0x10000)
        str_copy(it->text, text, sizeof(it->text));
}

static BOOL WINAPI InsertMenuW(HANDLE h, UINT pos, UINT flags, uintptr_t id, LPCWSTR text)
{
    const char *pass;
    char *n = menu_text(text, flags, &pass);
    struct w32_menu *m = menu_of(h);
    int at = -1;
    if (m && !(flags & MF_BYPOSITION) && !locate(m, pos, 0, &at))
        at = -1;
    struct w32_menu *in = m && at >= 0 && !(flags & MF_BYPOSITION) ? locate(m, pos, 0, &at) : m;
    BOOL ok = insert_item(in, (flags & MF_BYPOSITION) ? (pos == 0xffffffffu ? -1 : (int)pos) : at, flags & ~0x400u, id,
                          pass);
    w32_free(n);
    return ok;
}

static BOOL modify(HANDLE h, UINT pos, UINT flags, uintptr_t id, const char *text)
{
    int at;
    struct w32_menu *m = locate(menu_of(h), pos, flags, &at);
    if (!m)
        return FALSE;
    set_item(&m->items[at], flags, id, text);
    return TRUE;
}

static BOOL WINAPI ModifyMenuA(HANDLE h, UINT pos, UINT flags, uintptr_t id, LPCSTR text)
{
    return modify(h, pos, flags, id, (flags & 0x0104) && !(flags & MF_OWNERDRAW) ? NULL : text);
}

static BOOL WINAPI ModifyMenuW(HANDLE h, UINT pos, UINT flags, uintptr_t id, LPCWSTR text)
{
    const char *pass;
    char *n = menu_text(text, flags, &pass);
    BOOL ok = modify(h, pos, flags, id, pass);
    w32_free(n);
    return ok;
}

static BOOL remove_item(HANDLE h, UINT pos, UINT flags, bool destroy)
{
    int at;
    struct w32_menu *m = locate(menu_of(h), pos, flags, &at);
    if (!m) {
        w32_set_error(1456);
        return FALSE;
    }
    if (destroy && m->items[at].sub)
        m->items[at].sub->magic = 0;
    memmove(&m->items[at], &m->items[at + 1], sizeof(m->items[0]) * (size_t)(m->count - at - 1));
    m->count--;
    return TRUE;
}

static BOOL WINAPI RemoveMenu(HANDLE h, UINT pos, UINT flags)
{
    return remove_item(h, pos, flags, false);
}

static BOOL WINAPI DeleteMenu(HANDLE h, UINT pos, UINT flags)
{
    return remove_item(h, pos, flags, true);
}

static UINT WINAPI GetMenuItemID(HANDLE h, int pos)
{
    struct w32_menu *m = menu_of(h);
    if (!m || pos < 0 || pos >= m->count || m->items[pos].sub)
        return 0xffffffffu;
    return (UINT)m->items[pos].id;
}

static int WINAPI GetMenuStringA(HANDLE h, UINT item, char *out, int max, UINT flags)
{
    int at;
    struct w32_menu *m = locate(menu_of(h), item, flags, &at);
    if (!m)
        return 0;
    const char *t = m->items[at].text;
    if (!out || max <= 0)
        return (int)strlen(t);
    str_copy(out, t, (size_t)max);
    return (int)strlen(out);
}

static int WINAPI GetMenuStringW(HANDLE h, UINT item, WCHAR *out, int max, UINT flags)
{
    int at;
    struct w32_menu *m = locate(menu_of(h), item, flags, &at);
    if (!m)
        return 0;
    const char *t = m->items[at].text;
    if (!out || max <= 0)
        return (int)w32_cp_to_wide(t, (int)strlen(t), NULL, 0, 1);
    size_t n = w32_cp_to_wide(t, (int)strlen(t), out, (size_t)max - 1, 1);
    n = MIN(n, (size_t)max - 1);
    out[n] = 0;
    return (int)n;
}

static BOOL WINAPI CheckMenuRadioItem(HANDLE h, UINT first, UINT last, UINT check, UINT flags)
{
    struct w32_menu *m = menu_of(h);
    bool found = false;
    for (UINT k = first; m && k <= last; k++) {
        int at;
        struct w32_menu *in = locate(m, k, flags, &at);
        if (!in)
            continue;
        struct w32_menu_item *it = &in->items[at];
        it->flags &= ~(unsigned)MF_CHECKED;
        if (k == check) {
            it->flags |= MF_CHECKED | 0x0200;
            found = true;
        }
        if (k == 0xffffffffu)
            break;
    }
    return found;
}

static BOOL WINAPI SetMenuDefaultItem(HANDLE h, UINT item, UINT by_pos)
{
    struct w32_menu *m = menu_of(h);
    if (!m)
        return FALSE;
    for (int i = 0; i < m->count; i++)
        m->items[i].flags &= ~(unsigned)MF_DEFAULT;
    if (item == 0xffffffffu)
        return TRUE;
    int at;
    struct w32_menu *in = locate(m, item, by_pos ? MF_BYPOSITION : 0, &at);
    if (in != m)
        return FALSE;
    m->items[at].flags |= MF_DEFAULT;
    return TRUE;
}

static UINT WINAPI GetMenuDefaultItem(HANDLE h, UINT by_pos, UINT flags)
{
    UNUSED(flags);
    struct w32_menu *m = menu_of(h);
    for (int i = 0; m && i < m->count; i++)
        if (m->items[i].flags & MF_DEFAULT)
            return by_pos ? (UINT)i : (UINT)m->items[i].id;
    return 0xffffffffu;
}

/* MENUITEMINFO: cbSize, fMask, fType, fState, wID, hSubMenu, hbmpChecked, hbmpUnchecked, dwItemData, dwTypeData, cch */
enum { MII_MASK = 1, MII_TYPE, MII_STATE, MII_ID, MII_SUB, MII_DATA = 8, MII_TEXT, MII_CCH };

static void info_text(uint32_t *info, const char *text, bool wide)
{
    if (!info[MII_TEXT] || !info[MII_CCH]) {
        info[MII_CCH] = (uint32_t)(wide ? w32_cp_to_wide(text, (int)strlen(text), NULL, 0, 1) : strlen(text));
        return;
    }
    size_t cap = info[MII_CCH], n;
    if (wide) {
        WCHAR *out = (WCHAR *)(uintptr_t)info[MII_TEXT];
        n = MIN(w32_cp_to_wide(text, (int)strlen(text), out, cap - 1, 1), cap - 1);
        out[n] = 0;
    } else {
        char *out = (char *)(uintptr_t)info[MII_TEXT];
        str_copy(out, text, cap);
        n = strlen(out);
    }
    info[MII_CCH] = (uint32_t)n;
}

static BOOL get_item_info(HANDLE h, UINT item, BOOL by_pos, uint32_t *info, bool wide)
{
    int at;
    struct w32_menu *m = info ? locate(menu_of(h), item, by_pos ? MF_BYPOSITION : 0, &at) : NULL;
    if (!m) {
        w32_set_error(1456);
        return FALSE;
    }
    struct w32_menu_item *it = &m->items[at];
    uint32_t mask = info[MII_MASK];
    if (mask & 0x111)
        info[MII_TYPE] = it->flags & MENU_TYPE_BITS;
    if (mask & 1)
        info[MII_STATE] = it->flags & MENU_STATE_BITS;
    if (mask & 2)
        info[MII_ID] = (uint32_t)it->id;
    if (mask & 4)
        info[MII_SUB] = (uint32_t)(uintptr_t)it->sub;
    if (mask & 0x20)
        info[MII_DATA] = it->data;
    if (mask & 0x50)
        info_text(info, it->text, wide);
    return TRUE;
}

static BOOL WINAPI GetMenuItemInfoW(HANDLE h, UINT item, BOOL by_pos, uint32_t *info)
{
    return get_item_info(h, item, by_pos, info, true);
}

static BOOL WINAPI GetMenuItemInfoA(HANDLE h, UINT item, BOOL by_pos, uint32_t *info)
{
    return get_item_info(h, item, by_pos, info, false);
}

static void apply_item_info(struct w32_menu_item *it, const uint32_t *info, bool wide)
{
    uint32_t mask = info[MII_MASK];
    if (mask & 0x110)
        it->flags = (it->flags & ~(unsigned)MENU_TYPE_BITS) | (info[MII_TYPE] & MENU_TYPE_BITS);
    if (mask & 1)
        it->flags = (it->flags & ~(unsigned)MENU_STATE_BITS) | (info[MII_STATE] & MENU_STATE_BITS);
    if (mask & 2)
        it->id = info[MII_ID];
    if (mask & 4) {
        it->sub = menu_of((HANDLE)(uintptr_t)info[MII_SUB]);
        it->flags = it->sub ? it->flags | MF_POPUP : it->flags & ~(unsigned)MF_POPUP;
    }
    if (mask & 0x20)
        it->data = info[MII_DATA];
    bool text = (mask & 0x40) || ((mask & 0x10) && !(info[MII_TYPE] & 0x904));
    if (text && info[MII_TEXT] >= 0x10000) {
        if (wide) {
            char *n = w32_narrow((const WCHAR *)(uintptr_t)info[MII_TEXT]);
            if (n)
                str_copy(it->text, n, sizeof(it->text));
            w32_free(n);
        } else {
            str_copy(it->text, (const char *)(uintptr_t)info[MII_TEXT], sizeof(it->text));
        }
    }
    if (it->flags & MF_SEPARATOR)
        it->text[0] = 0;
}

static BOOL set_item_info(HANDLE h, UINT item, BOOL by_pos, const uint32_t *info, bool wide)
{
    int at;
    struct w32_menu *m = info ? locate(menu_of(h), item, by_pos ? MF_BYPOSITION : 0, &at) : NULL;
    if (!m) {
        w32_set_error(1456);
        return FALSE;
    }
    apply_item_info(&m->items[at], info, wide);
    return TRUE;
}

static BOOL WINAPI SetMenuItemInfoW(HANDLE h, UINT item, BOOL by_pos, const uint32_t *info)
{
    return set_item_info(h, item, by_pos, info, true);
}

static BOOL WINAPI SetMenuItemInfoA(HANDLE h, UINT item, BOOL by_pos, const uint32_t *info)
{
    return set_item_info(h, item, by_pos, info, false);
}

static BOOL insert_item_info(HANDLE h, UINT item, BOOL by_pos, const uint32_t *info, bool wide)
{
    struct w32_menu *m = menu_of(h);
    if (!m || !info)
        return FALSE;
    int at = by_pos ? (item >= (UINT)m->count ? -1 : (int)item) : -1;
    struct w32_menu *in = m;
    if (!by_pos && !(in = locate(m, item, 0, &at))) {
        in = m;
        at = -1;
    }
    if (!insert_item(in, at, 0, 0, NULL))
        return FALSE;
    apply_item_info(&in->items[at < 0 ? in->count - 1 : at], info, wide);
    return TRUE;
}

static BOOL WINAPI InsertMenuItemW(HANDLE h, UINT item, BOOL by_pos, const uint32_t *info)
{
    return insert_item_info(h, item, by_pos, info, true);
}

static BOOL WINAPI InsertMenuItemA(HANDLE h, UINT item, BOOL by_pos, const uint32_t *info)
{
    return insert_item_info(h, item, by_pos, info, false);
}

/* Popup menus open as desktop menus; the call waits for a pick like Windows' modal menu loop. */
struct popup_result {
    volatile bool done;
    volatile int index;
};

static W32_STATE struct popup_result *popup_wait;

static void popup_pick(struct window *owner, int index)
{
    UNUSED(owner);
    if (popup_wait) {
        popup_wait->index = index;
        popup_wait->done = true;
    }
    w32_kick_all();
}

#define POPUP_MAX 48

static struct w32_menu_item *popup_track(struct w32_menu *m, int x, int y, struct w32_window *owner)
{
    if (!m || !m->count || !gui_active())
        return NULL;
    if (owner)
        w32_send(owner, WM_INITMENUPOPUP, (WPARAM)m, 0);
    struct menu_item *items = kzalloc(sizeof(*items) * POPUP_MAX);
    char(*labels)[2][64] = kzalloc(sizeof(*labels) * POPUP_MAX);
    if (!items || !labels) {
        kfree(items);
        kfree(labels);
        return NULL;
    }
    int n = MIN(m->count, POPUP_MAX);
    for (int i = 0; i < n; i++) {
        struct w32_menu_item *it = &m->items[i];
        if (it->flags & MF_SEPARATOR) {
            items[i] = (struct menu_item){"", 0, NULL};
            continue;
        }
        char text[64];
        label_of(it->text, text, sizeof(text), labels[i][1], sizeof(labels[i][1]));
        ksnprintf(labels[i][0], sizeof(labels[i][0]), "%s%s%s", (it->flags & MF_CHECKED) ? "* " : "", text,
                 it->sub ? "  >" : "");
        items[i].label = labels[i][0];
        items[i].key = (it->flags & (MF_GRAYED | MF_DISABLED)) ? -1 : i;
        items[i].shortcut = labels[i][1][0] ? labels[i][1] : NULL;
    }
    int index = w32_popup_choose(items, n, x, y);
    kfree(items);
    kfree(labels);
    if (index < 0 || index >= m->count)
        return NULL;
    struct w32_menu_item *it = &m->items[index];
    return it->sub ? popup_track(it->sub, x + 24, y + 12, owner) : it;
}

int w32_popup_choose(const struct menu_item *items, int n, int x, int y)
{
    if (!gui_active())
        return -1;
    struct popup_result result = {false, -1};
    struct popup_result *saved = popup_wait;
    popup_wait = &result;
    struct window *menu = ui_menu_items(NULL, x, y, items, n, popup_pick);
    while (menu && !result.done && wm_window_alive(menu)) {
        MSG msg;
        if (!next_message(&msg, NULL, 0, 0, true)) {
            w32_block();
            continue;
        }
        if (msg.message == WM_QUIT) {
            PostQuitMessage((int)msg.wParam);
            break;
        }
        bool input = (msg.message >= WM_KEYDOWN && msg.message <= WM_SYSCHAR) ||
                     (msg.message >= WM_MOUSEMOVE && msg.message <= WM_MOUSEWHEEL);
        if (!input) {
            extern LRESULT WINAPI w32_dispatch(const MSG *msg);
            w32_dispatch(&msg);
        }
    }
    popup_wait = saved;
    if (menu && wm_window_alive(menu))
        wm_destroy(menu);
    return result.index;
}

static BOOL WINAPI TrackPopupMenuEx(HANDLE h, UINT flags, int x, int y, HANDLE hwnd, const void *params)
{
    UNUSED(params);
    struct w32_menu *m = menu_of(h);
    struct w32_window *owner = w32_win(hwnd);
    if (!m) {
        w32_set_error(1401);
        return FALSE;
    }
    struct w32_menu_item *it = popup_track(m, x, y, (flags & 0x80) ? NULL : owner);
    UINT id = it ? (UINT)it->id : 0;
    if (flags & 0x100)
        return (BOOL)id;
    if (it && owner && !(flags & 0x80))
        w32_post(owner, WM_COMMAND, id & 0xffff, 0);
    return it != NULL;
}

static BOOL WINAPI TrackPopupMenu(HANDLE h, UINT flags, int x, int y, int reserved, HANDLE hwnd, const void *rect)
{
    UNUSED(reserved);
    return TrackPopupMenuEx(h, flags, x, y, hwnd, rect);
}

/* the window menu: Restore, Move, Size, Minimize, Maximize, Close; programs add to it or gray items out */
static HANDLE WINAPI GetSystemMenu(HANDLE h, BOOL revert)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return NULL;
    if (revert) {
        if (w->sysmenu)
            DestroyMenu(w->sysmenu);
        w->sysmenu = NULL;
        return NULL;
    }
    if (!w->sysmenu && (w->sysmenu = CreateMenu())) {
        struct w32_menu *m = menu_of(w->sysmenu);
        insert_item(m, -1, 0, SC_RESTORE, "&Restore");
        insert_item(m, -1, 0, SC_MOVE, "&Move");
        insert_item(m, -1, 0, SC_SIZE, "&Size");
        insert_item(m, -1, 0, SC_MINIMIZE, "Mi&nimize");
        insert_item(m, -1, 0, SC_MAXIMIZE, "Ma&ximize");
        insert_item(m, -1, MF_SEPARATOR, 0, NULL);
        insert_item(m, -1, 0, SC_CLOSE, "&Close\tAlt+F4");
    }
    return w->sysmenu;
}

static void system_menu(struct w32_window *w, int x, int y)
{
    struct w32_menu *m = menu_of(GetSystemMenu(w, FALSE));
    if (!m)
        return;
    bool max = w->wm && (w->wm->flags & WIN_MAXIMIZED);
    for (int i = 0; i < m->count; i++) {
        struct w32_menu_item *it = &m->items[i];
        bool off = (it->id == SC_RESTORE && !max) || ((it->id == SC_MAXIMIZE || it->id == SC_SIZE) && max) ||
                   it->id == SC_MOVE || (it->id == SC_SIZE && !(w->style & WS_THICKFRAME)) ||
                   (it->id == SC_MAXIMIZE && !(w->style & WS_MAXIMIZEBOX)) ||
                   (it->id == SC_MINIMIZE && !(w->style & WS_MINIMIZEBOX));
        if (it->id >= SC_SIZE && !(it->flags & MF_SEPARATOR))
            it->flags = (it->flags & ~(unsigned)MF_GRAYED) | (off ? MF_GRAYED : 0);
    }
    struct w32_menu_item *it = popup_track(m, x, y, w);
    if (it && w32_win(w))
        w32_post(w, WM_SYSCOMMAND, it->id, (LPARAM)((uint32_t)(uint16_t)x | (uint32_t)(uint16_t)y << 16));
}

struct box_result {
    volatile bool done;
    volatile int choice;
};

static W32_STATE struct box_result *box;

static void box_pick(struct window *owner, int index)
{
    UNUSED(owner);
    if (box) {
        box->choice = index;
        box->done = true;
    }
}

int w32_gui_message_box(const char *text, const char *caption, UINT type)
{
    static const char *const sets[6][3] = {{"OK"},          {"Cancel", "OK"},        {"Abort", "Retry", "Ignore"},
                                           {"Cancel", "No", "Yes"}, {"No", "Yes"}, {"Cancel", "Retry"}};
    static const int ids[6][3] = {{1}, {2, 1}, {3, 4, 5}, {2, 7, 6}, {7, 6}, {2, 4}};
    static const int counts[6] = {1, 2, 3, 3, 2, 2};
    int set = (int)(type & 0xf);
    if (set > 5)
        set = 0;
    unsigned kind = type & 0xf0;
    enum icon_id icon = kind == 0x10 ? ICON_WARNING : kind == 0x30 ? ICON_WARNING : ICON_INFO;
    struct box_result result = {false, -1};
    struct box_result *saved = box;
    box = &result;
    struct window *owner = active && active->wm ? active->wm : NULL;
    KARR(const char *) labels[3];
    for (int i = 0; i < counts[set]; i++)
        labels[i] = (KARR(const char *))(uintptr_t)sets[set][i];
    if (!ui_alert(owner, caption ? caption : "Message", text ? text : "", icon, (const char *const *)labels,
                  counts[set], box_pick)) {
        box = saved;
        return 0;
    }
    while (!result.done) {
        MSG m;
        if (!next_message(&m, NULL, 0, 0, true)) {
            w32_block();
            continue;
        }
        bool input = (m.message >= WM_KEYDOWN && m.message <= WM_SYSCHAR) ||
                     (m.message >= WM_MOUSEMOVE && m.message <= WM_MOUSEWHEEL) || m.message == WM_CLOSE;
        if (m.message == WM_QUIT) {
            PostQuitMessage((int)m.wParam);
            break;
        }
        if (!input) {
            extern LRESULT WINAPI w32_dispatch(const MSG *msg);
            w32_dispatch(&m);
        }
    }
    box = saved;
    return result.choice >= 0 ? ids[set][result.choice] : ids[set][0];
}

struct pick_result {
    bool done, chosen;
    char path[PATH_MAX_LEN];
};

static void pick_done(void *ctx, const char *path)
{
    struct pick_result *r = ctx;
    if (path) {
        str_copy(r->path, path, sizeof(r->path));
        r->chosen = true;
    }
    r->done = true;
    w32_kick_all();
}

/* Shows the desktop's open/save panel and waits for it like a modal dialog, dispatching the program's messages. */
bool w32_gui_pick_file(const struct gui_picker *o, char *out, size_t cap)
{
    if (!gui_active())
        return false;
    struct pick_result result = {0};
    struct window *owner = active && active->wm ? active->wm : NULL;
    if (!gui_file_picker(owner, o, pick_done, &result))
        return false;
    while (!result.done) {
        MSG m;
        if (!next_message(&m, NULL, 0, 0, true)) {
            w32_block();
            continue;
        }
        bool input = (m.message >= WM_KEYDOWN && m.message <= WM_SYSCHAR) ||
                     (m.message >= WM_MOUSEMOVE && m.message <= WM_MOUSEWHEEL) || m.message == WM_CLOSE;
        if (m.message == WM_QUIT) {
            PostQuitMessage((int)m.wParam);
            break;
        }
        if (!input) {
            extern LRESULT WINAPI w32_dispatch(const MSG *msg);
            w32_dispatch(&m);
        }
    }
    if (result.chosen)
        str_copy(out, result.path, cap);
    return result.chosen;
}

static struct w32_window *window_at(struct w32_window *w, int x, int y)
{
    for (struct w32_window *c = w->child; c; c = c->sibling) {
        if (!c->visible || c->destroyed)
            continue;
        struct rect a = w32_area(c);
        if (rect_contains(a, x, y)) {
            struct w32_window *deeper = window_at(c, x, y);
            if (deeper)
                return deeper;
            if (c->control == CK_STATIC && !(c->style & 0x100))
                continue;
            return c;
        }
    }
    return NULL;
}

/* a program that draws its own title bar says with WM_NCHITTEST where its caption, edges and buttons are; the
   mouse there makes non-client messages, which DefWindowProc turns into moving, resizing and the window
   commands */
static bool nc_mouse(struct w32_window *top, struct w32_window *w, struct gui_event *e)
{
    int sx, sy;
    client_origin(top, &sx, &sy);
    LPARAM lp = (LPARAM)((uint32_t)(uint16_t)(e->x + sx) | (uint32_t)(uint16_t)(e->y + sy) << 16);
    int hit = (int)w32_send(w, WM_NCHITTEST, 0, lp);
    while (hit == -1 && w != top && is_child(w)) { /* HTTRANSPARENT: the window under it answers */
        w = w->parent;
        hit = (int)w32_send(w, WM_NCHITTEST, 0, lp);
    }
    if (hit == 1 || hit <= 0)
        return false;
    UINT msg = WM_NCMOUSEMOVE;
    if (e->type == EV_MOUSE_DOWN && e->button == BUTTON_RIGHT)
        msg = WM_NCRBUTTONDOWN;
    else if (e->type == EV_MOUSE_DOWN && e->button == BUTTON_LEFT)
        msg = e->clicks >= 2 ? WM_NCLBUTTONDBLCLK : WM_NCLBUTTONDOWN;
    else if (e->type == EV_MOUSE_UP && e->button == BUTTON_RIGHT)
        msg = WM_NCRBUTTONUP;
    else if (e->type == EV_MOUSE_UP && e->button == BUTTON_LEFT)
        msg = WM_NCLBUTTONUP;
    else if (e->type != EV_MOUSE_MOVE)
        return false;
    if (msg == WM_NCMOUSEMOVE && hover) {
        mouse_left(hover, false);
        hover = NULL;
    }
    w32_post(w, msg, (WPARAM)hit, lp);
    return true;
}

static void mouse_message(struct w32_window *top, struct gui_event *e)
{
    struct w32_window *target = capture && w32_top(capture) == top ? capture : NULL;
    if (!target) {
        target = window_at(top, e->x, e->y);
        if (!target)
            target = top;
    }
    if (!target->enabled)
        return;
    if (top->own_frame && target != capture && e->type != EV_WHEEL && nc_mouse(top, target, e))
        return;
    struct rect a = w32_area(target);
    int x = e->x - a.x, y = e->y - a.y;
    LPARAM lp = (LPARAM)((uint32_t)(uint16_t)x | (uint32_t)(uint16_t)y << 16);
    UINT msg = 0;
    switch (e->type) {
    case EV_MOUSE_MOVE: msg = WM_MOUSEMOVE; break;
    case EV_MOUSE_DOWN: {
        bool dbl = e->clicks >= 2 && (target->cls->style & 8);
        msg = e->button == BUTTON_RIGHT ? (dbl ? WM_RBUTTONDBLCLK : WM_RBUTTONDOWN)
              : e->button == 4          ? WM_MBUTTONDOWN
                                        : (dbl ? WM_LBUTTONDBLCLK : WM_LBUTTONDOWN);
        if (target->control == CK_EDIT || (target != top && (target->style & WS_TABSTOP)))
            w32_set_focus(target);
        break;
    }
    case EV_MOUSE_UP:
        msg = e->button == BUTTON_RIGHT ? WM_RBUTTONUP : e->button == 4 ? WM_MBUTTONUP : WM_LBUTTONUP;
        break;
    case EV_WHEEL: {
        int sx, sy;
        client_origin(top, &sx, &sy);
        lp = (LPARAM)((uint32_t)(uint16_t)(e->x + sx) | (uint32_t)(uint16_t)(e->y + sy) << 16);
        w32_post(w32_focus() ? w32_focus() : target, WM_MOUSEWHEEL,
                 (WPARAM)(mods_to_mk() | (uint32_t)(uint16_t)(-e->wheel * 120) << 16), lp);
        return;
    }
    default: return;
    }
    if (msg == WM_MOUSEMOVE && hover != target) {
        mouse_left(hover, false);
        hover = target;
    }
    if (msg == WM_MOUSEMOVE && track_hover == target &&
        (mouse_x - hover_x > 2 || hover_x - mouse_x > 2 || mouse_y - hover_y > 2 || hover_y - mouse_y > 2)) {
        hover_x = mouse_x;
        hover_y = mouse_y;
        hover_due = hal_ticks_ms() + hover_time;
    }
    w32_post(target, msg, mods_to_mk(), lp);
}

static void key_message(struct w32_window *top, int key)
{
    struct w32_window *target = w32_focus();
    if (!target || w32_top(target) != top)
        target = top;
    if (key >= KEY_COMMAND(0) && key < KEY_COMMAND(0x10000)) {
        w32_post(top, WM_COMMAND, (WPARAM)(key - KEY_COMMAND(0)), 0);
        return;
    }
    WORD vk = 0, scan = 0;
    WCHAR ch = 0;
    DWORD state = 0;
    if (!w32_key_info(key, &vk, &scan, &ch, &state))
        return;
    if (top->cls->dialog && w32_dialog_key(top, target, key))
        return;
    key_mods = (unsigned)key & KEY_MOD_MASK;
    if ((key & ~KEY_MOD_MASK) < 0x20 && vk >= 'A' && vk <= 'Z')
        key_mods |= KEY_MOD_CTRL;
    bool alt = key & KEY_MOD_ALT;
    LPARAM lp = (LPARAM)(1u | (uint32_t)scan << 16 | (alt ? 1u << 29 : 0));
    w32_post(target, alt ? WM_SYSKEYDOWN : WM_KEYDOWN, vk, lp);
    if (ch)
        w32_post(target, alt ? WM_SYSCHAR : WM_CHAR, ch, lp);
    w32_post(target, alt ? WM_SYSKEYUP : WM_KEYUP, vk, lp | (LPARAM)(3u << 30));
    key_mods = 0;
}

static struct w32_window *bridged(struct window *wm)
{
    struct w32_bridge *b = wm->data;
    return b && b->process == w32 && w32 ? b->win : NULL;
}

static HANDLE WINAPI WindowFromPoint(LONG px, LONG py)
{
    POINT p = {px, py};
    struct window *wm = wm_window_at(p.x, p.y);
    struct w32_window *top = wm ? bridged(wm) : NULL;
    if (!top || !top->visible)
        return NULL;
    struct rect cr = wm_client_rect(wm);
    struct w32_window *c = window_at(top, p.x - cr.x, p.y - cr.y);
    return c ? c : top;
}

static HANDLE WINAPI ChildWindowFromPointEx(HANDLE h, LONG px, LONG py, UINT skip)
{
    POINT p = {px, py};
    struct w32_window *w = w32_win(h);
    if (!w)
        return NULL;
    struct rect a = w32_area(w);
    if (p.x < 0 || p.y < 0 || p.x >= a.w || p.y >= a.h)
        return NULL;
    for (struct w32_window *c = w->child; c; c = c->sibling) {
        if (c->destroyed || ((skip & 1) && !c->visible) || ((skip & 2) && !c->enabled) ||
            ((skip & 4) && (c->exstyle & 0x20)))
            continue;
        if (rect_contains(w32_area(c), a.x + p.x, a.y + p.y))
            return c;
    }
    return w;
}

static HANDLE WINAPI ChildWindowFromPoint(HANDLE h, LONG x, LONG y)
{
    return ChildWindowFromPointEx(h, x, y, 0);
}

static HANDLE WINAPI RealChildWindowFromPoint(HANDLE h, LONG x, LONG y)
{
    return ChildWindowFromPointEx(h, x, y, 1);
}

static DWORD WINAPI GetMessagePos(void)
{
    return (uint32_t)(uint16_t)message_pos.x | (uint32_t)(uint16_t)message_pos.y << 16;
}

static UINT queue_bits(void)
{
    MSG m;
    if (!next_message(&m, NULL, 0, 0, false))
        return 0;
    if (m.message >= WM_KEYDOWN && m.message <= WM_SYSCHAR)
        return 1;
    if (m.message == WM_MOUSEMOVE)
        return 2;
    if (m.message > WM_MOUSEMOVE && m.message <= WM_MOUSEWHEEL)
        return 4;
    if (m.message == WM_TIMER)
        return 0x10;
    if (m.message == WM_PAINT)
        return 0x20;
    return 8;
}

static DWORD WINAPI GetQueueStatus(UINT flags)
{
    UINT bits = queue_bits() & flags;
    return bits << 16 | bits;
}

static BOOL WINAPI GetInputState(void)
{
    return (queue_bits() & 7) != 0;
}

#define TME_HOVER 0x1
#define TME_LEAVE 0x2
#define TME_QUERY 0x40000000u
#define TME_CANCEL 0x80000000u

/* TRACKMOUSEEVENT: cbSize, dwFlags, hwndTrack, dwHoverTime */
static BOOL WINAPI TrackMouseEvent(uint32_t *t)
{
    if (!t || t[0] < 16) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (t[1] & TME_QUERY) {
        struct w32_window *w = track_hover ? track_hover : track_leave;
        t[1] = (track_hover ? TME_HOVER : 0) | (track_leave ? TME_LEAVE : 0);
        t[2] = (uint32_t)(uintptr_t)w;
        t[3] = track_hover ? hover_time : 0;
        return TRUE;
    }
    struct w32_window *w = w32_win((HANDLE)(uintptr_t)t[2]);
    if (!w) {
        w32_set_error(1400);
        return FALSE;
    }
    if (t[1] & TME_CANCEL) {
        if ((t[1] & TME_LEAVE) && track_leave == w)
            track_leave = NULL;
        if ((t[1] & TME_HOVER) && track_hover == w)
            track_hover = NULL;
        return TRUE;
    }
    if (t[1] & TME_LEAVE) {
        if (hover == w)
            track_leave = w;
        else
            w32_post(w, WM_MOUSELEAVE, 0, 0);
    }
    if (t[1] & TME_HOVER) {
        track_hover = w;
        hover_time = t[3] == 0xffffffffu || !t[3] ? 400 : t[3];
        hover_due = hal_ticks_ms() + hover_time;
        hover_x = mouse_x;
        hover_y = mouse_y;
    }
    return TRUE;
}

/* Desktop events can arrive while another process runs: they wait here for the window's own process. */
#define DEFER_PAINT (-1)
#define DEFER_CLOSE (-2)
#define DEFER_DROP (-3)
#define DEFERRED_MAX 128

static struct deferred {
    struct window *wm;
    struct w32_process *proc;
    struct gui_event e;
} *deferred;
static unsigned deferred_count;

static bool defer(struct window *wm, const struct gui_event *e, int kind)
{
    struct w32_bridge *b = wm->data;
    if (!b || b->process == w32)
        return false;
    if (!deferred)
        deferred = kmalloc(sizeof(*deferred) * DEFERRED_MAX);
    if (deferred && deferred_count < DEFERRED_MAX) {
        struct deferred *d = &deferred[deferred_count++];
        d->wm = wm;
        d->proc = b->process;
        d->e = e ? *e : (struct gui_event){0};
        d->e.type = kind ? (enum gui_event_type)kind : d->e.type;
        w32_kick(b->process);
    }
    return true;
}

static void forget_deferred(struct window *wm)
{
    for (unsigned i = 0; i < deferred_count;)
        if (deferred[i].wm == wm)
            deferred[i] = deferred[--deferred_count];
        else
            i++;
}

static void bridge_dispatch(struct window *wm, struct gui_event *e);
static void drop_deliver(struct window *wm);

/* The agent's screen reader (gui_ax): a program keeps a list of its controls each time its window is painted, as
   the desktop cannot read another process's windows. */
#define AX_MAX 48
struct w32_ax {
    int n;
    struct {
        uint8_t kind, flags;
        struct rect r;
        char name[48], value[64];
    } it[AX_MAX];
};

static void ax_copy(char *out, const char *s, size_t n, size_t cap)
{
    size_t k = 0;
    for (size_t i = 0; s && i < n && s[i] && k + 1 < cap; i++)
        if (s[i] != '&' || s[i + 1] == '&')
            out[k++] = s[i] == '\t' || s[i] == '\r' || s[i] == '\n' ? ' ' : s[i];
        else if (s[i + 1] == '&')
            i++;
    out[k] = 0;
}

static void ax_keep(struct w32_window *top)
{
    struct w32_bridge *b = top->bridge;
    if (!b || (!b->ax && !(b->ax = kzalloc(sizeof(struct w32_ax)))))
        return;
    struct w32_ax *a = b->ax;
    int n = 0;
    for (struct w32_window *it = windows; it && n < AX_MAX; it = it->next_all) {
        if (it == top || it->destroyed || w32_top(it) != top)
            continue;
        bool shown = true;
        for (struct w32_window *p = it; p && p != top; p = p->parent)
            shown = shown && p->visible;
        int bs = (int)(it->style & 0xf), kind;
        switch (it->control) {
        case CK_BUTTON:
            kind = bs == 2 || bs == 3 || bs == 5 || bs == 6 ? AX_CHECK : bs == 4 || bs == 9 ? AX_RADIO
                   : bs == 7                                ? AX_TEXT
                                                            : AX_BUTTON;
            break;
        case CK_STATIC:
        case CK_STATUS:
            kind = AX_TEXT;
            break;
        case CK_EDIT:
            kind = AX_FIELD;
            break;
        case CK_LISTBOX:
        case CK_COMBOBOX:
        case CK_LISTVIEW:
            kind = AX_LIST;
            break;
        case CK_TAB:
            kind = AX_TAB;
            break;
        default:
            continue;
        }
        if (!shown)
            continue;
        a->it[n].kind = (uint8_t)kind;
        a->it[n].flags = (uint8_t)((it->checked ? AX_ON : 0) | (it->enabled ? 0 : AX_OFF) | (top->focus == it ? AX_FOCUS : 0));
        a->it[n].r = w32_area(it);
        bool edit = it->control == CK_EDIT;
        ax_copy(a->it[n].name, edit ? NULL : it->text, (size_t)-1, sizeof(a->it[n].name));
        if (edit && (it->style & 0x20))
            str_copy(a->it[n].value, "(hidden)", sizeof(a->it[n].value));
        else
            ax_copy(a->it[n].value, edit ? it->edit_buf : NULL, edit ? it->edit_len : 0, sizeof(a->it[n].value));
        n++;
    }
    a->n = n;
}

#ifdef __x86_64__
/* Force Quit (System Monitor): the program of a window, and the programs it started, end at once whatever
   they are doing; false when the window is not a Windows program's */
bool w32_force_quit(struct window *wm)
{
    struct w32_bridge *b = wm && wm->ops == &bridge_ops ? wm->data : NULL;
    struct w32_process *p = b ? b->process : NULL;
    if (!p || p->dead || !p->child || p == w32)
        return false;
    klog("win32: force quit %s", wm->title);
    w32_terminate_child(p->child, 1);
    return true;
}
#endif

void w32_describe(struct window *wm, struct ax_sink *s)
{
    struct w32_bridge *b = wm && wm->ops == &bridge_ops ? wm->data : NULL;
    for (int i = 0; b && b->ax && i < b->ax->n; i++) {
        const char *name = b->ax->it[i].name, *value = b->ax->it[i].value;
        s->note(s, b->ax->it[i].kind, b->ax->it[i].r, name, strlen(name), *value || b->ax->it[i].kind == AX_FIELD ? value : NULL,
                b->ax->it[i].flags);
    }
}

static void gui_replay(void)
{
    for (unsigned i = 0; i < deferred_count;) {
        if (deferred[i].proc != w32) {
            i++;
            continue;
        }
        struct deferred d = deferred[i];
        memmove(&deferred[i], &deferred[i + 1], (deferred_count - i - 1) * sizeof(deferred[0]));
        deferred_count--;
        struct w32_window *w = bridged(d.wm);
        if (!w)
            continue;
        if ((int)d.e.type == DEFER_PAINT) {
            w32_invalidate(w, NULL, true);
            ax_keep(w);
        }
        else if ((int)d.e.type == DEFER_CLOSE)
            w32_post(w, WM_CLOSE, 0, 0);
        else if ((int)d.e.type == DEFER_DROP)
            drop_deliver(d.wm);
        else
            bridge_dispatch(d.wm, &d.e);
    }
}

static void bridge_paint(struct window *wm, struct canvas *c)
{
    UNUSED(c);
    if (wm->flags & WIN_TRANSLUCENT)
        return;
    if (defer(wm, NULL, DEFER_PAINT))
        return;
    struct w32_window *w = bridged(wm);
    if (w) {
        w32_invalidate(w, NULL, true);
        ax_keep(w);
    }
}

static void bridge_event(struct window *wm, struct gui_event *e)
{
    if (defer(wm, e, 0)) {
        e->handled = e->type == EV_MOUSE_DOWN;
        return;
    }
    bridge_dispatch(wm, e);
}

static void bridge_dispatch(struct window *wm, struct gui_event *e)
{
    struct w32_window *w = bridged(wm);
    if (!w)
        return;
    struct rect cr = wm_client_rect(wm);
    mouse_x = cr.x + e->x;
    mouse_y = cr.y + e->y;
    bool mouse = e->type == EV_MOUSE_DOWN || e->type == EV_MOUSE_UP || e->type == EV_MOUSE_MOVE;
    if (mouse && !capture && rect_contains(w->caption, e->x, e->y)) {
        if (e->type == EV_MOUSE_DOWN)
            mouse_buttons |= e->button;
        else if (e->type == EV_MOUSE_UP)
            mouse_buttons &= ~e->button;
        mouse_left(hover, true);
        hover = NULL;
        e->handled = e->type == EV_MOUSE_DOWN;
        if (e->type == EV_MOUSE_UP && e->button == BUTTON_RIGHT)
            w32_post(w, WM_NCRBUTTONUP, 2, (LPARAM)((uint32_t)(uint16_t)mouse_x | (uint32_t)(uint16_t)mouse_y << 16));
        return;
    }
    switch (e->type) {
    case EV_MOUSE_DOWN:
        mouse_buttons |= e->button;
        mouse_message(w, e);
        e->handled = true;
        break;
    case EV_MOUSE_UP:
        mouse_buttons &= ~e->button;
        mouse_message(w, e);
        break;
    case EV_MOUSE_MOVE:
    case EV_WHEEL: mouse_message(w, e); break;
    case EV_KEY: key_message(w, e->key); break;
    case EV_FOCUS:
        active = w;
        w32_post(w, WM_ACTIVATE, 1, 0);
        w32_post(w, WM_SETFOCUS, 0, 0);
        break;
    case EV_BLUR:
        if (active == w)
            active = NULL;
        w32_post(w, WM_ACTIVATE, 0, 0);
        w32_post(w, WM_KILLFOCUS, 0, 0);
        break;
    case EV_RESIZE: {
        frame_calc(w);
        struct rect r = wm_client_rect(wm);
        w->rect.w = r.w;
        w->rect.h = r.h;
        w->caption = (struct rect){0, 0, 0, 0};
        if (!(wm->flags & WIN_NOTITLE)) {
            w->caption_due = hal_ticks_ms() + 200;
            w->caption_tries = 0;
        }
        send_pos_changed(w, false, true);
        w32_post(w, WM_SIZE, wm->flags & WIN_MAXIMIZED ? 2 : 0, (LPARAM)((uint32_t)r.w | (uint32_t)r.h << 16));
        w32_invalidate(w, NULL, true);
        break;
    }
    case EV_LEAVE:
        mouse_left(hover, true);
        hover = NULL;
        break;
    default: break;
    }
}

static bool bridge_close(struct window *wm)
{
    if (defer(wm, NULL, DEFER_CLOSE))
        return false;
    struct w32_window *w = bridged(wm);
    if (w)
        w32_post(w, WM_CLOSE, 0, 0);
    return w == NULL;
}

static void bridge_destroy(struct window *wm)
{
    forget_deferred(wm);
    struct w32_bridge *b = wm->data;
    if (b && b->process == w32 && b->win) {
        b->win->wm = NULL;
        b->win->bridge = NULL;
    }
    if (b)
        kfree(b->ax);
    kfree(b);
}

static const struct window_ops bridge_ops = {bridge_paint, bridge_event, bridge_close, bridge_destroy};

/* ---- files dragged in from the desktop or Files: WM_DROPFILES with an HDROP, for windows that accept files ---- */

#define WM_DROPFILES 0x0233
#define WS_EX_ACCEPTFILES 0x10

struct dropfiles {
    DWORD files; /* offset of the double-zero-ended list of paths */
    LONG x, y;
    BOOL nc, wide;
};

static struct {
    char *paths;
    int x, y;
} drop_wait;

static void drop_deliver(struct window *wm)
{
    struct w32_window *top = bridged(wm);
    char *paths = drop_wait.paths;
    drop_wait.paths = NULL;
    struct w32_window *t = top ? window_at(top, drop_wait.x, drop_wait.y) : NULL;
    for (t = t ? t : top; t && !(t->exstyle & WS_EX_ACCEPTFILES); t = t->parent)
        ;
    size_t chars = 1;
    char win[PATH_MAX_LEN], one[PATH_MAX_LEN];
    for (int pass = 0; t && paths && pass < 2; pass++) {
        struct dropfiles *d = NULL;
        WCHAR *out = NULL;
        if (pass) {
            d = w32_alloc(sizeof(*d) + chars * sizeof(WCHAR));
            if (!d)
                break;
            struct rect a = w32_area(t);
            *d = (struct dropfiles){sizeof(*d), drop_wait.x - a.x, drop_wait.y - a.y, FALSE, TRUE};
            out = (WCHAR *)(d + 1);
        }
        size_t at = 0;
        for (const char *p = paths; *p;) {
            const char *nl = strchr(p, '\n');
            size_t n = nl ? (size_t)(nl - p) : strlen(p);
            str_copy(one, p, MIN(n + 1, sizeof(one)));
            p += n + (nl ? 1 : 0);
            if (!one[0])
                continue;
            w32_path_to_win(one, win, sizeof(win));
            at += w32_cp_to_wide(win, -1, out ? out + at : NULL, out ? chars - at : 0, 65001);
        }
        if (!pass) {
            chars = at + 1;
            continue;
        }
        out[at] = 0;
        w32_post(t, WM_DROPFILES, (WPARAM)(uintptr_t)d, 0);
    }
    kfree(paths);
}

static void bridge_drop(struct window *wm, int x, int y, const char *paths)
{
    kfree(drop_wait.paths);
    drop_wait.paths = kstrdup(paths);
    drop_wait.x = x;
    drop_wait.y = y;
    if (!defer(wm, NULL, DEFER_DROP))
        drop_deliver(wm);
}

static void WINAPI DragAcceptFiles(HANDLE h, BOOL accept)
{
    struct w32_window *w = w32_win(h);
    if (w)
        w->exstyle = accept ? w->exstyle | WS_EX_ACCEPTFILES : w->exstyle & ~(uint32_t)WS_EX_ACCEPTFILES;
}

/* the i-th path of a drop (i = 0xffffffff: how many there are) */
static const WCHAR *drop_path(HANDLE drop, UINT i, UINT *count)
{
    const struct dropfiles *d = drop;
    const WCHAR *p = d ? (const WCHAR *)((const uint8_t *)d + d->files) : NULL;
    UINT k = 0;
    for (; p && *p; k++) {
        if (k == i)
            return p;
        p += w32_wcslen(p) + 1;
    }
    if (count)
        *count = k;
    return NULL;
}

static UINT WINAPI DragQueryFileW(HANDLE drop, UINT i, WCHAR *buf, UINT cch)
{
    UINT count = 0;
    const WCHAR *p = drop_path(drop, i, &count);
    if (!p)
        return i == 0xffffffffu ? count : 0;
    UINT n = (UINT)w32_wcslen(p);
    if (!buf)
        return n;
    UINT k = MIN(n, cch ? cch - 1 : 0);
    memcpy(buf, p, k * sizeof(WCHAR));
    if (cch)
        buf[k] = 0;
    return k;
}

static UINT WINAPI DragQueryFileA(HANDLE drop, UINT i, char *buf, UINT cch)
{
    UINT count = 0;
    const WCHAR *p = drop_path(drop, i, &count);
    if (!p)
        return i == 0xffffffffu ? count : 0;
    UINT n = (UINT)w32_wide_to_cp(p, -1, NULL, 0, 0) - 1;
    if (!buf)
        return n;
    if (!cch)
        return 0;
    w32_wide_to_cp(p, -1, buf, cch, 0);
    buf[cch - 1] = 0;
    return MIN(n, cch - 1);
}

static BOOL WINAPI DragQueryPoint(HANDLE drop, POINT *pt)
{
    const struct dropfiles *d = drop;
    if (!d || !pt)
        return FALSE;
    pt->x = d->x;
    pt->y = d->y;
    return !d->nc;
}

static void WINAPI DragFinish(HANDLE drop)
{
    w32_free(drop);
}

static const struct w32_export drop_exports[] = {
    W32_FN(DragAcceptFiles), W32_FN(DragQueryFileW), W32_FN(DragQueryFileA), W32_FN(DragQueryPoint),
    W32_FN(DragFinish),
};

W32_EXPORTS(drop_module, "shell32.dll", drop_exports);

void w32_gdi_reset(void);

void w32_gui_cleanup(void)
{
    clip_release();
    if (cursor_hid)
        wm_pointer_hide(false);
    cursor_hid = false;
    cursor_count = 0;
    w32_gdi_reset();
    for (int i = 0; shared_windows && i < SHARED_WINDOWS; i++)
        if (shared_windows[i].owner == w32)
            shared_windows[i].owner = NULL;
    for (struct w32_window *w = windows; w; w = w->next_all)
        if (w->wm) {
            struct window *wm = w->wm;
            w->wm = NULL;
            if (w->bridge)
                w->bridge->win = NULL;
            wm_destroy(wm);
        }
    for (struct w32_window *w = windows; w; w = w->next_all) {
        kfree(w->bar);
        w->bar = NULL;
    }
    classes = NULL;
    windows = NULL;
    queue_head = queue_tail = 0;
    queue = NULL;
    timers = NULL;
    quit_posted = false;
    capture = active = hover = track_leave = track_hover = NULL;
    next_atom = 0;
    box = NULL;
    if (process_app) {
        kfree(((struct process_app *)process_app)->picture.px);
        kfree(process_app);
    }
    process_app = NULL;
}

static void window_attach(void)
{
    w32_gui_cleanup();
}

static HANDLE WINAPI GetLastActivePopup(HANDLE wnd)
{
    return wnd;
}

static const struct w32_export window_exports[] = {
    W32_FN(RegisterClassA), W32_FN(RegisterClassW), W32_FN(RegisterClassExA), W32_FN(RegisterClassExW),
    W32_FN(UnregisterClassA), W32_FN(UnregisterClassW), W32_FN(GetClassInfoExA), W32_FN(GetClassInfoExW),
    W32_FN(CreateWindowExA), W32_FN(CreateWindowExW), W32_FN(DestroyWindow), W32_FN(ShowWindow),
    W32_FN(UpdateWindow), W32_FN(IsWindow), W32_FN(IsWindowVisible), W32_FN(IsWindowEnabled), W32_FN(EnableWindow),
    W32_FN(IsIconic), W32_FN(IsZoomed), W32_FN(GetClientRect), W32_FN(GetWindowRect), W32_AS("GetWindowRgnBox", w32_zero2), W32_FN(ClientToScreen),
    W32_FN(ScreenToClient), W32_FN(MapWindowPoints), W32_FN(AdjustWindowRect), W32_FN(AdjustWindowRectEx),
    W32_FN(MoveWindow), W32_FN(SetWindowPos), W32_FN(UpdateLayeredWindow), W32_FN(BringWindowToTop), W32_FN(SetForegroundWindow),
    W32_FN(GetLastActivePopup), W32_FN(GetForegroundWindow), W32_FN(SetActiveWindow), W32_FN(GetActiveWindow), W32_FN(GetParent),
    W32_FN(SetParent), W32_FN(GetDlgItem), W32_FN(GetDlgCtrlID), W32_FN(GetWindow), W32_FN(GetTopWindow), W32_FN(GetDesktopWindow),
    W32_FN(EnumChildWindows), W32_FN(EnumWindows), W32_FN(FindWindowA), W32_FN(FindWindowW),
    W32_FN(DefWindowProcA), W32_FN(DefWindowProcW), W32_FN(CallWindowProcA),
    W32_AS("CallWindowProcW", CallWindowProcA), W32_FN(SendMessageA), W32_FN(SendMessageW),
    W32_AS("SendNotifyMessageA", SendMessageA), W32_AS("SendNotifyMessageW", SendMessageW), W32_FN(PostMessageA),
    W32_AS("PostMessageW", PostMessageA), W32_FN(PostThreadMessageA), W32_AS("PostThreadMessageW", PostThreadMessageA),
    W32_FN(PostQuitMessage), W32_FN(SetWindowTextA), W32_FN(SetWindowTextW), W32_FN(GetWindowTextA),
    W32_FN(GetWindowTextW), W32_FN(GetWindowTextLengthA), W32_FN(GetWindowTextLengthW), W32_FN(SetDlgItemTextA),
    W32_FN(SetDlgItemTextW), W32_FN(GetDlgItemTextA), W32_FN(GetDlgItemTextW), W32_FN(GetDlgItemInt),
    W32_FN(SetDlgItemInt), W32_FN(SendDlgItemMessageA), W32_FN(SendDlgItemMessageW), W32_FN(CheckDlgButton), W32_FN(CheckRadioButton), W32_FN(GetWindowInfo),
    W32_AS("ShowWindowAsync", ShowWindow),
    W32_FN(IsDlgButtonChecked), W32_FN(GetWindowLongA), W32_FN(SetWindowLongA), W32_FN(GetWindowLongW),
    W32_FN(SetWindowLongW), W32_AS("GetWindowLongPtrA", GetWindowLongA), W32_AS("SetWindowLongPtrA", SetWindowLongA),
    W32_AS("GetWindowLongPtrW", GetWindowLongW), W32_AS("SetWindowLongPtrW", SetWindowLongW), W32_FN(GetClassLongA),
    W32_AS("GetClassLongW", GetClassLongA), W32_AS("GetClassLongPtrA", GetClassLongA),
    W32_AS("GetClassLongPtrW", GetClassLongA), W32_FN(SetClassLongA), W32_AS("SetClassLongW", SetClassLongA),
    W32_AS("SetClassLongPtrA", SetClassLongA), W32_AS("SetClassLongPtrW", SetClassLongA), W32_FN(GetClassNameA),
    W32_FN(InvalidateRect), W32_FN(InvalidateRgn), W32_FN(ValidateRect), W32_FN(GetUpdateRect), W32_FN(GetUpdateRgn), W32_FN(RedrawWindow),
    W32_AS("BeginPaint", w32_begin_paint), W32_AS("EndPaint", w32_end_paint), W32_FN(GetDC), W32_FN(GetDCEx),
    W32_AS("GetWindowDC", GetDC), W32_FN(ReleaseDC), W32_FN(SetTimer), W32_FN(KillTimer), W32_FN(GetMessageA),
    W32_FN(SetCoalescableTimer),
    W32_AS("GetMessageW", GetMessageA), W32_FN(PeekMessageA), W32_AS("PeekMessageW", PeekMessageA),
    W32_FN(RegisterRawInputDevices), W32_FN(GetRegisteredRawInputDevices), W32_FN(GetRawInputData),
    W32_FN(GetRawInputBuffer), W32_FN(GetRawInputDeviceList), W32_FN(GetRawInputDeviceInfoA),
    W32_FN(GetRawInputDeviceInfoW),
    W32_FN(WaitMessage), W32_FN(MsgWaitForMultipleObjects), W32_FN(TranslateMessage), W32_AS("DispatchMessageA", w32_dispatch),
    W32_AS("DispatchMessageW", w32_dispatch),
    W32_FN(SetCapture),
    W32_FN(ReleaseCapture), W32_FN(GetCapture), W32_FN(SetFocus), W32_FN(GetFocus), W32_FN(GetCursorPos),
    W32_FN(SetCursorPos), W32_FN(ClipCursor), W32_FN(GetClipCursor), W32_FN(GetKeyState),
#if defined(SYNTH_X32) || defined(SYNTH_W32SIG)
    W32_FN(GetAsyncKeyState),
#else
    W32_AS("GetAsyncKeyState", GetKeyState),
#endif
    W32_FN(GetSystemMetrics),
    W32_FN(SystemParametersInfoA), W32_FN(SystemParametersInfoW), W32_FN(SystemParametersInfoForDpi), W32_FN(LoadCursorA),
    W32_AS("LoadCursorW", LoadCursorA), W32_FN(LoadIconA), W32_FN(LoadIconW), W32_FN(LoadImageA),
    W32_FN(LoadImageW),
    W32_FN(LoadBitmapA), W32_FN(LoadBitmapW), W32_FN(SetCursor), W32_FN(ShowCursor), W32_FN(GetCursor), W32_FN(DestroyCursor),
    W32_FN(SetScrollInfo), W32_FN(GetScrollInfo), W32_FN(SetScrollPos), W32_FN(GetScrollPos), W32_FN(SetScrollRange),
    W32_FN(GetScrollRange), W32_FN(ShowScrollBar), W32_FN(EnableScrollBar), W32_FN(GetScrollBarInfo), W32_FN(ScrollWindowEx),
    W32_FN(ScrollWindow), W32_FN(ScrollDC), W32_FN(IsWindowUnicode), W32_FN(ShowOwnedPopups), W32_FN(DefFrameProcW),
    W32_AS("DefFrameProcA", DefFrameProcW), W32_FN(DefMDIChildProcW), W32_AS("DefMDIChildProcA", DefMDIChildProcW), W32_FN(CreateMDIWindowW), W32_AS("CreateMDIWindowA", CreateMDIWindowW),
    W32_FN(TranslateMDISysAccel), W32_FN(GetKeyNameTextA), W32_FN(GetKeyNameTextW), W32_FN(LoadKeyboardLayoutW),
 W32_FN(CreateMenu),
    W32_AS("CreatePopupMenu", CreateMenu), W32_FN(DestroyMenu), W32_FN(AppendMenuA), W32_FN(AppendMenuW),
    W32_FN(InsertMenuA), W32_FN(SetMenu), W32_FN(GetMenu), W32_FN(DrawMenuBar), W32_FN(GetSubMenu),
    W32_FN(CheckMenuItem), W32_FN(EnableMenuItem), W32_FN(GetMenuItemCount), W32_FN(GetMenuState), W32_FN(IsMenu),
    W32_FN(InsertMenuW), W32_FN(ModifyMenuA), W32_FN(ModifyMenuW), W32_FN(RemoveMenu), W32_FN(DeleteMenu),
    W32_FN(GetMenuItemID), W32_FN(GetMenuStringA), W32_FN(GetMenuStringW), W32_FN(CheckMenuRadioItem),
    W32_FN(SetMenuDefaultItem), W32_FN(GetMenuDefaultItem), W32_FN(GetMenuItemInfoW), W32_FN(GetMenuItemInfoA),
    W32_FN(SetMenuItemInfoW), W32_FN(SetMenuItemInfoA), W32_FN(InsertMenuItemW), W32_FN(InsertMenuItemA),
    W32_FN(TrackPopupMenu), W32_FN(TrackPopupMenuEx), W32_FN(WindowFromPoint), W32_FN(TrackMouseEvent), W32_FN(GetSystemMenu), W32_FN(ChildWindowFromPoint),
    W32_FN(ChildWindowFromPointEx), W32_FN(RealChildWindowFromPoint), W32_FN(GetMessagePos), W32_FN(GetQueueStatus),
    W32_FN(GetInputState),
    W32_FN(CopyImage),
};

W32_EXPORTS(window_module, "user32.dll", window_exports, .attach = window_attach);

static const struct w32_export subclass_exports[] = {
    W32_FN(SetWindowSubclass), W32_FN(GetWindowSubclass), W32_FN(RemoveWindowSubclass), W32_FN(DefSubclassProc),
    W32_AS("_TrackMouseEvent", TrackMouseEvent), W32_AS("InitializeFlatSB", w32_one1),
    W32_AS("UninitializeFlatSB", w32_zero1), W32_AS("FlatSB_SetScrollInfo", SetScrollInfo),
    W32_AS("FlatSB_GetScrollInfo", GetScrollInfo), W32_AS("FlatSB_SetScrollPos", SetScrollPos),
    W32_AS("FlatSB_GetScrollPos", GetScrollPos), W32_AS("FlatSB_SetScrollRange", SetScrollRange),
    W32_AS("FlatSB_GetScrollRange", GetScrollRange), W32_AS("FlatSB_ShowScrollBar", ShowScrollBar),
    W32_AS("FlatSB_EnableScrollBar", EnableScrollBar), W32_AS("FlatSB_SetScrollProp", w32_one4),
    W32_AS("FlatSB_GetScrollProp", w32_zero3),
};

static const char *const subclass_ordinals[414] = {
    [17] = "InitCommonControls",
    [410] = "SetWindowSubclass", [411] = "GetWindowSubclass", [412] = "RemoveWindowSubclass",
    [413] = "DefSubclassProc",
};

W32_EXPORTS(subclass_module, "comctl32.dll", subclass_exports, .ordinals = subclass_ordinals,
            .ordinal_count = ARRAY_SIZE(subclass_ordinals));
#endif
