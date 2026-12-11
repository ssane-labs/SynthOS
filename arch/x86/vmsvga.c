/* VMware SVGA II (PCI 15ad:0405): the display of VMware, of VirtualBox (VMSVGA, its default since 6.0) and of
   QEMU with -vga vmware. Registers are reached through an index and a value port (BAR0), the picture lives in
   BAR1 and commands (here only UPDATE, which tells the host what changed) go through a ring in the FIFO
   memory (BAR2). Any width and height up to the card's maximum, 32 bits a pixel. */
#ifdef __x86_64__
#include <synth/fbcon.h>
#include <synth/hal.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "io.h"
#include "vmsvga.h"

enum {
    REG_ID = 0,
    REG_ENABLE = 1,
    REG_WIDTH = 2,
    REG_HEIGHT = 3,
    REG_MAX_WIDTH = 4,
    REG_MAX_HEIGHT = 5,
    REG_BPP = 7,
    REG_BYTES_PER_LINE = 12,
    REG_FB_OFFSET = 14,
    REG_VRAM_SIZE = 15,
    REG_FB_SIZE = 16,
    REG_CAPABILITIES = 17,
    REG_MEM_SIZE = 19,
    REG_CONFIG_DONE = 20,
    REG_SYNC = 21,
    REG_BUSY = 22,
    REG_GUEST_ID = 23,
};

#define SVGA_ID_2 0x90000002u
#define CAP_EXTENDED_FIFO 0x8000u
#define FIFO_MIN 0
#define FIFO_MAX 1
#define FIFO_NEXT_CMD 2
#define FIFO_STOP 3
#define FIFO_NUM_REGS 293 /* the extended FIFO's registers come before the ring */
#define CMD_UPDATE 1
#define GUEST_OTHER_64 0x5018 /* GUEST_OS_OTHER + 64-bit */

static uint16_t io_base(const struct vmsvga *v)
{
    return v->port;
}

static uint32_t reg_read(const struct vmsvga *v, uint32_t reg)
{
    outl(io_base(v), reg);
    return inl((uint16_t)(io_base(v) + 1));
}

static void reg_write(const struct vmsvga *v, uint32_t reg, uint32_t value)
{
    outl(io_base(v), reg);
    outl((uint16_t)(io_base(v) + 1), value);
}

bool vmsvga_probe(const struct pci_device *d, struct vmsvga *v)
{
    uint64_t fb, fifo;
    uint32_t bar0 = pci_read(d, 0x10);
    if (!(bar0 & 1) || !pci_bar_base(d, 0x14, &fb) || !pci_bar_base(d, 0x18, &fifo) || !fb || !fifo)
        return false;
    pci_write(d, 0x04, pci_read(d, 0x04) | 0x7); /* I/O, memory, bus master */
    *v = (struct vmsvga){.port = (uint16_t)(bar0 & ~3u), .fb_phys = fb};
    reg_write(v, REG_ID, SVGA_ID_2);
    if (reg_read(v, REG_ID) != SVGA_ID_2) {
        klog("vmsvga: the card does not speak SVGA II");
        return false;
    }
    v->caps = reg_read(v, REG_CAPABILITIES);
    v->vram = reg_read(v, REG_VRAM_SIZE);
    v->fb_size = reg_read(v, REG_FB_SIZE);
    v->max_w = (int)reg_read(v, REG_MAX_WIDTH);
    v->max_h = (int)reg_read(v, REG_MAX_HEIGHT);
    v->boot_w = (int)reg_read(v, REG_WIDTH);
    v->boot_h = (int)reg_read(v, REG_HEIGHT);
    uint32_t fifo_size = reg_read(v, REG_MEM_SIZE);
    if (fifo_size < 4096 || fifo_size > (16u << 20))
        fifo_size = 256u << 10;
    v->fifo = vmm_map_uncached(fifo, fifo_size);
    if (!v->fifo)
        return false;
    v->fifo_size = fifo_size;
    reg_write(v, REG_GUEST_ID, GUEST_OTHER_64);
    uint32_t min = (v->caps & CAP_EXTENDED_FIFO) ? FIFO_NUM_REGS * 4 : 16;
    v->fifo[FIFO_MIN] = min;
    v->fifo[FIFO_MAX] = fifo_size;
    v->fifo[FIFO_NEXT_CMD] = min;
    v->fifo[FIFO_STOP] = min;
    reg_write(v, REG_CONFIG_DONE, 1);
    klog("vmsvga: VRAM %u KB, up to %dx%d, capabilities %x", v->vram >> 10, v->max_w, v->max_h, v->caps);
    return true;
}

