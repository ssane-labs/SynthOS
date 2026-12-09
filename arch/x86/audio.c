#include <synth/error.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "audio.h"
#include "io.h"

/* Sound output: Intel HD Audio (hda.c) where there is one, else Intel AC'97 (ICH, older PCs and VMs) with 16-bit
   stereo PCM through a ring of 32 DMA buffers. */

#define BUFFERS 32
#define BUFFER_FRAMES 512
#define NAM_RESET 0x00
#define NAM_MASTER 0x02
#define NAM_PCM 0x18
#define NAM_EXT_ID 0x28
#define NAM_EXT_CTRL 0x2a
#define NAM_FRONT_RATE 0x2c
#define PO_BDBAR 0x10
#define PO_CIV 0x14
#define PO_LVI 0x15
#define PO_SR 0x16
#define PO_CR 0x1b
#define GLOB_CNT 0x2c
#define GLOB_STA 0x30

struct bd {
    uint32_t addr;
    uint16_t samples;
    uint16_t flags;
};

static struct {
    bool probed, ready, running;
    uint16_t nam, nabm;
    int rate;
    struct bd *list;
    int16_t *data;
    int fill, fill_frames;
} ac;

static void found(const struct pci_device *d, void *ctx)
{
    UNUSED(ctx);
    if (ac.nam || d->class_code != 0x04 || d->subclass != 0x01)
        return;
    uint32_t bar0 = pci_read(d, 0x10), bar1 = pci_read(d, 0x14);
    if (!(bar0 & 1) || !(bar1 & 1))
        return;
    pci_write(d, 0x04, pci_read(d, 0x04) | 0x05);
    ac.nam = (uint16_t)(bar0 & ~3u);
    ac.nabm = (uint16_t)(bar1 & ~3u);
}

static bool probe(int rate)
{
    ac.probed = true;
    pci_foreach(found, NULL);
    if (!ac.nam)
        return false;
    outl(ac.nabm + GLOB_CNT, 0x02);
    for (int i = 0; i < 100 && !(inl(ac.nabm + GLOB_STA) & 0x100); i++)
        hal_sleep_ms(1);
    outw(ac.nam + NAM_RESET, 1);
    hal_sleep_ms(2);
    outw(ac.nam + NAM_MASTER, 0x0000);
    outw(ac.nam + NAM_PCM, 0x0808);
    ac.rate = 48000;
    if (inw(ac.nam + NAM_EXT_ID) & 1) {
        outw(ac.nam + NAM_EXT_CTRL, (uint16_t)(inw(ac.nam + NAM_EXT_CTRL) | 1));
        outw(ac.nam + NAM_FRONT_RATE, (uint16_t)rate);
        ac.rate = inw(ac.nam + NAM_FRONT_RATE);
        if (ac.rate < 8000)
            ac.rate = 48000;
    }
    ac.list = kmalloc_pages(4096);
    ac.data = kmalloc_pages(BUFFERS * BUFFER_FRAMES * 4);
    if (!ac.list || !ac.data)
        return false;
    memset(ac.data, 0, BUFFERS * BUFFER_FRAMES * 4);
    for (int i = 0; i < BUFFERS; i++)
        ac.list[i] = (struct bd){vmm_phys(ac.data + i * BUFFER_FRAMES * 2), BUFFER_FRAMES * 2, 0};
    outb(ac.nabm + PO_CR, 0x02);
    hal_sleep_ms(1);
    outb(ac.nabm + PO_CR, 0);
    outl(ac.nabm + PO_BDBAR, vmm_phys(ac.list));
    ac.ready = true;
    klog("audio: AC'97 at io %x/%x, %d Hz", ac.nam, ac.nabm, ac.rate);
    return true;
}

static bool use_hda(int rate)
{
    static bool tried, found;
    if (!tried) {
        tried = true;
        found = !hal_safe_mode() && hda_probe(rate);
    }
    return found;
}

#ifdef __x86_64__
#define USB_AUDIO 1
#else
#define USB_AUDIO 0
#define usbaudio_present() false
#define usbaudio_name() NULL
#define usbaudio_open(rate) E_NODEV
#define usbaudio_space() 0
#define usbaudio_write(frames, count) 0
#define usbaudio_close() ((void)0)
#define usbaudio_record_present(recording) false
#define usbaudio_record_open() E_NODEV
#define usbaudio_record_read(frames, max) 0
#define usbaudio_record_close() ((void)0)
#endif

/* sound goes to a USB audio device while one is plugged in, else to the built-in one */
static bool usb_out, usb_in;
static int open_rate = 44100, input_choice = HAL_INPUT_AUTO, output_choice = HAL_INPUT_AUTO;

/* the speakers: automatic (a USB device while plugged in), the built-in sound, or the USB device */
static bool play_usb(void)
{
    return output_choice != HAL_INPUT_BUILTIN && usbaudio_present();
}

#ifdef __x86_64__
void hal_audio_output_select(int output)
{
    output_choice = output;
}

int hal_audio_output_selected(void)
{
    return output_choice;
}

bool hal_audio_output_present(int output, const char **name)
{
    bool ok = output == HAL_INPUT_USB ? usbaudio_present()
                                      : use_hda(44100) || (ac.probed ? ac.ready : probe(44100));
    if (name)
        *name = !ok                       ? NULL
                : output == HAL_INPUT_USB ? usbaudio_name()
                : use_hda(44100)          ? hda_name()
                                          : "Intel AC'97";
    return ok;
}
#endif

