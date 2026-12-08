#include <synth/hal.h>
#include <synth/keys.h>

#include "io.h"
#include "usb.h"

#define BUFFER_SIZE 128

static volatile int buffer[BUFFER_SIZE];
static volatile unsigned head, tail;
static bool shift_l, shift_r, ctrl, alt, caps, extended, super, super_used;

/* Sticky Keys: Shift, Ctrl or Alt pressed and let go on its own holds for the next key; twice, until pressed again.
   Shift five times in a row turns it on or off, as in Windows. */
static bool sticky;
static int latched, locked, alone, taps;
static bool lang_combo; /* Alt and Shift went down together with no other key */
static uint64_t tap_at;

/* the keys held now, by DirectInput code (the set 1 scancode, + 0x80 for an 0xe0 one), and the last presses and
   releases in order (the code, + 0x100 for a release), numbered from 0; for games, so only in the 64-bit kernel (the
   32-bit one has no room left below 3.5 MiB) */
#ifdef __x86_64__ /* the 64-bit kernel */
static uint8_t held[256];
#define CHANGES 128
static uint16_t changes[CHANGES];
static uint32_t change_count;
#endif

static const char normal_map[0x3a] = {
    0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 8, 9,
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n', 0, 'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ',
};

static const char shift_map[0x3a] = {
    0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 8, 9,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0, 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ',
};

static void push(int key)
{
    /* Ctrl+Alt+Del is seen here, in the interrupt, so it can still end a frozen desktop (guard.c) */
#ifdef __x86_64__
    if (KEY_BASE(key) == KEY_DELETE &&
        ((ctrl && alt) || (key & (KEY_MOD_CTRL | KEY_MOD_ALT)) == (KEY_MOD_CTRL | KEY_MOD_ALT)))
        guard_sas_at = hal_ticks_ms();
#endif
    if (tail - head < BUFFER_SIZE)
        buffer[tail++ % BUFFER_SIZE] = key;
}

static int modifiers(void)
{
    return (ctrl ? KEY_MOD_CTRL : 0) | (alt ? KEY_MOD_ALT : 0) | (shift_l || shift_r ? KEY_MOD_SHIFT : 0) |
           (super ? KEY_MOD_SUPER : 0) | latched | locked;
}

/* a modifier went down or up; on its own, it may latch */
static void modifier(int bit, bool release)
{
    if (!release && ((bit == KEY_MOD_ALT && (shift_l || shift_r)) || (bit == KEY_MOD_SHIFT && alt)))
        lang_combo = true;
    else if (release && lang_combo && (bit == KEY_MOD_ALT || bit == KEY_MOD_SHIFT)) {
        lang_combo = false;
        push(KEY_LANG_SWITCH);
    }
    if (!release) {
        alone = bit;
        return;
    }
    if (alone != bit)
        return;
    alone = 0;
    if (bit == KEY_MOD_SHIFT) {
        uint64_t now = hal_ticks_ms();
        taps = now - tap_at < 1500 ? taps + 1 : 1;
        tap_at = now;
        if (taps == 5) {
            taps = 0;
            sticky = !sticky;
            latched = locked = 0;
            return;
        }
    }
    if (!sticky)
        return;
    if (locked & bit)
        locked &= ~bit, latched &= ~bit;
    else if (latched & bit)
        locked |= bit;
    else
        latched |= bit;
}

/* bits 0-3: latched (KEY_MOD_ bits >> 12), 4-7: locked, 8: Sticky Keys on; set: -1 asks, 0 or 1 turns it off or on */
int keyboard_sticky(int set)
{
    if (set >= 0) {
        sticky = set;
        latched = locked = 0;
    }
    return latched >> 12 | (locked >> 12) << 4 | (sticky ? 1 << 8 : 0);
}

/* a key from another input device (a touchpad's swipe) */
void keyboard_inject(int key)
{
    uint32_t flags = cpu_irq_save();
    push(key);
    cpu_irq_restore(flags);
}

