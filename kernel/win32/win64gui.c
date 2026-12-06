#include <synth/heap.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "win64.h"

#define P(v) w64_ptr(v)
#define U(v) ((uint32_t)(uintptr_t)(v))
#define WM_CREATE 0x0001
#define WM_NCCREATE 0x0081
#define GWLP_WNDPROC (-4)
#define CS_MAGIC 0x32335343u
#define MSG_MAGIC 0x3233534du
#define WM_WINDOWPOSCHANGING 0x0046
#define WM_WINDOWPOSCHANGED 0x0047
#define WM_NCCALCSIZE 0x0083
#define WM_DRAWITEM 0x002b
#define WM_MEASUREITEM 0x002c
#define WM_DELETEITEM 0x002d

#define ENUM4 0x104
#define ENUM3 0x103

struct thunk {
    uint8_t code[16];
    uint64_t fn;
    int argc;
    struct thunk *next;
};

static uint32_t rd32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint64_t rd64(const void *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

/* a pointer field of a 64-bit structure, as the 32-bit code reaches it */
static uint32_t rdp(const void *p)
{
    return U(P(rd64(p)));
}

static void put32(void *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void put64(void *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

/* a window handle, or HWND_TOP/BOTTOM/TOPMOST/NOTOPMOST in WINDOWPOS.hwndInsertAfter, as 64-bit code has it
 */
static uint64_t hwnd64(uint32_t v)
{
    return v >= 0xfffffff0u ? (uint64_t)(int64_t)(int32_t)v : v;
}

/* WINDOWPOS: two window handles, then x, y, cx, cy and flags (28 bytes; 40 in 64-bit code) */
static void pos_to64(uint8_t *d, const uint8_t *s)
{
    put64(d, hwnd64(rd32(s)));
    put64(d + 8, hwnd64(rd32(s + 4)));
    memcpy(d + 16, s + 8, 20);
}

/* The structures the system hands a window procedure that hold handles or pointers (WINDOWPOS,
   NCCALCSIZE_PARAMS, DRAWITEMSTRUCT, MEASUREITEMSTRUCT, DELETEITEMSTRUCT) in their 64-bit layout, followed by
   a tag and the 32-bit structure's address (lparam32() goes back to it). Returns the 64-bit copy or 0. */
static uint32_t msg64_make(uint32_t msg, uint32_t wp, uint32_t lp, uint8_t *b)
{
    const uint8_t *s = P(lp);
    uint32_t tag = 0;
    switch (msg) {
    case WM_WINDOWPOSCHANGING:
    case WM_WINDOWPOSCHANGED:
        pos_to64(b, s);
        tag = 40;
        break;
    case WM_NCCALCSIZE: /* three RECTs and a WINDOWPOS pointer; the WINDOWPOS goes after the tag */
        if (!wp)
            return 0;
        memcpy(b, s, 48);
        if (rd32(s + 48)) {
            pos_to64(b + 64, P(rd32(s + 48)));
            put64(b + 48, U(b + 64));
        }
        tag = 56;
        break;
    case WM_DRAWITEM: /* five UINTs, the control, the DC, the RECT and the item data */
        memcpy(b, s, 20);
        put64(b + 24, rd32(s + 20));
        put64(b + 32, rd32(s + 24));
        memcpy(b + 40, s + 28, 16);
        put64(b + 56, w64_high_back(rd32(s + 44)));
        tag = 64;
        break;
    case WM_MEASUREITEM: /* five UINTs and the item data */
        memcpy(b, s, 20);
        put64(b + 24, w64_high_back(rd32(s + 20)));
        tag = 32;
        break;
    case WM_DELETEITEM: /* three UINTs, the control and the item data */
        memcpy(b, s, 12);
        put64(b + 16, rd32(s + 12));
        put64(b + 24, w64_high_back(rd32(s + 16)));
        tag = 32;
        break;
    default:
        return 0;
    }
    put32(b + tag, MSG_MAGIC);
    put32(b + tag + 4, lp);
    return U(b);
}

/* what the window procedure may have changed goes back into the 32-bit structure */
static void msg_back(uint32_t msg, uint32_t lp, const uint8_t *b)
{
    uint8_t *s = P(lp);
    if (msg == WM_WINDOWPOSCHANGING)
        memcpy(s + 8, b + 16, 20);
    else if (msg == WM_NCCALCSIZE)
        memcpy(s, b, 48);
    else if (msg == WM_MEASUREITEM)
        memcpy(s + 12, b + 12, 8);
}

static uint32_t WINAPI bridge4(struct thunk *t, uint32_t h, uint32_t msg, uint32_t wp, uint32_t lp)
{
    uint64_t args[4] = {h, msg, w64_high_back(wp), w64_high_back(lp)};
    uint8_t cs[88];
    uint64_t big[14];
    uint32_t conv = lp ? msg64_make(msg, wp, lp, (uint8_t *)big) : 0;
    if (conv) {
        args[3] = conv;
        uint32_t r = (uint32_t)w64_call(t->fn, 4, args);
        msg_back(msg, lp, (const uint8_t *)big);
        return r;
    }
    if ((msg == WM_CREATE || msg == WM_NCCREATE) && lp) {
        const uint32_t *src = P(lp);
        memset(cs, 0, sizeof(cs));
        for (int i = 0; i < 4; i++)
            put64(cs + i * 8, w64_high_back(src[i]));
        memcpy(cs + 32, src + 4, 20);
        put64(cs + 56, src[9]);
        put64(cs + 64, src[10]);
        put32(cs + 72, src[11]);
        put32(cs + 80, CS_MAGIC);
        put32(cs + 84, lp);
        args[3] = U(cs);
    }
    return (uint32_t)w64_call(t->fn, 4, args);
}

static uint32_t WINAPI bridge2(struct thunk *t, uint32_t a, uint32_t b)
{
    uint64_t args[2] = {a, w64_high_back(b)};
    return (uint32_t)w64_call(t->fn, 2, args);
}

static uint32_t WINAPI bridge1(struct thunk *t, uint32_t a)
{
    uint64_t args[1] = {a};
    return (uint32_t)w64_call(t->fn, 1, args);
}

/* enumeration callbacks: four plain arguments, the last one the caller's own value */
static uint32_t WINAPI bridge_enum4(struct thunk *t, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    uint64_t args[4] = {a, b, c, w64_high_back(d)};
    return (uint32_t)w64_call(t->fn, 4, args);
}

static uint32_t WINAPI bridge_enum3(struct thunk *t, uint32_t a, uint32_t b, uint32_t c)
{
    uint64_t args[3] = {a, b, w64_high_back(c)};
    return (uint32_t)w64_call(t->fn, 3, args);
}

static bool is_stub_for(uint64_t addr, w64_handler fn, void **target);
static uint64_t h_proc32(uint64_t *a, const uint64_t *f, void *t);

static uint32_t to32(uint64_t fn, int argc)
{
    if (!fn)
        return 0;
    void *target;
    if (is_stub_for(fn, h_proc32, &target))
        return U(target);
    for (struct thunk *t = w32->w64_thunks; t; t = t->next)
        if (t->fn == fn && t->argc == argc)
            return U(t);
    struct thunk *t = w32_zalloc(sizeof(*t));
    if (!t)
        return 0;
    uint32_t self = U(t), entry = U(argc == 1 ? (void *)bridge1 : argc == 2 ? (void *)bridge2
                                    : argc == ENUM4 ? (void *)bridge_enum4
                                    : argc == ENUM3 ? (void *)bridge_enum3 : (void *)bridge4);
    int32_t rel = (int32_t)(entry - (self + 12));
    t->code[0] = 0x59;
    t->code[1] = 0x68;
    memcpy(t->code + 2, &self, 4);
    t->code[6] = 0x51;
    t->code[7] = 0xe9;
    memcpy(t->code + 8, &rel, 4);
    t->fn = fn;
    t->argc = argc;
    t->next = w32->w64_thunks;
    w32->w64_thunks = t;
    return self;
}

#ifdef __x86_64__
/* The thunk is 32-bit code a 32-bit caller jumps through; the kernel's own calls go straight to its bridge. */
bool w64_thunk_call(const void *fn, const uint32_t *w, int n, uint64_t *ret)
{
    if (!w32 || !w32->w64)
        return false;
    struct thunk *t = w32->w64_thunks;
    while (t && (const void *)t != fn)
        t = t->next;
    if (!t)
        return false;
    uint32_t a[4] = {0};
    for (int i = 0; i < n && i < 4; i++)
        a[i] = w[i];
    if (t->argc == 1)
        *ret = bridge1(t, a[0]);
    else if (t->argc == 2)
        *ret = bridge2(t, a[0], a[1]);
    else if (t->argc == ENUM4)
        *ret = bridge_enum4(t, a[0], a[1], a[2], a[3]);
    else if (t->argc == ENUM3)
        *ret = bridge_enum3(t, a[0], a[1], a[2]);
    else
        *ret = bridge4(t, a[0], a[1], a[2], a[3]);
    return true;
}
#endif

static uint64_t to64(uint32_t fn)
{
    if (!fn)
        return 0;
    for (struct thunk *t = w32->w64_thunks; t; t = t->next)
        if (U(t) == fn)
            return t->fn;
    return U(w64_target_stub(h_proc32, (void *)(uintptr_t)fn));
}

static bool is_stub_for(uint64_t addr, w64_handler fn, void **target)
{
    return !(addr >> 32) && w64_stub_info(addr, fn, target);
}

static uint32_t lparam32(uint64_t msg, uint64_t wp, uint64_t lp)
{
    uint32_t m = (uint32_t)msg, tag = m == WM_WINDOWPOSCHANGING || m == WM_WINDOWPOSCHANGED ? 40
                                      : m == WM_NCCALCSIZE && wp                            ? 56
                                      : m == WM_DRAWITEM                                    ? 64
                                      : m == WM_MEASUREITEM || m == WM_DELETEITEM           ? 32
                                                                                            : 0;
    if ((m == WM_CREATE || m == WM_NCCREATE) && lp && rd32(P(lp + 80)) == CS_MAGIC)
        return rd32(P(lp + 84));
    if (tag && lp && rd32(P(lp + tag)) == MSG_MAGIC)
        return rd32(P(lp + tag + 4));
    return U(P(lp));
}

/* a 32-bit window procedure (DefWindowProc, a built-in control) handled a structure msg64_make() made: what
   it changed goes into the 64-bit copy the program holds */
static uint32_t synced(uint32_t r, uint64_t msg, uint64_t wp, uint64_t lp)
{
    uint32_t orig = lparam32(msg, wp, lp);
    if (lp && orig != U(P(lp))) {
        uint32_t m = (uint32_t)msg;
        uint8_t *b = P(lp);
        const uint8_t *s = P(orig);
        if (m == WM_WINDOWPOSCHANGING)
            memcpy(b + 16, s + 8, 20);
        else if (m == WM_NCCALCSIZE)
            memcpy(b, s, 48);
        else if (m == WM_MEASUREITEM)
            memcpy(b + 12, s + 12, 8);
    }
    return r;
}

static uint64_t h_proc32(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_ret(synced((uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(P(a[2])), lparam32(a[1], a[2], a[3])),
                          a[1], a[2], a[3]));
}

static void class_to32(const uint8_t *c, uint32_t *o, uint32_t style)
{
    o[0] = style;
    o[1] = to32(rd64(c + 8), 4);
    memcpy(o + 2, c + 16, 8);
    for (int i = 0; i < 6; i++)
        o[4 + i] = rdp(c + 24 + i * 8);
}

static uint64_t h_register_class(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t wc[10];
    class_to32(P(a[0]), wc, rd32(P(a[0])));
    return T32(t, U(wc)) & 0xffff;
}

static uint64_t h_register_class_ex(uint64_t *a, const uint64_t *f, void *t)
{
    const uint8_t *c = P(a[0]);
    uint32_t wc[12];
    wc[0] = 48;
    class_to32(c, wc + 1, rd32(c + 4));
    wc[11] = rdp(c + 72);
    return T32(t, U(wc)) & 0xffff;
}

static uint64_t h_class_info_ex(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t wc[12] = {48};
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(wc));
    if (r) {
        uint8_t *o = P(a[2]);
        put32(o, 80);
        put32(o + 4, wc[1]);
        put64(o + 8, to64(wc[2]));
        memcpy(o + 16, wc + 3, 8);
        for (int i = 0; i < 7; i++)
            put64(o + 24 + i * 8, wc[5 + i]);
    }
    return r;
}

static uint64_t h_class_info(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t wc[10] = {0};
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(wc));
    if (r) {
        uint8_t *o = P(a[2]);
        put64(o, wc[0]);
        put64(o + 8, to64(wc[1]));
        memcpy(o + 16, wc + 2, 8);
        for (int i = 0; i < 5; i++)
            put64(o + 24 + i * 8, wc[4 + i]);
        put64(o + 64, a[1]);
    }
    return r;
}

static void msg_to64(const uint32_t *m, uint8_t *o)
{
    memset(o, 0, 48);
    put64(o, m[0]);
    put32(o + 8, m[1]);
    put64(o + 16, w64_high_back(m[2]));
    put64(o + 24, w64_high_back(m[3]));
    put32(o + 32, m[4]);
    memcpy(o + 36, m + 5, 8);
}

static void msg_to32(const uint8_t *o, uint32_t *m)
{
    m[0] = rdp(o);
    m[1] = rd32(o + 8);
    m[2] = U(P(rd64(o + 16)));
    m[3] = U(P(rd64(o + 24)));
    m[4] = rd32(o + 32);
    memcpy(m + 5, o + 36, 8);
}

static uint64_t h_get_message(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t m[7] = {0};
    uint32_t r = (uint32_t)T32(t, U(m), U(P(a[1])), U(P(a[2])), U(P(a[3])), U(P(a[4])));
    msg_to64(m, P(a[0]));
    return w64_sx(r);
}

static uint64_t h_msg_in0(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t m[7];
    msg_to32(P(a[0]), m);
    return w64_ret((uint32_t)T32(t, U(m)));
}

static uint64_t h_msg_in1(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t m[7];
    msg_to32(P(a[1]), m);
    return w64_ret((uint32_t)T32(t, U(P(a[0])), U(m)));
}

static uint64_t h_msg_in2(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t m[7];
    msg_to32(P(a[2]), m);
    return w64_ret((uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(m)));
}

static uint64_t h_begin_paint(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t ps[64];
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), U(ps));
    uint8_t *o = P(a[1]);
    memset(o, 0, 72);
    put64(o, rd32(ps));
    memcpy(o + 8, ps + 4, 60);
    return r;
}

