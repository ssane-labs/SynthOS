#include <synth/edid.h>
#include <synth/error.h>
#include <synth/fbcon.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "io.h"
#include "monitor.h"
#include "virtio_gpu.h"
#include "vmsvga.h"

#ifdef __x86_64__
#define MAX_OUTPUTS 8
#else
#define MAX_OUTPUTS 4
#endif
#define DISPI_INDEX 0x1ce
#define DISPI_DATA 0x1cf
#define DISPI_ENABLED 0x01
#define DISPI_LFB 0x40
#define DISPI_NOCLEAR 0x80
#define MAX_MAP (16u << 20)

enum dispi_reg {
    D_ID,
    D_XRES,
    D_YRES,
    D_BPP,
    D_ENABLE,
    D_BANK,
    D_VIRT_W,
    D_VIRT_H,
    D_X_OFF,
    D_Y_OFF,
    D_VRAM,
};

enum kind {
    K_VBE,
    K_GOP,
    K_BOCHS,
    K_VIRTIO,
    K_VIRTUAL,
    K_VMSVGA,
    K_INTEL, /* a pipe of Intel graphics the firmware lit as a copy of the main screen, given its own picture
              */
};

struct output {
    enum kind kind;
    char name[40];
    struct pci_device pci;
    volatile uint16_t *regs;
    uint32_t fb_phys, vram;
    uint8_t *fb_virt;
    bool primary, active;
    int more;
    uint16_t boot_w, boot_h;
    struct framebuffer fb;
#ifdef __x86_64__
    struct virtio_screen vs;
    struct vmsvga vm;
    int pipe;              /* K_INTEL: which pipe (0 = A) */
    uint32_t surf, mirror; /* its own picture's place in the graphics memory, and the main one's */
    struct edid_info *edid; /* what its monitor says about itself, read once (NULL: none or not read yet) */
    bool edid_read;
#endif
};

static struct output outputs[MAX_OUTPUTS];
static int output_count;
static bool probed;

static const struct display_mode common[] = {
    {640, 480},   {800, 600},   {1024, 768},  {1152, 864},  {1280, 720},  {1280, 800},  {1280, 1024},
    {1366, 768},  {1440, 900},  {1600, 900},  {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200},
    {2560, 1440}, {2560, 1600},
};

static uint16_t dispi_read(struct output *o, int reg)
{
    if (o->regs)
        return o->regs[reg];
    outw(DISPI_INDEX, (uint16_t)reg);
    return inw(DISPI_DATA);
}

static void dispi_write(struct output *o, int reg, uint16_t value)
{
    if (o->regs) {
        o->regs[reg] = value;
        return;
    }
    outw(DISPI_INDEX, (uint16_t)reg);
    outw(DISPI_DATA, value);
}

static bool is_uefi(void)
{
    return (x86_boot_info()->flags & BOOT_UEFI) != 0;
}

#ifndef CONFIG_SERIAL_CONSOLE
static void add_output(const struct output *o)
{
    if (o->primary) {
        memmove(&outputs[1], &outputs[0], sizeof(outputs[0]) * (size_t)output_count);
        outputs[0] = *o;
    } else {
        outputs[output_count] = *o;
    }
    output_count++;
}