/* waits until the host has taken every command in the ring */
static void fifo_sync(struct vmsvga *v)
{
    reg_write(v, REG_SYNC, 1);
    for (int i = 0; i < 1000000 && reg_read(v, REG_BUSY); i++)
        __asm__ volatile("pause");
}

static void fifo_put(struct vmsvga *v, const uint32_t *words, int n)
{
    volatile uint32_t *f = v->fifo;
    uint32_t min = f[FIFO_MIN], max = f[FIFO_MAX];
    for (int i = 0; i < n; i++) {
        uint32_t next = f[FIFO_NEXT_CMD], after = next + 4 >= max ? min : next + 4;
        if (after == f[FIFO_STOP]) /* full: let the host catch up */
            fifo_sync(v);
        f[next / 4] = words[i];
        __asm__ volatile("" ::: "memory");
        f[FIFO_NEXT_CMD] = after;
    }
}

bool vmsvga_set(struct vmsvga *v, int w, int h, struct framebuffer *fb)
{
    if (w < 320 || h < 200 || (v->max_w && w > v->max_w) || (v->max_h && h > v->max_h))
        return false;
    if (v->vram && (uint64_t)w * (uint64_t)h * 4 > v->vram)
        return false;
    reg_write(v, REG_ENABLE, 0);
    reg_write(v, REG_WIDTH, (uint32_t)w);
    reg_write(v, REG_HEIGHT, (uint32_t)h);
    reg_write(v, REG_BPP, 32);
    reg_write(v, REG_ENABLE, 1);
    if (reg_read(v, REG_WIDTH) != (uint32_t)w || reg_read(v, REG_HEIGHT) != (uint32_t)h)
        return false;
    uint32_t pitch = reg_read(v, REG_BYTES_PER_LINE), offset = reg_read(v, REG_FB_OFFSET);
    if (pitch < (uint32_t)w * 4)
        pitch = (uint32_t)w * 4;
    size_t size = (size_t)pitch * (size_t)h;
    if (!v->pixels || v->mapped < offset + size) {
        uint32_t want = v->vram ? MIN(v->vram, 64u << 20) : (uint32_t)(offset + size);
        v->base = vmm_map_framebuffer(v->fb_phys, MAX(want, (uint32_t)(offset + size)));
        if (!v->base)
            return false;
        v->mapped = MAX(want, (uint32_t)(offset + size));
    }
    v->pixels = v->base + offset;
    v->w = w;
    v->h = h;
    *fb = (struct framebuffer){.base = v->pixels,
                               .width = (uint32_t)w,
                               .height = (uint32_t)h,
                               .pitch = pitch,
                               .bpp = 32,
                               .red_shift = 16,
                               .green_shift = 8,
                               .blue_shift = 0};
    vmsvga_update(v, 0, 0, w, h);
    klog("display: VMware SVGA %dx%d", w, h);
    return true;
}

void vmsvga_update(struct vmsvga *v, int x, int y, int w, int h)
{
    if (!v->pixels)
        return;
    int x1 = MIN(x + w, v->w), y1 = MIN(y + h, v->h);
    x = MAX(x, 0), y = MAX(y, 0);
    if (x1 <= x || y1 <= y)
        return;
    uint32_t cmd[5] = {CMD_UPDATE, (uint32_t)x, (uint32_t)y, (uint32_t)(x1 - x), (uint32_t)(y1 - y)};
    fifo_put(v, cmd, 5);
}

void vmsvga_off(struct vmsvga *v)
{
    fifo_sync(v);
    reg_write(v, REG_ENABLE, 0); /* back to the VGA it pretends to be, for the text console */
    v->pixels = NULL;
}
#endif
