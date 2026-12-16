/* DirectInput 8 and XInput for 64-bit programs. The system keyboard and mouse are DirectInput devices: the keyboard
   reads the keys held (and pressed and let go, for buffered data) by their DirectInput codes, which are the keyboard's
   own scancodes; the mouse reads the window manager's raw motion, so a program that hides and holds the pointer
   still sees it move. Both only see input while the program is in front. XInput reads the Xbox controllers plugged
   in.
   Only in the 64-bit kernel: the 32-bit one has no room left below 3.5 MiB. */

#include <synth/config.h>
#include <synth/types.h>

#ifdef SYNTH_X32

#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>

#include "win64.h"
#if CONFIG_GUI
#include "w32gui.h"
#endif

#define DI_OK 0u
#define DI_NOEFFECT 1u
#define DI_BUFFEROVERFLOW 1u
#define E_NOTIMPL 0x80004001u
#define E_NOINTERFACE 0x80004002u
#define E_POINTER 0x80004003u
#define E_OUTOFMEMORY 0x8007000eu
#define DIERR_INVALIDPARAM 0x80070057u
#define DIERR_NOTACQUIRED 0x8007000cu
#define DIERR_DEVICENOTREG 0x80040154u
#define DIERR_NOTBUFFERED 0x80040207u
#define DIERR_UNSUPPORTED 0x80004001u
#define DIERR_OBJECTNOTFOUND 0x80070002u
#define ERROR_DEVICE_NOT_CONNECTED 1167u

#define GUID(d1, d2, d3, a, b, c, d, e, f, g, h)                                                                      \
    {(uint8_t)(d1), (uint8_t)((d1) >> 8), (uint8_t)((d1) >> 16), (uint8_t)((d1) >> 24), (uint8_t)(d2),               \
     (uint8_t)((d2) >> 8), (uint8_t)(d3), (uint8_t)((d3) >> 8), a, b, c, d, e, f, g, h}

static const uint8_t IID_Unknown[16] = GUID(0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46);
static const uint8_t IID_DirectInput8A[16] =
    GUID(0xbf798030, 0x483a, 0x4da2, 0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00);
static const uint8_t IID_DirectInput8W[16] =
    GUID(0xbf798031, 0x483a, 0x4da2, 0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00);
static const uint8_t IID_Device8A[16] =
    GUID(0x54d41080, 0xdc15, 0x4833, 0xa4, 0x1b, 0x74, 0x8f, 0x73, 0xa3, 0x81, 0x79);
static const uint8_t IID_Device8W[16] =
    GUID(0x54d41081, 0xdc15, 0x4833, 0xa4, 0x1b, 0x74, 0x8f, 0x73, 0xa3, 0x81, 0x79);
