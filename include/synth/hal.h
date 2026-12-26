#ifndef SYNTH_HAL_H
#define SYNTH_HAL_H

#include <synth/types.h>

struct cell {
    uint8_t ch;
    uint8_t attr;
};

enum cursor_shape {
    CURSOR_BLOCK,
    CURSOR_UNDERLINE,
    CURSOR_BAR,
};

enum {
    DISPLAY_GRID = 1u << 0,
    DISPLAY_PALETTE = 1u << 1,
    DISPLAY_CURSOR_SHAPE = 1u << 2,
    DISPLAY_UNICODE = 1u << 3,
};

struct display {
    const char *name;
    int cols;
    int rows;
    unsigned caps;
    void (*present)(const struct cell *cells, int cols, int y0, int y1);
    void (*cursor)(int x, int y, bool visible);
    void (*scroll)(int top, int bottom, int lines);
    void (*palette)(const uint32_t rgb[16]);
    void (*cursor_shape)(enum cursor_shape shape);
    void (*write)(const char *s, size_t n);
};

struct rtc_time {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
};

struct boot_info {
    void *heap;
    size_t heap_size;
    size_t mem_total;
    const void *initrd;
    size_t initrd_size;
    const char *cmdline;
};

struct pointer_event {
    int dx;
    int dy;
    int wheel;
    unsigned buttons;
    bool absolute;
    bool placed;
    int x, y;
};

struct framebuffer;

struct display *hal_display(void);
bool hal_pointer_read(struct pointer_event *ev);
bool hal_in_interrupt(void);
bool hal_pointer_present(void);
/* The hook sees every pointer event in interrupt context before it is queued; it may set x, y and placed (the
   pointer position in screen pixels), which then travel with the event. */
void hal_pointer_hook(void (*hook)(struct pointer_event *ev));
bool hal_input_pending(void);
uint32_t hal_irq_save(void);
void hal_irq_restore(uint32_t flags);
bool hal_graphics_enter(struct framebuffer *fb);
#ifdef __x86_64__
/* the screen the firmware set up (UEFI): where it is in physical memory, its size and bytes per line */
bool hal_firmware_screen(uint64_t *phys, uint32_t *width, uint32_t *height, uint32_t *pitch);
#endif
void hal_graphics_leave(void);
/* the built-in panel's backlight in percent; false when the kernel cannot drive it (dim in software then) */
bool hal_backlight(int percent);
/* ACPI at boot: the firmware's AML, the power and sleep buttons and the lid (they arrive as KEY_POWER, KEY_SLEEP,
   KEY_LID_CLOSE and KEY_LID_OPEN). A line for the boot screen, or NULL without ACPI. */
const char *hal_power_init(void);
/* input devices found through ACPI or that need it on: I2C HID touchpads, virtio-input */
void hal_input_init(void);
/* 1 open, 0 closed, -1 when there is no lid */
int hal_lid_state(void);
/* A laptop's batteries (ACPI control-method batteries): energy in mWh, power in mW (batteries that count in mAh are
   converted with their design voltage), 0 or -1 where the firmware does not say. Read at most every few seconds. */
struct battery_info {
    char name[8];   /* "BAT0" */
    char model[24];
    bool charging, discharging, critical;
    int percent;    /* of the last full charge; -1 unknown */
    int minutes;    /* to empty when discharging, to full when charging; -1 unknown */
    uint32_t now, full, design, rate, low;
    uint32_t cycles;
};
/* the batteries present (up to max), 0 when there are none */
int hal_batteries(struct battery_info *out, int max);
/* the AC adapter: 1 plugged in, 0 not, -1 no adapter is described */
int hal_ac_online(void);
/* the state of the SCI, GPEs and embedded controller, for the acpi command */
void hal_acpi_info(char *buf, size_t cap);

struct display_mode {
    uint16_t width, height;
};

int hal_screen_count(void);
const char *hal_screen_name(int index);
int hal_screen_modes(int index, struct display_mode *out, int max);
bool hal_screen_open(int index, int width, int height, struct framebuffer *fb);
void hal_screen_present(const struct framebuffer *fb, int x, int y, int w, int h);
#ifdef __x86_64__
void hal_virtual_display(bool on); /* a screen of memory only, shown on another computer over VNC */
bool hal_screen_virtual(int index);
/* a screen's monitor: the EDID its display hardware gives (its length, or E_NOENT / E_NOSYS), and its name from it
   (false when the monitor says nothing) */
