#include <synth/block.h>
#include <synth/console.h>
#include <synth/fmt.h>
#include <synth/fbcon.h>
#include <synth/hal.h>
#include <synth/keys.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "audio.h"
#include "io.h"
#include "usb.h"

#define BOOT_MAGIC 0x5359424fu
#define KERNEL_MAGIC 0x4b4e5953u
#define BOOT_AREA 8192u

#define PACK_MAGIC 0x4b505953u
/* entry.asm reads these two at fixed offsets */
_Static_assert(__builtin_offsetof(struct x86_bootinfo, flags) == 24, "bootinfo flags");
_Static_assert(__builtin_offsetof(struct x86_bootinfo, pack_addr) == 172, "bootinfo pack_addr");
extern char kernel_end[];

static const struct x86_bootinfo *bootinfo;
static struct display *display;
static char machine[49];

const struct x86_bootinfo *x86_boot_info(void)
{
    return bootinfo;
}

struct display *hal_display(void)
{
    return display;
}

static void (*idle_hook)(void);

void hal_set_idle(void (*fn)(void))
{
    idle_hook = fn;
}

void hal_debug_write(const char *s, size_t n)
{
    serial_write(s, n);
}

static bool debug_claimed;

int hal_debug_getc(void)
{
    debug_claimed = true;
    return serial_getc();
}

static char net_unknown[128];

/* network controllers that no driver took, for Settings > Network: "8086:15f3 Ethernet" */
static void unclaimed(const struct pci_device *d, void *ctx)
{
    UNUSED(ctx);
    if (d->class_code != 0x02)
        return;
    bool ours = d->vendor == 0x8086 ? e1000_supports(d->device) : realtek_supports(d->vendor, d->device);
    size_t n = strlen(net_unknown);
    if (ours || n + 24 >= sizeof(net_unknown))
        return;
    ksnprintf(net_unknown + n, sizeof(net_unknown) - n, "%s%04x:%04x %s", n ? ", " : "", d->vendor, d->device,
              d->subclass == 0x00 ? "Ethernet" : d->subclass == 0x80 ? "Wi-Fi" : "network");
}

void hal_input_init(void)
{
    virtio_input_init();
    i2c_hid_init();
}

void hal_net_init(void)
{
    e1000_init();
    realtek_init();
    pci_foreach(unclaimed, NULL);
    if (net_unknown[0])
        klog("net: no driver for %s", net_unknown);
}

const char *hal_net_unsupported(void)
{
    return net_unknown;
}

bool hal_safe_mode(void)
{
    return (bootinfo->flags & BOOT_SAFE) != 0;
}

uint32_t hal_boot_nonce(void)
{
    return (bootinfo->flags & BOOT_UEFI) ? bootinfo->boot_nonce : 0;
}

int hal_key_read(int timeout_ms)
{
    uint64_t end = timeout_ms > 0 ? hal_ticks_ms() + (uint64_t)timeout_ms : 0;
    for (;;) {
        usb_service();
        if (idle_hook && !hal_in_interrupt())
            idle_hook();
        int key = acpi_service();
        if (key != KEY_NONE)
            return key;
        key = keyboard_read();
        if (key == KEY_NONE && !debug_claimed)
            key = serial_key();
        if (key != KEY_NONE)
            return key;
        if (timeout_ms == 0 || (timeout_ms > 0 && hal_ticks_ms() >= end))
            return KEY_NONE;
        cpu_halt();
    }
}

int hal_key_modifiers(void)
{
    return keyboard_modifiers();
}

int hal_sticky_keys(int set)
{
    return keyboard_sticky(set);
}

void hal_key_inject(int key)
{
    keyboard_inject(key);
}

#ifdef __x86_64__
void hal_key_scancode(uint8_t code)
{
    keyboard_scancode(code);
}

void hal_pointer_absolute(int x, int y, int wheel, unsigned buttons)
{
    mouse_absolute(x, y, wheel, buttons);
}
#endif

