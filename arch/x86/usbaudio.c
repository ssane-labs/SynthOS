/* USB audio, class 1 (headsets, USB speakers and microphones, most USB sound cards and DACs): 16-bit PCM, mono or
   stereo, over isochronous endpoints. Sound plays through the last USB audio device plugged in while it is there;
   its microphone is one of the inputs to choose from. 64-bit kernel only (xHCI isochronous streams). */
#ifdef __x86_64__
#include <synth/error.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>

#include "audio.h"
#include "io.h"
#include "usb.h"

#define FIFO 16384u /* stereo frames, about a third of a second at 48 kHz */
#define MAX_RATES 8

struct stream {
    bool present;
    uint8_t interface, alt, channels;
    bool rate_control;
    uint32_t rates[MAX_RATES], rate_min, rate_max;
    int rate_count; /* 0: anything from rate_min to rate_max */
    struct usb_endpoint ep;
    /* while running */
    bool running;
    uint32_t rate, period_us, acc;
    int16_t *fifo;
    volatile uint32_t rd, wr;
};

struct uac {
    struct usb_device *dev;
    struct stream out, in;
};

static struct uac *current;

static uint32_t le24(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
}

static bool takes(const struct stream *s, uint32_t rate)
{
    if (!s->rate_count)
        return rate >= s->rate_min && rate <= s->rate_max;
    for (int i = 0; i < s->rate_count; i++)
        if (s->rates[i] == rate)
            return true;
    return false;
}

/* the alternate settings of streaming interfaces: a PCM 16-bit one per direction, stereo before mono, the one with
   48 kHz before others */
static void parse(struct uac *u, const uint8_t *p, int length)
{
    struct stream cand = {0};
    int cls = 0, sub = 0, pcm = 0;
    for (int at = 0; at + 2 <= length;) {
        int len = p[at], type = p[at + 1];
        if (len < 2 || at + len > length)
            break;
        const uint8_t *d = p + at;
        if (type == 4 && len >= 9) {
            memset(&cand, 0, sizeof(cand));
            cand.interface = d[2];
            cand.alt = d[3];
            cls = d[5];
            sub = d[6];
            pcm = 0;
        } else if (cls == 1 && sub == 2 && cand.alt && type == 0x24 && len >= 7 && d[2] == 1) {
            pcm = (d[5] | d[6] << 8) == 1;
        } else if (cls == 1 && sub == 2 && cand.alt && type == 0x24 && len >= 8 && d[2] == 2 && d[3] == 1) {
            cand.channels = d[4];
            if (d[5] != 2 || d[6] != 16 || !d[4] || d[4] > 2)
                pcm = 0;
            if (!d[7] && len >= 14) {
                cand.rate_min = le24(d + 8);
                cand.rate_max = le24(d + 11);
            }
            for (int i = 0; i < d[7] && i < MAX_RATES && 8 + i * 3 + 3 <= len; i++)
                cand.rates[cand.rate_count++] = le24(d + 8 + i * 3);
        } else if (cls == 1 && sub == 2 && cand.alt && type == 5 && len >= 7 && (d[3] & 3) == 1 && pcm) {
            cand.ep.address = d[2];
            cand.ep.attributes = d[3];
            cand.ep.max_packet = (uint16_t)(d[4] | d[5] << 8);
            cand.ep.interval = d[6];
            cand.present = true;
            struct stream *s = d[2] & USB_DIR_IN ? &u->in : &u->out;
            bool better = !s->present || (cand.channels == 2 && s->channels != 2) ||
                          (cand.channels == s->channels && takes(&cand, 48000) && !takes(s, 48000));
            if (better)
                *s = cand;
        } else if (type == 0x25 && len >= 4 && d[2] == 1 && cand.present) {
            struct stream *s = cand.ep.address & USB_DIR_IN ? &u->in : &u->out;
            if (s->interface == cand.interface && s->alt == cand.alt)
                s->rate_control = d[3] & 1;
        }
        at += len;
    }
}

static bool match(const struct usb_device *dev, const struct usb_interface *intf)
{
    return intf->cls == 1 && intf->subclass == 1 && dev->host->ops->iso_start;
}

static int attach(struct usb_device *dev, int interface)
{
    (void)interface;
    uint8_t head[9];
    int err = usb_control(dev, USB_DIR_IN, USB_GET_DESCRIPTOR, 0x0200, 0, head, 9);
    if (err)
        return err;
    uint16_t total = (uint16_t)MIN(head[2] | head[3] << 8, 4096);
    uint8_t *config = kmalloc(total);
    struct uac *u = kzalloc(sizeof(*u));
    if (!config || !u || (err = usb_control(dev, USB_DIR_IN, USB_GET_DESCRIPTOR, 0x0200, 0, config, total))) {
        kfree(config);
        kfree(u);
        return err ? err : E_NOMEM;
    }
    parse(u, config, total);
    kfree(config);
    if (!u->out.present && !u->in.present) {
        kfree(u);
        return E_NODEV;
    }
    u->dev = dev;
    dev->priv[interface] = u;
    if (current)
        klog("usb audio: %s now plays instead of %s", dev->name, current->dev->name);
    current = u;
    klog("usb audio: %s: %s%s%s", dev->name, u->out.present ? "output" : "",
         u->out.present && u->in.present ? ", " : "", u->in.present ? "microphone" : "");
    return 0;
}

static void stop(struct uac *u, struct stream *s)
{
    if (!s->running)
        return;
    s->running = false;
    u->dev->host->ops->iso_stop(u->dev, &s->ep);
    if (!u->dev->gone)
        usb_control(u->dev, USB_REQ_INTERFACE, 11, 0, s->interface, NULL, 0);
    kfree(s->fifo);
    s->fifo = NULL;
}

