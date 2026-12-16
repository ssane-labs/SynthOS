#include <synth/edid.h>
#include <synth/fmt.h>
#include <synth/gui.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/string.h>

#include "w32gui.h"

#define PRIMARY_MONITOR ((HANDLE)(uintptr_t)0x00010001u)
#define DUMMY_HANDLE ((HANDLE)(uintptr_t)0x00020002u)
#define HWND_MESSAGE ((HANDLE)(intptr_t)-3)

static void *user32_fn(const char *name)
{
    return w32_builtin_lookup("user32.dll", name);
}

static bool is_child(struct w32_window *w)
{
    return w->parent && (w->style & WS_CHILD);
}

static bool wide_equal_ci(const WCHAR *w, const char *s)
{
    for (;; w++, s++) {
        WCHAR a = *w, b = (uint8_t)*s;
        if (a >= 'A' && a <= 'Z')
            a += 32;
        if (b >= 'A' && b <= 'Z')
            b += 32;
        if (a != b)
            return false;
        if (!a)
            return true;
    }
}

static bool wide_equal(const WCHAR *w, const char *s)
{
    for (;; w++, s++) {
        if (*w != (uint8_t)*s)
            return false;
        if (!*w)
            return true;
    }
}

static bool class_matches(struct w32_window *w, const WCHAR *cls)
{
    if (!cls)
        return true;
    if ((uintptr_t)cls < 0x10000)
        return w->cls->atom == (uint16_t)(uintptr_t)cls;
    return wide_equal_ci(cls, w->cls->name);
}

static HANDLE WINAPI FindWindowExW(HANDLE parent_h, HANDLE after_h, const WCHAR *cls, const WCHAR *title)
{
    struct w32_window *parent = parent_h && parent_h != HWND_MESSAGE ? w32_win(parent_h) : NULL;
    bool seen = after_h == NULL;
    for (struct w32_window *w = w32_windows(); w; w = w->next_all) {
        if (w->destroyed)
            continue;
        if (parent ? w->parent != parent || !is_child(w)
                   : is_child(w) || (parent_h == HWND_MESSAGE) != w->message_only)
            continue;
        if (!seen) {
            seen = w == after_h;
            continue;
        }
        if (class_matches(w, cls) && (!title || wide_equal(title, w->text)))
            return w;
    }
    w32_set_error(2);
    return NULL;
}

static HANDLE WINAPI FindWindowExA(HANDLE parent, HANDLE after, const char *cls, const char *title)
{
    WCHAR *c = cls && (uintptr_t)cls >= 0x10000 ? w32_widen(cls) : (WCHAR *)cls;
    WCHAR *t = title ? w32_widen(title) : NULL;
    HANDLE h = FindWindowExW(parent, after, c, t);
    if (c != (WCHAR *)cls)
        w32_free(c);
    w32_free(t);
    return h;
}

static BOOL WINAPI EnumThreadWindows(DWORD tid, void *fn, LPARAM lp)
{
    typedef BOOL WINAPI (*enum_fn)(HANDLE, LPARAM);
    for (struct w32_window *w = w32_windows(); w; w = w->next_all)
        if (!w->destroyed && !is_child(w) && w->thread == tid && !W32_CALL(enum_fn, fn, w, lp))
            break;
    return TRUE;
}

static HANDLE WINAPI GetAncestor(HANDLE h, UINT flags)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return NULL;
    if (flags == 1)
        return is_child(w) ? w->parent : NULL;
    while (is_child(w))
        w = w->parent;
    if (flags == 3)
        while (w->owner && w32_win(w->owner))
            w = w->owner;
    return w;
}

static BOOL WINAPI IsChild(HANDLE parent, HANDLE h)
{
    struct w32_window *w = w32_win(h);
    while (w && is_child(w)) {
        if (w->parent == parent)
            return TRUE;
        w = w->parent;
    }
    return FALSE;
}

static int WINAPI GetClassNameW(HANDLE h, WCHAR *out, int max)
{
    struct w32_window *w = w32_win(h);
    if (!w || max <= 0)
        return 0;
    int n = 0;
    for (; w->cls->name[n] && n < max - 1; n++)
        out[n] = (uint8_t)w->cls->name[n];
    out[n] = 0;
    return n;
}

static BOOL class_info(const char *name, const void *orig, uint32_t *out)
{
    struct w32_class *c = w32_find_class(name);
    if (!c) {
        w32_set_error(1411);
        return FALSE;
    }
    uint32_t v[10] = {c->style, (uint32_t)c->proc, (uint32_t)c->class_extra, (uint32_t)c->window_extra,
                      (uint32_t)c->instance, (uint32_t)c->icon, (uint32_t)c->cursor, (uint32_t)c->background, 0,
                      (uint32_t)orig};
    memcpy(out, v, sizeof(v));
    return TRUE;
}

static BOOL WINAPI GetClassInfoW(HANDLE inst, const WCHAR *name, uint32_t *out)
{
    UNUSED(inst);
    char *n = (uintptr_t)name < 0x10000 ? NULL : w32_narrow(name);
    BOOL ok = class_info(n ? n : (const char *)name, name, out);
    w32_free(n);
    return ok;
}

static BOOL WINAPI GetClassInfoA(HANDLE inst, const char *name, uint32_t *out)
{
    UNUSED(inst);
    return class_info(name, name, out);
}

static DWORD WINAPI GetWindowThreadProcessId(HANDLE h, DWORD *pid)
{
    struct w32_window *w = w32_win(h);
    uint32_t other_pid, other_thread;
    if (!w && w32_foreign_window(h, &other_pid, &other_thread)) {
        if (pid)
            *pid = other_pid;
        return other_thread;
    }
    if (!w)
        return 0;
    if (pid) {
        DWORD(WINAPI * self)(void) = (DWORD(WINAPI *)(void))w32_builtin_lookup("kernel32.dll", "GetCurrentProcessId");
        *pid = self ? self() : 0;
    }
    return w->thread;
}

struct prop {
    struct w32_window *window;
    uintptr_t atom;
    char name[48];
    HANDLE value;
    struct prop *next;
};

static W32_STATE struct prop *props;

static struct prop **prop_find(struct w32_window *w, const WCHAR *name)
{
    for (struct prop **pp = &props; *pp; pp = &(*pp)->next) {
        struct prop *p = *pp;
        if (p->window != w)
            continue;
        if ((uintptr_t)name < 0x10000 ? p->atom == (uintptr_t)name : !p->atom && wide_equal_ci(name, p->name))
            return pp;
    }
    return NULL;
}

static BOOL WINAPI SetPropW(HANDLE h, const WCHAR *name, HANDLE value)
{
    struct w32_window *w = w32_win(h);
    if (!w || !name)
        return FALSE;
    struct prop **pp = prop_find(w, name);
    if (pp) {
        (*pp)->value = value;
        return TRUE;
    }
    struct prop *p = w32_zalloc(sizeof(*p));
    if (!p)
        return FALSE;
    p->window = w;
    if ((uintptr_t)name < 0x10000)
        p->atom = (uintptr_t)name;
    else
        for (size_t i = 0; name[i] && i < sizeof(p->name) - 1; i++)
            p->name[i] = (char)name[i];
    p->value = value;
    p->next = props;
    props = p;
    return TRUE;
}

static HANDLE WINAPI GetPropW(HANDLE h, const WCHAR *name)
{
    struct w32_window *w = w32_win(h);
    struct prop **pp = w && name ? prop_find(w, name) : NULL;
    return pp ? (*pp)->value : NULL;
}

static HANDLE WINAPI RemovePropW(HANDLE h, const WCHAR *name)
{
    struct w32_window *w = w32_win(h);
    struct prop **pp = w && name ? prop_find(w, name) : NULL;
    if (!pp)
        return NULL;
    struct prop *p = *pp;
    HANDLE v = p->value;
    *pp = p->next;
    w32_free(p);
    return v;
}

static BOOL WINAPI GetWindowPlacement(HANDLE h, uint32_t *wp)
{
    struct w32_window *w = w32_win(h);
    if (!w)
        return FALSE;
    BOOL(WINAPI * get_rect)(HANDLE, RECT *) = (BOOL(WINAPI *)(HANDLE, RECT *))user32_fn("GetWindowRect");
    memset(wp + 1, 0, 40);
    wp[0] = 44;
    wp[2] = !w->visible ? 0 : (w->wm && (w->wm->flags & WIN_MINIMIZED)) ? 2 : (w->wm && (w->wm->flags & WIN_MAXIMIZED)) ? 3 : 1;
    if (is_child(w))
        *(RECT *)(wp + 7) = (RECT){w->rect.x, w->rect.y, w->rect.x + w->rect.w, w->rect.y + w->rect.h};
    else if (get_rect)
        get_rect(h, (RECT *)(wp + 7));
    return TRUE;
}

static BOOL WINAPI SetWindowPlacement(HANDLE h, const uint32_t *wp)
{
    struct w32_window *w = w32_win(h);
    if (!w || !wp)
        return FALSE;
    BOOL(WINAPI * move)(HANDLE, int, int, int, int, BOOL) =
        (BOOL(WINAPI *)(HANDLE, int, int, int, int, BOOL))user32_fn("MoveWindow");
    BOOL(WINAPI * show)(HANDLE, int) = (BOOL(WINAPI *)(HANDLE, int))user32_fn("ShowWindow");
    const int32_t *rc = (const int32_t *)(wp + 7);
    bool normal = !w->wm || !(w->wm->flags & (WIN_MINIMIZED | WIN_MAXIMIZED));
    if (move && normal && rc[2] > rc[0] && rc[3] > rc[1])
        move(h, rc[0], rc[1], rc[2] - rc[0], rc[3] - rc[1], TRUE);
    if (show)
        show(h, (int)wp[2]);
    return TRUE;
}