uint32_t hal_entropy(void)
{
    static uint64_t state;
    uint64_t noise = cpu_info()->tsc ? cpu_rdtsc() : hal_ticks_ms() * 2654435761u + pit_counter();
    if (!state)
        state = noise ^ 0x9e3779b97f4a7c15ull;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    state += noise;
    return (uint32_t)(state >> 16);
}

#ifndef CONFIG_SERIAL_CONSOLE
static bool framebuffer_console;
#endif

void hal_set_codepage(int codepage)
{
#ifndef CONFIG_SERIAL_CONSOLE
    if (framebuffer_console)
        fbcon_codepage_changed();
    else
        vga_load_font(codepage);
#else
    UNUSED(codepage);
#endif
}

#ifndef CONFIG_SERIAL_CONSOLE
static struct framebuffer uefi_fb;
#endif

const struct framebuffer *uefi_framebuffer(void)
{
#ifdef CONFIG_SERIAL_CONSOLE
    return NULL;
#else
    return (bootinfo->flags & BOOT_UEFI) && uefi_fb.base ? &uefi_fb : NULL;
#endif
}

#ifdef __x86_64__
bool hal_firmware_screen(uint64_t *phys, uint32_t *width, uint32_t *height, uint32_t *pitch)
{
    if (!(bootinfo->flags & BOOT_UEFI) || !x86_fb_phys(bootinfo) || bootinfo->fb_bpp != 32)
        return false;
    *phys = x86_fb_phys(bootinfo);
    *width = bootinfo->fb_width;
    *height = bootinfo->fb_height;
    *pitch = bootinfo->fb_pitch;
    return true;
}
#endif

/* the other monitors the firmware gave a framebuffer of their own (see more_framebuffers in the UEFI loader) */
const struct framebuffer *uefi_more_framebuffer(int index)
{
#ifdef CONFIG_SERIAL_CONSOLE
    UNUSED(index);
    return NULL;
#else
    static struct framebuffer more[3];
    if (!(bootinfo->flags & BOOT_UEFI) || !(bootinfo->flags & BOOT_MORE_FB) || index < 0 ||
        (uint32_t)index >= MIN(bootinfo->more_count, 3u))
        return NULL;
    struct framebuffer *fb = &more[index];
    if (!fb->base) {
        const typeof(bootinfo->more[0]) *m = &bootinfo->more[index];
        uint64_t phys = m->addr | (uint64_t)m->addr_high << 32;
        if (!phys || m->width < 320 || m->height < 200 || m->pitch < m->width * 2)
            return NULL;
        *fb = (struct framebuffer){.width = m->width, .height = m->height, .pitch = m->pitch, .bpp = m->bpp,
                                   .red_shift = m->shift[0], .green_shift = m->shift[1], .blue_shift = m->shift[2]};
        fb->base = vmm_map_framebuffer(phys, (size_t)fb->pitch * fb->height);
        if (!fb->base)
            return NULL;
    }
    return fb;
#endif
}

#ifndef CONFIG_SERIAL_CONSOLE
static struct display *framebuffer_display(void)
{
    if (!(bootinfo->flags & BOOT_UEFI) || !x86_fb_phys(bootinfo))
        return NULL;
    struct framebuffer fb = {
        .width = bootinfo->fb_width,
        .height = bootinfo->fb_height,
        .pitch = bootinfo->fb_pitch,
        .bpp = bootinfo->fb_bpp,
        .red_shift = bootinfo->fb_shift[0],
        .green_shift = bootinfo->fb_shift[1],
        .blue_shift = bootinfo->fb_shift[2],
    };
    fb.base = vmm_map_framebuffer(x86_fb_phys(bootinfo), (size_t)fb.pitch * fb.height);
    if (!fb.base) {
        klog("display: framebuffer at %llx cannot be mapped", (unsigned long long)x86_fb_phys(bootinfo));
        return NULL;
    }
    uefi_fb = fb;
    struct display *d = fbcon_create(&fb);
    framebuffer_console = d != NULL;
    return d;
}
#endif