/* GUID_SysMouse, GUID_SysKeyboard and their "emulated" twins */
static const uint8_t GUID_SysMouse[16] =
    GUID(0x6f1d2b60, 0xd5a0, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
static const uint8_t GUID_SysKeyboard[16] =
    GUID(0x6f1d2b61, 0xd5a0, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
static const uint8_t GUID_SysMouseEm[16] =
    GUID(0x6f1d2b80, 0xd5a0, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
static const uint8_t GUID_SysMouseEm2[16] =
    GUID(0x6f1d2b81, 0xd5a0, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
static const uint8_t GUID_SysKeyboardEm[16] =
    GUID(0x6f1d2b82, 0xd5a0, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
static const uint8_t GUID_SysKeyboardEm2[16] =
    GUID(0x6f1d2b83, 0xd5a0, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
/* the axes and buttons objects are named by: GUID_XAxis .. GUID_ZAxis, GUID_Button, GUID_Key */
static const uint8_t GUID_XAxis[16] = GUID(0xa36d02e0, 0xc9f3, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0);
static const uint8_t GUID_YAxis[16] = GUID(0xa36d02e1, 0xc9f3, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0);
static const uint8_t GUID_ZAxis[16] = GUID(0xa36d02e2, 0xc9f3, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0);
static const uint8_t GUID_Button[16] = GUID(0xa36d02f0, 0xc9f3, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0);
static const uint8_t GUID_Key[16] = GUID(0x55728220, 0xd33c, 0x11cf, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0);

#define DI8DEVTYPE_MOUSE 0x12
#define DI8DEVTYPE_KEYBOARD 0x13
#define MOUSE_TYPE (DI8DEVTYPE_MOUSE | 2u << 8)     /* DI8DEVTYPEMOUSE_TRADITIONAL */
#define KEYBOARD_TYPE (DI8DEVTYPE_KEYBOARD | 4u << 8) /* DI8DEVTYPEKEYBOARD_PCENH */
#define DIDFT_RELAXIS 1u
#define DIDFT_ABSAXIS 2u
#define DIDFT_PSHBUTTON 4u
#define DIDFT_INSTANCE(n) ((uint32_t)(n) << 8)
#define DIPH_DEVICE 0u
#define DIPH_BYOFFSET 1u
#define DIGDD_PEEK 1u
#define RING 256 /* the most buffered data kept: a bigger DIPROP_BUFFERSIZE is taken as this */

static bool same(const void *a, const uint8_t *b)
{
    return a && !memcmp(a, b, 16);
}

static void put64(uint64_t where, uint64_t v)
{
    if (where)
        memcpy(w64_ptr(where), &v, 8);
}

static void put32(uint64_t where, uint32_t v)
{
    if (where)
        memcpy(w64_ptr(where), &v, 4);
}

static uint32_t get32(uint64_t where)
{
    uint32_t v = 0;
    if (where)
        memcpy(&v, w64_ptr(where), 4);
    return v;
}

static bool in_front(void)
{
#if CONFIG_GUI
    return w32_program_in_front();
#else
    return true;
#endif
}

/* ---- the objects: IDirectInput8 and IDirectInputDevice8 (A and W share their tables) */

enum { K_INPUT, K_KEYBOARD, K_MOUSE, K_COUNT };

struct event {
    uint32_t ofs, data, time, seq;
};

struct dobj {
    uint64_t vt;
    int32_t refs;
    uint32_t kind;
    bool wide, acquired, absolute, overflow;
    uint32_t data_size; /* from SetDataFormat: 0 until it is set */
    uint32_t buffer;    /* DIPROP_BUFFERSIZE */
    uint32_t key_seen, raw_seen;
    int32_t x, y, z;   /* the mouse: moved since the last GetDeviceState (or where it is, absolute) */
    unsigned buttons;  /* the mouse's buttons held */
    struct event *ring; /* buffered data: head..tail */
    uint32_t head, tail;
};

static W32_STATE uint64_t *vtables[K_COUNT];
static W32_STATE uint32_t sequence;
static W32_STATE uint8_t missing_seen[K_COUNT][4];

static uint64_t vtable(int kind);

static struct dobj *dnew(int kind, bool wide)
{
    struct dobj *o = w32_zalloc(sizeof(*o));
    if (!o)
        return NULL;
    if (!(o->vt = vtable(kind))) {
        w32_free(o);
        return NULL;
    }
    o->refs = 1;
    o->kind = (uint32_t)kind;
    o->wide = wide;
    o->key_seen = hal_key_changes(0, NULL, 0);
#if CONFIG_GUI
    o->raw_seen = gui_active() ? wm_raw_count() : 0;
#endif
    return o;
}

static void record(struct dobj *o, uint32_t ofs, uint32_t data)
{
    if (!o->buffer || !o->ring)
        return;
    if (o->tail - o->head >= MIN(o->buffer, RING)) {
        o->head++;
        o->overflow = true;
    }
    o->ring[o->tail++ % RING] = (struct event){ofs, data, (uint32_t)hal_ticks_ms(), ++sequence};
}

/* what happened since the last look: key presses and releases, the mouse's motion and buttons */
static void pump(struct dobj *o)
{
    bool front = in_front() && o->acquired;
    if (o->kind == K_KEYBOARD) {
        uint16_t codes[32];
        for (;;) {
            uint32_t was = o->key_seen;
            o->key_seen = hal_key_changes(was, codes, 32);
            int n = (int)(o->key_seen - was);
            if (n <= 0)
                break;
            for (int i = 0; i < n && front; i++)
                record(o, codes[i] & 0xff, codes[i] & 0x100 ? 0 : 0x80);
        }
        return;
    }
#if CONFIG_GUI
    if (o->kind != K_MOUSE || !gui_active())
        return;
    uint32_t n = wm_raw_count();
    if (n - o->raw_seen > 256)
        o->raw_seen = n - 256;
    for (; o->raw_seen != n; o->raw_seen++) {
        struct wm_raw r;
        if (!front || !wm_raw_get(o->raw_seen, &r))
            continue;
        o->x += r.dx, o->y += r.dy, o->z += r.wheel * 120;
        if (r.dx)
            record(o, 0, (uint32_t)r.dx);
        if (r.dy)
            record(o, 4, (uint32_t)r.dy);
        if (r.wheel)
            record(o, 8, (uint32_t)(r.wheel * 120));
        static const unsigned bits[3] = {BUTTON_LEFT, BUTTON_RIGHT, BUTTON_MIDDLE};
        for (int b = 0; b < 3; b++)
            if (r.changed & bits[b])
                record(o, 12 + (uint32_t)b, r.buttons & bits[b] ? 0x80 : 0);
        o->buttons = r.buttons;
    }
    if (!front)
        o->buttons = 0;
#endif
}

static uint64_t give(uint64_t out, struct dobj *o)
{
    put64(out, (uintptr_t)o);
    return o ? DI_OK : E_OUTOFMEMORY;
}

typedef uint64_t (*dmethod)(struct dobj *o, uint64_t *a);

static uint64_t m_qi(struct dobj *o, uint64_t *a)
{
    const void *iid = a[1] ? w64_ptr(a[1]) : NULL;
    if (!a[2])
        return E_POINTER;
    bool ok = same(iid, IID_Unknown);
    if (o->kind == K_INPUT)
        ok |= same(iid, o->wide ? IID_DirectInput8W : IID_DirectInput8A);
    else
        ok |= same(iid, o->wide ? IID_Device8W : IID_Device8A);
    if (!ok) {
        put64(a[2], 0);
        return E_NOINTERFACE;
    }
    o->refs++;
    put64(a[2], (uintptr_t)o);
    return DI_OK;
}

static uint64_t m_release(struct dobj *o, uint64_t *a)
{
    UNUSED(a);
    int32_t n = --o->refs;
    if (n == 0) {
        w32_free(o->ring);
        w32_free(o);
    }
    return (uint64_t)(uint32_t)MAX(n, 0);
}

static uint64_t m_ok(struct dobj *o, uint64_t *a)
{
    UNUSED(o);
    UNUSED(a);
    return DI_OK;
}

/* ---- IDirectInput8 */

static int device_of(const void *guid)
{
    if (same(guid, GUID_SysKeyboard) || same(guid, GUID_SysKeyboardEm) || same(guid, GUID_SysKeyboardEm2))
        return K_KEYBOARD;
    if (same(guid, GUID_SysMouse) || same(guid, GUID_SysMouseEm) || same(guid, GUID_SysMouseEm2))
        return K_MOUSE;
    return -1;
}

/* CreateDevice(guid, device, outer) */
static uint64_t m_create_device(struct dobj *o, uint64_t *a)
{
    if (!a[2])
        return E_POINTER;
    int kind = device_of(a[1] ? w64_ptr(a[1]) : NULL);
    if (kind < 0) {
        put64(a[2], 0);
        return DIERR_DEVICENOTREG;
    }
    return give(a[2], dnew(kind, o->wide));
}

/* DIDEVICEINSTANCE A (580 bytes) or W (1100): size, instance and product GUIDs, type, the two names, the force
   feedback driver, then the HID usage page and usage */
static void device_info(uint8_t *d, int kind, bool wide)
{
    const char *name = kind == K_KEYBOARD ? "Keyboard" : "Mouse";
    uint32_t type = kind == K_KEYBOARD ? KEYBOARD_TYPE : MOUSE_TYPE;
    size_t names = wide ? 520 : 260;
    memcpy(d + 4, kind == K_KEYBOARD ? GUID_SysKeyboard : GUID_SysMouse, 16);
    memcpy(d + 20, kind == K_KEYBOARD ? GUID_SysKeyboard : GUID_SysMouse, 16);
    memcpy(d + 36, &type, 4);
    for (int k = 0; k < 2; k++) {
        uint8_t *s = d + 40 + (size_t)k * names;
        memset(s, 0, names);
        for (size_t i = 0; name[i]; i++)
            s[wide ? i * 2 : i] = (uint8_t)name[i];
    }
    uint16_t page = 1, usage = kind == K_KEYBOARD ? 6 : 2;
    memcpy(d + 40 + 2 * names + 16, &page, 2);
    memcpy(d + 40 + 2 * names + 18, &usage, 2);
}

static size_t instance_size(bool wide)
{
    return wide ? 1100 : 580;
}

static bool wanted(uint32_t filter, int kind)
{
    uint32_t type = filter & 0xff;
    if (type == 0 || type == 1) /* DI8DEVCLASS_ALL, DI8DEVCLASS_DEVICE */
        return true;
    if (type == 2 || type == DI8DEVTYPE_MOUSE) /* DI8DEVCLASS_POINTER */
        return kind == K_MOUSE;
    if (type == 3 || type == DI8DEVTYPE_KEYBOARD) /* DI8DEVCLASS_KEYBOARD */
        return kind == K_KEYBOARD;
    return false; /* game controllers: there are none */
}

/* EnumDevices(type, callback, ref, flags): the keyboard and the mouse, while the callback says continue */
static uint64_t m_enum_devices(struct dobj *o, uint64_t *a)
{
    if (!a[2])
        return DIERR_INVALIDPARAM;
    size_t n = instance_size(o->wide);
    uint8_t *d = w32_zalloc(n);
    if (!d)
        return E_OUTOFMEMORY;
    static const int kinds[2] = {K_KEYBOARD, K_MOUSE};
    for (int i = 0; i < 2; i++) {
        if (!wanted((uint32_t)a[1], kinds[i]))
            continue;
        memset(d, 0, n);
        uint32_t size = (uint32_t)n;
        memcpy(d, &size, 4);
        device_info(d, kinds[i], o->wide);
        if (!(uint32_t)w64_call(a[2], 2, (uint64_t[]){(uintptr_t)d, a[3]}))
            break;
    }
    w32_free(d);
    return DI_OK;
}

/* GetDeviceStatus(guid) */
static uint64_t m_device_status(struct dobj *o, uint64_t *a)
{
    UNUSED(o);
    return device_of(a[1] ? w64_ptr(a[1]) : NULL) >= 0 ? DI_OK : DIERR_DEVICENOTREG;
}

/* ---- IDirectInputDevice8 */

/* GetCapabilities(DIDEVCAPS: size, flags, type, axes, buttons, POVs, ...) */
static uint64_t m_caps(struct dobj *o, uint64_t *a)
{
    if (!a[1])
        return E_POINTER;
    uint32_t size = get32(a[1]);
    if (size < 24)
        return DIERR_INVALIDPARAM;
    uint8_t *c = w64_ptr(a[1]);
    memset(c + 4, 0, size - 4);
    bool kb = o->kind == K_KEYBOARD;
    uint32_t v[5] = {1 /* DIDC_ATTACHED */, kb ? KEYBOARD_TYPE : MOUSE_TYPE, kb ? 0 : 3, kb ? 128 : 5, 0};
    memcpy(c + 4, v, sizeof(v));
    return DI_OK;
}

/* EnumObjects(callback, ref, flags): the mouse's three axes and five buttons, the keyboard's keys (just the common
   ones by scancode; each one's name is its code). DIDEVICEOBJECTINSTANCE A is 316 bytes, W 576. */
static uint64_t m_enum_objects(struct dobj *o, uint64_t *a)
{
    if (!a[1])
        return DIERR_INVALIDPARAM;
    size_t n = o->wide ? 576 : 316;
    uint8_t *d = w32_zalloc(n);
    if (!d)
        return E_OUTOFMEMORY;
    uint32_t flags = (uint32_t)a[3];
    int count = o->kind == K_KEYBOARD ? 0x58 : 8;
    for (int i = 0; i < count; i++) {
        const uint8_t *guid;
        uint32_t type, ofs;
        if (o->kind == K_KEYBOARD) {
            if (i == 0)
                continue;
            guid = GUID_Key, type = DIDFT_PSHBUTTON | DIDFT_INSTANCE(i), ofs = (uint32_t)i;
        } else if (i < 3) {
            guid = i == 0 ? GUID_XAxis : i == 1 ? GUID_YAxis : GUID_ZAxis;
            type = (o->absolute ? DIDFT_ABSAXIS : DIDFT_RELAXIS) | DIDFT_INSTANCE(i), ofs = (uint32_t)i * 4;
        } else {
            guid = GUID_Button, type = DIDFT_PSHBUTTON | DIDFT_INSTANCE(i - 3), ofs = 12 + (uint32_t)i - 3;
        }
        if (flags && !(flags & type & 0xff)) /* DIDFT_ALL is 0 */
            continue;
        memset(d, 0, n);
        uint32_t size = (uint32_t)n;
        memcpy(d, &size, 4);
        memcpy(d + 4, guid, 16);
        memcpy(d + 20, &ofs, 4);
        memcpy(d + 24, &type, 4);
        static const char *const mouse_names[8] = {"X", "Y", "Wheel", "Button 0", "Button 1", "Button 2",
                                                   "Button 3", "Button 4"};
        char key[8] = "Key 00";
        const char *name = o->kind == K_MOUSE ? mouse_names[i] : key;
        if (o->kind == K_KEYBOARD)
            key[4] = "0123456789abcdef"[i >> 4], key[5] = "0123456789abcdef"[i & 15];
        for (size_t k = 0; name[k]; k++)
            d[32 + (o->wide ? k * 2 : k)] = (uint8_t)name[k];
        if (!(uint32_t)w64_call(a[1], 2, (uint64_t[]){(uintptr_t)d, a[2]}))
            break;
    }
    w32_free(d);
    return DI_OK;
}

/* the property GUIDs are small numbers: MAKEDIPROP(n) */
#define DIPROP_BUFFERSIZE 1
#define DIPROP_AXISMODE 2
#define DIPROP_RANGE 4
#define DIPROP_GRANULARITY 3

/* GetProperty(guid, DIPROPHEADER: size, header size, object, how; then the value) */
static uint64_t m_get_property(struct dobj *o, uint64_t *a)
{
    if (!a[2])
        return E_POINTER;
    switch (a[1]) {
    case DIPROP_BUFFERSIZE: put32(a[2] + 16, o->buffer); return DI_OK;
    case DIPROP_AXISMODE: put32(a[2] + 16, o->absolute ? 1 : 0); return DI_OK;
    case DIPROP_GRANULARITY: put32(a[2] + 16, o->kind == K_MOUSE && get32(a[2] + 8) == 8 ? 120 : 1); return DI_OK;
    case DIPROP_RANGE: return DIERR_UNSUPPORTED;
    }
    return DIERR_UNSUPPORTED;
}

/* SetProperty(guid, header) */
static uint64_t m_set_property(struct dobj *o, uint64_t *a)
{
    if (!a[2])
        return E_POINTER;
    if (a[1] == DIPROP_BUFFERSIZE) {
        if (o->acquired)
            return 0x8007001eu; /* DIERR_ACQUIRED */
        o->buffer = get32(a[2] + 16);
        if (o->buffer && !o->ring && !(o->ring = w32_zalloc(sizeof(struct event) * RING)))
            return E_OUTOFMEMORY;
        o->head = o->tail = 0;
        return DI_OK;
    }
    if (a[1] == DIPROP_AXISMODE) {
        o->absolute = get32(a[2] + 16) == 1;
        return DI_OK;
    }
    return DI_OK; /* ranges, dead zones and the rest: nothing to change for a keyboard and a mouse */
}

static uint64_t m_acquire(struct dobj *o, uint64_t *a)
{
    UNUSED(a);
    if (!o->data_size)
        return DIERR_INVALIDPARAM;
    if (o->acquired)
        return DI_NOEFFECT;
    pump(o); /* what happened before is not this program's */
    o->acquired = true;
    o->x = o->y = o->z = 0;
    o->head = o->tail = 0;
    return DI_OK;
}

static uint64_t m_unacquire(struct dobj *o, uint64_t *a)
{
    UNUSED(a);
    if (!o->acquired)
        return DI_NOEFFECT;
    o->acquired = false;
    return DI_OK;
}

/* GetDeviceState(size, data): the keyboard's 256 keys, or DIMOUSESTATE (axes, 4 buttons) / DIMOUSESTATE2 (8) */
static uint64_t m_device_state(struct dobj *o, uint64_t *a)
{
    if (!a[2])
        return E_POINTER;
    if (!o->acquired)
        return DIERR_NOTACQUIRED;
    uint32_t size = (uint32_t)a[1];
    uint8_t *d = w64_ptr(a[2]);
    pump(o);
    bool front = in_front();
    if (o->kind == K_KEYBOARD) {
        if (size < 256)
            return DIERR_INVALIDPARAM;
        for (int i = 0; i < 256; i++)
            d[i] = front && hal_key_held(i) ? 0x80 : 0;
        return DI_OK;
    }
    if (size < 16)
        return DIERR_INVALIDPARAM;
    int32_t axes[3] = {o->x, o->y, o->z};
    memcpy(d, axes, 12);
    memset(d + 12, 0, MIN(size, 20u) - 12);
#if CONFIG_GUI
    d[12] = o->buttons & BUTTON_LEFT ? 0x80 : 0;
    d[13] = o->buttons & BUTTON_RIGHT ? 0x80 : 0;
    d[14] = o->buttons & BUTTON_MIDDLE ? 0x80 : 0;
#endif
    if (!o->absolute)
        o->x = o->y = o->z = 0;
    return DI_OK;
}

/* GetDeviceData(object data size, DIDEVICEOBJECTDATA[], in/out count, flags): offset, data, time, sequence and
   the program's own value (8 bytes for a 64-bit program) */
static uint64_t m_device_data(struct dobj *o, uint64_t *a)
{
    if (!a[3])
        return E_POINTER;
    if (!o->acquired)
        return DIERR_NOTACQUIRED;
    if (!o->buffer)
        return DIERR_NOTBUFFERED;
    uint32_t each = (uint32_t)a[1], want = get32(a[3]), got = 0;
    bool peek = (uint32_t)a[4] & DIGDD_PEEK;
    if (a[2] && each < 16)
        return DIERR_INVALIDPARAM;
    pump(o);
    uint32_t at = o->head;
    for (; at != o->tail && got < want; at++, got++) {
        if (!a[2])
            continue; /* no array: just drop them (or count them, to peek) */
        const struct event *e = &o->ring[at % RING];
        uint8_t *d = (uint8_t *)w64_ptr(a[2]) + (size_t)got * each;
        memset(d, 0, each);
        uint32_t v[4] = {e->ofs, e->data, e->time, e->seq};
        memcpy(d, v, 16);
    }
    if (!peek)
        o->head = at;
    put32(a[3], got);
    bool over = o->overflow;
    if (!peek)
        o->overflow = false;
    return over ? DI_BUFFEROVERFLOW : DI_OK;
}

/* SetDataFormat(DIDATAFORMAT: size, object size, flags, data size, object count, objects): the data size says
   which of the standard formats it is */
static uint64_t m_data_format(struct dobj *o, uint64_t *a)
{
    if (!a[1])
        return E_POINTER;
    if (o->acquired)
        return 0x8007001eu;
    uint32_t size = get32(a[1] + 12), flags = get32(a[1] + 8);
    if (!size)
        return DIERR_INVALIDPARAM;
    o->data_size = size;
    o->absolute = flags & 1; /* DIDF_ABSAXIS */
    return DI_OK;
}

/* GetDeviceInfo(DIDEVICEINSTANCE) */
static uint64_t m_device_info(struct dobj *o, uint64_t *a)
{
    if (!a[1])
        return E_POINTER;
    uint32_t size = get32(a[1]);
    if (size != 580 && size != 1100 && size != 576 && size != 1096)
        return DIERR_INVALIDPARAM;
    uint8_t *d = w64_ptr(a[1]);
    memset(d + 4, 0, size - 4);
    uint8_t *full = w32_zalloc(1100);
    if (!full)
        return E_OUTOFMEMORY;
    device_info(full, (int)o->kind, size >= 1096);
    memcpy(d + 4, full + 4, size - 4);
    w32_free(full);
    return DI_OK;
}

static uint64_t m_poll(struct dobj *o, uint64_t *a)
{
    UNUSED(a);
    return o->acquired ? DI_NOEFFECT : DIERR_NOTACQUIRED;
}

static uint64_t m_no_effects(struct dobj *o, uint64_t *a)
{
    UNUSED(o);
    UNUSED(a);
    return DIERR_UNSUPPORTED;
}

static const dmethod input_fns[] = {
    NULL,          NULL, NULL, m_create_device, m_enum_devices, m_device_status,
    m_ok /* RunControlPanel */, m_ok /* Initialize */,
};

static const dmethod device_fns[] = {
    NULL, NULL, NULL, m_caps, m_enum_objects, m_get_property, m_set_property, m_acquire, m_unacquire,
    m_device_state, m_device_data, m_data_format, m_ok /* SetEventNotification */, m_ok /* SetCooperativeLevel */,
    NULL /* GetObjectInfo */, m_device_info, m_ok /* RunControlPanel */, m_ok /* Initialize */,
    m_no_effects /* CreateEffect */, m_ok /* EnumEffects */, m_no_effects /* GetEffectInfo */,
    m_no_effects /* GetForceFeedbackState */, m_no_effects /* SendForceFeedbackCommand */,
    m_ok /* EnumCreatedEffectObjects */, m_no_effects /* Escape */, m_poll, m_ok /* SendDeviceData */,
};

static uint64_t h_slot(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    uint32_t code = (uint32_t)(uintptr_t)t, k = code >> 8, slot = code & 255;
    struct dobj *o = (struct dobj *)w64_ptr(a[0]);
    if (slot == 0)
        return m_qi(o, a);
    if (slot == 1)
        return (uint64_t)++o->refs;
    if (slot == 2)
        return m_release(o, a);
    const dmethod *fns = k == K_INPUT ? input_fns : device_fns;
    size_t count = k == K_INPUT ? ARRAY_SIZE(input_fns) : ARRAY_SIZE(device_fns);
    dmethod fn = slot < count ? fns[slot] : NULL;
    if (!fn) {
        if (slot < 32 && !(missing_seen[k][slot / 8] & (1u << (slot % 8)))) {
            missing_seen[k][slot / 8] |= (uint8_t)(1u << (slot % 8));
            klog("dinput: %s method %u is not done yet", k == K_INPUT ? "IDirectInput8" : "device", slot);
        }
        return E_NOTIMPL;
    }
    return fn(o, a);
}

static uint64_t vtable(int kind)
{
    if (vtables[kind])
        return (uintptr_t)vtables[kind];
    int n = kind == K_INPUT ? 11 : 32;
    uint64_t *t = w32_zalloc(sizeof(uint64_t) * (size_t)n);
    if (!t)
        return 0;
    for (int i = 0; i < n; i++) {
        void *stub = w64_target_stub(h_slot, (void *)(uintptr_t)((uint32_t)kind << 8 | (uint32_t)i));
        if (!stub)
            return 0;
        t[i] = (uintptr_t)stub;
    }
    vtables[kind] = t;
    return (uintptr_t)t;
}

/* DirectInput8Create(instance, version, iid, out, outer) */
static uint64_t h_create(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const void *iid = a[2] ? w64_ptr(a[2]) : NULL;
    if (!a[3])
        return E_POINTER;
    bool wide = same(iid, IID_DirectInput8W);
    if (!wide && !same(iid, IID_DirectInput8A) && !same(iid, IID_Unknown)) {
        put64(a[3], 0);
        return E_NOINTERFACE;
    }
    return give(a[3], dnew(K_INPUT, wide || same(iid, IID_Unknown)));
}

static uint64_t h_can_unload(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(a);
    UNUSED(f);
    UNUSED(t);
    return 1; /* S_FALSE */
}

static const struct w64_export dinput8_exports[] = {
    W64_FN("DirectInput8Create", h_create),
    W64_FN("DllCanUnloadNow", h_can_unload),
};

W64_EXPORTS(dinput8_module, "dinput8.dll", dinput8_exports);

/* ---- XInput: the Xbox controllers plugged in (arch/x86/usbxpad.c), players 0..3 */

#define XUSER_MAX 4
#define XUSER_INDEX_ANY 0xff
#define ERROR_EMPTY 4306u
#define XINPUT_GUIDE 0x400u

/* XInputEnable(FALSE): the pads read as at rest and their motors stop, until XInputEnable(TRUE) */
static W32_STATE bool xinput_off;
static W32_STATE uint16_t key_seen[XUSER_MAX];       /* buttons, and the triggers as bits 0x400 and 0x800 */
static W32_STATE uint16_t rumble_low[XUSER_MAX], rumble_high[XUSER_MAX];

static bool pad(uint64_t user, struct hal_pad *s)
{
    return user < XUSER_MAX && hal_pad_state((int)user, s) == 0;
}

/* XInputGetState(user, XINPUT_STATE: packet, buttons, triggers, sticks). The Xbox button is the system's, as on
   Windows */
static uint64_t h_get_state(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f), UNUSED(t);
    struct hal_pad s;
    if (!pad(a[0], &s))
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!a[1])
        return 87; /* ERROR_INVALID_PARAMETER */
    uint8_t *o = w64_ptr(a[1]);
    memset(o, 0, 16);
    memcpy(o, &s.packet, 4);
    if (xinput_off)
        return 0;
    uint16_t b = s.buttons & (uint16_t)~XINPUT_GUIDE;
    int16_t axes[4] = {s.lx, s.ly, s.rx, s.ry};
    memcpy(o + 4, &b, 2);
    o[6] = s.lt;
    o[7] = s.rt;
    memcpy(o + 8, axes, 8);
    return 0;
}

/* XInputSetState(user, XINPUT_VIBRATION: the low-frequency (left) and high-frequency (right) motor) */
static uint64_t h_set_state(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f), UNUSED(t);
    struct hal_pad s;
    if (!pad(a[0], &s))
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!a[1])
        return 87;
    uint16_t m[2];
    memcpy(m, w64_ptr(a[1]), 4);
    rumble_low[a[0]] = m[0];
    rumble_high[a[0]] = m[1];
    if (!xinput_off)
        hal_pad_rumble((int)a[0], m[0], m[1]);
    return 0;
}

/* XInputGetCapabilities(user, flags, XINPUT_CAPABILITIES): a wired game pad with every button, both sticks and
   triggers at full resolution and both motors */
static uint64_t h_get_caps(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f), UNUSED(t);
    struct hal_pad s;
    if (!pad(a[0], &s))
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!a[2] || ((uint32_t)a[1] & ~1u))
        return 87;
    uint8_t *o = w64_ptr(a[2]);
    memset(o, 0, 20);
    o[0] = 1; /* XINPUT_DEVTYPE_GAMEPAD */
    o[1] = 1; /* XINPUT_DEVSUBTYPE_GAMEPAD */
    uint16_t buttons = 0xf3ff, thumb = (uint16_t)0xffc0;
    memcpy(o + 4, &buttons, 2);
    o[6] = o[7] = 0xff;
    for (int i = 0; i < 4; i++)
        memcpy(o + 8 + 2 * i, &thumb, 2);
    o[16] = o[18] = 0xff; /* the motors: any strength */
    return 0;
}