#ifdef __x86_64__
bool hal_caps_lock(void)
{
    return caps;
}
#endif

int keyboard_modifiers(void)
{
    return modifiers();
}

static int extended_key(uint8_t code)
{
    switch (code) {
    case 0x48: return KEY_UP;
    case 0x50: return KEY_DOWN;
    case 0x4b: return KEY_LEFT;
    case 0x4d: return KEY_RIGHT;
    case 0x47: return KEY_HOME;
    case 0x4f: return KEY_END;
    case 0x49: return KEY_PGUP;
    case 0x51: return KEY_PGDN;
    case 0x52: return KEY_INSERT;
    case 0x53: return KEY_DELETE;
    case 0x1c: return KEY_ENTER;
    case 0x35: return '/';
    case 0x37: return KEY_PRINT;
    case 0x5f: return KEY_SLEEP; /* the keyboard's Sleep key (ACPI keyboards) */
    case 0x30:
        return KEY_VOLUME_UP;
    case 0x2e:
        return KEY_VOLUME_DOWN;
    case 0x20:
        return KEY_MUTE;
    case 0x22:
        return KEY_PLAY_PAUSE;
    case 0x19:
        return KEY_NEXT_TRACK;
    case 0x10:
        return KEY_PREV_TRACK;
    default: return KEY_NONE;
    }
}

static int keypad_key(uint8_t code)
{
    switch (code) {
    case 0x47: return KEY_HOME;
    case 0x48: return KEY_UP;
    case 0x49: return KEY_PGUP;
    case 0x4b: return KEY_LEFT;
    case 0x4d: return KEY_RIGHT;
    case 0x4f: return KEY_END;
    case 0x50: return KEY_DOWN;
    case 0x51: return KEY_PGDN;
    case 0x52: return KEY_INSERT;
    case 0x53: return KEY_DELETE;
    case 0x4a: return '-';
    case 0x4e: return '+';
    default: return KEY_NONE;
    }
}

static void handle(uint8_t sc)
{
    if (sc == 0xe0) {
        extended = true;
        return;
    }
    bool release = sc & 0x80;
    uint8_t code = sc & 0x7f;
    bool ext = extended;
    extended = false;
#ifdef __x86_64__ /* the 64-bit kernel */
    if (!(ext && (code == 0x2a || code == 0x36))) { /* not the fake shifts around an extended key */
        uint8_t dik = (uint8_t)(code | (ext ? 0x80 : 0));
        if (held[dik] == release) { /* a change, not the typematic repeat */
            changes[change_count++ % CHANGES] = (uint16_t)(dik | (release ? 0x100 : 0));
            held[dik] = !release;
        }
    }
#endif

    if (ext && (code == 0x5b || code == 0x5c)) {
        if (!release && !super) {
            super = true;
            super_used = false;
        } else if (release) {
            super = false;
            if (!super_used)
                push(KEY_SUPER);
        }
        return;
    }
    if (ext && (code == 0x2a || code == 0x36))
        return;
    switch (code) {
    case 0x2a: shift_l = !release; modifier(KEY_MOD_SHIFT, release); return;
    case 0x36: shift_r = !release; modifier(KEY_MOD_SHIFT, release); return;
    case 0x1d: ctrl = !release; modifier(KEY_MOD_CTRL, release); return;
    case 0x38: alt = !release; modifier(KEY_MOD_ALT, release); return;
    case 0x3a:
        if (!release)
            caps = !caps;
        return;
    }
    if (release)
        return;
    alone = 0;
    lang_combo = false;

    int key = KEY_NONE;
    int mods = modifiers();
    if (ext) {
        key = extended_key(code);
        if (key >= KEY_UP)
            key |= mods;
    } else if (code >= 0x3b && code <= 0x44) {
        key = (KEY_F1 + (code - 0x3b)) | mods;
    } else if (code == 0x54) {
        key = KEY_PRINT | mods;
    } else if (code == 0x57 || code == 0x58) {
        key = (KEY_F11 + (code - 0x57)) | mods;
    } else if (code >= 0x47 && code <= 0x53) {
        key = keypad_key(code);
        if (key >= KEY_UP)
            key |= mods;
    } else if (code < sizeof(normal_map)) {
        bool shifted = mods & KEY_MOD_SHIFT;
        bool ctrl_on = mods & KEY_MOD_CTRL, alt_on = mods & KEY_MOD_ALT;
        char c = shifted ? shift_map[code] : normal_map[code];
        if (caps && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
            c = shifted ? (char)(c + 32) : (char)(c - 32);
        if (!c)
            return;
        key = (uint8_t)c;
        if (ctrl_on && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '[' || c == ']' || c == '\\'))
            key = KEY_CTRL(c);
        else if (ctrl_on && (key == KEY_BACKSPACE || key == KEY_TAB || key == ' ' || key == ',' || key == '.'))
            key |= KEY_MOD_CTRL;
        if (alt_on)
            key |= KEY_MOD_ALT;
        if (super)
            key |= KEY_MOD_SUPER;
        if (key == KEY_TAB && shifted)
            key |= KEY_MOD_SHIFT;
    }
    if (key != KEY_NONE) {
        super_used |= super;
        latched = 0; /* used */
        push(key);
    }
}