static uint64_t h_end_paint(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t ps[64];
    const uint8_t *o = P(a[1]);
    put32(ps, rdp(o));
    memcpy(ps + 4, o + 8, 60);
    return (uint32_t)T32(t, U(P(a[0])), U(ps));
}

static uint64_t h_get_long(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), U(P(a[1])));
    return (int32_t)a[1] == GWLP_WNDPROC ? to64(r) : w64_high_back(w64_ret(r));
}

static uint64_t h_set_long(uint64_t *a, const uint64_t *f, void *t)
{
    bool proc = (int32_t)a[1] == GWLP_WNDPROC;
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), U(P(a[1])), proc ? to32(a[2], 4) : U(P(a[2])));
    return proc ? to64(r) : w64_high_back(w64_ret(r));
}

static uint64_t h_call_window_proc(uint64_t *a, const uint64_t *f, void *t)
{
    void *target;
    if (is_stub_for(a[0], h_proc32, &target))
        return w64_ret(
            synced((uint32_t)T32(target, U(P(a[1])), U(P(a[2])), U(P(a[3])), lparam32(a[2], a[3], a[4])),
                   a[2], a[3], a[4]));
    for (struct thunk *th = w32->w64_thunks; th; th = th->next)
        if (U(th) == a[0])
            a[0] = th->fn;
    /* a built-in window procedure lives in the kernel; anything in the program's memory is its own 64-bit code,
       a window thunk it built in the heap (ATL) as well */
    if (a[0] >= VMM_USER_END && a[0] >> 32 == 0 && !w64_is_code64(a[0]))
        return w64_ret(
            synced((uint32_t)T32(P(a[0]), U(P(a[1])), U(P(a[2])), U(P(a[3])), lparam32(a[2], a[3], a[4])),
                   a[2], a[3], a[4]));
    return w64_call(a[0], 4, a + 1);
}

