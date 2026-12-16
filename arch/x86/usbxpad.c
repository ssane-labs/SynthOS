/* Xbox controllers on USB: the Xbox 360 controller (and the many wired pads that copy it: class 0xff, subclass 0x5d,
   protocol 1) and the Xbox One and Series controllers (subclass 0x47, protocol 0xd0, GIP). They are not HID
   devices, so Windows games read them through XInput (kernel/win32/dinput.c), which asks this driver for each
   pad's state (hal_pad_state) and sets its motors (hal_pad_rumble). Up to four, numbered as they come, as XInput
   numbers players; a 360 pad's ring lights its number. 64-bit kernel only. */
#ifdef __x86_64__
#include <synth/error.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>

#include "io.h"
#include "usb.h"

#define MAX_PADS 4
#define QUEUE 4

enum { X360 = 1, XONE = 2 };

struct xpad {
    struct usb_device *dev;
    int kind, index;
    uint8_t in_ep, out_ep;
    uint8_t seq; /* GIP's packet counter */
    struct hal_pad state;
    /* packets for the OUT endpoint, sent one at a time (an endpoint takes one transfer); a rumble waiting replaces
       the one before it */
    uint8_t queue[QUEUE][16];
    uint8_t queue_len[QUEUE];
    int head, count;
    bool sending;
    bool rumble_queued;
};

static struct xpad *pads[MAX_PADS];

static bool xpad_match(const struct usb_device *dev, const struct usb_interface *intf)
{
    UNUSED(dev);
    if (intf->cls != 0xff)
        return false;
    return (intf->subclass == 0x5d && intf->protocol == 0x01) ||
           (intf->subclass == 0x47 && intf->protocol == 0xd0 && intf->number == 0);
}

static void send_next(struct xpad *p);

static void sent(struct usb_device *dev, void *ctx, const uint8_t *data, int length)
{
    UNUSED(dev), UNUSED(data), UNUSED(length);
    struct xpad *p = ctx;
    p->sending = false;
    send_next(p);
}

/* with interrupts off */
static void send_next(struct xpad *p)
{
    if (p->sending || !p->count || p->dev->gone)
        return;
    int at = p->head;
    if (p->dev->host->ops->submit(p->dev, p->out_ep, p->queue[at], p->queue_len[at], sent, p) != 0)
        return;
    p->sending = true;
    if (p->queue[at][0] == (p->kind == X360 ? 0x00 : 0x09))
        p->rumble_queued = false;
    p->head = (p->head + 1) % QUEUE;
    p->count--;
}

static void queue_packet(struct xpad *p, const uint8_t *packet, uint8_t length, bool rumble)
{
    uint32_t flags = cpu_irq_save();
    int slot = -1;
    if (rumble && p->rumble_queued) /* the newest strength is the one that counts */
        for (int i = 0, at = p->head; i < p->count && slot < 0; i++, at = (at + 1) % QUEUE)
            if (p->queue[at][0] == packet[0])
                slot = at;
    if (slot < 0 && p->count < QUEUE) {
        slot = (p->head + p->count) % QUEUE;
        p->count++;
    }
    if (slot >= 0) {
        memcpy(p->queue[slot], packet, length);
        p->queue_len[slot] = length;
        if (rumble)
            p->rumble_queued = true;
    }
    if (p->out_ep)
        send_next(p);
    cpu_irq_restore(flags);
}

static int16_t s16(const uint8_t *d)
{
    return (int16_t)(d[0] | d[1] << 8);
}

/* an Xbox 360 report: type 0, 20 bytes; its buttons are already XInput's bits */
static void report_360(struct xpad *p, const uint8_t *d, int length)
{
    if (length < 14 || d[0] != 0x00 || d[1] < 0x14)
        return;
    struct hal_pad *s = &p->state;
    s->buttons = (uint16_t)(d[2] | d[3] << 8);
    s->lt = d[4];
    s->rt = d[5];
    s->lx = s16(d + 6);
    s->ly = s16(d + 8);
    s->rx = s16(d + 10);
    s->ry = s16(d + 12);
    s->packet++;
}

/* GIP: 0x20 is the pad's input (triggers 0..1023), 0x07 the Xbox button on its own */
static void report_one(struct xpad *p, const uint8_t *d, int length)
{
    struct hal_pad *s = &p->state;
    if (length >= 5 && d[0] == 0x07) {
        s->buttons = (uint16_t)((s->buttons & ~0x400u) | (d[4] & 1 ? 0x400u : 0));
        s->packet++;
        return;
    }
    if (length < 18 || d[0] != 0x20)
        return;
    static const uint16_t first[8] = {0, 0, 0x0010 /* menu: START */, 0x0020 /* view: BACK */,
                                      0x1000,  0x2000, 0x4000, 0x8000};
    static const uint16_t second[8] = {0x0001, 0x0002, 0x0004, 0x0008, 0x0100, 0x0200, 0x0040, 0x0080};
    uint16_t b = s->buttons & 0x400;
    for (int i = 0; i < 8; i++) {
        if (d[4] & (1 << i))
            b |= first[i];
        if (d[5] & (1 << i))
            b |= second[i];
    }
    s->buttons = b;
    s->lt = (uint8_t)(((d[6] | d[7] << 8) & 0x3ff) >> 2);
    s->rt = (uint8_t)(((d[8] | d[9] << 8) & 0x3ff) >> 2);
    s->lx = s16(d + 10);
    s->ly = s16(d + 12);
    s->rx = s16(d + 14);
    s->ry = s16(d + 16);
    s->packet++;
}