static HANDLE WINAPI MonitorFromWindow(HANDLE h, DWORD flags)
{
    UNUSED(h);
    UNUSED(flags);
    return PRIMARY_MONITOR;
}

static HANDLE WINAPI MonitorFromPoint(LONG x, LONG y, DWORD flags)
{
    UNUSED(x);
    UNUSED(y);
    UNUSED(flags);
    return PRIMARY_MONITOR;
}

static void screen_size(int *w, int *h)
{
    int(WINAPI * metrics)(int) = (int(WINAPI *)(int))user32_fn("GetSystemMetrics");
    *w = metrics ? metrics(0) : 1024;
    *h = metrics ? metrics(1) : 768;
}

static BOOL monitor_info(HANDLE mon, uint32_t *info, bool wide)
{
    if (mon != PRIMARY_MONITOR || !info || info[0] < 40) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    int w, h;
    screen_size(&w, &h);
    int top = gui_active() ? wm_work_area(0).y : 0;
    uint32_t v[9] = {0, 0, (uint32_t)w, (uint32_t)h, 0, (uint32_t)top, (uint32_t)w, (uint32_t)h, 1};
    memcpy(info + 1, v, sizeof(v));
    static const char device[] = "\\\\.\\DISPLAY1";
    if (wide && info[0] >= 40 + 64) {
        WCHAR *d = (WCHAR *)(info + 10);
        for (size_t i = 0; i < sizeof(device); i++)
            d[i] = (uint8_t)device[i];
    } else if (!wide && info[0] >= 40 + 32) {
        memcpy(info + 10, device, sizeof(device));
    }
    return TRUE;
}

static BOOL WINAPI GetMonitorInfoW(HANDLE mon, uint32_t *info)
{
    return monitor_info(mon, info, true);
}

static BOOL WINAPI GetMonitorInfoA(HANDLE mon, uint32_t *info)
{
    return monitor_info(mon, info, false);
}

static BOOL WINAPI EnumDisplayMonitors(HANDLE dc, const RECT *clip, void *fn, LPARAM lp)
{
    UNUSED(dc);
    UNUSED(clip);
    int w, h;
    screen_size(&w, &h);
    RECT r = {0, 0, w, h};
    typedef BOOL WINAPI (*enum_fn)(HANDLE, HANDLE, RECT *, LPARAM);
    W32_CALL(enum_fn, fn, PRIMARY_MONITOR, NULL, &r, lp);
    return TRUE;
}

static void put_wide(WCHAR *dst, const char *src, size_t cap)
{
    size_t i = 0;
    for (; src[i] && i < cap - 1; i++)
        dst[i] = (uint8_t)src[i];
    dst[i] = 0;
}

/* the monitor of the main screen as its EDID describes it (false: it gives none) */
static bool main_monitor(struct edid_info *e)
{
#ifdef SYNTH_X32
    return hal_monitor_info(0, e) == 0;
#else /* the 32-bit kernel reads no EDID */
    UNUSED(e);
    return false;
#endif
}

/* its PnP id as Windows writes it: the three letters of the maker and the product code in hex ("DEL41A7") */
static void monitor_pnp(const struct edid_info *e, char *out, size_t cap)
{
    ksnprintf(out, cap, "%s%04X", e->maker, e->product);
}

static BOOL WINAPI EnumDisplayDevicesW(const WCHAR *device, DWORD index, uint8_t *dd, DWORD flags)
{
    UNUSED(flags);
    if (index != 0 || !dd) {
        return FALSE;
    }
    DWORD cb;
    memcpy(&cb, dd, 4);
    memset(dd + 4, 0, cb > 4 ? cb - 4 : 0);
    if (cb < 840)
        return FALSE;
    DWORD state = 1 | 4;
    if (!device) {
        put_wide((WCHAR *)(dd + 4), "\\\\.\\DISPLAY1", 32);
        put_wide((WCHAR *)(dd + 68), "SynthOS Display Adapter", 128);
        put_wide((WCHAR *)(dd + 328), "PCI\\VEN_1234&DEV_1111", 128);
        memcpy(dd + 324, &state, 4);
        return TRUE;
    }
    /* the monitor on it: its name and PnP id from the EDID, as Windows gives them */
    struct edid_info e;
    char id[96] = "MONITOR\\Default_Monitor", pnp[16];
    put_wide((WCHAR *)(dd + 4), "\\\\.\\DISPLAY1\\Monitor0", 32);
    if (main_monitor(&e)) {
        monitor_pnp(&e, pnp, sizeof(pnp));
        ksnprintf(id, sizeof(id), "MONITOR\\%s\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0000", pnp);
        put_wide((WCHAR *)(dd + 68), e.name[0] ? e.name : "Generic PnP Monitor", 128);
    } else {
        put_wide((WCHAR *)(dd + 68), "Generic PnP Monitor", 128);
    }
    state = 1 | 2; /* DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_ATTACHED */
    memcpy(dd + 324, &state, 4);
    put_wide((WCHAR *)(dd + 328), id, 128);
    return TRUE;
}

/* the refresh rate of the main screen's mode as its monitor lists it (60 when it says nothing) */
static uint32_t refresh_rate(int w, int h)
{
    struct edid_info e;
    if (!main_monitor(&e))
        return 60;
    for (int i = 0; i < e.mode_count; i++)
        if (e.modes[i].width == w && e.modes[i].height == h && !(e.modes[i].flags & EDID_MODE_INTERLACED))
            return (e.modes[i].millihertz + 500) / 1000;
    return 60;
}

static BOOL WINAPI EnumDisplaySettingsExW(const WCHAR *name, DWORD mode, uint8_t *dm, DWORD flags)
{
    UNUSED(name);
    UNUSED(flags);
    if (mode != 0xffffffffu && mode != 0xfffffffeu && mode != 0)
        return FALSE;
    int w, h;
    screen_size(&w, &h);
    uint16_t size;
    memcpy(&size, dm + 68, 2);
    /* programs leave dmSize unset now and then (OpenTTD): never write past a DEVMODEW */
    size = size > 188 && size <= 220 ? size : 188;
    memset(dm, 0, size);
    memcpy(dm + 68, &size, 2);
    uint32_t fields = 0x00040000u | 0x00080000u | 0x00100000u | 0x00400000u, bpp = 32, freq = refresh_rate(w, h);
    memcpy(dm + 72, &fields, 4);
    memcpy(dm + 168, &bpp, 4);
    memcpy(dm + 172, &w, 4);
    memcpy(dm + 176, &h, 4);
    memcpy(dm + 184, &freq, 4);
    return TRUE;
}

static BOOL WINAPI EnumDisplaySettingsW(const WCHAR *name, DWORD mode, uint8_t *dm)
{
    return EnumDisplaySettingsExW(name, mode, dm, 0);
}

/* ANSI DEVMODE: the device and form names are 32 chars instead of 32 WCHARs */
static BOOL WINAPI EnumDisplaySettingsA(const char *name, DWORD mode, uint8_t *dm)
{
    uint8_t w[220];
    memset(w, 0, sizeof(w));
    uint16_t size = 220;
    memcpy(w + 68, &size, 2);
    if (!dm || !EnumDisplaySettingsExW(NULL, mode, w, 0))
        return FALSE;
    UNUSED(name);
    memset(dm, 0, 156);
    memcpy(dm + 32, w + 64, 38);
    memcpy(dm + 102, w + 166, 54);
    size = 156;
    memcpy(dm + 36, &size, 2);
    return TRUE;
}

static BOOL WINAPI EnumDisplayDevicesA(const char *device, DWORD index, uint8_t *dd, DWORD flags)
{
    static const WCHAR monitor[] = {'x', 0};
    uint8_t w[840];
    DWORD cb = sizeof(w);
    memcpy(w, &cb, 4);
    if (!dd || !EnumDisplayDevicesW(device ? monitor : NULL, index, w, flags))
        return FALSE;
    memcpy(&cb, dd, 4);
    if (cb < 424)
        return FALSE;
    memset(dd + 4, 0, cb - 4);
    static const struct {
        uint16_t from, to, chars;
    } parts[] = {{4, 4, 32}, {68, 36, 128}, {328, 168, 128}, {584, 296, 128}};
    for (size_t i = 0; i < ARRAY_SIZE(parts); i++)
        for (uint16_t k = 0; k < parts[i].chars; k++)
            dd[parts[i].to + k] = (uint8_t)((const WCHAR *)(w + parts[i].from))[k];
    memcpy(dd + 164, w + 324, 4);
    return TRUE;
}

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 64-bit kernel and its call gates' signatures */
/* Display configuration (QueryDisplayConfig and its device names): one path, the main screen as source 0 of the
   adapter, its monitor as target 0, with a source mode and a target mode */
enum { DC_ADAPTER_LUID = 0x5d01, DC_TARGET_ID = 0x1100 };

static void dc_luid(uint8_t *p)
{
    uint32_t lo = DC_ADAPTER_LUID, hi = 0;
    memcpy(p, &lo, 4);
    memcpy(p + 4, &hi, 4);
}