static void found_pci(const struct pci_device *d, void *ctx)
{
    UNUSED(ctx);
#ifdef __x86_64__
    int scanouts;
    uint16_t pw, ph;
    if (d->vendor == 0x1af4 && d->device == 0x1050 && output_count < MAX_OUTPUTS && virtio_gpu_probe(d, &scanouts, &pw, &ph)) {
        for (int i = 0; i < scanouts && output_count < MAX_OUTPUTS; i++) {
            struct output o = {.kind = K_VIRTIO, .pci = *d, .primary = i == 0 && d->subclass == 0x00};
            o.vs.gpu = virtio_gpu_last();
            o.vs.scanout = i;
            virtio_gpu_preferred(o.vs.gpu, i, &o.boot_w, &o.boot_h);
            o.vram = 64u << 20;
            ksnprintf(o.name, sizeof(o.name), scanouts > 1 ? "Virtio GPU display %d" : "Virtio GPU", i + 1);
            add_output(&o);
        }
        return;
    }
    if (d->vendor == 0x15ad && d->device == 0x0405 && output_count < MAX_OUTPUTS) {
        struct output o = {.kind = K_VMSVGA, .pci = *d, .primary = d->subclass == 0x00};
        if (!vmsvga_probe(d, &o.vm))
            return;
        o.vram = o.vm.vram;
        o.boot_w = (uint16_t)o.vm.boot_w;
        o.boot_h = (uint16_t)o.vm.boot_h;
        str_copy(o.name, (pci_read(d, 0x2c) & 0xffff) == 0x80ee ? "VirtualBox SVGA" : "VMware SVGA",
                 sizeof(o.name));
        add_output(&o);
        return;
    }
#endif
    bool bochs = d->vendor == 0x1234 && d->device == 0x1111;
    bool vbox = d->vendor == 0x80ee && d->device == 0xbeef;
    /* QXL (SPICE): its VGA half speaks the same DISPI ports, with the picture at the start of BAR0 */
    bool qxl = d->vendor == 0x1b36 && d->device == 0x0100 && d->subclass == 0x00;
    if ((!bochs && !vbox && !qxl) || d->class_code != 0x03 || output_count >= MAX_OUTPUTS)
        return;
    struct output o = {.kind = K_BOCHS, .pci = *d};
    uint32_t bar0 = pci_read(d, 0x10), bar2 = pci_read(d, 0x18);

    o.fb_phys = bar0 & ~0xfu;
    pci_write(d, 0x04, pci_read(d, 0x04) | 0x2);
    o.primary = d->subclass == 0x00;
    if (bochs && !(bar2 & 1) && (bar2 & ~0xfu)) {
        uint8_t *mmio = vmm_map_phys(bar2 & ~0xfu, 4096);
        if (mmio)
            o.regs = (volatile uint16_t *)(mmio + 0x500);
    }
    if (!o.regs && !o.primary)
        return;
    uint16_t id = dispi_read(&o, D_ID);

    if (id < 0xb0c0 || id > 0xb0cf)
        return;
    o.vram = (uint32_t)dispi_read(&o, D_VRAM) * 65536u;
    if (!o.vram)
        o.vram = 16u << 20;
    o.boot_w = dispi_read(&o, D_XRES);
    o.boot_h = dispi_read(&o, D_YRES);
    ksnprintf(o.name, sizeof(o.name), "%s %s",
              vbox  ? "VirtualBox"
              : qxl ? "QXL"
                    : "QEMU",
              o.primary ? "VGA" : "display");
    add_output(&o);
}
#endif

#if defined(__x86_64__) && !defined(CONFIG_SERIAL_CONSOLE)
static void intel_more_pipes(void);
#endif
#ifdef __x86_64__
static bool intel_show(struct output *o, bool own);
#endif

static void probe(void)
{
    if (probed)
        return;
    probed = true;
#ifdef CONFIG_SERIAL_CONSOLE
    return;
#else
    if (!hal_safe_mode())
        pci_foreach(found_pci, NULL);
    if (output_count && outputs[0].primary)
        return;
    struct output o = {0};
    if (is_uefi()) {
        if (!uefi_framebuffer())
            return;
        o.kind = K_GOP;
        str_copy(o.name, "UEFI framebuffer", sizeof(o.name));
    } else {
        o.kind = K_VBE;
        str_copy(o.name, "VESA BIOS display", sizeof(o.name));
    }
    o.primary = true;
    memmove(&outputs[1], &outputs[0], sizeof(outputs[0]) * (size_t)output_count);
    outputs[0] = o;
    output_count++;
    for (int i = 0; is_uefi() && i < MAX_OUTPUTS - 1 && output_count < MAX_OUTPUTS; i++)
        if (uefi_more_framebuffer(i)) {
            struct output m = {.kind = K_GOP, .more = i + 1};
            ksnprintf(m.name, sizeof(m.name), "UEFI display %d", i + 2);
            outputs[output_count++] = m;
        }
#ifdef __x86_64__
    if (is_uefi() && output_count < MAX_OUTPUTS && !hal_safe_mode())
        intel_more_pipes();
#endif
#endif
}

int hal_screen_count(void)
{
    probe();
    return output_count;
}

const char *hal_screen_name(int index)
{
    probe();
    return index >= 0 && index < output_count ? outputs[index].name : "";
}

static uint32_t max_pixels(struct output *o)
{
    return MIN(o->vram, MAX_MAP) / 4;
}

#ifdef __x86_64__
/* A Virtual Display: a screen that is only memory. The desktop extends onto it like onto a monitor, and
   another computer or a tablet shows it with a VNC viewer (port 5901, remote.c): a second screen with no
   driver. */
void hal_virtual_display(bool on)
{
    probe();
    int at = -1;
    for (int i = 0; i < output_count; i++)
        if (outputs[i].kind == K_VIRTUAL)
            at = i;
    if (on && at < 0 && output_count < MAX_OUTPUTS) {
        struct output o = {.kind = K_VIRTUAL, .vram = 1920 * 1200 * 4};
        str_copy(o.name, "Virtual Display", sizeof(o.name));
        outputs[output_count++] = o;
    } else if (!on && at >= 0) {
        kfree(outputs[at].fb_virt);
        memmove(&outputs[at], &outputs[at + 1], sizeof(outputs[0]) * (size_t)(output_count - at - 1));
        output_count--;
    }
}