static uint64_t h_def_proc(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_ret(synced((uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(P(a[2])), lparam32(a[1], a[2], a[3])),
                          a[1], a[2], a[3]));
}

static uint64_t h_dialog(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_ret((uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(P(a[2])), to32(a[3], 4), U(P(a[4]))));
}

static uint64_t h_set_timer(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_ret((uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(P(a[2])), to32(a[3], 4)));
}

static uint64_t h_enum_windows(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, to32(a[0], 2), U(P(a[1])));
}

static uint64_t h_enum_resources(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, U(P(a[0])), U(P(a[1])), to32(a[2], ENUM4), U(P(a[3])));
}

static uint64_t h_enum_types(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, U(P(a[0])), to32(a[1], ENUM3), U(P(a[2])));
}

static uint64_t h_enum_fonts(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, U(P(a[0])), U(P(a[1])), to32(a[2], ENUM4), U(P(a[3])), (uint32_t)a[4]);
}

static uint64_t h_enum_locales(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, to32(a[0], 1), (uint32_t)a[1]);
}

static uint64_t h_enum_calendar(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, to32(a[0], 1), (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3]);
}

static uint64_t h_enum_thread_windows(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, (uint32_t)a[0], to32(a[1], 2), U(P(a[2])));
}

static uint64_t h_enum_monitors(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, U(P(a[0])), U(P(a[1])), to32(a[2], 4), U(P(a[3])));
}