#define RECORD 416
#define RECORD_INSTALLED 1u
#define RECORD_BIG_ESP 2u

static struct blockdev *boot_disk, *system_area;
static bool installed;
static uint32_t system_sectors = 4 * BOOT_AREA;

/* The system area starts with a copy of the image's boot sector: the "SynthOS:" marker in the loader code and an
   install record with the id the loaders pass on, so the right copy is found when several disks carry one. */
static bool is_system_area(struct blockdev *dev, uint32_t base, bool any_id)
{
    static uint8_t sector[512];
    if (base >= dev->sectors || block_read(dev, base, 1, sector) != 0 || sector[510] != 0x55 || sector[511] != 0xaa)
        return false;
    bool marker = false;
    for (int i = 0; i + 8 <= RECORD && !marker; i++)
        marker = memcmp(sector + i, "SynthOS:", 8) == 0;
    if (!marker)
        return false;
    bool record = memcmp(sector + RECORD, "SYID", 4) == 0;
    if ((bootinfo->flags & BOOT_SYSTEM) && !any_id &&
        (!record || memcmp(sector + RECORD + 4, bootinfo->id, 8)))
        return false;
    uint32_t flags = 0;
    if (record)
        memcpy(&flags, sector + RECORD + 12, 4);
    if (block_read(dev, base + bootinfo->kernel_lba, 1, sector) != 0)
        return false;
    uint32_t magic;
    memcpy(&magic, sector + 8, 4);
    if (magic != KERNEL_MAGIC)
        return false;
    installed = flags & RECORD_INSTALLED;
    system_sectors = flags & RECORD_BIG_ESP ? 4 * BOOT_AREA : 2 * BOOT_AREA;
    return true;
}

/* Without an id from the loader the copy that was not installed (the boot stick) wins over installed ones.
   The last pass takes the system where the loader said it is even when its id differs (a system installed
   again over one whose SYSTEM.CFG stayed). */
static bool is_boot_disk_candidate(struct blockdev *dev, uint32_t base, int pass)
{
    return is_system_area(dev, base, pass == 2) && (pass || (bootinfo->flags & BOOT_SYSTEM) || !installed);
}

struct blockdev *hal_boot_disk(void)
{
    return boot_disk;
}

struct blockdev *hal_system_area(void)
{
    return system_area;
}

bool hal_uefi(void)
{
    return (bootinfo->flags & BOOT_UEFI) != 0;
}

bool hal_installed(void)
{
    return installed;
}

/* The system area is the boot area and the EFI partition: 4 MiB of EFI partition in images made before shim came
   along, 12 MiB since (the install record says which). */
uint32_t hal_system_sectors(void)
{
    return system_sectors;
}

/* A program bundle (tools/mkbundle.py) may sit right after the system area; the data partition follows it. */
static uint32_t bundle_sectors(struct blockdev *dev)
{
    static uint8_t sector[BLOCK_SIZE];
    if (dev->sectors <= system_sectors || block_read(dev, system_sectors, 1, sector) || memcmp(sector, "SYNTHBDL", 8))
        return 0;
    uint32_t n = (uint32_t)sector[12] | (uint32_t)sector[13] << 8 | (uint32_t)sector[14] << 16 | (uint32_t)sector[15] << 24;
    return n < dev->sectors - system_sectors ? n : 0;
}

uint32_t hal_bundle_sectors(void)
{
    return system_area ? bundle_sectors(system_area) : 0;
}