bool hal_screen_virtual(int index)
{
    return index >= 0 && index < output_count && outputs[index].kind == K_VIRTUAL;
}

static bool virtual_set(struct output *o, int w, int h, struct framebuffer *fb)
{
    w = w >= 640 && w <= 1920 ? w : 1280;
    h = h >= 480 && h <= 1200 ? h : 800;
    if (!o->fb_virt || o->fb.width != (uint32_t)w || o->fb.height != (uint32_t)h) {
        kfree(o->fb_virt);
        if (!(o->fb_virt = kzalloc((size_t)w * (size_t)h * 4)))
            return false;
    }
    *fb = (struct framebuffer){o->fb_virt, (uint32_t)w, (uint32_t)h, (uint32_t)w * 4, 32, 16, 8, 0};
    return true;
}
#endif

#ifdef __x86_64__
/* the EDID the display hardware gives for an output's monitor: QEMU's standard VGA keeps it at the start of its
   MMIO bar, virtio-gpu answers a command for it */
static int output_edid(struct output *o, uint8_t *buf, int cap)
{
    if (o->kind == K_VIRTIO)
        return virtio_gpu_edid(o->vs.gpu, o->vs.scanout, buf, cap);
    if (o->kind == K_BOCHS && o->regs && o->pci.vendor == 0x1234)
        return monitor_bochs_edid((const volatile uint8_t *)o->regs - 0x500, buf, cap);
    return E_NOSYS;
}

static const struct edid_info *output_monitor(struct output *o)
{
    if (!o->edid_read) {
        o->edid_read = true;
        uint8_t *raw = kmalloc(512);
        struct edid_info *e = kmalloc(sizeof(*e));
        int n = raw && e ? output_edid(o, raw, 512) : E_NOMEM;
        if (n >= 128 && edid_parse(raw, (size_t)n, e) == 0) {
            o->edid = e;
            e = NULL;
        }
        kfree(e);
        kfree(raw);
    }
    return o->edid;
}

int hal_screen_edid(int index, uint8_t *buf, int cap)
{
    probe();
    return index >= 0 && index < output_count ? output_edid(&outputs[index], buf, cap) : E_NOENT;
}

bool hal_screen_monitor(int index, char *name, size_t cap)
{
    probe();
    const struct edid_info *e = index >= 0 && index < output_count ? output_monitor(&outputs[index]) : NULL;
    if (!e)
        return false;
    if (e->name[0])
        str_copy(name, e->name, cap);
    else
        ksnprintf(name, cap, "%s monitor %04X", e->maker, e->product);
    return true;
}

/* the monitor's own modes that this output can show, added to the list in order of size */
static int monitor_modes(struct output *o, struct display_mode *out, int n, int max)
{
    const struct edid_info *e = o->kind == K_BOCHS || o->kind == K_VIRTIO || o->kind == K_VMSVGA ? output_monitor(o) : NULL;
    for (int i = 0; e && i < e->mode_count && n < max; i++) {
        const struct edid_mode *m = &e->modes[i];
        bool dup = false;
        if ((m->flags & EDID_MODE_INTERLACED) || m->width < 640 || m->height < 480 || m->width > 4096 ||
            m->height > 4096 || (o->kind != K_VIRTIO && (uint32_t)m->width * m->height > max_pixels(o)))
            continue;
        if (o->kind == K_VMSVGA && ((o->vm.max_w && m->width > o->vm.max_w) || (o->vm.max_h && m->height > o->vm.max_h)))
            continue;
        for (int k = 0; k < n && !dup; k++)
            dup = out[k].width == m->width && out[k].height == m->height;
        if (dup)
            continue;
        int at = n;
        while (at > 0 && (uint32_t)out[at - 1].width * out[at - 1].height > (uint32_t)m->width * m->height)
            at--;
        memmove(&out[at + 1], &out[at], sizeof(out[0]) * (size_t)(n - at));
        out[at] = (struct display_mode){m->width, m->height};
        n++;
    }
    return n;
}

/* the monitor's native mode when this output can show it */
static bool native_mode(struct output *o, int *w, int *h)
{
    const struct edid_info *e = output_monitor(o);
    if (!e || e->preferred < 0)
        return false;
    const struct edid_mode *m = &e->modes[e->preferred];
    if ((m->flags & EDID_MODE_INTERLACED) || m->width < 640 || m->height < 480 ||
        (uint32_t)m->width * m->height > max_pixels(o))
        return false;
    *w = m->width;
    *h = m->height;
    return true;
}
#endif