static LONG WINAPI DisplayConfigGetDeviceInfo(uint8_t *packet)
{
    if (!packet)
        return 87;
    uint32_t type, size, id;
    memcpy(&type, packet, 4);
    memcpy(&size, packet + 4, 4);
    memcpy(&id, packet + 16, 4);
    switch (type) {
    case 1: /* DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME */
        if (size < 84)
            return 87;
        memset(packet + 20, 0, 64);
        put_wide((WCHAR *)(packet + 20), "\\\\.\\DISPLAY1", 32);
        return 0;
    case 2: { /* DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME: the monitor's name and ids from its EDID */
        if (size < 420)
            return 87;
        memset(packet + 20, 0, 400);
        struct edid_info e;
        uint32_t flags = 0, tech = 0xffffffffu; /* DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER */
        char path[128] = "", pnp[16];
        if (main_monitor(&e)) {
            flags = 1 | 4; /* friendlyNameFromEdid, edidIdsValid */
            tech = e.hdmi ? 5 : e.digital ? 10 : 0; /* HDMI, DisplayPort, VGA (HD15) */
            uint16_t maker = (uint16_t)((e.maker[0] - 64) << 10 | (e.maker[1] - 64) << 5 | (e.maker[2] - 64));
            maker = (uint16_t)(maker >> 8 | maker << 8); /* the EDID's two bytes as they come */
            memcpy(packet + 28, &maker, 2);
            memcpy(packet + 30, &e.product, 2);
            put_wide((WCHAR *)(packet + 36), e.name[0] ? e.name : "Generic PnP Monitor", 64);
            monitor_pnp(&e, pnp, sizeof(pnp));
            ksnprintf(path, sizeof(path),
                      "\\\\?\\DISPLAY#%s#5&1&0&UID%u#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}", pnp, DC_TARGET_ID);
        } else {
            put_wide((WCHAR *)(packet + 36), "Generic PnP Monitor", 64);
        }
        memcpy(packet + 20, &flags, 4);
        memcpy(packet + 24, &tech, 4);
        put_wide((WCHAR *)(packet + 164), path, 128);
        return 0;
    }
    case 4: /* DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME */
        if (size < 276)
            return 87;
        memset(packet + 20, 0, 256);
        put_wide((WCHAR *)(packet + 20),
                 "\\\\?\\PCI#VEN_1234&DEV_1111#3&1&0&0#{5b45201d-f2f2-4f3b-85bb-30ff1f953599}", 128);
        return 0;
    }
    UNUSED(id);
    return 50; /* ERROR_NOT_SUPPORTED */
}

static LONG WINAPI GetDisplayConfigBufferSizes(UINT flags, UINT *paths, UINT *modes)
{
    UNUSED(flags);
    if (!paths || !modes)
        return 87;
    *paths = 1;
    *modes = 2;
    return 0;
}

static LONG WINAPI QueryDisplayConfig(UINT flags, UINT *npaths, uint8_t *paths, UINT *nmodes, uint8_t *modes,
                                      uint32_t *topology)
{
    if (!npaths || !nmodes || !paths || !modes || !(flags & 7))
        return 87;
    if (*npaths < 1 || *nmodes < 2)
        return 122; /* ERROR_INSUFFICIENT_BUFFER */
    int w, h;
    screen_size(&w, &h);
    uint32_t hz = refresh_rate(w, h), one = 1, zero = 0, active = 1;
    struct edid_info e;
    bool mon = main_monitor(&e);
    memset(paths, 0, 72);
    dc_luid(paths);                    /* sourceInfo.adapterId, id 0, modeInfoIdx 1 */
    memcpy(paths + 12, &one, 4);
    memcpy(paths + 16, &active, 4);    /* DISPLAYCONFIG_SOURCE_IN_USE */
    dc_luid(paths + 20);               /* targetInfo */
    uint32_t tid = DC_TARGET_ID, tech = !mon ? 0xffffffffu : e.hdmi ? 5 : e.digital ? 10 : 0;
    memcpy(paths + 28, &tid, 4);
    memcpy(paths + 32, &zero, 4);      /* modeInfoIdx 0 */
    memcpy(paths + 36, &tech, 4);
    memcpy(paths + 40, &one, 4);       /* DISPLAYCONFIG_ROTATION_IDENTITY */
    memcpy(paths + 44, &one, 4);       /* DISPLAYCONFIG_SCALING_IDENTITY */
    memcpy(paths + 48, &hz, 4);        /* refreshRate hz / 1 */
    memcpy(paths + 52, &one, 4);
    memcpy(paths + 56, &one, 4);       /* DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE */
    memcpy(paths + 60, &one, 4);       /* targetAvailable */
    memcpy(paths + 64, &one, 4);       /* DISPLAYCONFIG_TARGET_IN_USE */
    memcpy(paths + 68, &one, 4);       /* DISPLAYCONFIG_PATH_ACTIVE */
    memset(modes, 0, 128);
    uint32_t target = 2, source = 1;   /* DISPLAYCONFIG_MODE_INFO_TYPE_TARGET, _SOURCE */
    memcpy(modes, &target, 4);
    memcpy(modes + 4, &tid, 4);
    dc_luid(modes + 8);
    uint64_t pixel_rate = (uint64_t)w * (uint64_t)h * hz;
    memcpy(modes + 16, &pixel_rate, 8);
    uint32_t hsync = (uint32_t)h * hz;
    memcpy(modes + 24, &hsync, 4);     /* hSyncFreq */
    memcpy(modes + 28, &one, 4);
    memcpy(modes + 32, &hz, 4);        /* vSyncFreq */
    memcpy(modes + 36, &one, 4);
    memcpy(modes + 40, &w, 4);         /* activeSize */
    memcpy(modes + 44, &h, 4);
    memcpy(modes + 48, &w, 4);         /* totalSize */
    memcpy(modes + 52, &h, 4);
    uint32_t standard = 255;           /* D3DKMDT_VSS_OTHER */
    memcpy(modes + 56, &standard, 4);
    memcpy(modes + 60, &one, 4);       /* progressive */
    memcpy(modes + 64, &source, 4);
    memcpy(modes + 68, &zero, 4);
    dc_luid(modes + 72);
    memcpy(modes + 80, &w, 4);
    memcpy(modes + 84, &h, 4);
    uint32_t format = 4;               /* DISPLAYCONFIG_PIXELFORMAT_32BPP */
    memcpy(modes + 88, &format, 4);
    *npaths = 1;
    *nmodes = 2;
    if (topology)
        *topology = 1;                 /* DISPLAYCONFIG_TOPOLOGY_INTERNAL */
    return 0;
}

#else /* the 32-bit kernel has no room left: no display configuration there */
static LONG WINAPI DisplayConfigGetDeviceInfo(void *packet)
{
    UNUSED(packet);
    return 50;
}

static LONG WINAPI GetDisplayConfigBufferSizes(UINT flags, UINT *paths, UINT *modes)
{
    UNUSED(flags);
    *paths = *modes = 0;
    return 50;
}
#endif

#define ATOM_MAX 128
static W32_STATE char (*atom_names)[48];

static UINT register_name(const char *name)
{
    if (!atom_names && !(atom_names = w32_zalloc(sizeof(*atom_names) * ATOM_MAX)))
        return 0;
    for (int i = 0; i < ATOM_MAX; i++)
        if (atom_names[i][0] && !str_casecmp(atom_names[i], name))
            return 0xc000u + (UINT)i;
    for (int i = 0; i < ATOM_MAX; i++)
        if (!atom_names[i][0]) {
            str_copy(atom_names[i], name, sizeof(atom_names[i]));
            return 0xc000u + (UINT)i;
        }
    return 0;
}

static UINT WINAPI RegisterWindowMessageA(const char *name)
{
    return name ? register_name(name) : 0;
}

static UINT WINAPI RegisterWindowMessageW(const WCHAR *name)
{
    char *n = name ? w32_narrow(name) : NULL;
    UINT id = n ? register_name(n) : 0;
    w32_free(n);
    return id;
}

static int WINAPI GetClipboardFormatNameW(UINT format, WCHAR *out, int max)
{
    if (!atom_names || format < 0xc000u || format >= 0xc000u + ATOM_MAX || !atom_names[format - 0xc000u][0] ||
        max <= 0)
        return 0;
    put_wide(out, atom_names[format - 0xc000u], (size_t)max);
    return (int)w32_wcslen(out);
}

/* The clipboard is the desktop's own (gui_clipboard): text and pictures go both ways between Windows programs and
   SynthOS apps. A handle GetClipboardData gives stays the clipboard's; the previous one of a format is freed. */
enum { CF_TEXT = 1, CF_OEMTEXT = 7, CF_DIB = 8, CF_UNICODETEXT = 13, CF_DIBV5 = 17 };

static W32_STATE void *clip_out[3];

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void set_le32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void clipboard_from_dib(const uint8_t *dib)
{
    uint32_t hsize = le32(dib), comp = le32(dib + 16), used = le32(dib + 32);
    int w = (int)le32(dib + 4), h = (int)le32(dib + 8), bpp = dib[14] | dib[15] << 8;
    bool bottom_up = h > 0;
    h = h < 0 ? -h : h;
    if (w <= 0 || h <= 0 || (bpp != 24 && bpp != 32) || w > 16384 || h > 16384)
        return;
    const uint8_t *bits = dib + hsize + (comp == 3 && hsize == 40 ? 12 : 0) + (bpp <= 8 ? (used ? used : 1u << bpp) * 4 : 0);
    int stride = ((w * bpp + 31) / 32) * 4;
    uint32_t *px = w32_alloc((size_t)w * (size_t)h * 4);
    if (!px)
        return;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = bits + (size_t)(bottom_up ? h - 1 - y : y) * (size_t)stride;
        for (int x = 0; x < w; x++) {
            const uint8_t *p = row + x * (bpp / 8);
            px[y * w + x] = 0xff000000u | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
        }
    }
    gui_clipboard_set_image(px, w, h, w);
    w32_free(px);
}