static uint64_t h_enum_children(uint64_t *a, const uint64_t *f, void *t)
{
    return (uint32_t)T32(t, U(P(a[0])), to32(a[1], 2), U(P(a[2])));
}

static uint64_t h_msg_wait(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t n = (uint32_t)MIN(a[0], 64u), handles[64];
    for (uint32_t i = 0; i < n; i++)
        handles[i] = rdp(P(a[1] + i * 8));
    return w64_ret((uint32_t)T32(t, n, U(handles), U(P(a[2])), U(P(a[3])), U(P(a[4]))));
}

static uint64_t h_dib_section(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t bits = 0;
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), U(P(a[1])), U(P(a[2])), a[3] ? U(&bits) : 0,
                               U(P(a[4])), U(P(a[5])));
    if (a[3])
        put64(P(a[3]), bits);
    return w64_ret(r);
}

static uint64_t h_get_object(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t buf[128];
    uint32_t size = (uint32_t)MIN(a[1], (uint64_t)sizeof(buf));
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), a[2] ? size : 0, a[2] ? U(buf) : 0);
    if (r == 24 && (!a[2] || a[1] >= 32)) {
        if (a[2]) {
            uint8_t *o = P(a[2]);
            memset(o, 0, 32);
            memcpy(o, buf, 20);
            put64(o + 24, rd32(buf + 20));
        }
        return 32;
    }
    if (a[2] && r)
        memcpy(P(a[2]), buf, MIN(r, size));
    return r;
}