int hal_screen_modes(int index, struct display_mode *out, int max)
{
    probe();
    if (index < 0 || index >= output_count)
        return 0;
    struct output *o = &outputs[index];
    if (o->kind == K_VBE)
        return vbe_modes(out, max);
    if (o->kind == K_GOP) {
        const struct framebuffer *fb = o->more ? uefi_more_framebuffer(o->more - 1) : uefi_framebuffer();
        if (!fb || max < 1)
            return 0;
        out[0] = (struct display_mode){(uint16_t)fb->width, (uint16_t)fb->height};
        return 1;
    }
    if (o->kind == K_INTEL) {
        if (max < 1)
            return 0;
        out[0] = (struct display_mode){(uint16_t)o->fb.width, (uint16_t)o->fb.height};
        return 1;
    }
    int n = 0;
    for (size_t i = 0; i < ARRAY_SIZE(common) && n < max; i++)
        if ((uint32_t)common[i].width * common[i].height <= max_pixels(o)
#ifdef __x86_64__
            && (o->kind != K_VMSVGA || ((!o->vm.max_w || common[i].width <= o->vm.max_w) &&
                                        (!o->vm.max_h || common[i].height <= o->vm.max_h)))
#endif
        )
            out[n++] = common[i];
#ifdef __x86_64__
    n = monitor_modes(o, out, n, max);
#endif
    return n;
}

static bool bochs_set(struct output *o, int w, int h, struct framebuffer *fb)
{
    if (w < 320 || h < 200 || w > 4096 || h > 4096 || (uint32_t)w * (uint32_t)h > max_pixels(o))
        return false;
    if (!o->fb_virt) {
        o->fb_virt = vmm_map_framebuffer(o->fb_phys, MIN(o->vram, MAX_MAP));
        if (!o->fb_virt)
            return false;
    }
    dispi_write(o, D_ENABLE, 0);
    dispi_write(o, D_XRES, (uint16_t)w);
    dispi_write(o, D_YRES, (uint16_t)h);
    dispi_write(o, D_BPP, 32);
    dispi_write(o, D_VIRT_W, (uint16_t)w);
    dispi_write(o, D_VIRT_H, (uint16_t)h);
    dispi_write(o, D_X_OFF, 0);
    dispi_write(o, D_Y_OFF, 0);
    dispi_write(o, D_ENABLE, DISPI_ENABLED | DISPI_LFB);
    if (o->regs) {
        volatile uint8_t *vga = (volatile uint8_t *)o->regs - 0x500 + 0x400;
        (void)vga[0x3da - 0x3c0];
        vga[0] = 0x20;
    }
    if (dispi_read(o, D_XRES) != w || dispi_read(o, D_YRES) != h)
        return false;
    *fb = (struct framebuffer){
        .base = o->fb_virt,
        .width = (uint32_t)w,
        .height = (uint32_t)h,
        .pitch = (uint32_t)w * 4,
        .bpp = 32,
        .red_shift = 16,
        .green_shift = 8,
        .blue_shift = 0,
    };
    klog("display: %s %dx%d", o->name, w, h);
    return true;
}

bool hal_screen_open(int index, int width, int height, struct framebuffer *fb)
{
    probe();
    if (index < 0 || index >= output_count)
        return false;
    struct output *o = &outputs[index];
    bool ok = false;
    switch (o->kind) {
    case K_VBE: ok = vbe_enter(width, height, fb); break;
    case K_GOP: {
        const struct framebuffer *g = o->more ? uefi_more_framebuffer(o->more - 1) : uefi_framebuffer();
        if (g) {
            *fb = *g;
            ok = true;
        }
        break;
    }
    case K_VIRTIO: {
#ifdef __x86_64__
        int w = width ? width : o->boot_w >= 640 ? o->boot_w : 1024, h = height ? height : o->boot_h >= 480 ? o->boot_h : 768;
        ok = w >= 320 && h >= 200 && w <= 4096 && h <= 4096 && virtio_gpu_set(o->vs.gpu, o->vs.scanout, w, h, &o->vs, fb);
        if (!ok && (width || height))
            ok = virtio_gpu_set(o->vs.gpu, o->vs.scanout, 1024, 768, &o->vs, fb);
#endif
        break;
    }
    case K_VIRTUAL:
#ifdef __x86_64__
        ok = virtual_set(o, width, height, fb);
#endif
        break;
    case K_INTEL:
#ifdef __x86_64__
        if (intel_show(o, true)) {
            *fb = o->fb;
            ok = true;
        }
#endif
        break;
    case K_VMSVGA: {
#ifdef __x86_64__
        bool keep = is_uefi() && o->boot_w >= 800; /* the firmware's mode; a BIOS leaves 640x480 */
        int w = width ? width : keep ? o->boot_w : 1024, h = height ? height : keep ? o->boot_h : 768;
        ok = vmsvga_set(&o->vm, w, h, fb) || ((width || height) && vmsvga_set(&o->vm, 1024, 768, fb));
#endif
        break;
    }
    case K_BOCHS: {
        int w = width, h = height;
        if (!w || !bochs_set(o, w, h, fb)) {
            bool uefi_boot = is_uefi() && o->primary && o->boot_w >= 640;
            w = uefi_boot ? o->boot_w : 1024;
            h = uefi_boot ? o->boot_h : 768;
#ifdef __x86_64__
            /* with no size asked for, the monitor's native one */
            ok = !width && !uefi_boot && native_mode(o, &w, &h) && bochs_set(o, w, h, fb);
            if (!ok)
                w = uefi_boot ? o->boot_w : 1024, h = uefi_boot ? o->boot_h : 768;
            ok = ok || bochs_set(o, w, h, fb);
#else
            ok = bochs_set(o, w, h, fb);
#endif
        } else {
            ok = true;
        }
        break;
    }
    }
    o->active = ok;
    if (ok)
        o->fb = *fb;
    return ok;
}

