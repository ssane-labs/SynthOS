#ifndef SYNTH_W32GUI_H
#define SYNTH_W32GUI_H

#include <synth/gui.h>

#include "win32.h"

typedef uint32_t COLORREF;
/* message parameters are 32-bit values for the 32-bit programs both kernels run */
typedef int32_t LRESULT;
typedef uint32_t WPARAM;
typedef int32_t LPARAM;
typedef LRESULT WINAPI (*WNDPROC)(HANDLE, UINT, WPARAM, LPARAM);

typedef struct {
    LONG left, top, right, bottom;
} RECT;

typedef struct {
    LONG x, y;
} POINT;

typedef struct {
    LONG cx, cy;
} SIZE;

typedef struct {
    HANDLE hwnd;
    UINT message;
    WPARAM wParam;
    LPARAM lParam;
    DWORD time;
    POINT pt;
} MSG;

typedef struct {
    HANDLE hdc;
    BOOL fErase;
    RECT rcPaint;
    BOOL fRestore;
    BOOL fIncUpdate;
    BYTE rgbReserved[32];
} PAINTSTRUCT;

enum {
    WM_NULL = 0x0000,
    WM_CREATE = 0x0001,
    WM_DESTROY = 0x0002,
    WM_MOVE = 0x0003,
    WM_SIZE = 0x0005,
    WM_ACTIVATE = 0x0006,
    WM_SETFOCUS = 0x0007,
    WM_KILLFOCUS = 0x0008,
    WM_ENABLE = 0x000a,
    WM_SETTEXT = 0x000c,
    WM_GETTEXT = 0x000d,
    WM_GETTEXTLENGTH = 0x000e,
    WM_PAINT = 0x000f,
    WM_CLOSE = 0x0010,
    WM_QUIT = 0x0012,
    WM_ERASEBKGND = 0x0014,
    WM_SHOWWINDOW = 0x0018,
    WM_ACTIVATEAPP = 0x001c,
    WM_SETCURSOR = 0x0020,
    WM_MOUSEACTIVATE = 0x0021,
    WM_GETMINMAXINFO = 0x0024,
    WM_SETFONT = 0x0030,
    WM_GETFONT = 0x0031,
    WM_WINDOWPOSCHANGED = 0x0047,
    WM_NOTIFY = 0x004e,
    WM_NCCREATE = 0x0081,
    WM_NCDESTROY = 0x0082,
    WM_NCCALCSIZE = 0x0083,
    WM_NCHITTEST = 0x0084,
    WM_NCPAINT = 0x0085,
    WM_NCACTIVATE = 0x0086,
    WM_GETDLGCODE = 0x0087,
    WM_KEYDOWN = 0x0100,
    WM_KEYUP = 0x0101,
    WM_CHAR = 0x0102,
    WM_SYSKEYDOWN = 0x0104,
    WM_SYSKEYUP = 0x0105,
    WM_SYSCHAR = 0x0106,
    WM_INITDIALOG = 0x0110,
    WM_COMMAND = 0x0111,
    WM_SYSCOMMAND = 0x0112,
    WM_TIMER = 0x0113,
    WM_HSCROLL = 0x0114,
    WM_VSCROLL = 0x0115,
    WM_INITMENU = 0x0116,
    WM_INITMENUPOPUP = 0x0117,
    WM_CTLCOLOREDIT = 0x0133,
    WM_CTLCOLORLISTBOX = 0x0134,
    WM_CTLCOLORBTN = 0x0135,
    WM_CTLCOLORDLG = 0x0136,
    WM_CTLCOLORSTATIC = 0x0138,
    WM_MOUSEMOVE = 0x0200,
    WM_LBUTTONDOWN = 0x0201,
    WM_LBUTTONUP = 0x0202,
    WM_LBUTTONDBLCLK = 0x0203,
    WM_RBUTTONDOWN = 0x0204,
    WM_RBUTTONUP = 0x0205,
    WM_CONTEXTMENU = 0x007b,
    WM_RBUTTONDBLCLK = 0x0206,
    WM_MBUTTONDOWN = 0x0207,
    WM_MBUTTONUP = 0x0208,
    WM_MOUSEWHEEL = 0x020a,
    WM_NCMOUSEMOVE = 0x00a0,
    WM_NCLBUTTONDOWN = 0x00a1,
    WM_NCLBUTTONUP = 0x00a2,
    WM_NCLBUTTONDBLCLK = 0x00a3,
    WM_NCRBUTTONDOWN = 0x00a4,
    WM_NCRBUTTONUP = 0x00a5,
    WM_MOUSEHOVER = 0x02a1,
    WM_MOUSELEAVE = 0x02a3,
    WM_USER = 0x0400,
};