static uint64_t h_point1(uint64_t *a, const uint64_t *f, void *t)
{
    return w64_ret((uint32_t)T32(t, U(P(a[0])), (uint32_t)a[1], (uint32_t)(a[1] >> 32), (uint32_t)a[2]));
}

/* TRACKMOUSEEVENT: the window handle is 8 bytes (24 bytes instead of 16) */
static uint64_t h_track_mouse(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *m = a[0] ? P(a[0]) : NULL;
    if (!m || rd32(m) < 24)
        return w64_ret((uint32_t)T32(t, 0u));
    uint32_t e[4] = {16, rd32(m + 4), rdp(m + 8), rd32(m + 16)};
    uint32_t r = (uint32_t)T32(t, U(e));
    if (r && (rd32(m + 4) & 0x40000000u)) {
        put32(m + 4, e[1]);
        put64(m + 8, w64_ret(e[2]));
        put32(m + 16, e[3]);
    }
    return r;
}

/* MENUITEMINFO: pointers and handles grow to 8 bytes from hSubMenu on (80 bytes instead of 48) */
static uint64_t h_menu_item(uint64_t *a, const uint64_t *f, void *t)
{
    uint8_t *m = a[3] ? P(a[3]) : NULL;
    uint32_t info[12] = {48};
    if (m) {
        for (int i = 1; i < 5; i++)
            info[i] = rd32(m + i * 4);
        info[5] = rd64(m + 24) ? rdp(m + 24) : 0;
        info[8] = (uint32_t)rd64(m + 48);
        info[9] = rd64(m + 56) ? rdp(m + 56) : 0;
        info[10] = rd32(m + 64);
    }
    uint32_t r = (uint32_t)T32(t, U(P(a[0])), (uint32_t)a[1], (uint32_t)a[2], m ? U(info) : 0);
    if (m && r) {
        for (int i = 2; i < 5; i++)
            memcpy(m + i * 4, &info[i], 4);
        put64(m + 24, info[5]);
        if (info[1] & 0x20)
            put64(m + 48, info[8]);
        memcpy(m + 64, &info[10], 4);
    }
    return w64_ret(r);
}