void hal_screen_close(int index)
{
    if (index < 0 || index >= output_count || !outputs[index].active)
        return;
    struct output *o = &outputs[index];
    o->active = false;
    if (o->kind == K_VIRTUAL)
        return;
#ifdef __x86_64__
    if (o->kind == K_INTEL) {
        intel_show(o, false); /* a copy of the main screen again */
        return;
    }
    if (o->kind == K_VMSVGA) {
        if (o->primary && is_uefi()) { /* the firmware's mode back, for the console on its framebuffer */
            struct framebuffer fb;
            vmsvga_set(&o->vm, o->boot_w, o->boot_h, &fb);
            fbcon_invalidate();
        } else {
            vmsvga_off(&o->vm);
            if (o->primary)
                vbe_leave();
        }
        return;
    }
#endif
    if (o->kind == K_GOP) {
        if (!o->more)
            fbcon_invalidate();
        return;
    }
    if (o->kind == K_VBE) {
        vbe_leave();
        return;
    }
    if (o->primary && is_uefi()) {
        struct framebuffer fb;
        bochs_set(o, o->boot_w, o->boot_h, &fb);
        fbcon_invalidate();
        return;
    }
    dispi_write(o, D_ENABLE, 0);
    if (o->primary)
        vbe_leave();
}

/* Shows what was drawn into a display's framebuffer, where the display needs telling (virtio-gpu) */
void hal_screen_present(const struct framebuffer *fb, int x, int y, int w, int h)
{
#ifdef __x86_64__
    for (int i = 0; i < output_count; i++)
        if (outputs[i].kind == K_VIRTIO && outputs[i].active && outputs[i].vs.pixels == fb->base)
            virtio_gpu_present(&outputs[i].vs, x, y, w, h);
        else if (outputs[i].kind == K_VMSVGA && outputs[i].active && outputs[i].vm.pixels == fb->base)
            vmsvga_update(&outputs[i].vm, x, y, w, h);
#else
    UNUSED(fb), UNUSED(x), UNUSED(y), UNUSED(w), UNUSED(h);
#endif
}

bool hal_screen_show_host(int gpu, uint32_t id, int w, int h)
{
#ifdef __x86_64__
    for (int i = 0; i < output_count; i++)
        if (outputs[i].kind == K_VIRTIO && outputs[i].active && outputs[i].vs.gpu == gpu && outputs[i].vs.resource) {
            virtio_gpu_scanout_3d(&outputs[i].vs, id, w, h);
            return true;
        }
#else
    UNUSED(gpu), UNUSED(id), UNUSED(w), UNUSED(h);
#endif
    return false;
}

bool hal_cursor_image(const struct framebuffer *fb, const uint32_t *argb, int w, int h, int hot_x, int hot_y, int x,
                      int y)
{
#ifdef __x86_64__
    for (int i = 0; i < output_count; i++)
        if (outputs[i].kind == K_VIRTIO && outputs[i].active && outputs[i].vs.pixels == fb->base)
            return virtio_gpu_cursor_image(outputs[i].vs.gpu, outputs[i].vs.scanout, argb, w, h, hot_x, hot_y, x, y);
#else
    UNUSED(fb), UNUSED(argb), UNUSED(w), UNUSED(h), UNUSED(hot_x), UNUSED(hot_y), UNUSED(x), UNUSED(y);
#endif
    return false;
}

bool hal_cursor_move(const struct framebuffer *fb, int x, int y, bool show)
{
#ifdef __x86_64__
    for (int i = 0; i < output_count; i++)
        if (outputs[i].kind == K_VIRTIO && outputs[i].active && outputs[i].vs.pixels == fb->base)
            return virtio_gpu_cursor_move(outputs[i].vs.gpu, outputs[i].vs.scanout, x, y, show);
#else
    UNUSED(fb), UNUSED(x), UNUSED(y), UNUSED(show);
#endif
    return false;
}