static HANDLE WINAPI SetClipboardData(UINT format, HANDLE data)
{
    if (!data)
        return NULL;
    if (format == CF_UNICODETEXT) {
        char *text = w32_narrow(data);
        if (text)
            gui_set_clipboard(text, strlen(text));
        w32_free(text);
    } else if (format == CF_TEXT || format == CF_OEMTEXT) {
        gui_set_clipboard(data, strlen(data));
    } else if (format == CF_DIB || format == CF_DIBV5) {
        clipboard_from_dib(data);
    }
    return data;
}

static BOOL WINAPI EmptyClipboard(void)
{
    gui_set_clipboard("", 0);
    return TRUE;
}

static bool has_text(void)
{
    return gui_clipboard()[0] != 0;
}

static bool has_image(void)
{
    int w, h;
    return gui_clipboard_image(&w, &h);
}

static BOOL WINAPI IsClipboardFormatAvailable(UINT format)
{
    if (format == CF_TEXT || format == CF_OEMTEXT || format == CF_UNICODETEXT)
        return has_text();
    if (format == CF_DIB || format == CF_DIBV5)
        return has_image();
    return FALSE;
}

static UINT WINAPI EnumClipboardFormats(UINT format)
{
    UINT list[4];
    int n = 0;
    if (has_text())
        list[n++] = CF_UNICODETEXT, list[n++] = CF_TEXT;
    if (has_image())
        list[n++] = CF_DIB;
    for (int i = 0; i < n; i++)
        if (!format || (i > 0 && list[i - 1] == format))
            return list[i];
    return 0;
}

static int WINAPI CountClipboardFormats(void)
{
    return (has_text() ? 2 : 0) + (has_image() ? 1 : 0);
}

static HANDLE WINAPI GetClipboardData(UINT format)
{
    int slot = format == CF_UNICODETEXT ? 0 : format == CF_DIB || format == CF_DIBV5 ? 2 : 1;
    void *out = NULL;
    if ((format == CF_TEXT || format == CF_OEMTEXT) && has_text()) {
        const char *text = gui_clipboard();
        if ((out = w32_alloc(strlen(text) + 1)))
            memcpy(out, text, strlen(text) + 1);
    } else if (format == CF_UNICODETEXT && has_text()) {
        WCHAR *wide = w32_widen(gui_clipboard());
        out = wide;
    } else if ((format == CF_DIB || format == CF_DIBV5) && has_image()) {
        int w, h;
        gui_clipboard_image(&w, &h);
        uint8_t *dib = w32_alloc(40 + (size_t)w * (size_t)h * 4);
        uint32_t *px = w32_alloc((size_t)w * (size_t)h * 4);
        if (dib && px) {
            memset(dib, 0, 40);
            set_le32(dib, 40);
            set_le32(dib + 4, (uint32_t)w);
            set_le32(dib + 8, (uint32_t)h);
            dib[12] = 1;
            dib[14] = 32;
            set_le32(dib + 20, (uint32_t)(w * h * 4));
            gui_clipboard_copy_image(px, w);
            uint32_t *bits = (uint32_t *)(dib + 40);
            for (int y = 0; y < h; y++)
                memcpy(bits + (size_t)(h - 1 - y) * (size_t)w, px + (size_t)y * (size_t)w, (size_t)w * 4);
            out = dib;
        } else {
            w32_free(dib);
        }
        w32_free(px);
    }
    if (out) {
        w32_free(clip_out[slot]);
        clip_out[slot] = out;
    }
    return out;
}

static DWORD WINAPI GetClipboardSequenceNumber(void)
{
    return gui_clipboard_seq();
}

static HANDLE WINAPI GetKeyboardLayout(DWORD thread)
{
    UNUSED(thread);
    return (HANDLE)(uintptr_t)0x04090409u;
}

static int WINAPI GetKeyboardLayoutList(int n, HANDLE *list)
{
    if (n > 0 && list)
        list[0] = GetKeyboardLayout(0);
    return 1;
}

static BOOL WINAPI GetKeyboardLayoutNameW(WCHAR *out)
{
    put_wide(out, "00000409", 9);
    return TRUE;
}

static BOOL WINAPI GetKeyboardState(uint8_t *keys)
{
    memset(keys, 0, 256);
    return TRUE;
}

static UINT WINAPI MapVirtualKeyW(UINT code, UINT type)
{
    if (type == 2) {
        if ((code >= '0' && code <= '9') || (code >= 'A' && code <= 'Z'))
            return code;
        switch (code) {
        case 0x20: return ' ';
        case 0xbc: return ',';
        case 0xbe: return '.';
        case 0xbd: return '-';
        case 0xbb: return '=';
        default: return 0;
        }
    }
    return 0;
}

/* US layout: the character a key makes with the given shift and caps lock state */
static int key_char(UINT vk, const BYTE *state)
{
    bool shift = state && (state[0x10] & 0x80), caps = state && (state[0x14] & 1), ctrl = state && (state[0x11] & 0x80);
    if (vk >= 'A' && vk <= 'Z')
        return ctrl ? (int)(vk - 'A' + 1) : (shift != caps) ? (int)vk : (int)(vk + 32);
    if (ctrl)
        return 0;
    if (vk >= '0' && vk <= '9')
        return shift ? ")!@#$%^&*("[vk - '0'] : (int)vk;
    if (vk >= 0x60 && vk <= 0x69)
        return (int)('0' + vk - 0x60);
    static const struct {
        uint8_t vk;
        char plain, shifted;
    } keys[] = {
        {0x20, ' ', ' '},  {0x0d, '\r', '\r'}, {0x08, 8, 8},     {0x09, '\t', '\t'}, {0x1b, 27, 27},
        {0xba, ';', ':'},  {0xbb, '=', '+'},   {0xbc, ',', '<'}, {0xbd, '-', '_'},   {0xbe, '.', '>'},
        {0xbf, '/', '?'},  {0xc0, '`', '~'},   {0xdb, '[', '{'}, {0xdc, '\\', '|'},  {0xdd, ']', '}'},
        {0xde, '\'', '"'}, {0x6a, '*', '*'},   {0x6b, '+', '+'}, {0x6d, '-', '-'},   {0x6e, '.', '.'},
        {0x6f, '/', '/'},
    };
    for (size_t i = 0; i < ARRAY_SIZE(keys); i++)
        if (keys[i].vk == vk)
            return shift ? keys[i].shifted : keys[i].plain;
    return 0;
}

static int WINAPI ToUnicodeEx(UINT vk, UINT scan, const BYTE *state, LPWSTR out, int size, UINT flags, HANDLE layout)
{
    UNUSED(flags);
    UNUSED(layout);
    int c = (scan & 0x8000) ? 0 : key_char(vk, state);
    if (!c || !out || size < 1)
        return 0;
    out[0] = (WCHAR)c;
    if (size > 1)
        out[1] = 0;
    return 1;
}

static int WINAPI ToUnicode(UINT vk, UINT scan, const BYTE *state, LPWSTR out, int size, UINT flags)
{
    return ToUnicodeEx(vk, scan, state, out, size, flags, NULL);
}

static int WINAPI ToAsciiEx(UINT vk, UINT scan, const BYTE *state, uint16_t *out, UINT flags, HANDLE layout)
{
    UNUSED(flags);
    UNUSED(layout);
    int c = (scan & 0x8000) ? 0 : key_char(vk, state);
    if (!c || !out)
        return 0;
    *out = (uint16_t)c;
    return 1;
}

static int WINAPI ToAscii(UINT vk, UINT scan, const BYTE *state, uint16_t *out, UINT flags)
{
    return ToAsciiEx(vk, scan, state, out, flags, NULL);
}

static UINT WINAPI MapVirtualKeyExW(UINT code, UINT type, HANDLE layout)
{
    UNUSED(layout);
    return MapVirtualKeyW(code, type);
}

static short WINAPI VkKeyScanExW(DWORD ch_arg, HANDLE layout)
{
    WCHAR ch = (WCHAR)ch_arg;
    UNUSED(layout);
    static const char shifted[] = ")!@#$%^&*(";
    static const char plain[] = ";=,-./`[\\]'";
    static const char upper[] = ":+<_>?~{|}\"";
    static const uint8_t vk[] = {0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf, 0xc0, 0xdb, 0xdc, 0xdd, 0xde};
    if (ch >= 'a' && ch <= 'z')
        return (short)(ch - 'a' + 'A');
    if (ch >= 'A' && ch <= 'Z')
        return (short)(0x100 | ch);
    if (ch >= '0' && ch <= '9')
        return (short)ch;
    for (int i = 0; i < 10; i++)
        if (ch == (uint8_t)shifted[i])
            return (short)(0x100 | ('0' + i));
    for (int i = 0; i < 11; i++) {
        if (ch == (uint8_t)plain[i])
            return vk[i];
        if (ch == (uint8_t)upper[i])
            return (short)(0x100 | vk[i]);
    }
    if (ch == ' ' || ch == '\r' || ch == '\t' || ch == 8 || ch == 27)
        return (short)(ch == '\r' ? 0x0d : ch);
    if (ch == '\n')
        return 0x20d;
    return -1;
}

static short WINAPI VkKeyScanExA(DWORD ch_arg, HANDLE layout)
{
    char ch = (char)ch_arg;
    return VkKeyScanExW((uint8_t)ch, layout);
}