static uint64_t h_time_event(uint64_t *a, const uint64_t *f, void *t)
{
    uint32_t flags = (uint32_t)a[4];
    uint32_t proc = (flags & 0x30) ? (uint32_t)a[2] : to32(a[2], 4);
    return T32(t, (uint32_t)a[0], (uint32_t)a[1], proc, U(P(a[3])), flags | 0x80000000u);
}

static const struct w64_export user32_exports[] = {
    W64_FN("RegisterClassA", h_register_class),
    W64_FN("RegisterClassW", h_register_class),
    W64_FN("RegisterClassExA", h_register_class_ex),
    W64_FN("RegisterClassExW", h_register_class_ex),
    W64_FN("GetClassInfoExA", h_class_info_ex),
    W64_FN("GetClassInfoExW", h_class_info_ex),
    W64_FN("GetClassInfoA", h_class_info),
    W64_FN("GetClassInfoW", h_class_info),
    W64_FN("GetMessageA", h_get_message),
    W64_FN("GetMessageW", h_get_message),
    W64_FN("PeekMessageA", h_get_message),
    W64_FN("PeekMessageW", h_get_message),
    W64_FN("TranslateMessage", h_msg_in0),
    W64_FN("DispatchMessageA", h_msg_in0),
    W64_FN("DispatchMessageW", h_msg_in0),
    W64_FN("IsDialogMessageA", h_msg_in1),
    W64_FN("IsDialogMessageW", h_msg_in1),
    W64_FN("TranslateAcceleratorA", h_msg_in2),
    W64_FN("TranslateAcceleratorW", h_msg_in2),
    W64_FN("BeginPaint", h_begin_paint),
    W64_FN("EndPaint", h_end_paint),
    W64_FN("GetWindowLongPtrA", h_get_long),
    W64_FN("GetWindowLongPtrW", h_get_long),
    W64_FN("GetWindowLongA", h_get_long),
    W64_FN("GetWindowLongW", h_get_long),
    W64_FN("SetWindowLongPtrA", h_set_long),
    W64_FN("SetWindowLongPtrW", h_set_long),
    W64_FN("SetWindowLongA", h_set_long),
    W64_FN("SetWindowLongW", h_set_long),
    W64_FN("CallWindowProcA", h_call_window_proc),
    W64_FN("CallWindowProcW", h_call_window_proc),
    W64_FN("DialogBoxParamA", h_dialog),
    W64_FN("DialogBoxParamW", h_dialog),
    W64_FN("DialogBoxIndirectParamA", h_dialog),
    W64_FN("DialogBoxIndirectParamW", h_dialog),
    W64_FN("CreateDialogParamA", h_dialog),
    W64_FN("CreateDialogParamW", h_dialog),
    W64_FN("CreateDialogIndirectParamA", h_dialog),
    W64_FN("CreateDialogIndirectParamW", h_dialog),
    W64_FN("DefWindowProcA", h_def_proc),
    W64_FN("DefWindowProcW", h_def_proc),
    W64_FN("DefDlgProcA", h_def_proc),
    W64_FN("DefDlgProcW", h_def_proc),
    W64_FN("DefFrameProcA", h_def_proc),
    W64_FN("DefMDIChildProcA", h_def_proc),
    W64_FN("SetTimer", h_set_timer),
    W64_FN("SetCoalescableTimer", h_set_timer),
    W64_FN("EnumWindows", h_enum_windows),
    W64_FN("EnumChildWindows", h_enum_children),
    W64_FN("EnumDisplayMonitors", h_enum_monitors),
    W64_FN("MsgWaitForMultipleObjects", h_msg_wait),
    W64_FLAG("WindowFromPoint", W64F_SPLIT0),
    W64_FLAG("MonitorFromPoint", W64F_SPLIT0),
    W64_FN("ChildWindowFromPoint", h_point1),
    W64_FN("ChildWindowFromPointEx", h_point1),
    W64_FN("RealChildWindowFromPoint", h_point1),
    W64_FN("GetMenuItemInfoA", h_menu_item),
    W64_FN("GetMenuItemInfoW", h_menu_item),
    W64_FN("SetMenuItemInfoA", h_menu_item),
    W64_FN("SetMenuItemInfoW", h_menu_item),
    W64_FN("InsertMenuItemA", h_menu_item),
    W64_FN("InsertMenuItemW", h_menu_item),
    W64_FN("TrackMouseEvent", h_track_mouse),
};
W64_EXPORTS(user32_module, "user32.dll", user32_exports);