bool hal_graphics_enter(struct framebuffer *fb)
{
    return hal_screen_open(0, 0, 0, fb);
}

void hal_graphics_leave(void)
{
    for (int i = output_count - 1; i >= 0; i--)
        hal_screen_close(i);
}

/* ---- sleep in S3: the displays lose their mode; those this driver sets itself are set again */

bool display_can_sleep(char *why, size_t cap)
{
    probe();
    for (int i = 0; i < output_count; i++)
        if (outputs[i].kind == K_GOP || outputs[i].kind == K_VIRTIO) {
            ksnprintf(why, cap, "the %s cannot be set up again after sleep", outputs[i].name);
            return false;
        }
    return true;
}

void display_resume(void)
{
    bool any = false;
    for (int i = 0; i < output_count; i++) {
        struct output *o = &outputs[i];
        struct framebuffer fb;
        if (!o->active)
            continue;
        any |= o->primary;
        if (o->kind == K_BOCHS && !bochs_set(o, (int)o->fb.width, (int)o->fb.height, &fb))
            klog("display: %s did not come back", o->name);
        if (o->kind == K_VBE && !vbe_enter((int)o->fb.width, (int)o->fb.height, &fb))
            klog("display: %s did not come back", o->name);
#ifdef __x86_64__
        if (o->kind == K_VMSVGA &&
            (!vmsvga_probe(&o->pci, &o->vm) || !vmsvga_set(&o->vm, (int)o->fb.width, (int)o->fb.height, &fb)))
            klog("display: %s did not come back", o->name);
#endif
    }
    if (any || !output_count)
        return;
    /* the text console: on the firmware's framebuffer (UEFI) or in VGA text mode */
    if (is_uefi() && outputs[0].kind == K_BOCHS) {
        struct framebuffer fb;
        bochs_set(&outputs[0], outputs[0].boot_w, outputs[0].boot_h, &fb);
        fbcon_invalidate();
    } else if (!is_uefi()) {
        vbe_leave();
    }
}

/* The backlight of a laptop's built-in panel on Intel graphics: the PWM the firmware set up is left running at its
   frequency and only its duty cycle changes. The registers moved over the generations: GM45 and Pineview keep period
   and duty in one register of the display engine (0x61254), Bay Trail and Cherry Trail in the same one 0x180000
   further on, Ironlake to Ivy Bridge the period in the PCH (0xc8254) and the duty in the CPU (0x48254), Haswell to
   Kaby Lake both halves in 0xc8254, Broxton and Cannon Point onwards in two registers (0xc8254, 0xc8258). Without
   Intel graphics, or when the firmware left the PWM off, ACPI's _BCM sets the level (acpi.c). */
static uint64_t intel_base;
static uint16_t intel_id;
static bool intel_probed;
static struct pci_device intel_dev;
static struct {
    uint32_t page;
    volatile uint32_t *map;
} intel_pages[16];

static void find_intel(const struct pci_device *d, void *ctx)
{
    (void)ctx;
    uint64_t base;
    if (intel_base || d->vendor != 0x8086 || d->class_code != 0x03 || !pci_bar_base(d, 0x10, &base) || !base)
        return;
    intel_base = base;
    intel_id = d->device;
    intel_dev = *d;
}

static volatile uint32_t *intel_reg(uint32_t offset)
{
    uint32_t page = offset & ~0xfffu;
    for (size_t i = 0; i < ARRAY_SIZE(intel_pages); i++) {
        if (!intel_pages[i].map) {
            intel_pages[i].page = page;
            intel_pages[i].map = vmm_map_uncached(intel_base + page, 0x1000);
        }
        if (intel_pages[i].page == page)
            return intel_pages[i].map ? intel_pages[i].map + (offset & 0xfff) / 4 : NULL;
    }
    return NULL;
}

/* period and duty in the halves of one register (GM45, Bay Trail, Haswell to Kaby Lake) */
static bool halves(uint32_t offset, int percent, int shift)
{
    volatile uint32_t *r = intel_reg(offset);
    if (!r)
        return false;
    uint32_t v = *r, max = v >> (16 + shift);
    if (!max || (shift && (v & 0x10000))) /* (legacy mode also goes through PCI configuration space) */
        return false;
    uint32_t duty = max * (uint32_t)percent / 100;
    *r = (v & ~(0xffffu >> shift << shift)) | duty << shift;
    return true;
}

