/* NVIDIA graphics cards, the first part of their driver: which card and chip it is (PMC_BOOT_0), its memory, and
   its video BIOS, read from the card's own ROM through BAR0 (PROM at 0x300000, the way nouveau reads it) or the
   copy the PC BIOS left at C0000, with what each display output is wired to. All of it only reads the card: the
   firmware's picture on the screen stays as it is. */

#ifdef __x86_64__

#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/nvbios.h>
#include <synth/string.h>
#include <synth/shell.h>
#include <synth/vfs.h>
#include <synth/vmm.h>

#include "io.h"

#define PROM 0x300000u
#define PROM_SIZE (1u << 20)

struct nvcard {
    struct pci_device pci;
    uint64_t bar0;
    uint32_t boot0;
};

static const struct {
    uint16_t device;
    const char *name;
} products[] = {
    {0x1200, "GeForce GTX 560 Ti"},     {0x1201, "GeForce GTX 560"},       {0x1080, "GeForce GTX 580"},
    {0x1086, "GeForce GTX 570"},        {0x1187, "GeForce GTX 760"},       {0x1184, "GeForce GTX 770"},
    {0x13c2, "GeForce GTX 970"},        {0x13c0, "GeForce GTX 980"},       {0x1401, "GeForce GTX 960"},
    {0x1b80, "GeForce GTX 1080"},       {0x1b81, "GeForce GTX 1070"},      {0x1c03, "GeForce GTX 1060 6GB"},
    {0x1c02, "GeForce GTX 1060 3GB"},   {0x1c82, "GeForce GTX 1050 Ti"},   {0x1c81, "GeForce GTX 1050"},
    {0x2182, "GeForce GTX 1660 Ti"},    {0x2191, "GeForce GTX 1660 Ti (laptop)"}, {0x2184, "GeForce GTX 1660"},
    {0x21c4, "GeForce GTX 1660 SUPER"}, {0x2187, "GeForce GTX 1650 SUPER"}, {0x1f82, "GeForce GTX 1650"},
    {0x1f91, "GeForce GTX 1650 (laptop)"}, {0x1f08, "GeForce RTX 2060"},  {0x1f06, "GeForce RTX 2060 SUPER"},
    {0x1f02, "GeForce RTX 2070"},       {0x1e84, "GeForce RTX 2070 SUPER"}, {0x1e87, "GeForce RTX 2080"},
    {0x1e82, "GeForce RTX 2080"},       {0x1e07, "GeForce RTX 2080 Ti"},   {0x2503, "GeForce RTX 3060"},
    {0x2487, "GeForce RTX 3060"},       {0x2484, "GeForce RTX 3070"},      {0x2206, "GeForce RTX 3080"},
    {0x2704, "GeForce RTX 4080"},       {0x2684, "GeForce RTX 4090"},      {0x2782, "GeForce RTX 4070 Ti"},
    {0x2786, "GeForce RTX 4070"},       {0x2803, "GeForce RTX 4060 Ti"},   {0x2882, "GeForce RTX 4060"},
};

/* the chip from PMC_BOOT_0 bits 20-28 */
static void chip_name(uint32_t boot0, char *out, size_t cap)
{
    static const struct {
        uint16_t id;
        const char *name;
    } chips[] = {
        {0x0c0, "GF100"}, {0x0c4, "GF104"}, {0x0c3, "GF106"}, {0x0ce, "GF114"}, {0x0cf, "GF116"}, {0x0c8, "GF110"},
        {0x0e4, "GK104"}, {0x0e7, "GK107"}, {0x0e6, "GK106"}, {0x0f0, "GK110"}, {0x106, "GK208"},
        {0x117, "GM107"}, {0x118, "GM108"}, {0x120, "GM200"}, {0x124, "GM204"}, {0x126, "GM206"},
        {0x132, "GP102"}, {0x134, "GP104"}, {0x136, "GP106"}, {0x137, "GP107"}, {0x138, "GP108"},
        {0x162, "TU102"}, {0x164, "TU104"}, {0x166, "TU106"}, {0x167, "TU117"}, {0x168, "TU116"},
        {0x172, "GA102"}, {0x173, "GA103"}, {0x174, "GA104"}, {0x176, "GA106"}, {0x177, "GA107"},
        {0x192, "AD102"}, {0x193, "AD103"}, {0x194, "AD104"}, {0x196, "AD106"}, {0x197, "AD107"},
    };
    unsigned id = boot0 >> 20 & 0x1ff;
    const char *family = id >= 0x190   ? "Ada Lovelace"
                         : id >= 0x170 ? "Ampere"
                         : id >= 0x160 ? "Turing"
                         : id >= 0x140 ? "Volta"
                         : id >= 0x130 ? "Pascal"
                         : id >= 0x110 ? "Maxwell"
                         : id >= 0x0e0 ? "Kepler"
                         : id >= 0x0c0 ? "Fermi"
                                       : "older";
    const char *name = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(chips); i++)
        if (chips[i].id == id)
            name = chips[i].name;
    if (name)
        ksnprintf(out, cap, "%s (%s), chip %03X revision %02X", name, family, id, boot0 & 0xff);
    else
        ksnprintf(out, cap, "%s, chip %03X revision %02X", family, id, boot0 & 0xff);
}