/* XInputGetBatteryInformation(user, type, XINPUT_BATTERY_INFORMATION): a USB pad is wired; there is no headset */
static uint64_t h_battery(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f), UNUSED(t);
    struct hal_pad s;
    if (!pad(a[0], &s))
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!a[2])
        return 87;
    uint8_t *o = w64_ptr(a[2]);
    bool headset = (uint8_t)a[1] == 1;
    o[0] = headset ? 0 : 1; /* BATTERY_TYPE_DISCONNECTED, BATTERY_TYPE_WIRED */
    o[1] = headset ? 0 : 3; /* BATTERY_LEVEL_FULL */
    return 0;
}

/* XInputGetKeystroke(user or XUSER_INDEX_ANY, reserved, XINPUT_KEYSTROKE): the next button (or trigger) that went
   down or up since the last call, as a VK_PAD_ key */
static uint64_t h_keystroke(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f), UNUSED(t);
    static const struct {
        uint16_t bit, vk;
    } keys[] = {
        {0x1000, 0x5800}, {0x2000, 0x5801}, {0x4000, 0x5802}, {0x8000, 0x5803}, {0x0200, 0x5804},
        {0x0100, 0x5805}, {0x0400, 0x5806}, {0x0800, 0x5807}, {0x0001, 0x5810}, {0x0002, 0x5811},
        {0x0004, 0x5812}, {0x0008, 0x5813}, {0x0010, 0x5814}, {0x0020, 0x5815}, {0x0040, 0x5816},
        {0x0080, 0x5817},
    };
    uint32_t user = (uint32_t)a[0];
    if (!a[2])
        return 87;
    bool any = (user & 0xff) == XUSER_INDEX_ANY, connected = false;
    for (uint32_t u = any ? 0 : user; u < XUSER_MAX && (any || u == user); u++) {
        struct hal_pad s;
        if (!pad(u, &s))
            continue;
        connected = true;
        /* the triggers count as pressed past XINPUT_GAMEPAD_TRIGGER_THRESHOLD, in the bits the Xbox button and
           the unused 0x800 leave */
        uint16_t now = xinput_off ? 0 : (uint16_t)((s.buttons & ~0xc00u) | (s.lt > 30 ? 0x400 : 0) |
                                                     (s.rt > 30 ? 0x800 : 0));
        uint16_t changed = now ^ key_seen[u];
        for (size_t k = 0; k < ARRAY_SIZE(keys); k++) {
            if (!(changed & keys[k].bit))
                continue;
            key_seen[u] ^= keys[k].bit;
            uint8_t *o = w64_ptr(a[2]);
            memset(o, 0, 8);
            uint16_t flags = now & keys[k].bit ? 1 : 2; /* XINPUT_KEYSTROKE_KEYDOWN, _KEYUP */
            memcpy(o, &keys[k].vk, 2);
            memcpy(o + 4, &flags, 2);
            o[6] = (uint8_t)u;
            return 0;
        }
    }
    if (!any && !connected)
        return ERROR_DEVICE_NOT_CONNECTED;
    return any && !connected ? ERROR_DEVICE_NOT_CONNECTED : ERROR_EMPTY;
}