static bool intel_backlight(int percent)
{
    if (!intel_probed) {
        intel_probed = true;
        pci_foreach(find_intel, NULL);
    }
    if (!intel_base)
        return false;
    uint16_t id = intel_id;
    if (id == 0x2a02 || id == 0x2a12 || id == 0x2a42) /* GM965, GME965, GM45 */
        return halves(0x61254, percent, 0);
    if (id == 0xa001 || id == 0xa011) /* Pineview: the duty in bits 15..1 */
        return halves(0x61254, percent, 1);
    if ((id & 0xfffc) == 0x0f30 || (id & 0xfffc) == 0x22b0) /* Bay Trail, Cherry Trail */
        return halves(0x180000 + 0x61254, percent, 0);
    volatile uint32_t *pch1 = intel_reg(0xc8250), *pch2 = intel_reg(0xc8254), *duty_reg = intel_reg(0xc8258);
    if (!pch1 || !pch2 || !duty_reg || !(*pch1 & 0x80000000u))
        return false;
    uint32_t ctl2 = *pch2, max = ctl2 >> 16;
    if (id == 0x0046 || (id & 0xff00) == 0x0100) { /* Ironlake, Sandy Bridge, Ivy Bridge */
        volatile uint32_t *cpu = intel_reg(0x48254);
        if (!max || !cpu)
            return false;
        *cpu = (*cpu & 0xffff0000u) | (max * (uint32_t)percent / 100);
        return true;
    }
    uint32_t duty = *duty_reg;
    if (max && (ctl2 & 0xffff) <= max && !duty) {
        *pch2 = (max << 16) | (max * (uint32_t)percent / 100);
        return true;
    }
    if (ctl2 && duty <= ctl2) {
        *duty_reg = (uint32_t)((uint64_t)ctl2 * (uint32_t)percent / 100);
        return true;
    }
    return false;
}

#ifdef __x86_64__
/* ---- Intel graphics, gen9 onwards (Skylake to Meteor Lake): more monitors without setting modes
   Most firmware lights every monitor that is plugged in at boot as a copy of the main one: each pipe's
   primary plane reads the same picture. Each further pipe that is running is given a picture of its own, in
   pages placed in the global GTT after the firmware's, so the desktop extends onto it at the size the
   firmware chose. Its registers: the plane's control (bit 31 on, bits 12..10 tiling, 0 linear), stride in
   64-byte units, size (height-1 << 16 | width-1), surface (its graphics address; writing it takes the change
   at the next frame) and the pipe's frame counter. The GTT's entries are 64 bits (page | 1) in the second
   half of BAR0; the CPU draws through the aperture (BAR2), which the GTT maps the same way. */
#define I_STEP 0x1000u
#define I_PLANE_CTL 0x70180u
#define I_PLANE_STRIDE 0x70188u
#define I_PLANE_SIZE 0x70190u
#define I_PLANE_SURF 0x7019cu
#define I_PLANE_OFFSET 0x701a4u
#define I_FRAMES 0x70040u
#define I_GTT 0x800000u
#define I_FLUSH 0x101008u
#define I_PIPES 4

static void iwrite(uint32_t offset, uint32_t value)
{
    volatile uint32_t *r = intel_reg(offset);
    if (r)
        *r = value;
}

#ifndef CONFIG_SERIAL_CONSOLE
static uint64_t intel_aperture, intel_aperture_size;
static uint32_t intel_next_surf; /* the first free graphics address after the firmware's picture and ours */

static uint32_t ireg(uint32_t offset)
{
    volatile uint32_t *r = intel_reg(offset);
    return r ? *r : 0;
}

static bool intel_map_pages(uint32_t surf, size_t size)
{
    size_t n = (size + VMM_PAGE - 1) / VMM_PAGE;
    uint32_t *pfns = kmalloc(n * sizeof(uint32_t));
    if (!pfns)
        return false;
    if (!vmm_frames_alloc(pfns, n)) {
        kfree(pfns);
        return false;
    }
    size_t first = surf / VMM_PAGE, span = (n * 8 + (first * 8 & 0xfff) + 0xfff) & ~(size_t)0xfff;
    volatile uint64_t *gtt = vmm_map_uncached(intel_base + I_GTT + (first * 8 & ~(size_t)0xfff), span);
    if (!gtt) {
        vmm_frames_free(pfns, n);
        kfree(pfns);
        return false;
    }
    gtt += (first * 8 & 0xfff) / 8;
    for (size_t i = 0; i < n; i++)
        gtt[i] = (uint64_t)pfns[i] << 12 | 1;
    (void)gtt[n - 1];
    iwrite(I_FLUSH, 1); /* the GTT's writes reach the display engine */
    kfree(pfns);
    return true;
}