enum {
    WS_OVERLAPPED = 0x00000000u,
    WS_TABSTOP = 0x00010000u,
    WS_GROUP = 0x00020000u,
    WS_MAXIMIZEBOX = 0x00010000u,
    WS_MINIMIZEBOX = 0x00020000u,
    WS_THICKFRAME = 0x00040000u,
    WS_SYSMENU = 0x00080000u,
    WS_HSCROLL = 0x00100000u,
    WS_VSCROLL = 0x00200000u,
    WS_DLGFRAME = 0x00400000u,
    WS_BORDER = 0x00800000u,
    WS_CAPTION = 0x00c00000u,
    WS_MAXIMIZE = 0x01000000u,
    WS_CLIPCHILDREN = 0x02000000u,
    WS_CLIPSIBLINGS = 0x04000000u,
    WS_DISABLED = 0x08000000u,
    WS_VISIBLE = 0x10000000u,
    WS_MINIMIZE = 0x20000000u,
    WS_CHILD = 0x40000000u,
    WS_POPUP = 0x80000000u,
};

#ifndef ABS
#define ABS(x) ((x) < 0 ? -(x) : (x))
#endif

#define W32_CW_USEDEFAULT ((int)0x80000000)
#define W32_WINDOW_MAGIC 0x57444e57u
#define W32_GDI_MAGIC 0x49444757u
#define W32_DC_MAGIC 0x43444457u

enum control_kind {
    CK_NONE,
    CK_BUTTON,
    CK_STATIC,
    CK_EDIT,
    CK_PROGRESS,
    CK_LISTBOX,
    CK_COMBOBOX,
    CK_TAB,
    CK_LISTVIEW,
    CK_TOOLBAR,
    CK_STATUS,
};

struct w32_class {
    char name[64];
    WNDPROC proc;
    uint32_t style;
    HANDLE background;
    HANDLE icon, cursor;
    int class_extra, window_extra;
    bool unicode;
    HANDLE instance;
    uint16_t atom;
    enum control_kind control;
    bool dialog;
    char *menu_name;
    uintptr_t menu_ord;
    uintptr_t extra[8];
    struct w32_class *next;
};

struct w32_scroll {
    int min, max, pos;
    UINT page;
    bool disabled;
};

struct w32_bridge {
    struct w32_process *process;
    struct w32_window *win;
    struct w32_ax *ax; /* its controls as the agent's screen reader sees them, kept by the program */
};

