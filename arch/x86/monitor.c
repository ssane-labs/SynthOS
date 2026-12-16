/* Monitors: the EDID each one gives its display hardware (who made it, its name, size and modes), read from every
   card that passes it on, also when the system runs with no screen of its own. QEMU's standard VGA and
   bochs-display keep it in their MMIO bar, virtio-gpu answers a command for each of its displays. */

#ifdef __x86_64__

#include <synth/command.h>
#include <synth/edid.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "io.h"
#include "monitor.h"
#include "virtio_gpu.h"

int monitor_bochs_edid(const volatile uint8_t *mmio, uint8_t *buf, int cap)
{
    static const uint8_t header[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    if (!mmio || cap < 128)
        return E_NOENT;
    for (int i = 0; i < 8; i++)
        if (mmio[i] != header[i])
            return E_NOENT;
    int len = 128 * (1 + mmio[126]);
    len = MIN(MIN(len, 1024), cap & ~127);
    for (int i = 0; i < len; i++)
        buf[i] = mmio[i];
    return len;
}

struct scan {
    struct hal_monitor *out;
    int max, n;
};

static void found(const struct pci_device *d, void *ctx)
{
    struct scan *s = ctx;
    if (s->n >= s->max || d->vendor != 0x1234 || d->device != 0x1111 || d->class_code != 0x03)
        return;
    uint32_t bar2 = pci_read(d, 0x18);
    if ((bar2 & 1) || !(bar2 & ~0xfu))
        return;
    pci_write(d, 0x04, pci_read(d, 0x04) | 0x2);
    const uint8_t *mmio = vmm_map_phys(bar2 & ~0xfu, 4096);
    struct hal_monitor *m = &s->out[s->n];
    int len = monitor_bochs_edid(mmio, m->edid, (int)sizeof(m->edid));
    if (len < 128)
        return;
    m->len = (uint16_t)len;
    m->bus = d->bus, m->dev = d->dev, m->fn = d->fn, m->scanout = 0;
    str_copy(m->source, d->subclass == 0x00 ? "QEMU VGA" : "QEMU display", sizeof(m->source));
    s->n++;
}

int hal_monitors(struct hal_monitor *out, int max)
{
    struct scan s = {out, max, 0};
    pci_foreach(found, &s);
    int gpus = virtio_gpu_count();
    for (int g = 0; g < gpus; g++) {
        int scanouts = virtio_gpu_scanouts(g);
        for (int i = 0; i < scanouts && s.n < max; i++) {
            struct hal_monitor *m = &out[s.n];
            int len = virtio_gpu_edid(g, i, m->edid, (int)sizeof(m->edid));
            if (len < 128)
                continue;
            m->len = (uint16_t)len;
            m->scanout = (uint8_t)i;
            m->bus = m->dev = m->fn = 0;
            ksnprintf(m->source, sizeof(m->source), scanouts > 1 ? "Virtio GPU display %d" : "Virtio GPU", i + 1);
            s.n++;
        }
    }
    return s.n;
}

int hal_monitor_info(int index, struct edid_info *out)
{
    int r = E_NOENT;
    if (index < 0 || !out)
        return r;
    if (hal_screen_count()) {
        uint8_t *raw = kmalloc(512);
        int n = raw ? hal_screen_edid(index, raw, 512) : E_NOMEM;
        r = n >= 128 && edid_parse(raw, (size_t)n, out) == 0 ? 0 : E_NOENT;
        kfree(raw);
        return r;
    }
    struct hal_monitor *mons = kmalloc(sizeof(*mons) * 4);
    int n = mons ? hal_monitors(mons, 4) : 0;
    if (index < n && edid_parse(mons[index].edid, mons[index].len, out) == 0)
        r = 0;
    kfree(mons);
    return r;
}

static const char *maker_name(const char *id)
{
    static const struct {
        char id[4];
        const char *name;
    } makers[] = {
        {"AAC", "AcerView"}, {"ACI", "ASUS"},     {"ACR", "Acer"},       {"AOC", "AOC"},       {"APP", "Apple"},
        {"AUO", "AU Optronics"}, {"BNQ", "BenQ"}, {"BOE", "BOE"},        {"CMN", "Chimei Innolux"},
        {"DEL", "Dell"},     {"ENC", "EIZO"},     {"GSM", "LG"},         {"HPN", "HP"},        {"HWP", "HP"},
        {"IVM", "iiyama"},   {"LEN", "Lenovo"},   {"LGD", "LG Display"}, {"MEI", "Panasonic"}, {"MSI", "MSI"},
        {"NEC", "NEC"},      {"PHL", "Philips"},  {"RHT", "Red Hat"}, {"SAM", "Samsung"}, {"SDC", "Samsung Display"},
        {"SHP", "Sharp"},    {"SNY", "Sony"},     {"VSC", "ViewSonic"},  {"XMI", "Xiaomi"},
    };
    for (size_t i = 0; i < ARRAY_SIZE(makers); i++)
        if (!memcmp(makers[i].id, id, 3))
            return makers[i].name;
    return NULL;
}

static void hz(char *buf, size_t cap, uint32_t millihertz)
{
    if (millihertz % 1000 >= 5 && millihertz % 1000 <= 995)
        ksnprintf(buf, cap, "%u.%02u", millihertz / 1000, (millihertz % 1000 + 5) / 10 % 100);
    else
        ksnprintf(buf, cap, "%u", (millihertz + 500) / 1000);
}

COMMAND(monitors, "edid", "system", "monitors [-v]", "the monitors plugged in: name, maker, size and modes from their EDID")
{
    bool verbose = argc > 1 && !strcmp(argv[1], "-v");
    struct hal_monitor *mons = kmalloc(sizeof(*mons) * 4);
    struct edid_info *e = kmalloc(sizeof(*e));
    int n = mons && e ? hal_monitors(mons, 4) : 0;
    if (!n)
        sh_printf(sh, "no monitor gives its EDID%s\n", mons && e ? "" : " (out of memory)");
    for (int i = 0; i < n; i++) {
        if (edid_parse(mons[i].edid, mons[i].len, e) != 0) {
            sh_printf(sh, "%s: EDID with a bad checksum\n", mons[i].source);
            continue;
        }
        const char *maker = maker_name(e->maker);
        sh_printf(sh, "%s: %s\n", mons[i].source, e->name[0] ? e->name : "(no name)");
        sh_printf(sh, "  maker %s%s%s%s, product %04X", e->maker, maker ? " (" : "", maker ? maker : "", maker ? ")" : "",
                  e->product);
        if (e->serial_text[0])
            sh_printf(sh, ", serial %s", e->serial_text);
        else if (e->serial)
            sh_printf(sh, ", serial %u", e->serial);
        sh_printf(sh, "\n");
        int diag = edid_diagonal_tenths(e);
        if (diag)
            sh_printf(sh, "  size %u x %u mm, %d.%d inch\n", e->width_mm, e->height_mm, diag / 10, diag % 10);
        if (e->year)
            sh_printf(sh, "  made %s%u, EDID %u.%u, %s%s%s\n", e->week == 255 ? "model year " : "", e->year,
                      e->version, e->revision, e->digital ? "digital" : "analog", e->hdmi ? ", HDMI" : "",
                      e->hdr ? ", HDR" : "");
        if (e->bits)
            sh_printf(sh, "  %u bits per colour\n", e->bits);
        if (e->max_hz)
            sh_printf(sh, "  refresh %u-%u Hz\n", e->min_hz, e->max_hz);
        char rate[16];
        if (e->preferred >= 0) {
            hz(rate, sizeof(rate), e->modes[e->preferred].millihertz);
            sh_printf(sh, "  native %ux%u @ %s Hz\n", e->modes[e->preferred].width, e->modes[e->preferred].height, rate);
        }
        sh_printf(sh, "  modes:");
        for (int k = 0; k < e->mode_count; k++) {
            if (!verbose && k == 12) {
                sh_printf(sh, " (+%d, monitors -v)", e->mode_count - k);
                break;
            }
            hz(rate, sizeof(rate), e->modes[k].millihertz);
            sh_printf(sh, " %ux%u%s@%s", e->modes[k].width, e->modes[k].height,
                      e->modes[k].flags & EDID_MODE_INTERLACED ? "i" : "", rate);
        }
        sh_printf(sh, "\n");
    }
    kfree(e);
    kfree(mons);
    return n ? 0 : 1;
}

#endif