static void intel_more_pipes(void)
{
    const struct framebuffer *gop = uefi_framebuffer();
    if (!gop)
        return;
    if (!intel_probed) {
        intel_probed = true;
        pci_foreach(find_intel, NULL);
    }
    if (!intel_base || !pci_bar_base(&intel_dev, 0x18, &intel_aperture) || !intel_aperture)
        return;
    uint32_t bar = pci_read(&intel_dev, 0x18); /* the aperture's size, from the BAR's writable bits */
    pci_write(&intel_dev, 0x18, 0xfffffff0u);
    uint32_t mask = pci_read(&intel_dev, 0x18) & 0xfffffff0u;
    pci_write(&intel_dev, 0x18, bar);
    intel_aperture_size = mask ? (uint64_t)(~mask + 1u) : 0;
    if (intel_aperture_size < (64u << 20))
        intel_aperture_size = 256u << 20;
    uint32_t counts[I_PIPES];
    for (int p = 0; p < I_PIPES; p++)
        counts[p] = ireg(I_FRAMES + (uint32_t)p * I_STEP);
    hal_delay_ms(60); /* a running pipe counts at least three frames meanwhile */
    int main_pipe = -1;
    uint32_t main_surf = 0;
    uint64_t gop_phys = x86_fb_phys(x86_boot_info());
    for (int p = 0; p < I_PIPES; p++) {
        uint32_t at = (uint32_t)p * I_STEP, ctl = ireg(I_PLANE_CTL + at),
                 surf = ireg(I_PLANE_SURF + at) & ~0xfffu;
        if ((ctl & 0x80000000u) && ireg(I_FRAMES + at) != counts[p] &&
            (!gop_phys || intel_aperture + surf == gop_phys) &&
            ireg(I_PLANE_STRIDE + at) * 64 == gop->pitch) {
            main_pipe = p;
            main_surf = surf;
            break;
        }
    }
    if (main_pipe < 0) {
        klog("display: Intel graphics: no running pipe shows the firmware's picture (other generation?)");
        return;
    }
    intel_next_surf = (main_surf + (uint32_t)gop->pitch * gop->height + (1u << 20) - 1) & ~((1u << 20) - 1);
    for (int p = 0; p < I_PIPES && output_count < MAX_OUTPUTS; p++) {
        uint32_t at = (uint32_t)p * I_STEP, ctl = ireg(I_PLANE_CTL + at), size = ireg(I_PLANE_SIZE + at);
        if (p == main_pipe || !(ctl & 0x80000000u) || (ctl & 0x1c00u) || ireg(I_FRAMES + at) == counts[p])
            continue;
        int w = (int)(size & 0x1fff) + 1, h = (int)(size >> 16 & 0x1fff) + 1;
        if (w < 320 || h < 200)
            continue;
        struct output o = {.kind = K_INTEL, .pipe = p, .mirror = ireg(I_PLANE_SURF + at)};
        uint32_t pitch = ((uint32_t)w * 4 + 63) & ~63u;
        size_t bytes = (size_t)pitch * (size_t)h;
        o.surf = intel_next_surf;
        if (o.surf + bytes > intel_aperture_size || !intel_map_pages(o.surf, bytes))
            continue;
        intel_next_surf = (uint32_t)((o.surf + bytes + (1u << 20) - 1) & ~(size_t)((1u << 20) - 1));
        uint8_t *px = vmm_map_framebuffer(intel_aperture + o.surf, bytes);
        if (!px)
            continue;
        memset(px, 0, bytes);
        o.fb = (struct framebuffer){.base = px,
                                    .width = (uint32_t)w,
                                    .height = (uint32_t)h,
                                    .pitch = pitch,
                                    .bpp = 32,
                                    .red_shift = 16,
                                    .green_shift = 8,
                                    .blue_shift = 0};
        ksnprintf(o.name, sizeof(o.name), "Intel display %c", 'A' + p);
        klog("display: Intel pipe %c lit by the firmware: %dx%d, its own picture at %x", 'A' + p, w, h,
             o.surf);
        outputs[output_count++] = o;
    }
}

#endif

static bool intel_show(struct output *o, bool own)
{
    uint32_t at = (uint32_t)o->pipe * I_STEP;
    if (own) {
        iwrite(I_PLANE_STRIDE + at, o->fb.pitch / 64);
        iwrite(I_PLANE_OFFSET + at, 0);
        iwrite(I_PLANE_SURF + at, o->surf);
    } else {
        const struct framebuffer *gop = uefi_framebuffer();
        if (gop)
            iwrite(I_PLANE_STRIDE + at, gop->pitch / 64);
        iwrite(I_PLANE_SURF + at, o->mirror);
    }
    return true;
}
#endif

bool hal_backlight(int percent)
{
    percent = percent <= 0 ? 0 : percent < 5 ? 5 : percent > 100 ? 100 : percent;
    return intel_backlight(percent) || acpi_backlight(percent);
}