static bool attach_boot_disk(void)
{
    uint32_t base = bootinfo->flags & BOOT_SYSTEM ? bootinfo->system_lba : 0;
    for (int pass = 0; pass < (base ? 3 : 2); pass++)
        for (struct blockdev *dev = block_list(); dev; dev = dev->next) {
            if (dev->parent || !bootinfo->kernel_lba || !is_boot_disk_candidate(dev, base, pass))
                continue;
#ifdef __x86_64__
            if (pass == 2)
                klog("disk: %s: another id", dev->name);
#endif
            boot_disk = system_area = dev;
            if (base) {
                uint32_t n = bootinfo->system_sectors ? bootinfo->system_sectors : dev->sectors - base;
                if (!(system_area = block_add_partition(dev, "system0", base, n)))
                    return true;
            }
            if (bootinfo->kernel_lba + bootinfo->kernel_sectors > system_sectors) {
                klog("disk: kernel image overlaps the data area, persistence disabled");
                return true;
            }
            struct blockdev *area = system_area;
            uint32_t data = system_sectors + bundle_sectors(area);
            if (data > system_sectors)
                block_add_partition(area, "bundle0", system_sectors, data - system_sectors);
            if (area->sectors > data + 256)
                block_add_partition(area, "data0", data, area->sectors - data);
            klog("disk: system on %s at sector %u%s", dev->name, (unsigned)base, installed ? " (installed)" : "");
            return true;
        }
    return false;
}

#ifdef __x86_64__
uint32_t hal_boot_system_lba(void)
{
    return bootinfo->flags & BOOT_SYSTEM ? bootinfo->system_lba : 0;
}
#endif

void hal_fs_init(void)
{
    ata_init();
    ahci_init();
    nvme_init();
    usb_init();
    if (attach_boot_disk())
        return;
#ifdef __x86_64__
    if (bootinfo->flags & BOOT_UEFI) {
        klog("disk: the system at sector %u is on none of the disks found:", (unsigned)hal_boot_system_lba());
        for (struct blockdev *dev = block_list(); dev; dev = dev->next)
            if (!dev->parent)
                klog("disk:   %s, %u sectors", dev->name, (unsigned)dev->sectors);
    }
#endif
    if ((bootinfo->flags & BOOT_UEFI) || !(bootinfo->drive & 0x80))
        return;
    bios_init();
    biosdisk_init((uint8_t)bootinfo->drive);
    attach_boot_disk();
}

const char *hal_arch(void)
{
#ifdef __x86_64__
    return "x86-64";
#endif
    uint32_t family = cpu_info()->family;
    return family >= 6 ? "x86 (i686)" : family == 5 ? "x86 (i586)" : "x86 (i486)";
}

static void cpuid(uint32_t leaf, uint32_t out[4])
{
    __asm__ volatile("cpuid" : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3]) : "a"(leaf), "c"(0));
}

const char *hal_machine(void)
{
    if (!machine[0] && !cpu_info()->cpuid)
        str_copy(machine, "IBM PC compatible (486)", sizeof(machine));
    if (!machine[0]) {
        uint32_t r[4];
        cpuid(0x80000000u, r);
        if (r[0] >= 0x80000004u) {
            for (uint32_t i = 0; i < 3; i++) {
                cpuid(0x80000002u + i, r);
                memcpy(machine + i * 16, r, 16);
            }
            machine[48] = 0;
            char *s = machine;
            while (*s == ' ')
                s++;
            memmove(machine, s, strlen(s) + 1);
        } else {
            str_copy(machine, "IBM PC compatible", sizeof(machine));
        }
    }
    return machine;
}

void hal_reboot(void)
{
    hda_quiet();
    ahci_flush_all();
    acpi_init();
    cpu_cli();
    acpi_reset();
    for (int i = 0; i < 100000 && (inb(0x64) & 2); i++)
        ;
    outb(0x64, 0xfe);
    struct {
        uint16_t limit;
        uint32_t base;
    } __attribute__((packed)) null_idt = {0, 0};
    __asm__ volatile("lidt %0; int $3" : : "m"(null_idt));
    for (;;)
        __asm__ volatile("hlt");
}