#ifdef __x86_64__ /* the 64-bit kernel */
bool hal_key_held(int dik)
{
    return dik >= 0 && dik < 256 && held[dik];
}

uint32_t hal_key_changes(uint32_t since, uint16_t *out, int max)
{
    uint32_t flags = cpu_irq_save(), n = change_count;
    if (n - since > CHANGES)
        since = n - CHANGES;
    for (int i = 0; since != n && i < max; i++, since++)
        out[i] = changes[since % CHANGES];
    cpu_irq_restore(flags);
    return since;
}
#endif

void keyboard_scancode(uint8_t code)
{
    uint32_t flags = cpu_irq_save();
    handle(code);
    cpu_irq_restore(flags);
}

void i8042_drain(void)
{
    uint8_t status;
    while ((status = inb(0x64)) & 1) {
        uint8_t data = inb(0x60);
        if (status & 0x20)
            mouse_byte(data);
        else
            handle(data);
    }
}

static void keyboard_irq(struct regs *r)
{
    UNUSED(r);
    i8042_drain();
}

void keyboard_init(void)
{
    while (inb(0x64) & 1)
        inb(0x60);
    irq_install(1, keyboard_irq);
}

static bool ps2_send(uint8_t v)
{
    for (int i = 0; i < 20000 && (inb(0x64) & 2); i++)
        ;
    outb(0x60, v);
    for (int i = 0; i < 20000; i++)
        if (inb(0x64) & 1)
            return inb(0x60) == 0xfa;
    return false;
}

/* USB keyboards repeat in software; a PS/2 keyboard gets the nearest typematic setting
   (delay 250..1000 ms, period (8 + A) * 2^B * 4.17 ms). */
void hal_key_repeat(int delay_ms, int rate)
{
    int period = 1000 / MAX(rate, 1);
    usbhid_repeat(delay_ms, period);
    int best = 0, best_err = 1 << 30;
    for (int code = 0; code < 32; code++) {
        int p = (8 + (code & 7)) * (1 << (code >> 3)) * 417 / 100, err = p > period ? p - period : period - p;
        if (err < best_err) {
            best = code;
            best_err = err;
        }
    }
    uint8_t typematic = (uint8_t)(CLAMP((delay_ms + 125) / 250 - 1, 0, 3) << 5 | best);
    uint32_t flags = cpu_irq_save();
    if (ps2_send(0xf3))
        ps2_send(typematic);
    cpu_irq_restore(flags);
}

bool keyboard_pending(void)
{
    return head != tail;
}

int keyboard_read(void)
{
    if (head == tail)
        return KEY_NONE;
    return buffer[head++ % BUFFER_SIZE];
}