static const struct w64_export winmm_exports[] = {
    W64_FN("timeSetEvent", h_time_event),
};
W64_EXPORTS(winmm_module, "winmm.dll", winmm_exports);

static const struct w64_export comctl32_exports[] = {
    W64_FN("LBItemFromPt", h_point1),
};
W64_EXPORTS(comctl32_module, "comctl32.dll", comctl32_exports);

/* arrays of handles: 8 bytes each */
static const struct w64_export wait_exports[] = {
    W64_FN("MsgWaitForMultipleObjectsEx", h_msg_wait),
    W64_FN("WSAWaitForMultipleEvents", h_msg_wait),
};
W64_EXPORTS(wait_module, "*", wait_exports);

static const struct w64_export enum_exports[] = {
    W64_FN("EnumResourceNamesW", h_enum_resources),
    W64_FN("EnumResourceNamesA", h_enum_resources),
    W64_FN("EnumResourceTypesW", h_enum_types),
    W64_FN("EnumResourceTypesA", h_enum_types),
    W64_FN("EnumFontFamiliesExA", h_enum_fonts),
    W64_FN("EnumFontFamiliesExW", h_enum_fonts),
    W64_FN("EnumSystemLocalesA", h_enum_locales),
    W64_FN("EnumSystemLocalesW", h_enum_locales),
    W64_FN("EnumCalendarInfoA", h_enum_calendar),
    W64_FN("EnumCalendarInfoW", h_enum_calendar),
    W64_FN("EnumThreadWindows", h_enum_thread_windows),
};
W64_EXPORTS(enum_module, "*", enum_exports);

static const struct w64_export gdi32_exports[] = {
    W64_FN("CreateDIBSection", h_dib_section),
    W64_FN("GetObjectA", h_get_object),
    W64_FN("GetObjectW", h_get_object),
};
W64_EXPORTS(gdi32_module, "gdi32.dll", gdi32_exports);