static short WINAPI VkKeyScanW(DWORD ch_arg)
{
    WCHAR ch = (WCHAR)ch_arg;
    return VkKeyScanExW(ch, NULL);
}

static short WINAPI VkKeyScanA(DWORD ch_arg)
{
    char ch = (char)ch_arg;
    return VkKeyScanExW((uint8_t)ch, NULL);
}

static LPARAM WINAPI PackDDElParam(UINT msg, uintptr_t lo, uintptr_t hi)
{
    UNUSED(msg);
    return (LPARAM)((lo & 0xffff) | (hi << 16));
}

static BOOL WINAPI UnpackDDElParam(UINT msg, LPARAM lp, uintptr_t *lo, uintptr_t *hi)
{
    UNUSED(msg);
    if (lo)
        *lo = (uintptr_t)lp & 0xffff;
    if (hi)
        *hi = (uintptr_t)lp >> 16;
    return TRUE;
}

static BOOL WINAPI GetLastInputInfo(uint32_t *info)
{
    info[1] = (uint32_t)hal_ticks_ms();
    return TRUE;
}

static UINT WINAPI GetCaretBlinkTime(void)
{
    return 530;
}

static UINT WINAPI GetDoubleClickTime(void)
{
    return 500;
}

static LONG WINAPI GetMessageTime(void)
{
    return (LONG)hal_ticks_ms();
}

static BOOL WINAPI GetCursorInfo(uint32_t *info)
{
    BOOL(WINAPI * pos)(POINT *) = (BOOL(WINAPI *)(POINT *))user32_fn("GetCursorPos");
    info[1] = 1;
    info[2] = 0;
    if (pos)
        pos((POINT *)(info + 3));
    return TRUE;
}

/* INPUT records: a mouse's relative motion, buttons and wheel go where the mouse's own would (raw input); keys and
   absolute moves are taken and dropped */
static UINT WINAPI SendInput(UINT count, const uint8_t *inputs, int size)
{
    if (!inputs || (size != 28 && size != 40))
        return 0;
    uint32_t at = size == 40 ? 8 : 4; /* MOUSEINPUT after the type (and padding in 64-bit programs) */
    for (UINT i = 0; i < count; i++) {
        const uint8_t *in = inputs + (size_t)i * (uint32_t)size;
        uint32_t type, flags;
        int32_t dx, dy, data;
        memcpy(&type, in, 4);
        memcpy(&dx, in + at, 4), memcpy(&dy, in + at + 4, 4), memcpy(&data, in + at + 8, 4);
        memcpy(&flags, in + at + 12, 4);
        if (type != 0 /* INPUT_MOUSE */)
            continue;
        unsigned press = (flags & 2 ? BUTTON_LEFT : 0) | (flags & 8 ? BUTTON_RIGHT : 0) | (flags & 0x20 ? 4u : 0);
        unsigned release = (flags & 4 ? BUTTON_LEFT : 0) | (flags & 0x10 ? BUTTON_RIGHT : 0) | (flags & 0x40 ? 4u : 0);
        bool moved = (flags & 1) && !(flags & 0x8000);
        wm_raw_inject(moved ? dx : 0, moved ? dy : 0, flags & 0x800 ? -data / 120 : 0, press, release);
    }
    return count;
}

static BOOL WINAPI GetPointerDevices(uint32_t *count, void *devices)
{
    UNUSED(devices);
    *count = 0;
    return TRUE;
}

static HANDLE WINAPI dummy_handle1(uint32_t a)
{
    UNUSED(a);
    return DUMMY_HANDLE;
}

static HANDLE WINAPI dummy_handle2(uint32_t a, uint32_t b)
{
    UNUSED(b);
    return dummy_handle1(a);
}

static HANDLE WINAPI dummy_handle3(uint32_t a, uint32_t b, uint32_t c)
{
    UNUSED(c);
    return dummy_handle2(a, b);
}

static HANDLE WINAPI dummy_handle4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    UNUSED(d);
    return dummy_handle3(a, b, c);
}

static HANDLE WINAPI dummy_handle7(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g)
{
    UNUSED(e);
    UNUSED(f);
    UNUSED(g);
    return dummy_handle4(a, b, c, d);
}

/* Hooks: a chain per type, newest first; WH_CBT hears about windows being created and destroyed (MFC attaches its
   window objects there) */
struct hook {
    struct hook *next;
    int id;
    DWORD thread;
    void *proc;
    bool dead;
};

static W32_STATE struct hook *hooks;

typedef LRESULT(WINAPI *hook_fn)(int, WPARAM, LPARAM);