static int builtin_open(int rate);

int hal_audio_open(int rate)
{
    open_rate = rate;
    usb_out = false;
    if (play_usb()) {
        int got = usbaudio_open(rate);
        if (got > 0) {
            usb_out = true;
            return got;
        }
    }
    return builtin_open(rate);
}

/* the USB device went away while playing: carry on with the built-in one */
static bool on_usb(void)
{
    if (usb_out && !play_usb()) {
        usb_out = false;
        builtin_open(open_rate);
    }
    return usb_out;
}

static int builtin_open(int rate)
{
    if (use_hda(rate))
        return hda_open(rate);
    if (!ac.probed && !probe(rate))
        return E_NODEV;
    if (!ac.ready)
        return E_NODEV;
    ac.running = false;
    ac.fill_frames = 0;
    return ac.rate;
}

static int civ(void)
{
    return inb(ac.nabm + PO_CIV) % BUFFERS;
}

static int queued(void)
{
    if (!ac.running)
        return 0;
    if (inw(ac.nabm + PO_SR) & 1)
        return 0;
    int lvi = inb(ac.nabm + PO_LVI) % BUFFERS;
    return (lvi - civ() + BUFFERS) % BUFFERS + 1;
}

int hal_audio_space(void)
{
    if (on_usb())
        return usbaudio_space();
    if (use_hda(44100))
        return hda_space();
    if (!ac.ready)
        return 0;
    int q = queued();
    return MAX(0, (BUFFERS - 2 - q) * BUFFER_FRAMES - ac.fill_frames);
}

static void submit(void)
{
    outw(ac.nabm + PO_SR, 0x1c);
    outb(ac.nabm + PO_LVI, (uint8_t)ac.fill);
    ac.fill = (ac.fill + 1) % BUFFERS;
    if (!ac.running) {
        outb(ac.nabm + PO_CR, 0x01);
        ac.running = true;
    }
}

static int next_buffer(void)
{
    if (!ac.running)
        return civ();
    if (inw(ac.nabm + PO_SR) & 1)
        return (civ() + 1) % BUFFERS;
    return ac.fill;
}

int hal_audio_write(const int16_t *frames, int count)
{
    if (on_usb())
        return usbaudio_write(frames, count);
    if (use_hda(44100))
        return hda_write(frames, count);
    if (!ac.ready)
        return E_NODEV;
    int done = 0;
    while (done < count) {
        if (!ac.fill_frames) {
            if (ac.running && !(inw(ac.nabm + PO_SR) & 1) && queued() >= BUFFERS - 2)
                break;
            ac.fill = next_buffer();
        }
        int n = MIN(count - done, BUFFER_FRAMES - ac.fill_frames);
        memcpy(ac.data + (ac.fill * BUFFER_FRAMES + ac.fill_frames) * 2, frames + done * 2, (size_t)n * 4);
        ac.fill_frames += n;
        done += n;
        if (ac.fill_frames == BUFFER_FRAMES) {
            ac.fill_frames = 0;
            submit();
        }
    }
    return done;
}

void hal_audio_close(void)
{
    if (usb_out) {
        usb_out = false;
        usbaudio_close();
        return;
    }
    if (use_hda(44100)) {
        hda_close();
        return;
    }
    if (!ac.ready)
        return;
    outb(ac.nabm + PO_CR, 0);
    ac.running = false;
    ac.fill_frames = 0;
}

/* the microphone: the input chosen, or (automatic) a USB one while plugged in, else the built-in one */
bool hal_audio_input_present(int input, const char **name)
{
    bool ok = input == HAL_INPUT_USB ? usbaudio_record_present(NULL) : use_hda(44100) && hda_record_present(NULL);
    if (name)
        *name = !ok ? NULL : input == HAL_INPUT_USB ? usbaudio_name() : hda_name();
    return ok;
}

void hal_audio_input_select(int input)
{
    input_choice = input;
}

int hal_audio_input_selected(void)
{
    return input_choice;
}

static bool record_usb(void)
{
    if (input_choice == HAL_INPUT_USB)
        return true;
    return input_choice == HAL_INPUT_AUTO && usbaudio_record_present(NULL);
}

bool hal_audio_record_present(bool *recording)
{
    if (recording)
        *recording = false;
    if (record_usb())
        return usbaudio_record_present(recording);
    return use_hda(44100) && hda_record_present(recording);
}

/* 16-bit stereo frames; returns the rate, or an error when there is nothing to record from */
int hal_audio_record_open(void)
{
    usb_in = record_usb();
    if (usb_in)
        return usbaudio_record_open();
    return use_hda(44100) ? hda_record_open() : E_NODEV;
}

int hal_audio_record_read(int16_t *frames, int max)
{
    if (usb_in)
        return usbaudio_record_read(frames, max);
    return use_hda(44100) ? hda_record_read(frames, max) : 0;
}

void hal_audio_record_close(void)
{
    if (usb_in) {
        usb_in = false;
        usbaudio_record_close();
        return;
    }
    if (use_hda(44100))
        hda_record_close();
}

const char *hal_audio_name(void)
{
    if (play_usb())
        return usbaudio_name();
    if (use_hda(44100))
        return hda_name();
    if (!ac.probed)
        probe(44100);
    return ac.ready ? "Intel AC'97" : NULL;
}
