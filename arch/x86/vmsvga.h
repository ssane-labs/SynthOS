#ifndef ARCH_X86_VMSVGA_H
#define ARCH_X86_VMSVGA_H

#include <synth/types.h>

struct pci_device;
struct framebuffer;

/* a VMware SVGA II card (VMware, VirtualBox VMSVGA, QEMU -vga vmware) */
struct vmsvga {
    uint16_t port;
    uint64_t fb_phys;
    uint32_t caps, vram, fb_size, fifo_size, mapped;
    int max_w, max_h, boot_w, boot_h, w, h;
    volatile uint32_t *fifo;
    uint8_t *base, *pixels;
};

bool vmsvga_probe(const struct pci_device *d, struct vmsvga *v);
bool vmsvga_set(struct vmsvga *v, int w, int h, struct framebuffer *fb);
void vmsvga_update(struct vmsvga *v, int x, int y, int w, int h);
void vmsvga_off(struct vmsvga *v);

#endif