void hal_poweroff(void)
{
    hda_quiet();
    ahci_flush_all();
    acpi_init();
    cpu_cli();
    acpi_poweroff();
    outw(0x604, 0x2000);
    outw(0xb004, 0x2000);
    outw(0x4004, 0x3400);
    con_reset();
    con_clear();
    con_role(ROLE_ACCENT);
    kprintf("\n  It is now safe to turn off your computer.\n");
    con_flush();
    cpu_cli();
    for (;;)
        __asm__ volatile("hlt");
}

static void setup_heap(struct boot_info *bi)
{
    uintptr_t start = ALIGN_UP((uintptr_t)kernel_end - KERNEL_OFFSET, 4096);
    uint64_t low_end = 0, best_base = 0, best_end = 0, total = 0;
    const struct e820_entry *map = (const struct e820_entry *)(uintptr_t)bootinfo->mmap_addr;
    for (uint32_t i = 0; i < bootinfo->mmap_count; i++) {
        if (map[i].type != 1)
            continue;
        total += map[i].length;
        uint64_t base = MAX(map[i].base, (uint64_t)start), end = MIN(map[i].base + map[i].length, 0xf0000000ull);
        if (map[i].base <= start && end > start)
            low_end = MAX(low_end, end);
        if (end > base && end - base > best_end - best_base) {
            best_base = base;
            best_end = end;
        }
    }
    if (!low_end)
        low_end = start + (16u << 20);
    if (!best_end) {
        best_base = start;
        best_end = low_end;
    }
    const uint32_t *pack = (const uint32_t *)(uintptr_t)PACK_LOCATION;
    uint32_t pack_bytes = pack[0] == PACK_MAGIC ? ALIGN_UP(pack[1] + 8u, 4096u) : 0;
    if (pack_bytes) {
        /* to the start of the largest free memory (where entry.asm already put it, or down from where the
           UEFI loader did) */
        uint64_t at = ALIGN_UP(best_base, 2u << 20);
        if (at + pack_bytes + (4u << 20) <= best_end) {
            if (at != PACK_LOCATION)
                memmove((void *)(uintptr_t)at, pack, pack_bytes);
            best_base = at;
        } else {
            pack_bytes = 0;
        }
    }
    bi->heap = paging_init((uint32_t)start, (uint32_t)MIN(low_end, 0x400000ull), (uint32_t)best_base,
                           (uint32_t)best_end, &bi->heap_size);
    if (!bi->heap) {
        bi->heap = (void *)start;
        bi->heap_size = (size_t)(low_end - start);
        pack_bytes = 0;
    }
    if (pack_bytes && bi->heap_size > pack_bytes) {
        bi->initrd = (const uint8_t *)bi->heap + 8;
        bi->initrd_size = ((const uint32_t *)bi->heap)[1];
        bi->heap = (uint8_t *)bi->heap + pack_bytes;
        bi->heap_size -= pack_bytes;
    }
    bi->mem_total = (size_t)MIN(total, 0xffffffffull);
}

void x86_main(uint32_t magic, const struct x86_bootinfo *info)
{
    static struct boot_info bi;
    static const struct x86_bootinfo fallback = {.magic = BOOT_MAGIC, .drive = 0x80};
    bootinfo = magic == BOOT_MAGIC ? info : &fallback;

    cpu_init();
    pit_init(1000);
    keyboard_init();
    mouse_init();
    serial_init();
#ifdef CONFIG_SERIAL_CONSOLE
    display = serial_display();
#else
    if (!(bootinfo->flags & BOOT_UEFI)) {
        vga_init();
        display = vga_display();
    }
#endif
    cpu_sti();

    setup_heap(&bi);
#ifndef CONFIG_SERIAL_CONSOLE
    if (!display && !(display = framebuffer_display())) {
        klog("display: no framebuffer from the firmware, VGA text mode");
        vga_text_mode();
        vga_init();
        display = vga_display();
    }
#endif
#ifdef CONFIG_CMDLINE
    bi.cmdline = CONFIG_CMDLINE;
#else
    bi.cmdline = "";
#endif
    kmain(&bi);
}