struct w32_window {
    uint32_t magic;
    struct w32_class *cls;
    WNDPROC proc;
    bool unicode;
    uint32_t style, exstyle;
    char *text;
    struct w32_window *parent, *owner;
    struct w32_window *child, *sibling;
    struct w32_window *next_all;
    struct rect rect;
    struct window *wm;
    struct w32_bridge *bridge;
    intptr_t id;
    intptr_t userdata;
    uint8_t *extra;
    bool visible, enabled, destroyed;
    bool need_paint, erase;
    bool need_size; /* an overlapped window: WM_SIZE and WM_MOVE wait for the first ShowWindow, as in Windows */
    uint32_t validated;
    struct rect painted;
    struct rect update;
    uint32_t thread;
    HANDLE font;
    HANDLE menu;
    HANDLE sysmenu;
    struct w32_window *focus;
    enum control_kind control;
    bool pressed, hot, checked;
    HANDLE image; /* BM_SETIMAGE / STM_SETIMAGE: a bitmap, or an icon when image_icon */
    bool image_icon;
    char *edit_buf;
    size_t edit_cap, edit_len, caret;
    size_t sel_anchor, sel_at; /* a selection from sel_anchor to the caret, while the caret is still at sel_at */
    bool has_sel;
    int scroll;
    int range_min, range_max, pos, step;
    void *bar;
    void *dlgproc;
    intptr_t dlg_result;
    bool dlg_ended, is_dialog;
    intptr_t dlg_msgresult, dlg_user;
    bool message_only;
    struct rect caption;
    uint64_t caption_due;
    uint8_t caption_tries;
    bool own_frame;  /* WM_NCCALCSIZE left the title band to the program, which draws its own title bar */
    int8_t nc_press; /* the WM_NCHITTEST button (minimize, maximize, close) the left button went down on */
    struct subclasses *subs;
    struct w32_scroll bars[3];
    bool rich;
    struct rich_style {
        uint32_t color; /* COLORREF, ~0 (or 0 with has_color false) for the window text color */
        bool has_color;
        int twips, weight, tab;
        char face[32];
    } rich_style;
    void *list;
};

typedef struct {
    UINT type, id, item, action, state;
    HANDLE hwnd, dc;
    RECT rect;
    uintptr_t data;
} DRAWITEMSTRUCT;

struct w32_window *w32_win(HANDLE h);
struct w32_window *w32_windows(void);
struct w32_class *w32_find_class(const char *name);
LRESULT w32_send(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp);
extern bool w32_caller_wide;
bool w32_edit_selection(struct w32_window *w, size_t *from, size_t *to);
void w32_edit_select(struct w32_window *w, size_t anchor, size_t caret);
LRESULT w32_send_as(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp, bool unicode);
void w32_post(struct w32_window *w, UINT msg, WPARAM wp, LPARAM lp);
struct rect w32_area(struct w32_window *w);
struct rect w32_visible_area(struct w32_window *w);
struct w32_window *w32_top(struct w32_window *w);
void w32_damage(struct w32_window *w, struct rect surface_rect);
void w32_invalidate(struct w32_window *w, const struct rect *r, bool erase);
void w32_set_text(struct w32_window *w, const char *text);
void w32_set_focus(struct w32_window *w);
struct w32_window *w32_focus(void);
void w32_gui_cleanup(void);

HANDLE w32_window_dc(struct w32_window *w, struct rect clip);
HANDLE w32_window_dc_live(struct w32_window *w);
void w32_free_dc(HANDLE dc);
uint32_t w32_rgb(COLORREF c);
COLORREF w32_colorref(uint32_t px);
COLORREF w32_syscolor(int index);
HANDLE w32_syscolor_brush(int index);
const struct ui_font *w32_font_of(HANDLE font);
HANDLE w32_stock(int index);
HANDLE w32_check_sheet(void);
void w32_fill_brush(HANDLE dc, const RECT *r, HANDLE brush);
bool w32_brush_rgb(HANDLE dc, HANDLE brush, uint32_t *rgb);
struct canvas *w32_dc_canvas(HANDLE dc, int *ox, int *oy);
bool w32_gui_pick_file(const struct gui_picker *o, char *out, size_t cap);
void w32_dc_damage(HANDLE dc, struct rect r);
struct canvas *w32_dc_target(HANDLE dc, int *ox, int *oy, struct rect *clip);
HANDLE w32_bitmap_argb(int w, int h, const uint32_t *px, int stride);
struct canvas *w32_bitmap_canvas(HANDLE bitmap);
bool w32_bitmap_pixel(HANDLE bitmap, int x, int y, uint32_t *out);
bool w32_bitmap_size(HANDLE bitmap, int *w, int *h);
HANDLE w32_icon_load(HANDLE inst, const void *name, bool wide, bool icon, int cx, int cy);
bool w32_icon_render(HANDLE icon, uint32_t *out, int w, int h);
HANDLE w32_icon_from_argb(const uint32_t *px, int w, int h, int stride);
HANDLE w32_icon_from_file(const uint8_t *d, size_t n, bool icon, int cx, int cy);
bool w32_icon_size(HANDLE icon, int *w, int *h);
void w32_icon_paint(HANDLE icon, struct canvas *c, struct rect clip, int x, int y, int w, int h, UINT how);
HANDLE w32_icon_copy(HANDLE icon, int cx, int cy);
const struct ui_font *w32_pick_font(int height, int weight, const char *face, int pitch);
uint32_t w32_stream_call(void *stream, int slot, const void *buf, uint32_t n, uint32_t *done);
HANDLE w32_dc_font(HANDLE dc);
COLORREF w32_dc_text_color(HANDLE dc);
void w32_dc_set_text_color(HANDLE dc, COLORREF color);