static HANDLE WINAPI SetWindowsHookExW(int id, void *proc, HANDLE module, DWORD thread)
{
    UNUSED(module);
    struct hook *h = w32_zalloc(sizeof(*h));
    if (!h || !proc) {
        w32_free(h);
        w32_set_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    *h = (struct hook){hooks, id, thread, proc, false};
    hooks = h;
    return h;
}

static BOOL WINAPI UnhookWindowsHookEx(HANDLE hook)
{
    for (struct hook *h = hooks; h; h = h->next)
        if (h == hook && !h->dead) {
            h->dead = true;
            return TRUE;
        }
    w32_set_error(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static LRESULT run_hooks(struct hook *h, int id, int code, WPARAM wp, LPARAM lp)
{
    DWORD self = w32_thread_id();
    for (; h; h = h->next)
        if (h->id == id && !h->dead && (!h->thread || h->thread == self))
            return W32_CALL(hook_fn, h->proc, code, wp, lp);
    return 0;
}

static LRESULT WINAPI CallNextHookEx(HANDLE hook, int code, WPARAM wp, LPARAM lp)
{
    for (struct hook *h = hooks; h; h = h->next)
        if (h == hook)
            return run_hooks(h->next, h->id, code, wp, lp);
    return 0;
}

LRESULT w32_call_hooks(int id, int code, WPARAM wp, LPARAM lp)
{
    return hooks ? run_hooks(hooks, id, code, wp, lp) : 0;
}

/* Window stations and desktops are named objects as in Windows: a program can make its own (Chromium's sandbox puts
   its renderers on a separate station and desktop) and ask their names; all of them show on the one screen. */
#define UOI_FLAGS 1
#define UOI_NAME 2
#define UOI_TYPE 3
#define UOI_USER_SID 4
#define UOI_HEAPSIZE 5
#define UOI_IO 6
#define WSF_VISIBLE 1
#define ERROR_INSUFFICIENT_BUFFER 122

static W32_STATE HANDLE station, desktop;
static W32_STATE uint32_t station_serial;

static HANDLE user_object(enum w32_object_type type, const char *name)
{
    HANDLE h = w32_handle_new(type);
    struct w32_object *o = w32_handle_get(h);
    if (!o)
        return NULL;
    o->path = kstrdup(name);
    return h;
}

static struct w32_object *user_object_get(HANDLE h, enum w32_object_type type)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != type) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return o;
}

static HANDLE WINAPI GetProcessWindowStation(void)
{
    if (!user_object_get(station, WH_WINSTA))
        station = user_object(WH_WINSTA, "WinSta0");
    return station;
}

static HANDLE WINAPI GetThreadDesktop(DWORD tid)
{
    UNUSED(tid);
    if (!user_object_get(desktop, WH_DESKTOP))
        desktop = user_object(WH_DESKTOP, "Default");
    return desktop;
}

static HANDLE WINAPI OpenInputDesktop(DWORD flags, BOOL inherit, DWORD access)
{
    UNUSED(flags);
    UNUSED(access);
    HANDLE h = user_object(WH_DESKTOP, "Default");
    struct w32_object *o = w32_handle_get(h);
    if (o)
        o->inherit = inherit;
    return h;
}

static HANDLE WINAPI CreateWindowStationW(const WCHAR *name, DWORD flags, DWORD access, void *sa)
{
    UNUSED(flags);
    UNUSED(access);
    UNUSED(sa);
    char generated[40];
    char *n = name ? w32_narrow(name) : NULL;
    if (!n)
        ksnprintf(generated, sizeof(generated), "Service-0x0-%x$", 0x3e7 + ++station_serial);
    HANDLE h = user_object(WH_WINSTA, n ? n : generated);
    w32_free(n);
    return h;
}

static HANDLE WINAPI OpenWindowStationW(const WCHAR *name, BOOL inherit, DWORD access)
{
    UNUSED(access);
    char *n = name ? w32_narrow(name) : NULL;
    if (!n) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    HANDLE h = user_object(WH_WINSTA, n);
    w32_free(n);
    struct w32_object *o = w32_handle_get(h);
    if (o)
        o->inherit = inherit;
    return h;
}

static BOOL WINAPI SetProcessWindowStation(HANDLE h)
{
    if (!user_object_get(h, WH_WINSTA))
        return FALSE;
    station = h;
    return TRUE;
}

static BOOL WINAPI CloseWindowStation(HANDLE h)
{
    if (!user_object_get(h, WH_WINSTA))
        return FALSE;
    if (h == station)
        station = NULL;
    return w32_handle_close(h);
}

static HANDLE WINAPI CreateDesktopW(const WCHAR *name, const WCHAR *device, void *mode, DWORD flags, DWORD access,
                                    void *sa)
{
    UNUSED(device);
    UNUSED(mode);
    UNUSED(flags);
    UNUSED(access);
    UNUSED(sa);
    char *n = name ? w32_narrow(name) : NULL;
    if (!n) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    HANDLE h = user_object(WH_DESKTOP, n);
    w32_free(n);
    return h;
}

static HANDLE WINAPI OpenDesktopW(const WCHAR *name, DWORD flags, BOOL inherit, DWORD access)
{
    HANDLE h = CreateDesktopW(name, NULL, NULL, flags, access, NULL);
    struct w32_object *o = w32_handle_get(h);
    if (o)
        o->inherit = inherit;
    return h;
}

static BOOL WINAPI SetThreadDesktop(HANDLE h)
{
    if (!user_object_get(h, WH_DESKTOP))
        return FALSE;
    desktop = h;
    return TRUE;
}

static BOOL WINAPI CloseDesktop(HANDLE h)
{
    if (!user_object_get(h, WH_DESKTOP))
        return FALSE;
    if (h == desktop)
        desktop = NULL;
    return w32_handle_close(h);
}

static BOOL WINAPI SwitchDesktop(HANDLE h)
{
    return user_object_get(h, WH_DESKTOP) != NULL;
}

static BOOL put_info(void *info, DWORD len, DWORD *needed, const void *data, DWORD n)
{
    if (needed)
        *needed = n;
    if (len < n || !info) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(info, data, n);
    return TRUE;
}

static BOOL user_object_info(HANDLE obj, int index, void *info, DWORD len, DWORD *needed, bool wide)
{
    struct w32_object *o = w32_handle_get(obj);
    bool is_station = o ? o->type == WH_WINSTA : obj != DUMMY_HANDLE;
    const char *name = o && (o->type == WH_WINSTA || o->type == WH_DESKTOP) && o->path ? o->path
                       : is_station                                                    ? "WinSta0"
                                                                                       : "Default";
    if (o && o->type != WH_WINSTA && o->type != WH_DESKTOP) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    switch (index) {
    case UOI_FLAGS: {
        uint32_t v[3] = {o && o->inherit, 0, is_station ? WSF_VISIBLE : 0};
        return put_info(info, len, needed, v, sizeof(v));
    }
    case UOI_NAME:
    case UOI_TYPE: {
        const char *text = index == UOI_NAME ? name : is_station ? "WindowStation" : "Desktop";
        size_t n = strlen(text) + 1;
        if (!wide)
            return put_info(info, len, needed, text, (DWORD)n);
        if (needed)
            *needed = (DWORD)(n * 2);
        if (len < n * 2 || !info) {
            w32_set_error(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        put_wide(info, text, n);
        return TRUE;
    }
    case UOI_USER_SID:
        if (needed)
            *needed = 0;
        return TRUE;
    case UOI_HEAPSIZE: {
        uint32_t kb = 20480;
        return put_info(info, len, needed, &kb, sizeof(kb));
    }
    case UOI_IO: {
        uint32_t input = !is_station && !strcmp(name, "Default");
        return put_info(info, len, needed, &input, sizeof(input));
    }
    }
    w32_set_error(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static BOOL WINAPI GetUserObjectInformationW(HANDLE obj, int index, void *info, DWORD len, DWORD *needed)
{
    return user_object_info(obj, index, info, len, needed, true);
}

static BOOL WINAPI GetUserObjectInformationA(HANDLE obj, int index, void *info, DWORD len, DWORD *needed)
{
    return user_object_info(obj, index, info, len, needed, false);
}

static UINT WINAPI DdeInitializeW(DWORD *inst, void *callback, DWORD cmd, DWORD reserved)
{
    UNUSED(callback);
    UNUSED(cmd);
    UNUSED(reserved);
    *inst = 0;
    return 0x400f;
}

static UINT WINAPI DdeGetLastError(DWORD inst)
{
    UNUSED(inst);
    return 0x400f;
}

static BOOL WINAPI EqualRect(const RECT *a, const RECT *b)
{
    return a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom;
}

static BOOL WINAPI IsRectEmpty(const RECT *r)
{
    return !r || r->right <= r->left || r->bottom <= r->top;
}

static BOOL WINAPI InflateRect(RECT *r, int dx, int dy)
{
    r->left -= dx;
    r->right += dx;
    r->top -= dy;
    r->bottom += dy;
    return TRUE;
}

static BOOL WINAPI OffsetRect(RECT *r, int dx, int dy)
{
    r->left += dx;
    r->right += dx;
    r->top += dy;
    r->bottom += dy;
    return TRUE;
}

static BOOL WINAPI SetRect(RECT *r, int left, int top, int right, int bottom)
{
    *r = (RECT){left, top, right, bottom};
    return TRUE;
}

static BOOL WINAPI SetRectEmpty(RECT *r)
{
    *r = (RECT){0, 0, 0, 0};
    return TRUE;
}

static BOOL WINAPI CopyRect(RECT *dst, const RECT *src)
{
    *dst = *src;
    return TRUE;
}

static BOOL WINAPI IntersectRect(RECT *out, const RECT *a, const RECT *b)
{
    RECT r = {MAX(a->left, b->left), MAX(a->top, b->top), MIN(a->right, b->right), MIN(a->bottom, b->bottom)};
    if (IsRectEmpty(&r)) {
        *out = (RECT){0, 0, 0, 0};
        return FALSE;
    }
    *out = r;
    return TRUE;
}

static BOOL WINAPI UnionRect(RECT *out, const RECT *a, const RECT *b)
{
    if (IsRectEmpty(a)) {
        *out = *b;
    } else if (IsRectEmpty(b)) {
        *out = *a;
    } else {
        *out = (RECT){MIN(a->left, b->left), MIN(a->top, b->top), MAX(a->right, b->right), MAX(a->bottom, b->bottom)};
    }
    return !IsRectEmpty(out);
}

static BOOL WINAPI PtInRect(const RECT *r, LONG x, LONG y)
{
    return x >= r->left && x < r->right && y >= r->top && y < r->bottom;
}

static BOOL WINAPI CharToOemBuffW(const WCHAR *src, char *dst, DWORD n)
{
    for (DWORD i = 0; i < n; i++)
        dst[i] = src[i] < 0x80 ? (char)src[i] : '?';
    return TRUE;
}

static BOOL WINAPI OemToCharBuffA(const char *src, char *dst, DWORD n)
{
    if (src != dst)
        memmove(dst, src, n);
    return TRUE;
}

static DWORD WINAPI MsgWaitForMultipleObjectsEx(DWORD count, const HANDLE *handles, DWORD ms, DWORD mask, DWORD flags)
{
    DWORD(WINAPI * wait)(DWORD, const HANDLE *, BOOL, DWORD, DWORD) =
        (DWORD(WINAPI *)(DWORD, const HANDLE *, BOOL, DWORD, DWORD))user32_fn("MsgWaitForMultipleObjects");
    return wait ? wait(count, handles, flags & 1, ms, mask) : 0xffffffffu;
}

static LRESULT WINAPI SendMessageTimeoutW(HANDLE h, UINT msg, WPARAM wp, LPARAM lp, UINT flags, UINT timeout,
                                          uintptr_t *result)
{
    UNUSED(flags);
    UNUSED(timeout);
    LRESULT(WINAPI * send)(HANDLE, UINT, WPARAM, LPARAM) =
        (LRESULT(WINAPI *)(HANDLE, UINT, WPARAM, LPARAM))user32_fn("SendMessageW");
    if (!send || !w32_win(h))
        return 0;
    LRESULT r = send(h, msg, wp, lp);
    if (result)
        *result = (uintptr_t)r;
    return 1;
}

static void WINAPI no_op4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    UNUSED(a);
    UNUSED(b);
    UNUSED(c);
    UNUSED(d);
}

static UINT WINAPI GetDpi(void)
{
    return 96;
}

static UINT WINAPI GetDpiForWindow(HANDLE h)
{
    UNUSED(h);
    return 96;
}

static int WINAPI GetSystemMetricsForDpi(int index, UINT dpi)
{
    UNUSED(dpi);
    int(WINAPI * metrics)(int) = (int(WINAPI *)(int))user32_fn("GetSystemMetrics");
    return metrics ? metrics(index) : 0;
}

static BOOL WINAPI AdjustWindowRectExForDpi(RECT *r, DWORD style, BOOL menu, DWORD ex, UINT dpi)
{
    UNUSED(dpi);
    BOOL(WINAPI * adjust)(RECT *, DWORD, BOOL, DWORD) =
        (BOOL(WINAPI *)(RECT *, DWORD, BOOL, DWORD))user32_fn("AdjustWindowRectEx");
    return adjust && adjust(r, style, menu, ex);
}

static HANDLE WINAPI GetDpiAwarenessContext(void)
{
    return (HANDLE)(intptr_t)-4;
}

static HANDLE WINAPI DpiAwarenessContextOf(HANDLE target)
{
    UNUSED(target);
    return GetDpiAwarenessContext();
}

static int WINAPI GetAwarenessFromDpiAwarenessContext(HANDLE context)
{
    UNUSED(context);
    return 2;
}

static BOOL WINAPI AreDpiAwarenessContextsEqual(HANDLE a, HANDLE b)
{
    return a == b;
}

static WCHAR *prop_name(const char *name)
{
    return (uintptr_t)name < 0x10000 ? (WCHAR *)(uintptr_t)name : w32_widen(name);
}

static void prop_done(const char *name, WCHAR *w)
{
    if ((uintptr_t)name >= 0x10000)
        w32_free(w);
}

static BOOL WINAPI SetPropA(HANDLE h, const char *name, HANDLE value)
{
    WCHAR *w = prop_name(name);
    BOOL ok = w && SetPropW(h, w, value);
    prop_done(name, w);
    return ok;
}

static HANDLE WINAPI GetPropA(HANDLE h, const char *name)
{
    WCHAR *w = prop_name(name);
    HANDLE v = w ? GetPropW(h, w) : NULL;
    prop_done(name, w);
    return v;
}

static HANDLE WINAPI RemovePropA(HANDLE h, const char *name)
{
    WCHAR *w = prop_name(name);
    HANDLE v = w ? RemovePropW(h, w) : NULL;
    prop_done(name, w);
    return v;
}

static UINT WINAPI MapVirtualKeyA(UINT code, UINT type)
{
    return MapVirtualKeyW(code, type);
}

static LRESULT WINAPI SendMessageTimeoutA(HANDLE h, UINT msg, WPARAM wp, LPARAM lp, UINT flags, UINT timeout,
                                          uintptr_t *result)
{
    UNUSED(flags);
    UNUSED(timeout);
    LRESULT(WINAPI * send)(HANDLE, UINT, WPARAM, LPARAM) =
        (LRESULT(WINAPI *)(HANDLE, UINT, WPARAM, LPARAM))user32_fn("SendMessageA");
    if (!send || !w32_win(h))
        return 0;
    LRESULT r = send(h, msg, wp, lp);
    if (result)
        *result = (uintptr_t)r;
    return 1;
}

static LONG WINAPI GetMenuCheckMarkDimensions(void)
{
    return 13 | 13 << 16;
}

static BOOL WINAPI OpenIcon(HANDLE h)
{
    BOOL(WINAPI * show)(HANDLE, int) = (BOOL(WINAPI *)(HANDLE, int))user32_fn("ShowWindow");
    if (!w32_win(h) || !show)
        return FALSE;
    show(h, 9);
    return TRUE;
}

static HANDLE WINAPI GetNextDlgGroupItem(HANDLE dlg, HANDLE ctl, BOOL previous)
{
    HANDLE(WINAPI * next)(HANDLE, HANDLE, BOOL) = (HANDLE(WINAPI *)(HANDLE, HANDLE, BOOL))user32_fn("GetNextDlgTabItem");
    return next ? next(dlg, ctl, previous) : NULL;
}

typedef BOOL(WINAPI *text_out_w_fn)(HANDLE, int, int, const WCHAR *, int);
typedef BOOL(WINAPI *extent_w_fn)(HANDLE, const WCHAR *, int, SIZE *);
typedef BOOL(WINAPI *metrics_w_fn)(HANDLE, uint8_t *);

/* Text with tabs: stops at the given positions (one value = every N pixels, none = 8 average characters) */
static DWORD tabbed_text(HANDLE dc, int x, int y, const WCHAR *s, int n, int count, const int *stops, int origin,
                         bool draw)
{
    text_out_w_fn out = (text_out_w_fn)w32_builtin_lookup("gdi32.dll", "TextOutW");
    extent_w_fn extent = (extent_w_fn)w32_builtin_lookup("gdi32.dll", "GetTextExtentPoint32W");
    metrics_w_fn metrics = (metrics_w_fn)w32_builtin_lookup("gdi32.dll", "GetTextMetricsW");
    uint8_t tm[64] = {0};
    if (!s || !extent || !metrics || !out || !metrics(dc, tm))
        return 0;
    int32_t height, avg;
    memcpy(&height, tm, 4);
    memcpy(&avg, tm + 20, 4);
    int step = count == 1 && stops ? stops[0] : count <= 0 || !stops ? 8 * MAX(avg, 1) : 0;
    if (n < 0)
        n = (int)w32_wcslen(s);
    int pos = x;
    for (int i = 0; i < n;) {
        int j = i;
        while (j < n && s[j] != '\t')
            j++;
        SIZE sz = {0, 0};
        if (j > i) {
            extent(dc, s + i, j - i, &sz);
            if (draw)
                out(dc, pos, y, s + i, j - i);
            pos += sz.cx;
        }
        if (j >= n)
            break;
        int rel = pos - origin, next = 0;
        if (step > 0)
            next = (rel / step + 1) * step;
        else {
            int k = 0;
            while (k < count && stops[k] <= rel)
                k++;
            next = k < count ? stops[k] : rel + 8 * MAX(avg, 1);
        }
        pos = origin + next;
        i = j + 1;
    }
    return (DWORD)(pos - x) | (DWORD)height << 16;
}

static LONG WINAPI TabbedTextOutW(HANDLE dc, int x, int y, const WCHAR *s, int n, int count, const int *stops,
                                  int origin)
{
    return (LONG)tabbed_text(dc, x, y, s, n, count, stops, origin, true);
}

static LONG WINAPI TabbedTextOutA(HANDLE dc, int x, int y, const char *s, int n, int count, const int *stops,
                                  int origin)
{
    char *copy = s ? w32_zalloc((size_t)(n < 0 ? (int)strlen(s) : n) + 1) : NULL;
    if (!copy)
        return 0;
    memcpy(copy, s, n < 0 ? strlen(s) : (size_t)n);
    WCHAR *w = w32_widen(copy);
    LONG r = w ? (LONG)tabbed_text(dc, x, y, w, -1, count, stops, origin, true) : 0;
    w32_free(w);
    w32_free(copy);
    return r;
}

static DWORD WINAPI GetTabbedTextExtentW(HANDLE dc, const WCHAR *s, int n, int count, const int *stops)
{
    return tabbed_text(dc, 0, 0, s, n, count, stops, 0, false);
}

static DWORD WINAPI GetTabbedTextExtentA(HANDLE dc, const char *s, int n, int count, const int *stops)
{
    char *copy = s ? w32_zalloc((size_t)(n < 0 ? (int)strlen(s) : n) + 1) : NULL;
    if (!copy)
        return 0;
    memcpy(copy, s, n < 0 ? strlen(s) : (size_t)n);
    WCHAR *w = w32_widen(copy);
    DWORD r = w ? tabbed_text(dc, 0, 0, w, -1, count, stops, 0, false) : 0;
    w32_free(w);
    w32_free(copy);
    return r;
}

typedef BOOL(WINAPI *gray_proc_fn)(HANDLE, uintptr_t, int);

/* Disabled-looking text: the program's own drawing, or the string in the grey text colour */
static BOOL gray_string(HANDLE dc, void *proc, uintptr_t data, int n, int x, int y, bool wide)
{
    if (proc)
        return W32_CALL(gray_proc_fn, proc, dc, data, n);
    DWORD(WINAPI * color)(int) = (DWORD(WINAPI *)(int))user32_fn("GetSysColor");
    DWORD(WINAPI * set)(HANDLE, DWORD) = (DWORD(WINAPI *)(HANDLE, DWORD))w32_builtin_lookup("gdi32.dll", "SetTextColor");
    BOOL(WINAPI * out)(HANDLE, int, int, const void *, int) =
        (BOOL(WINAPI *)(HANDLE, int, int, const void *, int))w32_builtin_lookup("gdi32.dll", wide ? "TextOutW" : "TextOutA");
    if (!set || !out || !color || !data)
        return FALSE;
    if (!n)
        n = wide ? (int)w32_wcslen((const WCHAR *)data) : (int)strlen((const char *)data);
    DWORD old = set(dc, color(17));
    BOOL ok = out(dc, x, y, (const void *)data, n);
    set(dc, old);
    return ok;
}

static BOOL WINAPI GrayStringA(HANDLE dc, HANDLE brush, void *proc, uintptr_t data, int n, int x, int y, int w, int h)
{
    UNUSED(brush);
    UNUSED(w);
    UNUSED(h);
    return gray_string(dc, proc, data, n, x, y, false);
}

static BOOL WINAPI GrayStringW(HANDLE dc, HANDLE brush, void *proc, uintptr_t data, int n, int x, int y, int w, int h)
{
    UNUSED(brush);
    UNUSED(w);
    UNUSED(h);
    return gray_string(dc, proc, data, n, x, y, true);
}

static int WINAPI DrawTextExA(HANDLE dc, char *s, int n, RECT *r, UINT format, void *params)
{
    UNUSED(params);
    int(WINAPI * draw)(HANDLE, const char *, int, RECT *, UINT) =
        (int(WINAPI *)(HANDLE, const char *, int, RECT *, UINT))user32_fn("DrawTextA");
    return draw ? draw(dc, s, n, r, format) : 0;
}

static const struct w32_export user32x_exports[] = {
    W32_AS("SetProcessDpiAwarenessContext", w32_one1),
    W32_AS("IsValidDpiAwarenessContext", w32_one1),
    W32_FN(AreDpiAwarenessContextsEqual),
    W32_FN(GetAwarenessFromDpiAwarenessContext),
    W32_AS("GetThreadDpiAwarenessContext", GetDpiAwarenessContext),
    W32_AS("SetThreadDpiAwarenessContext", DpiAwarenessContextOf),
    W32_AS("GetWindowDpiAwarenessContext", DpiAwarenessContextOf),
    W32_AS("GetDpiForSystem", GetDpi),
    W32_FN(GetDpiForWindow),
    W32_FN(GetSystemMetricsForDpi),
    W32_FN(AdjustWindowRectExForDpi),
    W32_AS("EnableNonClientDpiScaling", w32_one1),
    W32_FN(FindWindowExW),
    W32_FN(FindWindowExA),
    W32_FN(EnumThreadWindows),
    W32_FN(GetAncestor),
    W32_FN(IsChild),
    W32_FN(GetClassNameW),
    W32_FN(GetClassInfoW), W32_FN(GetClassInfoA), W32_FN(ToUnicode), W32_FN(ToUnicodeEx), W32_FN(ToAscii),
    W32_FN(ToAsciiEx),
    W32_FN(GetWindowThreadProcessId),
    W32_FN(SetPropW),
    W32_FN(GetPropW),
    W32_FN(RemovePropW),
    W32_FN(SetPropA),
    W32_FN(GetPropA),
    W32_FN(RemovePropA),
    W32_FN(MapVirtualKeyA),
    W32_FN(SendMessageTimeoutA),
    W32_FN(GetMenuCheckMarkDimensions),
    W32_FN(OpenIcon),
    W32_FN(GetNextDlgGroupItem),
    W32_FN(TabbedTextOutW),
    W32_FN(TabbedTextOutA),
    W32_FN(GetTabbedTextExtentW),
    W32_FN(GetTabbedTextExtentA),
    W32_FN(GrayStringA),
    W32_FN(GrayStringW),
    W32_FN(DrawTextExA),
    W32_AS("SetMenuItemBitmaps", w32_one5),
    W32_AS("DrawAnimatedRects", w32_one4),
    W32_AS("SetWindowContextHelpId", w32_one2),
    W32_AS("WinHelpA", w32_zero4),
    W32_AS("WinHelpW", w32_zero4),
    W32_FN(GetWindowPlacement),
    W32_FN(SetWindowPlacement),
    W32_AS("GetWindowRgn", w32_zero2),
    W32_AS("SetWindowRgn", w32_one3),
    W32_AS("GetWindowDisplayAffinity", w32_one2),
    W32_AS("SetWindowDisplayAffinity", w32_one2),
    W32_AS("GetLayeredWindowAttributes", w32_zero4),
    W32_AS("PrintWindow", w32_zero3),
    W32_AS("FlashWindowEx", w32_zero1),
    W32_AS("IsWindowArranged", w32_zero1),
    W32_AS("GetMenuInfo", w32_zero2),
    W32_AS("SetMenuInfo", w32_one2),
    W32_FN(MonitorFromWindow),
    W32_FN(MonitorFromPoint),
    W32_AS("MonitorFromRect", MonitorFromWindow),
    W32_FN(GetMonitorInfoW),
    W32_FN(GetMonitorInfoA),
    W32_FN(EnumDisplayMonitors),
    W32_FN(EnumDisplayDevicesW),
    W32_FN(EnumDisplaySettingsW),
    W32_FN(EnumDisplaySettingsExW),
    W32_FN(GetDisplayConfigBufferSizes),
#if defined(SYNTH_X32) || defined(SYNTH_W32SIG)
    W32_FN(QueryDisplayConfig),
#else
    W32_AS("QueryDisplayConfig", w32_fail6),
#endif
    W32_FN(DisplayConfigGetDeviceInfo),
    W32_AS("OpenClipboard", w32_one1),
    W32_AS("CloseClipboard", w32_one0),
    W32_FN(EmptyClipboard),
    W32_FN(GetClipboardData),
    W32_FN(SetClipboardData),
    W32_FN(IsClipboardFormatAvailable),
    W32_FN(EnumClipboardFormats),
    W32_FN(CountClipboardFormats),
    W32_FN(GetClipboardFormatNameW),
    W32_AS("RegisterClipboardFormatW", RegisterWindowMessageW),
    W32_AS("RegisterClipboardFormatA", RegisterWindowMessageA),
    W32_FN(GetClipboardSequenceNumber),
    W32_AS("AddClipboardFormatListener", w32_one1),
    W32_AS("RemoveClipboardFormatListener", w32_one1),
    W32_FN(RegisterWindowMessageW),
    W32_FN(RegisterWindowMessageA),
    W32_FN(GetKeyboardLayoutList),
    W32_FN(GetKeyboardLayoutNameW),
    W32_FN(GetKeyboardState),
    W32_AS("SetKeyboardState", w32_one1),
    W32_FN(MapVirtualKeyW),
    W32_FN(MapVirtualKeyExW),
    W32_AS("MapVirtualKeyExA", MapVirtualKeyExW),
    W32_FN(VkKeyScanExA),
    W32_FN(VkKeyScanExW),
    W32_FN(VkKeyScanA),
    W32_FN(VkKeyScanW),
    W32_FN(PackDDElParam),
    W32_FN(UnpackDDElParam),
    W32_AS("FreeDDElParam", w32_one2),
    W32_AS("ReuseDDElParam", w32_zero5),
    W32_AS("DdeFreeDataHandle", w32_one1),
    W32_AS("DdeCreateDataHandle", w32_zero7),
    W32_AS("DdeGetData", w32_zero4),
    W32_AS("DdeNameService", w32_zero4),
    W32_AS("DdeQueryStringW", w32_zero5),
    W32_AS("DdeCreateStringHandleA", w32_zero3),
    W32_AS("DdeInitializeA", DdeInitializeW),
    W32_AS("GetClipboardOwner", w32_zero0),
    W32_AS("SetClipboardViewer", w32_zero1),
    W32_AS("GetClipboardViewer", w32_zero0),
    W32_AS("ChangeClipboardChain", w32_zero2),
    W32_AS("FlashWindow", w32_zero2),
    W32_AS("keybd_event", w32_zero4), W32_AS("mouse_event", w32_zero5), W32_AS("BlockInput", w32_zero1),
    W32_AS("IsProcessDPIAware", w32_one0),
    W32_FN(EnumDisplaySettingsA),
    W32_FN(EnumDisplayDevicesA),
    W32_FN(GetLastInputInfo),
    W32_FN(GetCaretBlinkTime),
    W32_FN(GetDoubleClickTime),
    W32_AS("GetMessageExtraInfo", w32_zero0),
    W32_FN(GetMessageTime),
    W32_FN(GetCursorInfo),
    W32_FN(SendInput),
    W32_AS("RegisterHotKey", w32_one4),
    W32_AS("UnregisterHotKey", w32_one2),
    W32_AS("DefRawInputProc", w32_zero3),
    W32_AS("GetPointerDevice", w32_zero2),
    W32_FN(GetPointerDevices),
    W32_AS("GetPointerPenInfo", w32_zero2),
    W32_AS("GetPointerType", w32_zero2),
    W32_AS("RegisterPointerDeviceNotifications", w32_one2),
    W32_AS("CloseTouchInputHandle", w32_one1),
    W32_FN(SetWindowsHookExW),
    W32_AS("SetWindowsHookExA", SetWindowsHookExW),
    W32_FN(UnhookWindowsHookEx),
    W32_FN(CallNextHookEx),
    W32_AS("SetWinEventHook", dummy_handle7),
    W32_AS("UnhookWinEvent", w32_one1),
    W32_AS("NotifyWinEvent", no_op4),
    W32_FN(GetProcessWindowStation),
    W32_FN(GetThreadDesktop),
    W32_FN(OpenInputDesktop),
    W32_FN(GetUserObjectInformationW),
    W32_FN(GetUserObjectInformationA),
    W32_FN(CreateDesktopW),
    W32_FN(OpenDesktopW),
    W32_FN(CloseDesktop),
    W32_FN(SetThreadDesktop),
    W32_FN(SwitchDesktop),
    W32_FN(CreateWindowStationW),
    W32_FN(OpenWindowStationW),
    W32_FN(CloseWindowStation),
    W32_FN(SetProcessWindowStation),
    W32_AS("GetShellWindow", w32_zero0),
    W32_AS("AllowSetForegroundWindow", w32_one1),
    W32_FN(DdeInitializeW),
    W32_AS("DdeConnect", w32_zero4),
    W32_AS("DdeDisconnect", w32_zero1),
    W32_AS("DdeCreateStringHandleW", w32_zero3),
    W32_AS("DdeFreeStringHandle", w32_zero2),
    W32_AS("DdeClientTransaction", w32_zero8),
    W32_FN(DdeGetLastError),
    W32_AS("DdeUninitialize", w32_one1),
    W32_AS("RegisterDeviceNotificationW", dummy_handle3),
    W32_AS("UnregisterDeviceNotification", w32_one1),
    W32_AS("RegisterPowerSettingNotification", dummy_handle3),
    W32_AS("UnregisterPowerSettingNotification", w32_one1),
    W32_AS("RegisterSuspendResumeNotification", dummy_handle2),
    W32_AS("UnregisterSuspendResumeNotification", w32_one1),
    W32_FN(EqualRect),
    W32_FN(IsRectEmpty),
    W32_FN(InflateRect),
    W32_FN(OffsetRect),
    W32_FN(SetRect),
    W32_FN(SetRectEmpty),
    W32_FN(CopyRect),
    W32_FN(IntersectRect),
    W32_FN(UnionRect),
    W32_FN(PtInRect),
    W32_AS("DragDetect", w32_zero3),
    W32_FN(CharToOemBuffW),
    W32_FN(OemToCharBuffA),
    W32_AS("GetGuiResources", w32_zero2),
    W32_FN(MsgWaitForMultipleObjectsEx),
    W32_FN(SendMessageTimeoutW),
    W32_AS("SetProcessDPIAware", w32_one0),
    W32_AS("ShutdownBlockReasonCreate", w32_one2),
    W32_AS("ShutdownBlockReasonDestroy", w32_one1),
    W32_AS("ShutdownBlockReasonQuery", w32_zero3),
    W32_AS("SetLayeredWindowAttributes", w32_one4),
    W32_AS("ChangeWindowMessageFilter", w32_one2),
    W32_AS("ChangeWindowMessageFilterEx", w32_one4),
    W32_AS("DisableProcessWindowsGhosting", w32_zero0),
    W32_AS("WINNLSEnableIME", w32_one2),
};

W32_EXPORTS(user32x_module, "user32.dll", user32x_exports);