static void xpad_complete(struct usb_device *dev, void *ctx, const uint8_t *data, int length)
{
    UNUSED(dev);
    struct xpad *p = ctx;
    if (p->kind == X360)
        report_360(p, data, length);
    else
        report_one(p, data, length);
}

static int xpad_attach(struct usb_device *dev, int index)
{
    const struct usb_interface *intf = &dev->interfaces[index];
    const struct usb_endpoint *in = usb_find_endpoint(intf, 3, true);
    const struct usb_endpoint *out = usb_find_endpoint(intf, 3, false);
    int slot = -1;
    for (int i = 0; i < MAX_PADS && slot < 0; i++)
        if (!pads[i])
            slot = i;
    if (!in || slot < 0 || !dev->host->ops->submit)
        return E_NOSYS;
    struct xpad *p = kzalloc(sizeof(*p));
    if (!p)
        return E_NOMEM;
    p->dev = dev;
    p->kind = intf->subclass == 0x5d ? X360 : XONE;
    p->index = slot;
    p->in_ep = in->address;
    p->out_ep = out ? out->address : 0;
    p->state.kind = (uint8_t)p->kind;
    p->state.vendor = dev->vendor;
    p->state.product = dev->product;
    uint16_t length = (uint16_t)MIN(MAX(in->max_packet & 0x7ff, 20), 64);
    int err = dev->host->ops->interrupt(dev, in->address, length, xpad_complete, p);
    if (err) {
        kfree(p);
        return err;
    }
    dev->priv[index] = p;
    pads[slot] = p;
    if (p->kind == X360) {
        const uint8_t led[3] = {0x01, 0x03, (uint8_t)(0x06 + slot)}; /* its quarter of the ring, after a flash */
        queue_packet(p, led, sizeof(led), false);
    } else {
        const uint8_t power_on[5] = {0x05, 0x20, p->seq++, 0x01, 0x00};
        queue_packet(p, power_on, sizeof(power_on), false);
    }
    klog("usb: %s controller %04x:%04x is player %d\n", p->kind == X360 ? "Xbox 360" : "Xbox One", dev->vendor,
         dev->product, slot + 1);
    return 0;
}

static void xpad_detach(struct usb_device *dev, int index)
{
    struct xpad *p = dev->priv[index];
    if (!p)
        return;
    uint32_t flags = cpu_irq_save();
    pads[p->index] = NULL;
    dev->priv[index] = NULL;
    cpu_irq_restore(flags);
    if (dev->host->ops->abort) {
        dev->host->ops->abort(dev, p->in_ep);
        if (p->out_ep)
            dev->host->ops->abort(dev, p->out_ep);
    }
    kfree(p);
}

int hal_pad_state(int index, struct hal_pad *out)
{
    if (index < 0 || index >= MAX_PADS)
        return E_INVAL;
    uint32_t flags = cpu_irq_save();
    struct xpad *p = pads[index];
    if (p)
        *out = p->state;
    cpu_irq_restore(flags);
    return p ? 0 : E_NOENT;
}

int hal_pad_rumble(int index, uint16_t low, uint16_t high)
{
    if (index < 0 || index >= MAX_PADS)
        return E_INVAL;
    uint32_t flags = cpu_irq_save();
    struct xpad *p = pads[index];
    int err = !p ? E_NOENT : !p->out_ep ? E_NOSYS : 0;
    if (!err) {
        p->state.low = low;
        p->state.high = high;
        if (p->kind == X360) {
            const uint8_t r[8] = {0x00, 0x08, 0x00, (uint8_t)(low >> 8), (uint8_t)(high >> 8), 0, 0, 0};
            queue_packet(p, r, sizeof(r), true);
        } else { /* both motors in the grips, none in the triggers, for as long as it is set */
            const uint8_t r[13] = {0x09, 0x00, p->seq++,          0x09, 0x00, 0x0f, 0x00,
                                   0x00, (uint8_t)(low / 656), (uint8_t)(high / 656), 0xff, 0x00, 0xff};
            queue_packet(p, r, sizeof(r), true);
        }
    }
    cpu_irq_restore(flags);
    return err;
}

const struct usb_driver usb_xpad_driver = {
    .name = "xpad",
    .match = xpad_match,
    .attach = xpad_attach,
    .detach = xpad_detach,
};
#endif