static void detach(struct usb_device *dev, int interface)
{
    struct uac *u = dev->priv[interface];
    if (!u)
        return;
    if (current == u)
        current = NULL;
    stop(u, &u->out);
    stop(u, &u->in);
    kfree(u);
    dev->priv[interface] = NULL;
}

const struct usb_driver usb_audio_driver = {"usb-audio", match, attach, detach};

/* frames in the packet due now: the rate over the service interval, the remainder carried */
static uint32_t frames_due(struct stream *s)
{
    s->acc += s->rate * s->period_us;
    uint32_t n = s->acc / 1000000u;
    s->acc %= 1000000u;
    return n;
}

static int out_packet(void *ctx, uint8_t *packet, int room)
{
    struct stream *s = ctx;
    uint32_t n = frames_due(s), bytes = 2u * s->channels;
    n = MIN(n, (uint32_t)room / bytes);
    int16_t *o = (int16_t *)packet;
    for (uint32_t i = 0; i < n; i++) {
        int16_t l = 0, r = 0;
        if (s->rd != s->wr) {
            l = s->fifo[(s->rd % FIFO) * 2];
            r = s->fifo[(s->rd % FIFO) * 2 + 1];
            s->rd++;
        }
        if (s->channels == 2) {
            o[i * 2] = l;
            o[i * 2 + 1] = r;
        } else {
            o[i] = (int16_t)(((int32_t)l + r) / 2);
        }
    }
    return (int)(n * bytes);
}

static int in_packet(void *ctx, uint8_t *packet, int length)
{
    struct stream *s = ctx;
    const int16_t *p = (const int16_t *)packet;
    int frames = length / (2 * s->channels);
    for (int i = 0; i < frames; i++) {
        if (s->wr - s->rd >= FIFO)
            s->rd++; /* nobody reads: the oldest goes */
        int16_t l = p[i * s->channels], r = s->channels == 2 ? p[i * 2 + 1] : l;
        s->fifo[(s->wr % FIFO) * 2] = l;
        s->fifo[(s->wr % FIFO) * 2 + 1] = r;
        cpu_barrier();
        s->wr++;
    }
    return 0;
}

static int start(struct uac *u, struct stream *s, uint32_t want)
{
    if (s->running)
        stop(u, s);
    uint32_t rate = takes(s, want) ? want : takes(s, 48000) ? 48000 : takes(s, 44100) ? 44100
                                                                  : s->rate_count ? s->rates[0] : s->rate_max;
    struct usb_device *dev = u->dev;
    int err = usb_control(dev, USB_REQ_INTERFACE, 11, s->alt, s->interface, NULL, 0);
    if (!err && s->rate_control) {
        uint8_t f[3] = {(uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16)};
        usb_control(dev, USB_REQ_CLASS | USB_REQ_ENDPOINT, 1, 0x0100, s->ep.address, f, 3);
    }
    if (err)
        return err;
    s->fifo = kzalloc(FIFO * 2 * sizeof(int16_t));
    if (!s->fifo)
        return E_NOMEM;
    s->rate = rate;
    s->period_us = (dev->speed == USB_HIGH || dev->speed == USB_SUPER ? 125u : 1000u)
                   << (MIN(MAX(s->ep.interval, 1), 16) - 1);
    s->acc = 0;
    s->rd = s->wr = 0;
    s->running = true;
    err = dev->host->ops->iso_start(dev, &s->ep, s == &u->out ? out_packet : in_packet, s);
    if (err) {
        s->running = false;
        kfree(s->fifo);
        s->fifo = NULL;
        return err;
    }
    klog("usb audio: %s %s at %u Hz", dev->name, s == &u->out ? "playing" : "recording", (unsigned)rate);
    return (int)rate;
}

bool usbaudio_present(void)
{
    return current && current->out.present;
}

const char *usbaudio_name(void)
{
    return current ? current->dev->name : NULL;
}

int usbaudio_open(int rate)
{
    return usbaudio_present() ? start(current, &current->out, (uint32_t)rate) : E_NODEV;
}

int usbaudio_space(void)
{
    if (!current || !current->out.running)
        return E_NODEV;
    struct stream *s = &current->out;
    return (int)(FIFO - (s->wr - s->rd));
}

int usbaudio_write(const int16_t *frames, int count)
{
    if (!current || !current->out.running)
        return E_NODEV;
    struct stream *s = &current->out;
    int n = 0;
    for (; n < count && s->wr - s->rd < FIFO; n++) {
        s->fifo[(s->wr % FIFO) * 2] = frames[n * 2];
        s->fifo[(s->wr % FIFO) * 2 + 1] = frames[n * 2 + 1];
        cpu_barrier();
        s->wr++;
    }
    return n;
}

void usbaudio_close(void)
{
    if (current)
        stop(current, &current->out);
}

bool usbaudio_record_present(bool *recording)
{
    if (recording)
        *recording = current && current->in.running;
    return current && current->in.present;
}

int usbaudio_record_open(void)
{
    return current && current->in.present ? start(current, &current->in, 48000) : E_NODEV;
}

int usbaudio_record_read(int16_t *frames, int max)
{
    if (!current || !current->in.running)
        return 0;
    struct stream *s = &current->in;
    int n = 0;
    for (; n < max && s->rd != s->wr; n++) {
        frames[n * 2] = s->fifo[(s->rd % FIFO) * 2];
        frames[n * 2 + 1] = s->fifo[(s->rd % FIFO) * 2 + 1];
        s->rd++;
    }
    return n;
}

void usbaudio_record_close(void)
{
    if (current)
        stop(current, &current->in);
}
#endif