int hal_screen_edid(int index, uint8_t *buf, int cap);
bool hal_screen_monitor(int index, char *name, size_t cap);
/* every monitor whose display hardware gives its EDID, also on a system with no screen of its own */
struct hal_monitor {
    char source[40]; /* the output it is plugged into, named as hal_screen_name names it */
    uint8_t bus, dev, fn;
    uint8_t scanout;
    uint16_t len;
    uint8_t edid[512];
};
int hal_monitors(struct hal_monitor *out, int max);
/* what monitor index says about itself: a screen's own monitor, or with no screen open the ones on the cards;
   0 or E_NOENT */
struct edid_info;
int hal_monitor_info(int index, struct edid_info *out);
#endif
/* The first screen of virtio-gpu gpu shows its 3D resource id (w x h) instead of its framebuffer, or the
   framebuffer again with id 0; false when no screen of that card is open */
bool hal_screen_show_host(int gpu, uint32_t id, int w, int h);
/* a pointer the display hardware draws over the screen (virtio-gpu): its picture and hot spot, then where it is;
   false: this screen has none, the pointer is drawn into the picture */
bool hal_cursor_image(const struct framebuffer *fb, const uint32_t *argb, int w, int h, int hot_x, int hot_y, int x,
                      int y);
bool hal_cursor_move(const struct framebuffer *fb, int x, int y, bool show);
void hal_screen_close(int index);
int hal_key_read(int timeout_ms);
int hal_key_modifiers(void);
/* whether a key is held now, by its DirectInput code (the set 1 scancode, + 0x80 for an extended one) */
bool hal_key_held(int dik);
/* the presses and releases numbered since..: up to max codes (+ 0x100 for a release); returns the number after the
   last one given (the count of all so far when out is empty) */
uint32_t hal_key_changes(uint32_t since, uint16_t *out, int max);
/* Sticky Keys: bits 0-3 the modifiers held for the next key (KEY_MOD_ bits >> 12), 4-7 those locked, 8 on;
   set -1 only asks, 0 or 1 turns it off or on */
bool hal_caps_lock(void);
int hal_sticky_keys(int set);
/* a key as if typed on the keyboard (the on-screen keyboard) */
void hal_key_inject(int key);
#ifdef __x86_64__
void hal_key_scancode(uint8_t code); /* a keyboard scancode (set 1) as if typed: Remote Management */
void hal_pointer_absolute(int x, int y, int wheel, unsigned buttons); /* 0..65535 over all screens */
#endif
void hal_key_repeat(int delay_ms, int rate);

struct usb_info {
    char name[48];
    char driver[16];
    char host[12];
    uint16_t vendor, product;
    int speed;
    int port;
    int depth;
};

int hal_usb_devices(struct usb_info *out, int max);
#ifdef __x86_64__
/* the USB device `vendor`:`product` (or on `port`, when vendor is negative) handed to Windows drivers, its
   system driver stopped, or handed back: 0, or E_NOENT when there is no such device */
int hal_usb_give(int vendor, int product, int port, bool windows);
/* an Xbox controller (arch/x86/usbxpad.c), as XInput reads it: player `index` 0..3. The same layout in x32 code */
struct hal_pad {
    uint32_t packet;  /* counts the reports that came */
    uint16_t buttons; /* XInput's bits; 0x400 is the Xbox button */
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
    uint16_t vendor, product;
    uint16_t low, high; /* the motors' strengths last set */
    uint8_t kind;       /* 1 Xbox 360, 2 Xbox One */
    uint8_t pad[3];
};
int hal_pad_state(int index, struct hal_pad *out); /* 0, or E_NOENT when that player has no controller */
int hal_pad_rumble(int index, uint16_t low, uint16_t high);
#endif
void hal_net_init(void);
/* network controllers found without a driver ("8086:15f3 Ethernet, ..."), empty when there are none */
const char *hal_net_unsupported(void);
void hal_debug_write(const char *s, size_t n);
/* a byte from the debug serial port, or -1 when none is waiting; once called, keyboard reads leave the port alone */
int hal_debug_getc(void);
void hal_set_idle(void (*fn)(void));
uint64_t hal_ticks_ms(void);
void hal_profile_start(uint32_t *buf, uint32_t cap);
uint32_t hal_profile_stop(void);
void hal_profile_callers(bool on);
/* samples only while `since` (a time in ms) is at least ms old; NULL samples always */
void hal_profile_gate(volatile const uint64_t *since, uint32_t ms);
void hal_sleep_ms(uint32_t ms);
void hal_rtc(struct rtc_time *t); /* UTC: hal_rtc_shift is taken off */
extern int hal_rtc_shift; /* minutes the hardware clock runs ahead of UTC (Windows keeps it in local time) */
void hal_beep(uint32_t hz, uint32_t ms);
int hal_audio_open(int rate);
int hal_audio_space(void);
int hal_audio_write(const int16_t *frames, int count);
void hal_audio_close(void);
const char *hal_audio_name(void);