struct w32_paint {
    HANDLE dc;
    struct canvas *c;
    struct rect r;
    COLORREF text;
    bool custom_text, printing;
};
bool w32_ctl_begin(struct w32_window *w, struct w32_paint *p, UINT color_msg);
void w32_ctl_end(struct w32_window *w, struct w32_paint *p);
void w32_ctl_print(struct w32_window *w, HANDLE dc);
const struct ui_font *w32_ctl_font(struct w32_window *w);
void w32_ctl_notify(struct w32_window *w, unsigned code);
int w32_popup_choose(const struct menu_item *items, int count, int x, int y);
void w32_client_origin(struct w32_window *w, int *x, int *y);
int w32_combo_field_height(struct w32_window *w);
short w32_get_key_state(int vk);
bool w32_vk_held(int vk);
bool w32_program_in_front(void);
int w32_string_message(struct w32_window *w, UINT msg);
LRESULT WINAPI w32_listbox_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_combobox_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_control_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_button_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_static_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_edit_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_progress_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_datetime_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_tab_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_listview_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_treeview_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
enum { WH_CBT = 5, HCBT_CREATEWND = 3, HCBT_DESTROYWND = 4 };
LRESULT w32_call_hooks(int id, int code, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_mdiclient_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_scrollbar_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
void w32_draw_arrow(struct canvas *c, struct rect r, int dir, uint32_t color);
void w32_draw_check(struct canvas *c, struct rect box, uint32_t color);
LRESULT WINAPI w32_header_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_toolbar_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_status_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_tooltip_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_rebar_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
int w32_rebar_height(struct w32_window *w);
LRESULT WINAPI w32_comboex_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
int w32_comboex_height(struct w32_window *w);
struct w32_window *w32_text_owner(struct w32_window *w);
bool w32_comboex_key(struct w32_window *combo, WPARAM vk);
HANDLE WINAPI w32_set_capture_internal(struct w32_window *w);
LRESULT WINAPI w32_richedit_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_dialog_proc(HANDLE hwnd, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI w32_dispatch(const MSG *msg);
LRESULT WINAPI w32_def_window_proc(HANDLE h, UINT msg, WPARAM wp, LPARAM lp);
bool w32_dialog_key(struct w32_window *dialog, struct w32_window *focus, int key);
bool w32_next_message(MSG *msg);
HANDLE w32_create_window(DWORD ex, const char *cls, const char *title, DWORD style, int x, int y, int w, int h,
                         HANDLE parent, HANDLE menu, HANDLE inst, void *param);
HANDLE w32_menu_new(void);
bool w32_menu_append(HANDLE menu, UINT flags, uintptr_t id, const char *text);
const void *w32_find_resource(HANDLE module, const void *type, const void *name, uint32_t *size);

bool w32_foreign_window(HANDLE h, uint32_t *pid, uint32_t *thread);
struct window *w32_foreign_wm(HANDLE h);
HANDLE w32_foreign_dc(HANDLE h);

#endif