/* XInputEnable(enable): off when the game goes to the background; the motors stop and come back */
static uint64_t h_enable(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f), UNUSED(t);
    xinput_off = !(uint32_t)a[0];
    for (int u = 0; u < XUSER_MAX; u++)
        if (rumble_low[u] || rumble_high[u])
            hal_pad_rumble(u, xinput_off ? 0 : rumble_low[u], xinput_off ? 0 : rumble_high[u]);
    return 0;
}

/* XInputGetDSoundAudioDeviceGuids, XInputGetAudioDeviceIds: no headset; a pad that is there has none */
static uint64_t h_audio(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f), UNUSED(t);
    struct hal_pad s;
    return pad(a[0], &s) ? 0 : ERROR_DEVICE_NOT_CONNECTED;
}

#define XINPUT_EXPORTS(id, dll)                                                                                   \
    static const struct w64_export id##_exports[] = {                                                             \
        W64_FN("XInputGetState", h_get_state),                                                                    \
        W64_FN("XInputSetState", h_set_state),                                                                    \
        W64_FN("XInputGetCapabilities", h_get_caps),                                                              \
        W64_FN("XInputGetBatteryInformation", h_battery),                                                         \
        W64_FN("XInputGetKeystroke", h_keystroke),                                                                \
        W64_FN("XInputGetDSoundAudioDeviceGuids", h_audio),                                                       \
        W64_FN("XInputGetAudioDeviceIds", h_audio),                                                               \
        W64_FN("XInputEnable", h_enable),                                                                         \
    };                                                                                                            \
    W64_EXPORTS(id, dll, id##_exports)

XINPUT_EXPORTS(xinput14_module, "xinput1_4.dll");
XINPUT_EXPORTS(xinput13_module, "xinput1_3.dll");
XINPUT_EXPORTS(xinput910_module, "xinput9_1_0.dll");

#endif