/* the vector instructions this processor has and the kernel has turned on, for code that picks its fastest path */
#define HAL_SIMD_SSE2 0x001u
#define HAL_SIMD_SSSE3 0x002u
#define HAL_SIMD_SSE41 0x004u
#define HAL_SIMD_AVX 0x008u
#define HAL_SIMD_AVX2 0x010u
#define HAL_SIMD_FMA 0x020u
#define HAL_SIMD_F16C 0x040u
#define HAL_SIMD_AVXVNNI 0x080u
#define HAL_SIMD_AVX512 0x100u /* F, BW */
#define HAL_SIMD_AVX512VNNI 0x200u
uint32_t hal_simd(void);
/* microphone inputs: the built-in one (HD Audio) or a USB one; automatic takes USB while one is plugged in */
enum { HAL_INPUT_AUTO = -1, HAL_INPUT_BUILTIN = 0, HAL_INPUT_USB = 1 };
bool hal_audio_input_present(int input, const char **name);
void hal_audio_input_select(int input);
int hal_audio_input_selected(void);
/* the speakers, with the same choices */
bool hal_audio_output_present(int output, const char **name);
void hal_audio_output_select(int output);
int hal_audio_output_selected(void);
/* whether a microphone input can be recorded from (the one selected); recording: in use now */
bool hal_audio_record_present(bool *recording);
int hal_audio_record_open(void);
int hal_audio_record_read(int16_t *frames, int max);
void hal_audio_record_close(void);
uint32_t hal_entropy(void);
void hal_fs_init(void);
struct blockdev;
struct blockdev *hal_boot_disk(void);
uint32_t hal_system_sectors(void);
struct blockdev *hal_system_area(void);
uint32_t hal_boot_system_lba(void);
uint32_t hal_bundle_sectors(void);
bool hal_installed(void);
bool hal_uefi(void);
void hal_set_codepage(int codepage);
const char *hal_arch(void);
const char *hal_machine(void);
int hal_start_cpus(void);
bool hal_safe_mode(void);
uint32_t hal_boot_nonce(void);
void hal_delay_ms(uint32_t ms);
/* runs fn; a CPU fault in it returns the vector, an app stuck in its own code for seconds returns HAL_GUARD_HUNG */
#define HAL_GUARD_HUNG 256
int hal_guard(void (*fn)(void *ctx), void *ctx);
#ifdef __x86_64__
extern bool (*guard_hang_ask)(
    void); /* "not responding": true closes the stuck app, false waits (the desktop sets it) */
#endif
int hal_cpu_count(void);
/* runs fn over [0, count) split into ranges of at least grain items on every processor; fn must only touch memory
   all address spaces share and call nothing that locks, sleeps or allocates */
void hal_parallel(void (*fn)(void *ctx, int from, int to), void *ctx, int count, int grain);
int hal_parallel_cpus(void);
/* sleep in S3 (suspend to RAM): false with the reason when the firmware or a device in use cannot */
bool hal_can_suspend(char *why, size_t cap);
/* 0 once the machine is awake again, or an error before it slept */
int hal_suspend(void);
NORETURN void hal_reboot(void);
NORETURN void hal_poweroff(void);

NORETURN void kmain(const struct boot_info *bi);

#endif