static volatile uint32_t *reg(const struct nvcard *c, uint32_t offset, uint32_t size)
{
    return vmm_map_uncached(c->bar0 + offset, size); /* registers: never cached */
}

/* video memory in MB: Turing and later keep it at 0x1183a4; Fermi and Kepler in each memory partition at
   0x11020c (nouveau's gf100 ram); 0 unknown */
static uint32_t vram_mb(const struct nvcard *c)
{
    unsigned id = c->boot0 >> 20 & 0x1ff;
    if (id >= 0x160) {
        volatile uint32_t *r = reg(c, 0x118000, 0x1000);
        return r ? r[0x3a4 / 4] : 0;
    }
    if (id >= 0x0c0 && id < 0x110) {
        volatile uint32_t *top = reg(c, 0x022000, 0x1000);
        if (!top)
            return 0;
        uint32_t parts = top[0x438 / 4], masked = top[0x554 / 4], total = 0;
        for (uint32_t i = 0; i < parts && i < 16; i++) {
            if (masked & (1u << i))
                continue;
            volatile uint32_t *p = reg(c, 0x110000 + i * 0x1000, 0x1000);
            total += p ? p[0x20c / 4] : 0;
        }
        return total;
    }
    return 0;
}

/* a ROM image of the card within buf: 55 AA on a 512-byte boundary with a PCI data structure of NVIDIA's (Turing
   and later put a header of their own, NVGI, before it) */
static const uint8_t *find_image(const uint8_t *buf, size_t len, size_t *left)
{
    for (size_t at = 0; at + 0x40 <= len; at += 512) {
        if (buf[at] != 0x55 || buf[at + 1] != 0xaa)
            continue;
        size_t pcir = at + (size_t)(buf[at + 0x18] | buf[at + 0x19] << 8);
        if (pcir + 8 <= len && !memcmp(buf + pcir, "PCIR", 4) && buf[pcir + 4] == 0xde && buf[pcir + 5] == 0x10) {
            *left = len - at;
            return buf + at;
        }
    }
    return NULL;
}

/* the video BIOS through PROM: the ROM's shadow in PCI config 0x50 is switched off while reading, as nouveau does */
static size_t read_prom(const struct nvcard *c, uint8_t *buf)
{
    volatile uint32_t *rom = reg(c, PROM, PROM_SIZE);
    if (!rom)
        return 0;
    uint32_t shadow = pci_read(&c->pci, 0x50);
    pci_write(&c->pci, 0x50, shadow & ~1u);
    size_t n = 0;
    for (; n < PROM_SIZE; n += 4) {
        uint32_t w = rom[n / 4];
        memcpy(buf + n, &w, 4);
    }
    pci_write(&c->pci, 0x50, shadow);
    return n;
}

struct scan {
    struct nvcard cards[4];
    int n;
};

static void found(const struct pci_device *d, void *ctx)
{
    struct scan *s = ctx;
    if (d->vendor != 0x10de || d->class_code != 0x03 || s->n >= (int)ARRAY_SIZE(s->cards))
        return;
    struct nvcard *c = &s->cards[s->n];
    c->pci = *d;
    if (!pci_bar_base(d, 0x10, &c->bar0) || !c->bar0)
        return;
    pci_write(d, 0x04, pci_read(d, 0x04) | 0x2); /* memory space on */
    volatile uint32_t *r = reg(c, 0, 0x1000);
    c->boot0 = r ? r[0] : 0;
    if (c->boot0 == 0 || c->boot0 == 0xffffffffu)
        return;
    s->n++;
}

static void print_bios(struct shell *sh, const struct nvbios_info *bios, const char *from)
{
    sh_printf(sh, "  video BIOS %s (%u KB image) from %s, DCB %u.%u\n", bios->version[0] ? bios->version : "?",
              bios->image_size / 1024, from, bios->dcb_version >> 4, bios->dcb_version & 0xf);
    for (int k = 0; k < bios->output_count; k++) {
        const struct nvbios_output *o = &bios->outputs[k];
        sh_printf(sh, "  output %d: %s on connector %u (%s), I2C port %u, heads %x\n", k + 1,
                  nvbios_output_type(o->type), o->connector, nvbios_connector_type(o->conn_type), o->i2c, o->heads);
    }
}

/* gpu FILE: a video BIOS saved to a file (GPU-Z, nvflash --save), read the same way */
static int bios_file(struct shell *sh, const char *name)
{
    char path[PATH_MAX_LEN];
    int err = sh_resolve(sh, name, path, sizeof(path));
    char *data = NULL;
    size_t len = 0;
    if (!err)
        err = vfs_read_all(path, &data, &len);
    if (err)
        return sh_fs_error(sh, "gpu", name, err);
    size_t left = 0;
    const uint8_t *image = find_image((const uint8_t *)data, len, &left);
    struct nvbios_info *bios = kmalloc(sizeof(*bios));
    int rc = 0;
    if (!bios)
        rc = sh_error(sh, "gpu", "out of memory");
    else if (!image || nvbios_parse(image, left, bios) != 0)
        rc = sh_error(sh, "gpu", "%s: not a video BIOS of an NVIDIA card", name);
    else {
        sh_printf(sh, "%s:\n", name);
        print_bios(sh, bios, "the file");
    }
    kfree(bios);
    kfree(data);
    return rc;
}

COMMAND(gpu, "lsgpu", "system", "gpu [rom-file]",
        "the NVIDIA graphics cards: chip, memory, video BIOS and display outputs; or a video BIOS saved to a file")
{
    if (argc > 1)
        return bios_file(sh, argv[1]);
    struct scan *s = kzalloc(sizeof(*s));
    if (!s)
        return sh_error(sh, "gpu", "out of memory");
    pci_foreach(found, s);
    if (!s->n)
        sh_puts(sh, "no NVIDIA graphics card\n");
    uint8_t *buf = s->n ? kmalloc(PROM_SIZE) : NULL;
    struct nvbios_info *bios = s->n ? kmalloc(sizeof(*bios)) : NULL;
    for (int i = 0; i < s->n; i++) {
        const struct nvcard *c = &s->cards[i];
        const char *product = "NVIDIA graphics card";
        uint16_t sub = (uint16_t)(pci_read(&c->pci, 0x2c) & 0xffff);
        for (size_t k = 0; k < ARRAY_SIZE(products); k++)
            if (products[k].device == c->pci.device)
                product = products[k].name;
        char chip[64];
        chip_name(c->boot0, chip, sizeof(chip));
        sh_printf(sh, "%s [10DE:%04X, made by %04X] at PCI %02x:%02x.%u\n", product, c->pci.device, sub, c->pci.bus,
                  c->pci.dev, c->pci.fn);
        sh_printf(sh, "  %s\n", chip);
        uint32_t mb = vram_mb(c);
        if (mb && mb < (1u << 20))
            sh_printf(sh, "  memory %u MB\n", mb);
        if (!buf || !bios)
            continue;
        size_t len = read_prom(c, buf), left = 0;
        const uint8_t *image = find_image(buf, len, &left);
        const char *from = "the card's ROM";
        if (!image && c->pci.subclass == 0x00 && !(x86_boot_info()->flags & BOOT_UEFI)) {
            const uint8_t *legacy = vmm_map_phys(0xc0000, 0x20000);
            if (legacy) {
                memcpy(buf, legacy, 0x20000);
                image = find_image(buf, 0x20000, &left);
                from = "the copy at C0000";
            }
        }
        if (!image || nvbios_parse(image, left, bios) != 0)
            sh_printf(sh, "  video BIOS: not readable\n");
        else
            print_bios(sh, bios, from);
    }
    kfree(bios);
    kfree(buf);
    kfree(s);
    return 0;
}

#endif
