#include <synth/string.h>

#include "../../arch/x86/io.h"
#include "../../arch/x86/usb.h"
#include <synth/fmt.h>
#include <synth/string.h>

#include <synth/ntk.h>

#include "win32.h"

/* the 64-bit kernel only: the 32-bit one must stay below 3.5 MiB (devices.c has its empty device tree) */
#if defined(SYNTH_X32) || defined(SYNTH_W32SIG)

/* The device tree that setupapi and cfgmgr32 show programs: the computer's PCI functions with the ids Windows
   gives them (PCI\VEN_10DE&DEV_2484&SUBSYS_...&REV_A1\3&11583659&0&08), their setup class and a few
   interfaces. Driver installers (NVIDIA, AMD, Intel and the rest) look for their hardware here, tools such as
   GPU-Z and HWiNFO list it, games find the display adapter through it. Devnode 1 is the root, device i is
   devnode i + 2. */

#define DT_MAX 96
#define SET_MAGIC 0x53455444u /* "DTES" */
#define SET_MAX DT_MAX

#define CR_SUCCESS 0u
#define CR_INVALID_POINTER 3u
#define CR_INVALID_FLAG 4u
#define CR_INVALID_DEVNODE 5u
#define CR_NO_SUCH_DEVNODE 13u
#define CR_BUFFER_SMALL 0x1au
#define CR_NO_SUCH_VALUE 0x25u
#define CR_INVALID_PROPERTY 0x35u

#define ERROR_NO_SUCH_DEVINST 0xe000020bu
#define ERROR_INVALID_REG_PROPERTY 0xe0000209u
#define ERROR_INVALID_CLASS 0xe0000206u
#define ERROR_NOT_FOUND 1168u
#define ERROR_INVALID_USER_BUFFER 1784u

#define DIGCF_PRESENT 2u
#define DIGCF_ALLCLASSES 4u
#define DIGCF_DEVICEINTERFACE 0x10u

#define REG_SZ 1u
#define REG_DWORD 4u
#define REG_MULTI_SZ 7u

#define DN_DRIVER_LOADED 0x2u
#define DN_STARTED 0x8u
#define DN_NT_ENUMERATOR 0x800000u
#define DN_NT_DRIVER 0x1000000u

struct guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};

struct dt_class {
    const char *name, *desc;
    struct guid guid;
};

enum { C_DISPLAY, C_NET, C_HDC, C_SCSI, C_USB, C_MEDIA, C_SYSTEM, C_PORTS, C_HID, C_COUNT };

static const struct dt_class classes[C_COUNT] = {
    {"Display",
     "Display adapters",
     {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}},
    {"Net",
     "Network adapters",
     {0x4d36e972, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}},
    {"hdc",
     "IDE ATA/ATAPI controllers",
     {0x4d36e96a, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}},
    {"SCSIAdapter",
     "Storage controllers",
     {0x4d36e97b, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}},
    {"USB",
     "Universal Serial Bus controllers",
     {0x36fc9e60, 0xc465, 0x11cf, {0x80, 0x56, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}}},
    {"MEDIA",
     "Sound, video and game controllers",
     {0x4d36e96c, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}},
    {"System",
     "System devices",
     {0x4d36e97d, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}},
    {"Ports",
     "Ports (COM & LPT)",
     {0x4d36e978, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}},
    {"HIDClass",
     "Human Interface Devices",
     {0x745a17a0, 0x74d3, 0x11d0, {0xb6, 0xfe, 0x00, 0xa0, 0xc9, 0x0f, 0x57, 0xda}}},
};

/* device interface classes a device can expose */
enum { I_DISPLAY, I_DISPLAY_ARRIVAL, I_NET, I_USB_HOST, I_COUNT };

/* the classes devices have from the start, then the ones drivers register (IoRegisterDeviceInterface) */
#define I_MAX 16
static int iface_count = I_COUNT;
static struct guid interfaces[I_MAX] = {
    {0x5b45201d,
     0xf2f2,
     0x4f3b,
     {0x85, 0xbb, 0x30, 0xff, 0x1f, 0x95, 0x35, 0x99}}, /* GUID_DEVINTERFACE_DISPLAY_ADAPTER */
    {0x1ca05180,
     0xa699,
     0x450a,
     {0x9a, 0x0c, 0xde, 0x4f, 0xbe, 0x3d, 0xdd, 0x89}}, /* GUID_DISPLAY_DEVICE_ARRIVAL */
    {0xcac88484,
     0x7515,
     0x4c03,
     {0x82, 0xe6, 0x71, 0xa8, 0x7a, 0xba, 0xc3, 0x61}}, /* GUID_DEVINTERFACE_NET */
    {0x3abf6f2d,
     0x71c4,
     0x462a,
     {0x8a, 0x92, 0x1e, 0x68, 0x61, 0xe6, 0xaf, 0x27}}, /* GUID_DEVINTERFACE_USB_HOST_CONTROLLER */
};

struct dt_dev {
    struct pci_info pci;
    int cls;
    uint32_t ifaces; /* bit per interface class */
    int index;       /* its number within its setup class: the driver key {class}\0000 */
    char id[96];     /* instance id */
    char desc[80];
    bool root; /* a software device an installer made (SetupDiCreateDeviceInfo): ROOT\NET\0000 */
    bool gone; /* removed: its devnode number stays taken, nothing lists it */
    char hwid[160], compat[160]; /* a root device's ids, '\n' between them */
    /* a USB device no built-in driver took (USB\\VID_0403&PID_6001\\...): the device while it is plugged in, and
       what its descriptors said */
    uint64_t usb; /* its struct usb_device (64-bit), 0 once unplugged */
    bool is_usb;
    uint16_t vid, pid, rev;
    uint8_t ucls, usub, uproto;
    int port;
    /* a HID collection (HID\\VID_1209&PID_5348\\...) on a device whose driver is a HID minidriver: hidclass in
       kernel/ntk made it, raw (no function driver), its interface GUID_DEVINTERFACE_HID */
    bool is_hid;
    uint16_t hpage, husage;
    int parent;
};

static struct dt_dev devs[DT_MAX];
static int dev_count = -1;

static const struct {
    uint16_t id;
    const char *name;
} vendors[] = {
    {0x8086, "Intel(R)"},
    {0x10de, "NVIDIA"},
    {0x1002, "AMD"},
    {0x1022, "AMD"},
    {0x10ec, "Realtek"},
    {0x14e4, "Broadcom"},
    {0x168c, "Qualcomm Atheros"},
    {0x1b21, "ASMedia"},
    {0x144d, "Samsung"},
    {0x15b7, "Western Digital"},
    {0x1987, "Phison"},
    {0x1179, "Toshiba"},
    {0x1af4, "Red Hat VirtIO"},
    {0x1b36, "Red Hat QEMU"},
    {0x15ad, "VMware"},
    {0x80ee, "VirtualBox"},
    {0x1414, "Microsoft Hyper-V"},
    {0x1106, "VIA"},
    {0x1039, "SiS"},
    {0x8087, "Intel(R)"},
};

static const char *vendor_of(uint16_t id)
{
    for (size_t i = 0; i < ARRAY_SIZE(vendors); i++)
        if (vendors[i].id == id)
            return vendors[i].name;
    return NULL;
}

static int class_of(const struct pci_info *p, const char **what, uint32_t *ifaces)
{
    uint8_t c = p->class_code, s = p->subclass;
    *ifaces = 0;
    switch (c) {
    case 0x03:
        *what = s == 0x80 ? "Display Controller" : s == 0x02 ? "3D Video Controller" : "Graphics Adapter";
        *ifaces = 1u << I_DISPLAY | 1u << I_DISPLAY_ARRIVAL;
        return C_DISPLAY;
    case 0x02:
        *what = s == 0x80 ? "Wireless Network Adapter" : "Ethernet Controller";
        *ifaces = 1u << I_NET;
        return C_NET;
    case 0x01:
        if (s == 0x01) {
            *what = "IDE Controller";
            return C_HDC;
        }
        if (s == 0x06) {
            *what = "SATA AHCI Controller";
            return C_HDC;
        }
        *what = s == 0x08 ? "NVM Express Controller" : s == 0x04 ? "RAID Controller" : "Storage Controller";
        return C_SCSI;
    case 0x0c:
        if (s == 0x03) {
            *what = p->prog_if == 0x30   ? "USB eXtensible Host Controller"
                    : p->prog_if == 0x20 ? "USB Enhanced Host Controller"
                                         : "USB Universal Host Controller";
            *ifaces = 1u << I_USB_HOST;
            return C_USB;
        }
        *what = s == 0x05 ? "SMBus Controller" : s == 0x80 ? "Serial Bus Controller" : "Bus Controller";
        return C_SYSTEM;
    case 0x04:
        *what = s == 0x03 ? "High Definition Audio Controller" : "Multimedia Device";
        return s == 0x03 ? C_SYSTEM : C_MEDIA;
    case 0x06: {
        static const char *const bridges[] = {"Host Bridge",  "ISA Bridge",        "EISA Bridge",
                                              "MCA Bridge",   "PCI-to-PCI Bridge", "PCMCIA Bridge",
                                              "NuBus Bridge", "CardBus Bridge"};
        *what = s < ARRAY_SIZE(bridges) ? bridges[s] : "Bridge";
        return C_SYSTEM;
    }
    case 0x05:
        *what = "Memory Controller";
        return C_SYSTEM;
    case 0x08:
        *what = "System Peripheral";
        return C_SYSTEM;
    case 0x0d:
        *what = "Wireless Controller";
        return C_NET;
    default:
        *what = "PCI Device";
        return C_SYSTEM;
    }
}

static void usb_sync(void);
static size_t guid_text(char *out, size_t cap, const struct guid *g, bool upper);

static void build(void)
{
    if (dev_count >= 0) {
        usb_sync();
        return;
    }
    static struct pci_info pci[DT_MAX];
    int n = pci_list(pci, DT_MAX);
    int per_class[C_COUNT] = {0};
    dev_count = 0;
    for (int i = 0; i < n; i++) {
        struct dt_dev *d = &devs[dev_count++];
        const struct pci_info *p = &pci[i];
        const char *what;
        d->pci = *p;
        d->cls = class_of(p, &what, &d->ifaces);
        d->index = per_class[d->cls]++;
        const char *v = vendor_of(p->vendor);
        ksnprintf(d->desc, sizeof(d->desc), "%s%s%s", v ? v : "", v ? " " : "", what);
        /* the parent's part as Windows makes it: a hash of the bus, "3&11583659&0" on the first one */
        uint32_t parent = p->bus ? 0x2b61e1u * (p->bus + 7u) ^ 0x9d1c5au : 0x11583659u;
        ksnprintf(d->id, sizeof(d->id), "PCI\\VEN_%04X&DEV_%04X&SUBSYS_%04X%04X&REV_%02X\\%u&%X&0&%02X",
                  p->vendor, p->device, p->subdevice, p->subvendor, p->rev, p->bus ? 4u : 3u, parent,
                  (unsigned)(p->dev << 3 | p->fn));
    }
    usb_sync();
}

/* the class an installed driver package gave a USB device, else the one its interfaces suggest */
static int usb_class(const struct dt_dev *d)
{
    char key[160], text[48];
    ksnprintf(key, sizeof(key), "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\%s", d->id);
    if (w32_reg_read(key, "ClassGUID", text, sizeof(text)) && text[0] == '{') {
        for (int c = 0; c < C_COUNT; c++) {
            char g[40];
            guid_text(g, sizeof(g), &classes[c].guid, false);
            if (!str_casecmp(g, text))
                return c;
        }
    }
    return d->ucls == 3 ? C_HID : d->ucls == 2 ? C_PORTS : C_USB;
}

/* the USB devices no built-in driver took, as they come and go: a device plugged in again on the same port
   finds its devnode (and its installed driver) again */
static void usb_sync(void)
{
    static struct usb_free now[32];
    int n = usb_free_devices(now, ARRAY_SIZE(now));
    bool seen[32] = {0};
    for (int i = 0; i < dev_count; i++) {
        struct dt_dev *d = &devs[i];
        if (!d->is_usb || !d->usb)
            continue;
        int k = 0;
        while (k < n && (now[k].handle != d->usb || now[k].vendor != d->vid || now[k].product != d->pid))
            k++;
        if (k < n) {
            seen[k] = true;
            int cls = usb_class(d); /* a driver package installed since may have given it its class */
            if (cls != d->cls) {
                d->cls = cls;
                d->index = 0;
                for (int j = 0; j < dev_count; j++)
                    d->index += &devs[j] != d && !devs[j].gone && devs[j].cls == cls;
            }
        } else {
            d->usb = 0;
            d->gone = true;
        }
    }
    for (int k = 0; k < n; k++) {
        if (seen[k])
            continue;
        const struct usb_free *u = &now[k];
        char id[96];
        ksnprintf(id, sizeof(id), "USB\\VID_%04X&PID_%04X\\5&%X&0&%d", u->vendor, u->product,
                  0x2d1a7f3u ^ (uint32_t)u->root_port * 0x10001u ^ u->route, u->port);
        struct dt_dev *d = NULL;
        for (int i = 0; i < dev_count && !d; i++)
            if (devs[i].is_usb && devs[i].gone && !str_casecmp(devs[i].id, id))
                d = &devs[i];
        if (!d) {
            if (dev_count >= DT_MAX)
                return;
            d = &devs[dev_count++];
            memset(d, 0, sizeof(*d));
            str_copy(d->id, id, sizeof(d->id));
            d->is_usb = true;
        }
        d->usb = u->handle;
        d->gone = false;
        d->vid = u->vendor;
        d->pid = u->product;
        d->rev = u->release;
        d->ucls = u->cls;
        d->usub = u->subclass;
        d->uproto = u->protocol;
        d->port = u->port;
        str_copy(d->desc, u->name[0] ? u->name : "USB Device", sizeof(d->desc));
        d->cls = usb_class(d);
        d->index = 0;
        for (int i = 0; i < dev_count; i++)
            d->index += &devs[i] != d && !devs[i].gone && devs[i].cls == d->cls;
    }
}

/* for kernel/ntk: the USB device behind a devnode, while it is plugged in */
uint64_t w32_dev_usb(int i)
{
    build();
    return i >= 0 && i < dev_count && !devs[i].gone ? devs[i].usb : 0;
}

static struct dt_dev *by_devnode(uint32_t dn)
{
    build();
    return dn >= 2 && dn < (uint32_t)dev_count + 2 && !devs[dn - 2].gone ? &devs[dn - 2] : NULL;
}

/* ---- strings ---- */

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static bool wide_eq_ascii(const WCHAR *w, const char *a)
{
    if (!w)
        return false;
    for (; *a; w++, a++)
        if (*w > 0x7f || lower(*w) != lower((unsigned char)*a))
            return false;
    return *w == 0;
}

static bool wide_prefix_ascii(const WCHAR *w, const char *a)
{
    for (; *w; w++, a++)
        if (!*a || *w > 0x7f || lower(*w) != lower((unsigned char)*a))
            return false;
    return *a == 0 || *a == '\\';
}

static void ansi_to_wide(WCHAR *w, const char *a, size_t cap)
{
    size_t i = 0;
    for (; a && a[i] && i + 1 < cap; i++)
        w[i] = (uint8_t)a[i];
    w[i] = 0;
}

static void wide_to_ansi(char *a, const WCHAR *w, size_t cap)
{
    size_t i = 0;
    for (; w && w[i] && i + 1 < cap; i++)
        a[i] = w[i] < 0x80 ? (char)w[i] : '?';
    a[i] = 0;
}

static size_t guid_text(char *out, size_t cap, const struct guid *g, bool upper)
{
    return (size_t)ksnprintf(out, cap,
                             upper ? "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}"
                                   : "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
                             g->a, g->b, g->c, g->d[0], g->d[1], g->d[2], g->d[3], g->d[4], g->d[5], g->d[6],
                             g->d[7]);
}

/* ---- properties: an SPDRP_ number gives a registry value of the device ---- */

enum {
    SPDRP_DEVICEDESC = 0,
    SPDRP_HARDWAREID = 1,
    SPDRP_COMPATIBLEIDS = 2,
    SPDRP_SERVICE = 4,
    SPDRP_CLASS = 7,
    SPDRP_CLASSGUID = 8,
    SPDRP_DRIVER = 9,
    SPDRP_MFG = 0x0b,
    SPDRP_FRIENDLYNAME = 0x0c,
    SPDRP_LOCATION_INFORMATION = 0x0d,
    SPDRP_PHYSICAL_DEVICE_OBJECT_NAME = 0x0e,
    SPDRP_BUSNUMBER = 0x15,
    SPDRP_ENUMERATOR_NAME = 0x16,
    SPDRP_ADDRESS = 0x1c,
    SPDRP_INSTALL_STATE = 0x22,
    SPDRP_LOCATION_PATHS = 0x23,
};

static const char *service_of(const struct dt_dev *d)
{
    switch (d->cls) {
    case C_DISPLAY:
        return "BasicDisplay";
    case C_NET:
        return "SynthNet";
    case C_HDC:
        return d->pci.subclass == 0x06 ? "storahci" : "pciide";
    case C_SCSI:
        return d->pci.subclass == 0x08 ? "stornvme" : "storport";
    case C_USB:
        return d->pci.prog_if == 0x30 ? "USBXHCI" : "usbehci";
    default:
        return d->pci.class_code == 0x06 && d->pci.subclass == 0x04 ? "pci" : NULL;
    }
}

/* writes the value as REG_SZ/REG_MULTI_SZ text (with '\n' between the strings of a list) or a DWORD; false
   when the device has no such value */
/* a value of the device's key under Enum, where an installed driver package (inf.c) is recorded */
static bool enum_value(const struct dt_dev *d, const char *name, char *out, size_t cap)
{
    char key[160];
    ksnprintf(key, sizeof(key), "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\%s", d->id);
    return w32_reg_read(key, name, out, cap) && out[0];
}

static bool root_property(const struct dt_dev *d, DWORD prop, char *text, size_t cap, DWORD *type,
                          DWORD *number)
{
    switch (prop) {
    case SPDRP_DEVICEDESC:
    case SPDRP_FRIENDLYNAME:
        if (!enum_value(d, prop == SPDRP_FRIENDLYNAME ? "FriendlyName" : "DeviceDesc", text, cap) &&
            !enum_value(d, "DeviceDesc", text, cap))
            str_copy(text, d->ucls == 3 ? "USB Input Device" : d->desc, cap);
        return true;
    case SPDRP_HARDWAREID:
    case SPDRP_COMPATIBLEIDS:
        *type = REG_MULTI_SZ;
        str_copy(text, prop == SPDRP_HARDWAREID ? d->hwid : d->compat, cap);
        return text[0] != 0;
    case SPDRP_SERVICE:
        return enum_value(d, "Service", text, cap);
    case SPDRP_MFG:
        if (!enum_value(d, "Mfg", text, cap))
            str_copy(text, "(Standard system devices)", cap);
        return true;
    case SPDRP_PHYSICAL_DEVICE_OBJECT_NAME:
        ksnprintf(text, cap, "\\Device\\%08x", (unsigned)(d - devs) + 0x40u);
        return true;
    case SPDRP_ENUMERATOR_NAME:
        str_copy(text, "ROOT", cap);
        return true;
    case SPDRP_INSTALL_STATE:
        *type = REG_DWORD;
        *number =
            enum_value(d, "Service", text, cap) ? 0 : 3; /* installed, or CM_INSTALL_STATE_FAILED_INSTALL */
        text[0] = 0;
        return true;
    case SPDRP_CLASS:
    case SPDRP_CLASSGUID:
    case SPDRP_DRIVER:
        return false; /* the shared cases below */
    default:
        return false;
    }
}

/* a HID collection's values, as Windows' HID class driver gives them; no service (a raw collection) */
static bool hid_property(const struct dt_dev *d, DWORD prop, char *text, size_t cap, DWORD *type, DWORD *number)
{
    switch (prop) {
    case SPDRP_DEVICEDESC:
    case SPDRP_FRIENDLYNAME:
        str_copy(text, d->desc, cap);
        return true;
    case SPDRP_HARDWAREID:
    case SPDRP_COMPATIBLEIDS:
        *type = REG_MULTI_SZ;
        str_copy(text, prop == SPDRP_HARDWAREID ? d->hwid : d->compat, cap);
        return text[0] != 0;
    case SPDRP_MFG:
        str_copy(text, "(Standard system devices)", cap);
        return true;
    case SPDRP_PHYSICAL_DEVICE_OBJECT_NAME:
        ksnprintf(text, cap, "\\Device\\_HID%08X", (unsigned)(d - devs) + 1u);
        return true;
    case SPDRP_ENUMERATOR_NAME:
        str_copy(text, "HID", cap);
        return true;
    case SPDRP_INSTALL_STATE:
        *type = REG_DWORD;
        *number = 0;
        return true;
    default:
        return false;
    }
}

/* for kernel/ntk's HID class driver: a collection comes, with the ids Windows gives it */
int w32_dev_hid_add(const struct ntk_hid_node *n)
{
    build();
    char id[96], parent[96] = "";
    if (n->parent >= 0 && n->parent < dev_count)
        str_copy(parent, devs[n->parent].id, sizeof(parent));
    uint32_t hash = 0x811c9dc5u;
    for (const char *c = parent; *c; c++)
        hash = (hash ^ (uint8_t)*c) * 0x01000193u;
    char col[12] = "";
    if (n->col >= 0)
        ksnprintf(col, sizeof(col), "&Col%02d", n->col + 1);
    ksnprintf(id, sizeof(id), "HID\\VID_%04X&PID_%04X%s\\%u&%X&0&%04X", n->vid, n->pid, col, 7u,
              hash & 0xfffffffu, n->col >= 0 ? (unsigned)n->col : 0u);
    struct dt_dev *d = NULL;
    for (int i = 0; i < dev_count && !d; i++)
        if (devs[i].is_hid && devs[i].gone && !str_casecmp(devs[i].id, id))
            d = &devs[i];
    if (!d) {
        if (dev_count >= DT_MAX)
            return -1;
        d = &devs[dev_count++];
    }
    memset(d, 0, sizeof(*d));
    str_copy(d->id, id, sizeof(d->id));
    d->is_hid = true;
    d->vid = n->vid, d->pid = n->pid, d->rev = n->ver;
    d->hpage = n->page, d->husage = n->usage;
    d->parent = n->parent;
    d->cls = C_HID;
    const char *kind = "HID_DEVICE_UP:%04X_U:%04X";
    const char *system = NULL;
    if (n->page == 1 && (n->usage == 4 || n->usage == 5))
        system = "HID_DEVICE_SYSTEM_GAME", str_copy(d->desc, "HID-compliant game controller", sizeof(d->desc));
    else if (n->page == 1 && n->usage == 2)
        system = "HID_DEVICE_SYSTEM_MOUSE", str_copy(d->desc, "HID-compliant mouse", sizeof(d->desc));
    else if (n->page == 1 && n->usage == 6)
        system = "HID_DEVICE_SYSTEM_KEYBOARD", str_copy(d->desc, "HID Keyboard Device", sizeof(d->desc));
    else if (n->page == 0x0c)
        system = "HID_DEVICE_SYSTEM_CONSUMER", str_copy(d->desc, "HID-compliant consumer control device",
                                                         sizeof(d->desc));
    else if (n->page >= 0xff00)
        str_copy(d->desc, "HID-compliant vendor-defined device", sizeof(d->desc));
    else
        str_copy(d->desc, "HID-compliant device", sizeof(d->desc));
    ksnprintf(d->hwid, sizeof(d->hwid), "HID\\VID_%04X&PID_%04X&REV_%04X%s\nHID\\VID_%04X&PID_%04X%s\n"
              "HID\\VID_%04X&UP:%04X_U:%04X", n->vid, n->pid, n->ver, col, n->vid, n->pid, col, n->vid,
              n->page, n->usage);
    size_t k = 0;
    if (system)
        k = (size_t)ksnprintf(d->compat, sizeof(d->compat), "%s\n", system);
    k += (size_t)ksnprintf(d->compat + k, sizeof(d->compat) - k, kind, n->page, n->usage);
    ksnprintf(d->compat + k, sizeof(d->compat) - k, "\nHID_DEVICE");
    d->index = 0;
    for (int i = 0; i < dev_count; i++)
        d->index += &devs[i] != d && !devs[i].gone && devs[i].cls == d->cls;
    return (int)(d - devs);
}

void w32_dev_hid_remove(int index)
{
    if (index >= 0 && index < dev_count && devs[index].is_hid) {
        devs[index].gone = true;
        devs[index].ifaces = 0;
    }
}

/* the driver of a USB device: the one a driver package installed for it, else, for a HID device (a game
   controller, a joystick, a vendor's input device), the in-box HidUsb as Windows' input.inf gives it */
static bool usb_driver_of(const struct dt_dev *d, char *text, size_t cap)
{
    if (enum_value(d, "Service", text, cap))
        return true;
    if (d->ucls != 3)
        return false;
    str_copy(text, "HidUsb", cap);
    return true;
}

/* a USB device's values, as Windows' USB hub driver gives them */
static bool usb_property(const struct dt_dev *d, DWORD prop, char *text, size_t cap, DWORD *type, DWORD *number)
{
    switch (prop) {
    case SPDRP_DEVICEDESC:
    case SPDRP_FRIENDLYNAME:
        if (!enum_value(d, prop == SPDRP_FRIENDLYNAME ? "FriendlyName" : "DeviceDesc", text, cap) &&
            !enum_value(d, "DeviceDesc", text, cap))
            str_copy(text, d->ucls == 3 ? "USB Input Device" : d->desc, cap);
        return true;
    case SPDRP_HARDWAREID:
        *type = REG_MULTI_SZ;
        ksnprintf(text, cap, "USB\\VID_%04X&PID_%04X&REV_%04X\nUSB\\VID_%04X&PID_%04X", d->vid, d->pid, d->rev,
                  d->vid, d->pid);
        return true;
    case SPDRP_COMPATIBLEIDS:
        *type = REG_MULTI_SZ;
        ksnprintf(text, cap, "USB\\Class_%02X&SubClass_%02X&Prot_%02X\nUSB\\Class_%02X&SubClass_%02X\nUSB\\Class_%02X",
                  d->ucls, d->usub, d->uproto, d->ucls, d->usub, d->ucls);
        return true;
    case SPDRP_SERVICE:
        return usb_driver_of(d, text, cap);
    case SPDRP_MFG:
        if (!enum_value(d, "Mfg", text, cap))
            str_copy(text, d->ucls == 3 ? "(Standard system devices)" : "(Standard USB Host Controller)", cap);
        return true;
    case SPDRP_LOCATION_INFORMATION:
        ksnprintf(text, cap, "Port_#%04d.Hub_#%04d", d->port, 1);
        return true;
    case SPDRP_LOCATION_PATHS:
        *type = REG_MULTI_SZ;
        ksnprintf(text, cap, "PCIROOT(0)#USBROOT(0)#USB(%d)", d->port);
        return true;
    case SPDRP_PHYSICAL_DEVICE_OBJECT_NAME:
        ksnprintf(text, cap, "\\Device\\NTPNP_USB%04d", (int)(d - devs));
        return true;
    case SPDRP_ENUMERATOR_NAME:
        str_copy(text, "USB", cap);
        return true;
    case SPDRP_ADDRESS:
        *type = REG_DWORD;
        *number = (DWORD)d->port;
        return true;
    case SPDRP_INSTALL_STATE:
        *type = REG_DWORD;
        *number = usb_driver_of(d, text, cap) ? 0 : 3;
        text[0] = 0;
        return true;
    default:
        return false;
    }
}

static bool property(const struct dt_dev *d, DWORD prop, char *text, size_t cap, DWORD *type, DWORD *number)
{
    const struct pci_info *p = &d->pci;
    *type = REG_SZ;
    text[0] = 0;
    if (d->gone)
        return false;
    if (d->root && prop != SPDRP_CLASS && prop != SPDRP_CLASSGUID && prop != SPDRP_DRIVER)
        return root_property(d, prop, text, cap, type, number);
    if (d->is_usb && prop != SPDRP_CLASS && prop != SPDRP_CLASSGUID && prop != SPDRP_DRIVER)
        return usb_property(d, prop, text, cap, type, number);
    if (d->is_hid && prop != SPDRP_CLASS && prop != SPDRP_CLASSGUID && prop != SPDRP_DRIVER)
        return hid_property(d, prop, text, cap, type, number);
    switch (prop) {
    case SPDRP_DEVICEDESC:
    case SPDRP_FRIENDLYNAME:
        if (!enum_value(d, "DeviceDesc", text, cap))
            str_copy(text, d->desc, cap);
        return true;
    case SPDRP_HARDWAREID:
        *type = REG_MULTI_SZ;
        ksnprintf(text, cap,
                  "PCI\\VEN_%04X&DEV_%04X&SUBSYS_%04X%04X&REV_%02X\nPCI\\VEN_%04X&DEV_%04X&SUBSYS_%04X%04X\n"
                  "PCI\\VEN_%04X&DEV_%04X&CC_%02X%02X%02X\nPCI\\VEN_%04X&DEV_%04X&CC_%02X%02X",
                  p->vendor, p->device, p->subdevice, p->subvendor, p->rev, p->vendor, p->device,
                  p->subdevice, p->subvendor, p->vendor, p->device, p->class_code, p->subclass, p->prog_if,
                  p->vendor, p->device, p->class_code, p->subclass);
        return true;
    case SPDRP_COMPATIBLEIDS:
        *type = REG_MULTI_SZ;
        ksnprintf(text, cap,
                  "PCI\\VEN_%04X&DEV_%04X&REV_%02X\nPCI\\VEN_%04X&DEV_%04X\nPCI\\VEN_%04X&CC_%02X%02X%02X\n"
                  "PCI\\VEN_%04X&CC_%02X%02X\nPCI\\VEN_%04X\nPCI\\CC_%02X%02X%02X\nPCI\\CC_%02X%02X",
                  p->vendor, p->device, p->rev, p->vendor, p->device, p->vendor, p->class_code, p->subclass,
                  p->prog_if, p->vendor, p->class_code, p->subclass, p->vendor, p->class_code, p->subclass,
                  p->prog_if, p->class_code, p->subclass);
        return true;
    case SPDRP_SERVICE: {
        if (enum_value(d, "Service", text, cap))
            return true;
        const char *s = service_of(d);
        if (!s)
            return false;
        str_copy(text, s, cap);
        return true;
    }
    case SPDRP_CLASS:
        str_copy(text, classes[d->cls].name, cap);
        return true;
    case SPDRP_CLASSGUID:
        guid_text(text, cap, &classes[d->cls].guid, false);
        return true;
    case SPDRP_DRIVER: {
        size_t n = guid_text(text, cap, &classes[d->cls].guid, false);
        ksnprintf(text + n, cap - n, "\\%04d", d->index);
        return true;
    }
    case SPDRP_MFG: {
        if (enum_value(d, "Mfg", text, cap))
            return true;
        const char *v = vendor_of(p->vendor);
        str_copy(text, v ? v : "(Standard system devices)", cap);
        return true;
    }
    case SPDRP_LOCATION_INFORMATION:
        ksnprintf(text, cap, "PCI bus %u, device %u, function %u", p->bus, p->dev, p->fn);
        return true;
    case SPDRP_LOCATION_PATHS:
        *type = REG_MULTI_SZ;
        ksnprintf(text, cap, "PCIROOT(0)#PCI(%02X%02X)", p->dev, p->fn);
        return true;
    case SPDRP_PHYSICAL_DEVICE_OBJECT_NAME:
        ksnprintf(text, cap, "\\Device\\NTPNP_PCI%04d", (int)(d - devs));
        return true;
    case SPDRP_ENUMERATOR_NAME:
        str_copy(text, "PCI", cap);
        return true;
    case SPDRP_BUSNUMBER:
        *type = REG_DWORD;
        *number = p->bus;
        return true;
    case SPDRP_ADDRESS:
        *type = REG_DWORD;
        *number = (uint32_t)p->dev << 16 | p->fn;
        return true;
    case SPDRP_INSTALL_STATE:
        *type = REG_DWORD;
        *number = 0; /* CM_INSTALL_STATE_INSTALLED */
        return true;
    default:
        return false;
    }
}

/* for inf.c: the devices and their properties as text, lists with '\n' between the strings */
int w32_dev_count(void)
{
    build();
    return dev_count;
}

bool w32_dev_property(int i, uint32_t prop, char *text, size_t cap)
{
    build();
    if (i < 0 || i >= dev_count)
        return false;
    DWORD type, number = 0;
    if (!property(&devs[i], prop, text, cap, &type, &number))
        return false;
    if (type == REG_DWORD)
        ksnprintf(text, cap, "%u", (unsigned)number);
    return true;
}

bool w32_dev_instance(int i, char *out, size_t cap)
{
    build();
    if (i < 0 || i >= dev_count || devs[i].gone)
        return false;
    str_copy(out, devs[i].id, cap);
    return true;
}

/* the value in the program's form: UTF-16 or ANSI text (a list ends with an extra NUL), or a DWORD; how many
   bytes it takes, whether or not it fit */
static DWORD put_value(const char *text, DWORD type, DWORD number, bool wide, uint8_t *buf, DWORD size)
{
    if (type == REG_DWORD) {
        if (buf && size >= 4)
            memcpy(buf, &number, 4);
        return 4;
    }
    size_t n = strlen(text);
    DWORD unit = wide ? 2 : 1, need = (DWORD)(n + 1 + (type == REG_MULTI_SZ)) * unit;
    if (!buf || size < need)
        return need;
    for (size_t i = 0; i <= n; i++) {
        uint16_t c = text[i] == '\n' ? 0 : (uint8_t)text[i];
        if (wide)
            memcpy(buf + i * 2, &c, 2);
        else
            buf[i] = (uint8_t)c;
    }
    if (type == REG_MULTI_SZ)
        memset(buf + (n + 1) * unit, 0, unit);
    return need;
}

/* ---- device information sets (HDEVINFO) ---- */

struct devset {
    uint32_t magic;
    bool interfaces;
    struct guid filter; /* a set made for one interface class: SetupDiEnumDeviceInterfaces looks for it */
    int count;
    uint8_t dev[SET_MAX];
};

static struct devset *set_of(HANDLE h)
{
    struct devset *s = h;
    if (!s || h == INVALID_HANDLE_VALUE || !w32_heap_owns(s, sizeof(*s)) || s->magic != SET_MAGIC) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return s;
}

static bool guid_eq(const void *a, const struct guid *b)
{
    return memcmp(a, b, sizeof(*b)) == 0;
}

static int interface_index(const void *g)
{
    for (int i = 0; i < iface_count; i++)
        if (guid_eq(g, &interfaces[i]))
            return i;
    return -1;
}

/* a driver turned one of its device's interfaces on or off: SetupDi and CM_Get_Device_Interface_List list it
 */
bool w32_dev_interface(int i, const void *guid, bool on)
{
    build();
    if (i < 0 || i >= dev_count || !guid)
        return false;
    int k = interface_index(guid);
    if (k < 0) {
        if (!on)
            return true;
        if (iface_count >= I_MAX)
            return false;
        k = iface_count++;
        memcpy(&interfaces[k], guid, sizeof(interfaces[k]));
    }
    if (on)
        devs[i].ifaces |= 1u << k;
    else
        devs[i].ifaces &= ~(1u << k);
    return true;
}

static bool enumerator_matches(const WCHAR *enumerator, const struct dt_dev *d)
{
    if (!enumerator || !enumerator[0])
        return true;
    /* an enumerator ("PCI", "ROOT") or a whole instance id */
    return wide_eq_ascii(enumerator, d->root ? "ROOT" : d->is_usb ? "USB" : d->is_hid ? "HID" : "PCI") || wide_eq_ascii(enumerator, d->id) ||
           wide_prefix_ascii(enumerator, d->id);
}

static HANDLE make_set(const void *guid, const WCHAR *enumerator, DWORD flags)
{
    build();
    struct devset *s = w32_zalloc(sizeof(*s));
    if (!s) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    s->magic = SET_MAGIC;
    s->interfaces = (flags & DIGCF_DEVICEINTERFACE) != 0;
    int iface = -1;
    if (guid && s->interfaces) {
        memcpy(&s->filter, guid, sizeof(s->filter));
        iface = interface_index(guid);
    }
    if (flags == 0 && !guid)
        return s; /* an empty list to be filled by SetupDiOpenDeviceInfo */
    for (int i = 0; i < dev_count; i++) {
        const struct dt_dev *d = &devs[i];
        if (d->gone || !enumerator_matches(enumerator, d))
            continue;
        if (s->interfaces) {
            if (guid && (iface < 0 || !(d->ifaces >> iface & 1)) && !(flags & DIGCF_ALLCLASSES))
                continue;
            if (!guid && !d->ifaces)
                continue;
        } else if (guid && !(flags & DIGCF_ALLCLASSES) && !guid_eq(guid, &classes[d->cls].guid)) {
            continue;
        }
        s->dev[s->count++] = (uint8_t)i;
    }
    return s;
}

static HANDLE WINAPI SetupDiGetClassDevsW(const void *guid, const WCHAR *enumerator, HANDLE parent,
                                          DWORD flags)
{
    UNUSED(parent);
    if (!(flags & (DIGCF_ALLCLASSES | DIGCF_DEVICEINTERFACE)) && !guid)
        flags |= DIGCF_ALLCLASSES;
    if (!flags && guid)
        flags = DIGCF_PRESENT;
    return make_set(guid, enumerator, flags ? flags : DIGCF_PRESENT);
}

static HANDLE WINAPI SetupDiGetClassDevsA(const void *guid, const char *enumerator, HANDLE parent,
                                          DWORD flags)
{
    WCHAR w[96];
    ansi_to_wide(w, enumerator, ARRAY_SIZE(w));
    return SetupDiGetClassDevsW(guid, enumerator ? w : NULL, parent, flags);
}

static HANDLE WINAPI SetupDiGetClassDevsExW(const void *guid, const WCHAR *enumerator, HANDLE parent,
                                            DWORD flags, HANDLE existing, const WCHAR *machine,
                                            void *reserved)
{
    UNUSED(reserved);
    if (machine && machine[0]) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE made = SetupDiGetClassDevsW(guid, enumerator, parent, flags);
    struct devset *into = existing && existing != INVALID_HANDLE_VALUE ? set_of(existing) : NULL;
    struct devset *from = made != INVALID_HANDLE_VALUE ? made : NULL;
    if (!into || !from)
        return made;
    for (int i = 0; i < from->count; i++) {
        bool have = false;
        for (int k = 0; k < into->count; k++)
            have |= into->dev[k] == from->dev[i];
        if (!have && into->count < SET_MAX)
            into->dev[into->count++] = from->dev[i];
    }
    from->magic = 0;
    w32_free(from);
    return existing;
}

static HANDLE WINAPI SetupDiGetClassDevsExA(const void *guid, const char *enumerator, HANDLE parent,
                                            DWORD flags, HANDLE existing, const char *machine, void *reserved)
{
    WCHAR w[96], m[2] = {(WCHAR)(machine ? (uint8_t)machine[0] : 0), 0};
    ansi_to_wide(w, enumerator, ARRAY_SIZE(w));
    return SetupDiGetClassDevsExW(guid, enumerator ? w : NULL, parent, flags, existing, m, reserved);
}

static HANDLE WINAPI SetupDiCreateDeviceInfoList(const void *guid, HANDLE parent)
{
    UNUSED(guid);
    UNUSED(parent);
    return make_set(NULL, NULL, 0);
}

static HANDLE WINAPI SetupDiCreateDeviceInfoListExW(const void *guid, HANDLE parent, const WCHAR *machine,
                                                    void *reserved)
{
    UNUSED(reserved);
    if (machine && machine[0]) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    return SetupDiCreateDeviceInfoList(guid, parent);
}

static BOOL WINAPI SetupDiDestroyDeviceInfoList(HANDLE h)
{
    struct devset *s = set_of(h);
    if (!s)
        return FALSE;
    s->magic = 0;
    w32_free(s);
    return TRUE;
}

/* SP_DEVINFO_DATA: cbSize, ClassGuid, DevInst, Reserved (a ULONG_PTR: 28 bytes for 32-bit programs, 32 for
 * 64-bit) */
static bool fill_devinfo(uint8_t *data, int dev)
{
    DWORD cb;
    memcpy(&cb, data, 4);
    if (cb != 28 && cb != 32) {
        w32_set_error(ERROR_INVALID_USER_BUFFER);
        return false;
    }
    memcpy(data + 4, &classes[devs[dev].cls].guid, 16);
    DWORD dn = (DWORD)dev + 2;
    memcpy(data + 20, &dn, 4);
    memset(data + 24, 0, cb - 24);
    return true;
}

/* the device a SP_DEVINFO_DATA names, if it belongs to the set */
static struct dt_dev *dev_of(HANDLE h, const uint8_t *data)
{
    struct devset *s = set_of(h);
    if (!s)
        return NULL;
    DWORD dn = 0;
    if (data)
        memcpy(&dn, data + 20, 4);
    for (int i = 0; i < s->count; i++)
        if (s->dev[i] + 2u == dn)
            return &devs[s->dev[i]];
    w32_set_error(ERROR_NO_SUCH_DEVINST);
    return NULL;
}

static BOOL WINAPI SetupDiEnumDeviceInfo(HANDLE h, DWORD index, uint8_t *data)
{
    struct devset *s = set_of(h);
    if (!s)
        return FALSE;
    if (!data) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (index >= (DWORD)s->count) {
        w32_set_error(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }
    return fill_devinfo(data, s->dev[index]);
}

static BOOL get_instance_id(HANDLE h, const uint8_t *data, void *buf, DWORD size, DWORD *required, bool wide)
{
    const struct dt_dev *d = dev_of(h, data);
    if (!d)
        return FALSE;
    DWORD need = (DWORD)strlen(d->id) + 1;
    if (required)
        *required = need;
    if (!buf || size < need) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (wide)
        ansi_to_wide(buf, d->id, need);
    else
        str_copy(buf, d->id, need);
    return TRUE;
}

static BOOL WINAPI SetupDiGetDeviceInstanceIdW(HANDLE h, const uint8_t *data, WCHAR *buf, DWORD size,
                                               DWORD *required)
{
    return get_instance_id(h, data, buf, size, required, true);
}

static BOOL WINAPI SetupDiGetDeviceInstanceIdA(HANDLE h, const uint8_t *data, char *buf, DWORD size,
                                               DWORD *required)
{
    return get_instance_id(h, data, buf, size, required, false);
}

static BOOL get_registry_property(HANDLE h, const uint8_t *data, DWORD prop, DWORD *type, uint8_t *buf,
                                  DWORD size, DWORD *required, bool wide)
{
    const struct dt_dev *d = dev_of(h, data);
    if (!d)
        return FALSE;
    char text[512];
    DWORD t, number = 0;
    if (!property(d, prop, text, sizeof(text), &t, &number)) {
        w32_set_error(prop > 0x30 ? ERROR_INVALID_REG_PROPERTY : ERROR_INVALID_DATA);
        return FALSE;
    }
    DWORD need = put_value(text, t, number, wide, buf, size);
    if (type)
        *type = t;
    if (required)
        *required = need;
    if (!buf || size < need) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    return TRUE;
}

static BOOL WINAPI SetupDiGetDeviceRegistryPropertyW(HANDLE h, const uint8_t *data, DWORD prop, DWORD *type,
                                                     uint8_t *buf, DWORD size, DWORD *required)
{
    return get_registry_property(h, data, prop, type, buf, size, required, true);
}

static BOOL WINAPI SetupDiGetDeviceRegistryPropertyA(HANDLE h, const uint8_t *data, DWORD prop, DWORD *type,
                                                     uint8_t *buf, DWORD size, DWORD *required)
{
    return get_registry_property(h, data, prop, type, buf, size, required, false);
}

/* DEVPKEY_Device_* (fmtid {a45c254e-df1c-4efd-8020-67d146a850e0}) as the registry properties they mirror */
static BOOL WINAPI SetupDiGetDevicePropertyW(HANDLE h, const uint8_t *data, const uint8_t *key, DWORD *type,
                                             uint8_t *buf, DWORD size, DWORD *required, DWORD flags)
{
    UNUSED(flags);
    static const uint8_t device_fmtid[16] = {0x4e, 0x25, 0x5c, 0xa4, 0x1c, 0xdf, 0xfd, 0x4e,
                                             0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0};
    const struct dt_dev *d = dev_of(h, data);
    if (!d)
        return FALSE;
    DWORD pid = 0;
    if (key)
        memcpy(&pid, key + 16, 4);
    if (!key || memcmp(key, device_fmtid, 16) != 0 || pid < 2 || pid > 0x24) {
        w32_set_error(ERROR_NOT_FOUND);
        return FALSE;
    }
    DWORD prop = pid - 2; /* DEVPKEY_Device_DeviceDesc is pid 2, the rest follow the SPDRP_ order */
    char text[512];
    DWORD t, number = 0;
    if (!property(d, prop, text, sizeof(text), &t, &number)) {
        w32_set_error(ERROR_NOT_FOUND);
        return FALSE;
    }
    DWORD need = put_value(text, t, number, true, buf, size);
    if (type) /* DEVPROP_TYPE_STRING 0x12, STRING_LIST 0x2012, UINT32 7 */
        *type = t == REG_DWORD ? 7u : t == REG_MULTI_SZ ? 0x2012u : 0x12u;
    if (required)
        *required = need;
    if (!buf || size < need) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    return TRUE;
}

static bool id_eq(const char *a, const char *b)
{
    for (; *a && lower((unsigned char)*a) == lower((unsigned char)*b); a++, b++)
        ;
    return *a == 0 && *b == 0;
}

static BOOL open_device_info(HANDLE h, const char *id, uint8_t *data)
{
    struct devset *s = set_of(h);
    if (!s)
        return FALSE;
    build();
    for (int i = 0; i < dev_count; i++) {
        if (devs[i].gone || !id_eq(devs[i].id, id))
            continue;
        bool have = false;
        for (int k = 0; k < s->count; k++)
            have |= s->dev[k] == i;
        if (!have && s->count < SET_MAX)
            s->dev[s->count++] = (uint8_t)i;
        return data ? fill_devinfo(data, i) : TRUE;
    }
    w32_set_error(ERROR_NO_SUCH_DEVINST);
    return FALSE;
}

static BOOL WINAPI SetupDiOpenDeviceInfoW(HANDLE h, const WCHAR *id, HANDLE parent, DWORD flags,
                                          uint8_t *data)
{
    UNUSED(parent);
    UNUSED(flags);
    char a[96];
    wide_to_ansi(a, id, sizeof(a));
    return open_device_info(h, a, data);
}

static BOOL WINAPI SetupDiOpenDeviceInfoA(HANDLE h, const char *id, HANDLE parent, DWORD flags, uint8_t *data)
{
    UNUSED(parent);
    UNUSED(flags);
    return open_device_info(h, id ? id : "", data);
}

/* ---- device interfaces: SP_DEVICE_INTERFACE_DATA is cbSize, InterfaceClassGuid, Flags, Reserved (28 or 32
   bytes); the n-th interface of the set is a (device, interface class) pair. Its path is the one Windows
   gives:
   \\?\pci#ven_10de&dev_2484&subsys_...#3&11583659&0&08#{5b45201d-...} ---- */

static bool nth_interface(const struct devset *s, const struct dt_dev *only, const void *guid, DWORD n,
                          int *dev, int *iface)
{
    for (int i = 0; i < s->count; i++) {
        const struct dt_dev *d = &devs[s->dev[i]];
        if (only && d != only)
            continue;
        for (int k = 0; k < iface_count; k++) {
            if (!(d->ifaces >> k & 1) || (guid && !guid_eq(guid, &interfaces[k])))
                continue;
            if (n-- == 0) {
                *dev = s->dev[i];
                *iface = k;
                return true;
            }
        }
    }
    return false;
}

static BOOL WINAPI SetupDiEnumDeviceInterfaces(HANDLE h, const uint8_t *devinfo, const void *guid,
                                               DWORD index, uint8_t *data)
{
    struct devset *s = set_of(h);
    if (!s)
        return FALSE;
    const struct dt_dev *only = devinfo ? dev_of(h, devinfo) : NULL;
    if (devinfo && !only)
        return FALSE;
    DWORD cb = 0;
    if (data)
        memcpy(&cb, data, 4);
    if (cb != 28 && cb != 32) {
        w32_set_error(ERROR_INVALID_USER_BUFFER);
        return FALSE;
    }
    int dev, iface;
    if (!nth_interface(s, only, guid, index, &dev, &iface)) {
        w32_set_error(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }
    memcpy(data + 4, &interfaces[iface], 16);
    DWORD active = 1; /* SPINT_ACTIVE */
    memcpy(data + 20, &active, 4);
    /* Reserved: which pair this is, for the detail call */
    DWORD tag = (DWORD)dev << 8 | (DWORD)iface | 0x5d000000u;
    memset(data + 24, 0, cb - 24);
    memcpy(data + 24, &tag, 4);
    return TRUE;
}

static size_t interface_path(char *out, size_t cap, const struct dt_dev *d, int iface)
{
    size_t n = 0;
    n += (size_t)ksnprintf(out, cap, "\\\\?\\");
    for (const char *c = d->id; *c && n + 1 < cap; c++)
        out[n++] = *c == '\\' ? '#' : (char)lower((unsigned char)*c);
    out[n++] = '#';
    n += guid_text(out + n, cap - n, &interfaces[iface], false);
    return n;
}

static BOOL interface_detail(HANDLE h, const uint8_t *ifdata, uint8_t *detail, DWORD size, DWORD *required,
                             uint8_t *devinfo, bool wide)
{
    struct devset *s = set_of(h);
    if (!s)
        return FALSE;
    DWORD tag = 0;
    if (ifdata)
        memcpy(&tag, ifdata + 24, 4);
    int dev = (int)(tag >> 8 & 0xff), iface = (int)(tag & 0xff);
    if ((tag & 0xff000000u) != 0x5d000000u || dev >= dev_count || iface >= iface_count) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    char path[200];
    size_t n = interface_path(path, sizeof(path), &devs[dev], iface);
    DWORD need = 4 + (DWORD)(n + 1) * (wide ? 2 : 1);
    if (required)
        *required = need;
    if (devinfo && !fill_devinfo(devinfo, dev))
        return FALSE;
    if (!detail || size < need) {
        w32_set_error(detail && size < 4 ? ERROR_INVALID_USER_BUFFER : ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    /* cbSize: 6 (W) or 5 (A) for 32-bit programs, 8 for 64-bit ones; the path starts at offset 4 either way
     */
    DWORD cb;
    memcpy(&cb, detail, 4);
    if (cb != 5 && cb != 6 && cb != 8) {
        w32_set_error(ERROR_INVALID_USER_BUFFER);
        return FALSE;
    }
    if (wide)
        ansi_to_wide((WCHAR *)(detail + 4), path, n + 1);
    else
        str_copy((char *)detail + 4, path, n + 1);
    return TRUE;
}

static BOOL WINAPI SetupDiGetDeviceInterfaceDetailW(HANDLE h, const uint8_t *ifdata, uint8_t *detail,
                                                    DWORD size, DWORD *required, uint8_t *devinfo)
{
    return interface_detail(h, ifdata, detail, size, required, devinfo, true);
}

static BOOL WINAPI SetupDiGetDeviceInterfaceDetailA(HANDLE h, const uint8_t *ifdata, uint8_t *detail,
                                                    DWORD size, DWORD *required, uint8_t *devinfo)
{
    return interface_detail(h, ifdata, detail, size, required, devinfo, false);
}

/* ---- setup classes ---- */

static int class_by_guid(const void *g)
{
    for (int i = 0; g && i < C_COUNT; i++)
        if (guid_eq(g, &classes[i].guid))
            return i;
    return -1;
}

static BOOL class_text(const void *guid, void *buf, DWORD size, DWORD *required, bool desc, bool wide)
{
    int c = class_by_guid(guid);
    if (c < 0) {
        w32_set_error(ERROR_INVALID_CLASS);
        return FALSE;
    }
    const char *t = desc ? classes[c].desc : classes[c].name;
    DWORD need = (DWORD)strlen(t) + 1;
    if (required)
        *required = need;
    if (!buf || size < need) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (wide)
        ansi_to_wide(buf, t, need);
    else
        str_copy(buf, t, need);
    return TRUE;
}

static BOOL WINAPI SetupDiClassNameFromGuidW(const void *guid, WCHAR *buf, DWORD size, DWORD *required)
{
    return class_text(guid, buf, size, required, false, true);
}

static BOOL WINAPI SetupDiClassNameFromGuidA(const void *guid, char *buf, DWORD size, DWORD *required)
{
    return class_text(guid, buf, size, required, false, false);
}

static BOOL WINAPI SetupDiGetClassDescriptionW(const void *guid, WCHAR *buf, DWORD size, DWORD *required)
{
    return class_text(guid, buf, size, required, true, true);
}

static BOOL WINAPI SetupDiGetClassDescriptionA(const void *guid, char *buf, DWORD size, DWORD *required)
{
    return class_text(guid, buf, size, required, true, false);
}

static BOOL guids_from_name(const char *name, uint8_t *out, DWORD size, DWORD *required)
{
    DWORD n = 0;
    for (int i = 0; i < C_COUNT; i++) {
        if (!id_eq(classes[i].name, name))
            continue;
        if (out && n < size)
            memcpy(out + n * 16, &classes[i].guid, 16);
        n++;
    }
    if (required)
        *required = n;
    if (n > size) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    return TRUE;
}

static BOOL WINAPI SetupDiClassGuidsFromNameW(const WCHAR *name, uint8_t *out, DWORD size, DWORD *required)
{
    char a[64];
    wide_to_ansi(a, name, sizeof(a));
    return guids_from_name(a, out, size, required);
}

static BOOL WINAPI SetupDiClassGuidsFromNameA(const char *name, uint8_t *out, DWORD size, DWORD *required)
{
    return guids_from_name(name ? name : "", out, size, required);
}

/* ---- cfgmgr32: devnode 1 is the root, every PCI function its child ---- */

static uint32_t WINAPI CM_Locate_DevNodeW(DWORD *dn, const WCHAR *id, DWORD flags)
{
    UNUSED(flags);
    if (!dn)
        return CR_INVALID_POINTER;
    build();
    if (!id || !id[0] || wide_eq_ascii(id, "HTREE\\ROOT\\0")) {
        *dn = 1;
        return CR_SUCCESS;
    }
    for (int i = 0; i < dev_count; i++)
        if (!devs[i].gone && wide_eq_ascii(id, devs[i].id)) {
            *dn = (DWORD)i + 2;
            return CR_SUCCESS;
        }
    *dn = 0;
    return CR_NO_SUCH_DEVNODE;
}

static uint32_t WINAPI CM_Locate_DevNodeA(DWORD *dn, const char *id, DWORD flags)
{
    WCHAR w[96];
    ansi_to_wide(w, id, ARRAY_SIZE(w));
    return CM_Locate_DevNodeW(dn, id ? w : NULL, flags);
}

static uint32_t WINAPI CM_Locate_DevNode_ExW(DWORD *dn, const WCHAR *id, DWORD flags, HANDLE machine)
{
    UNUSED(machine);
    return CM_Locate_DevNodeW(dn, id, flags);
}

static uint32_t WINAPI CM_Locate_DevNode_ExA(DWORD *dn, const char *id, DWORD flags, HANDLE machine)
{
    UNUSED(machine);
    return CM_Locate_DevNodeA(dn, id, flags);
}

static const char *devnode_id(DWORD dn)
{
    if (dn == 1)
        return "HTREE\\ROOT\\0";
    const struct dt_dev *d = by_devnode(dn);
    return d ? d->id : NULL;
}

static uint32_t device_id(DWORD dn, void *buf, DWORD len, bool wide)
{
    const char *id = devnode_id(dn);
    if (!id)
        return CR_INVALID_DEVNODE;
    if (!buf)
        return CR_INVALID_POINTER;
    DWORD n = (DWORD)strlen(id);
    if (len < n)
        return CR_BUFFER_SMALL;
    /* a buffer of exactly the id's length (CM_Get_Device_ID_Size) gets it without the terminating NUL */
    for (DWORD i = 0; i < n; i++) {
        if (wide)
            ((WCHAR *)buf)[i] = (uint8_t)id[i];
        else
            ((char *)buf)[i] = id[i];
    }
    if (len > n) {
        if (wide)
            ((WCHAR *)buf)[n] = 0;
        else
            ((char *)buf)[n] = 0;
    }
    return CR_SUCCESS;
}

static uint32_t WINAPI CM_Get_Device_IDW(DWORD dn, WCHAR *buf, DWORD len, DWORD flags)
{
    UNUSED(flags);
    return device_id(dn, buf, len, true);
}

static uint32_t WINAPI CM_Get_Device_IDA(DWORD dn, char *buf, DWORD len, DWORD flags)
{
    UNUSED(flags);
    return device_id(dn, buf, len, false);
}

static uint32_t WINAPI CM_Get_Device_ID_Ex(DWORD dn, WCHAR *buf, DWORD len, DWORD flags, HANDLE machine)
{
    UNUSED(machine);
    return CM_Get_Device_IDW(dn, buf, len, flags);
}

static uint32_t WINAPI CM_Get_Device_ID_Size(DWORD *len, DWORD dn, DWORD flags)
{
    UNUSED(flags);
    const char *id = devnode_id(dn);
    if (!len)
        return CR_INVALID_POINTER;
    if (!id)
        return CR_INVALID_DEVNODE;
    *len = (DWORD)strlen(id);
    return CR_SUCCESS;
}

static uint32_t WINAPI CM_Get_Parent(DWORD *out, DWORD dn, DWORD flags)
{
    UNUSED(flags);
    if (!out)
        return CR_INVALID_POINTER;
    *out = 0;
    if (dn == 1)
        return CR_NO_SUCH_DEVNODE;
    if (!by_devnode(dn))
        return CR_INVALID_DEVNODE;
    *out = 1;
    return CR_SUCCESS;
}

static uint32_t WINAPI CM_Get_Child(DWORD *out, DWORD dn, DWORD flags)
{
    UNUSED(flags);
    if (!out)
        return CR_INVALID_POINTER;
    *out = 0;
    build();
    if (dn != 1)
        return by_devnode(dn) ? CR_NO_SUCH_DEVNODE : CR_INVALID_DEVNODE;
    for (DWORD k = 2; k < (DWORD)dev_count + 2; k++)
        if (by_devnode(k)) {
            *out = k;
            return CR_SUCCESS;
        }
    return CR_NO_SUCH_DEVNODE;
}

static uint32_t WINAPI CM_Get_Sibling(DWORD *out, DWORD dn, DWORD flags)
{
    UNUSED(flags);
    if (!out)
        return CR_INVALID_POINTER;
    *out = 0;
    if (dn == 1)
        return CR_NO_SUCH_DEVNODE;
    if (!by_devnode(dn))
        return CR_INVALID_DEVNODE;
    for (DWORD k = dn + 1; k < (DWORD)dev_count + 2; k++)
        if (by_devnode(k)) {
            *out = k;
            return CR_SUCCESS;
        }
    return CR_NO_SUCH_DEVNODE;
}

static uint32_t WINAPI CM_Get_DevNode_Status(DWORD *status, DWORD *problem, DWORD dn, DWORD flags)
{
    UNUSED(flags);
    if (!status || !problem)
        return CR_INVALID_POINTER;
    if (dn != 1 && !by_devnode(dn))
        return CR_INVALID_DEVNODE;
    *status = DN_DRIVER_LOADED | DN_STARTED | DN_NT_ENUMERATOR | DN_NT_DRIVER;
    *problem = 0;
    return CR_SUCCESS;
}

/* CM_DRP_* are the SPDRP_ numbers plus one; *len is the buffer's size in, the value's size out */
static uint32_t devnode_property(DWORD dn, DWORD prop, DWORD *type, uint8_t *buf, DWORD *len, bool wide)
{
    const struct dt_dev *d = by_devnode(dn);
    if (!d)
        return dn == 1 ? CR_NO_SUCH_VALUE : CR_INVALID_DEVNODE;
    if (!len)
        return CR_INVALID_POINTER;
    if (prop == 0 || prop > 0x25)
        return CR_INVALID_PROPERTY;
    char text[512];
    DWORD t, number = 0;
    if (!property(d, prop - 1, text, sizeof(text), &t, &number))
        return CR_NO_SUCH_VALUE;
    DWORD need = put_value(text, t, number, wide, buf, *len);
    bool fit = buf && *len >= need;
    *len = need;
    if (type)
        *type = t;
    return fit ? CR_SUCCESS : CR_BUFFER_SMALL;
}

static uint32_t WINAPI CM_Get_DevNode_Registry_PropertyW(DWORD dn, DWORD prop, DWORD *type, uint8_t *buf,
                                                         DWORD *len, DWORD flags)
{
    UNUSED(flags);
    return devnode_property(dn, prop, type, buf, len, true);
}

static uint32_t WINAPI CM_Get_DevNode_Registry_PropertyA(DWORD dn, DWORD prop, DWORD *type, uint8_t *buf,
                                                         DWORD *len, DWORD flags)
{
    UNUSED(flags);
    return devnode_property(dn, prop, type, buf, len, false);
}

/* CM_GETIDLIST_FILTER_ENUMERATOR 1: filter is "PCI"; FILTER_SERVICE 2; FILTER_CLASS 0x200: a class GUID's
 * text */
static bool id_listed(const struct dt_dev *d, const char *filter, DWORD flags)
{
    if (!filter || !filter[0])
        return true;
    if (flags & 0x200u) {
        char g[40];
        guid_text(g, sizeof(g), &classes[d->cls].guid, false);
        return id_eq(g, filter);
    }
    if (flags & 2u) {
        const char *s = service_of(d);
        return s && id_eq(s, filter);
    }
    if (flags & 1u) {
        size_t n = strlen(filter);
        if (id_eq(filter, "PCI"))
            return true;
        return strlen(d->id) > n && d->id[n] == '\\' && !strncmp(d->id, filter, n);
    }
    return true;
}

static uint32_t id_list(const char *filter, void *buf, DWORD *len, DWORD cap, DWORD flags, bool wide)
{
    build();
    DWORD n = 0;
    for (int i = 0; i < dev_count; i++) {
        if (devs[i].gone || !id_listed(&devs[i], filter, flags))
            continue;
        const char *id = devs[i].id;
        size_t k = strlen(id) + 1;
        if (buf && n + k < cap) {
            for (size_t j = 0; j < k; j++) {
                if (wide)
                    ((WCHAR *)buf)[n + j] = (uint8_t)id[j];
                else
                    ((char *)buf)[n + j] = id[j];
            }
        }
        n += (DWORD)k;
    }
    n++; /* the list's closing NUL */
    if (len)
        *len = n;
    if (!buf)
        return CR_SUCCESS;
    if (n > cap)
        return CR_BUFFER_SMALL;
    if (wide)
        ((WCHAR *)buf)[n - 1] = 0;
    else
        ((char *)buf)[n - 1] = 0;
    return CR_SUCCESS;
}

static uint32_t WINAPI CM_Get_Device_ID_List_SizeW(DWORD *len, const WCHAR *filter, DWORD flags)
{
    if (!len)
        return CR_INVALID_POINTER;
    char a[96];
    wide_to_ansi(a, filter, sizeof(a));
    return id_list(a, NULL, len, 0, flags, true);
}

static uint32_t WINAPI CM_Get_Device_ID_List_SizeA(DWORD *len, const char *filter, DWORD flags)
{
    if (!len)
        return CR_INVALID_POINTER;
    return id_list(filter, NULL, len, 0, flags, false);
}

static uint32_t WINAPI CM_Get_Device_ID_ListW(const WCHAR *filter, WCHAR *buf, DWORD len, DWORD flags)
{
    if (!buf)
        return CR_INVALID_POINTER;
    char a[96];
    wide_to_ansi(a, filter, sizeof(a));
    DWORD need;
    return id_list(a, buf, &need, len, flags, true);
}

static uint32_t WINAPI CM_Get_Device_ID_ListA(const char *filter, char *buf, DWORD len, DWORD flags)
{
    if (!buf)
        return CR_INVALID_POINTER;
    DWORD need;
    return id_list(filter, buf, &need, len, flags, false);
}

/* every interface of one class (of one device, when id names it), as a list of paths */
static uint32_t interface_list(const void *guid, const char *id, void *buf, DWORD cap, DWORD *len, bool wide)
{
    build();
    DWORD n = 0;
    for (int i = 0; i < dev_count; i++) {
        if (devs[i].gone || (id && id[0] && !id_eq(devs[i].id, id)))
            continue;
        for (int k = 0; k < iface_count; k++) {
            if (!(devs[i].ifaces >> k & 1) || !guid || !guid_eq(guid, &interfaces[k]))
                continue;
            char path[200];
            size_t m = interface_path(path, sizeof(path), &devs[i], k) + 1;
            if (buf && n + m < cap)
                for (size_t j = 0; j < m; j++) {
                    if (wide)
                        ((WCHAR *)buf)[n + j] = (uint8_t)path[j];
                    else
                        ((char *)buf)[n + j] = path[j];
                }
            n += (DWORD)m;
        }
    }
    n++;
    if (len)
        *len = n;
    if (!buf)
        return CR_SUCCESS;
    if (n > cap)
        return CR_BUFFER_SMALL;
    if (wide)
        ((WCHAR *)buf)[n - 1] = 0;
    else
        ((char *)buf)[n - 1] = 0;
    return CR_SUCCESS;
}

static uint32_t WINAPI CM_Get_Device_Interface_List_SizeW(DWORD *len, const void *guid, const WCHAR *id,
                                                          DWORD flags)
{
    UNUSED(flags);
    if (!len)
        return CR_INVALID_POINTER;
    char a[96];
    wide_to_ansi(a, id, sizeof(a));
    return interface_list(guid, a, NULL, 0, len, true);
}

static uint32_t WINAPI CM_Get_Device_Interface_List_SizeA(DWORD *len, const void *guid, const char *id,
                                                          DWORD flags)
{
    UNUSED(flags);
    if (!len)
        return CR_INVALID_POINTER;
    return interface_list(guid, id, NULL, 0, len, false);
}

static uint32_t WINAPI CM_Get_Device_Interface_ListW(const void *guid, const WCHAR *id, WCHAR *buf, DWORD len,
                                                     DWORD flags)
{
    UNUSED(flags);
    if (!buf)
        return CR_INVALID_POINTER;
    char a[96];
    wide_to_ansi(a, id, sizeof(a));
    DWORD need;
    return interface_list(guid, a, buf, len, &need, true);
}

static uint32_t WINAPI CM_Get_Device_Interface_ListA(const void *guid, const char *id, char *buf, DWORD len,
                                                     DWORD flags)
{
    UNUSED(flags);
    if (!buf)
        return CR_INVALID_POINTER;
    DWORD need;
    return interface_list(guid, id, buf, len, &need, false);
}

/* ---- software devices: installers of VPN adapters, virtual audio and game controllers and the like make a
   root-enumerated device (devcon install, tapctl, SetupDiCreateDeviceInfo + DIF_REGISTERDEVICE), give it a
   hardware id, then install their INF on it (UpdateDriverForPlugAndPlayDevices, inf.c), which starts the
   driver on it (kernel/ntk). Removing it (DIF_REMOVE) takes the driver off it. ---- */

#define DICD_GENERATE_ID 1u
#define DIF_INSTALLDEVICE 2u
#define DIF_REMOVE 5u
#define DIF_PROPERTYCHANGE 0x12u
#define DIF_SELECTBESTCOMPATDRV 0x17u
#define DIF_REGISTERDEVICE 0x19u
#define ERROR_DEVINST_ALREADY_EXISTS 0xe0000207u
#define ERROR_INVALID_DEVINST_NAME 0xe0000205u

static BOOL create_device(HANDLE h, const char *name, const void *guid, const char *desc, DWORD flags,
                          uint8_t *data)
{
    struct devset *s = set_of(h);
    if (!s)
        return FALSE;
    build();
    int cls = class_by_guid(guid);
    if (!guid || !name || !name[0] || (strchr(name, '\\') && (flags & DICD_GENERATE_ID))) {
        w32_set_error(!guid ? ERROR_INVALID_CLASS : ERROR_INVALID_DEVINST_NAME);
        return FALSE;
    }
    if (dev_count >= DT_MAX || s->count >= SET_MAX) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    char id[96];
    if (flags & DICD_GENERATE_ID) { /* ROOT\NET\0000: the first number no device has */
        for (int n = 0; n < 10000; n++) {
            ksnprintf(id, sizeof(id), "ROOT\\%s\\%04d", name, n);
            for (char *c = id + 5; *c && *c != '\\'; c++)
                *c = (char)(*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
            bool taken = false;
            for (int i = 0; i < dev_count && !taken; i++)
                taken = !devs[i].gone && id_eq(devs[i].id, id);
            if (!taken)
                break;
        }
    } else {
        ksnprintf(id, sizeof(id), "%s%s", strchr(name, '\\') ? "" : "ROOT\\", name);
        for (int i = 0; i < dev_count; i++)
            if (!devs[i].gone && id_eq(devs[i].id, id)) {
                w32_set_error(ERROR_DEVINST_ALREADY_EXISTS);
                return FALSE;
            }
    }
    struct dt_dev *d = &devs[dev_count];
    memset(d, 0, sizeof(*d));
    d->root = true;
    d->cls = cls >= 0 ? cls : C_SYSTEM;
    for (int i = 0; i < dev_count; i++)
        d->index += !devs[i].gone && devs[i].cls == d->cls;
    str_copy(d->id, id, sizeof(d->id));
    str_copy(d->desc, desc && desc[0] ? desc : classes[d->cls].desc, sizeof(d->desc));
    int i = dev_count++;
    s->dev[s->count++] = (uint8_t)i;
    char key[160];
    ksnprintf(key, sizeof(key), "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\%s", d->id);
    w32_reg_write(key, "DeviceDesc", d->desc);
    return data ? fill_devinfo(data, i) : TRUE;
}

static BOOL WINAPI SetupDiCreateDeviceInfoW(HANDLE h, const WCHAR *name, const void *guid, const WCHAR *desc,
                                            HANDLE parent, DWORD flags, uint8_t *data)
{
    UNUSED(parent);
    char n[96], t[80];
    if (name)
        wide_to_ansi(n, name, sizeof(n));
    if (desc)
        wide_to_ansi(t, desc, sizeof(t));
    return create_device(h, name ? n : NULL, guid, desc ? t : NULL, flags, data);
}

static BOOL WINAPI SetupDiCreateDeviceInfoA(HANDLE h, const char *name, const void *guid, const char *desc,
                                            HANDLE parent, DWORD flags, uint8_t *data)
{
    UNUSED(parent);
    return create_device(h, name, guid, desc, flags, data);
}

/* a root device's ids (REG_MULTI_SZ) or name; other properties are the system's */
static BOOL set_property(HANDLE h, const uint8_t *data, DWORD prop, const uint8_t *buf, DWORD size, bool wide)
{
    struct dt_dev *d = dev_of(h, data);
    if (!d)
        return FALSE;
    char text[160];
    size_t n = 0, unit = wide ? 2 : 1;
    for (DWORD i = 0; buf && i + unit <= size && n + 1 < sizeof(text); i += unit) {
        uint16_t c = wide ? (uint16_t)(buf[i] | buf[i + 1] << 8) : buf[i];
        if (!c && (!n || text[n - 1] == '\n'))
            break;
        text[n++] = c ? (char)(c < 0x80 ? c : '?') : '\n';
    }
    while (n && text[n - 1] == '\n')
        n--;
    text[n] = 0;
    char key[160];
    ksnprintf(key, sizeof(key), "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\%s", d->id);
    switch (prop) {
    case SPDRP_HARDWAREID:
    case SPDRP_COMPATIBLEIDS:
        if (!d->root)
            break;
        str_copy(prop == SPDRP_HARDWAREID ? d->hwid : d->compat, text, sizeof(d->hwid));
        return TRUE;
    case SPDRP_FRIENDLYNAME:
        return w32_reg_write(key, "FriendlyName", text);
    case SPDRP_DEVICEDESC:
        if (d->root)
            str_copy(d->desc, text, sizeof(d->desc));
        return w32_reg_write(key, "DeviceDesc", text);
    default:
        break;
    }
    w32_set_error(ERROR_INVALID_REG_PROPERTY);
    return FALSE;
}

static BOOL WINAPI SetupDiSetDeviceRegistryPropertyW(HANDLE h, uint8_t *data, DWORD prop, const uint8_t *buf,
                                                     DWORD size)
{
    return set_property(h, data, prop, buf, size, true);
}

static BOOL WINAPI SetupDiSetDeviceRegistryPropertyA(HANDLE h, uint8_t *data, DWORD prop, const uint8_t *buf,
                                                     DWORD size)
{
    return set_property(h, data, prop, buf, size, false);
}

static BOOL remove_device(HANDLE h, const uint8_t *data)
{
    struct dt_dev *d = dev_of(h, data);
    if (!d)
        return FALSE;
    if (!d->root)
        return TRUE; /* a PCI function comes back at the next scan, as on Windows */
    ntk_pnp_remove_index((int)(d - devs));
    d->gone = true;
    return TRUE;
}

static BOOL WINAPI SetupDiCallClassInstaller(DWORD dif, HANDLE h, uint8_t *data)
{
    if (dif == DIF_REMOVE)
        return remove_device(h, data);
    if (!set_of(h) || (data && !dev_of(h, data)))
        return FALSE;
    switch (dif) {
    case DIF_REGISTERDEVICE:
    case DIF_INSTALLDEVICE:
    case DIF_PROPERTYCHANGE:
    case DIF_SELECTBESTCOMPATDRV:
        return TRUE;
    default:
        w32_set_error(0xe000020eu); /* ERROR_DI_DO_DEFAULT: nothing more to do */
        return FALSE;
    }
}

static BOOL WINAPI SetupDiRemoveDevice(HANDLE h, uint8_t *data)
{
    return remove_device(h, data);
}

static const struct w32_export devtree_setupapi_exports[] = {
    W32_FN(SetupDiCreateDeviceInfoW),
    W32_FN(SetupDiCreateDeviceInfoA),
    W32_FN(SetupDiSetDeviceRegistryPropertyW),
    W32_FN(SetupDiSetDeviceRegistryPropertyA),
    W32_FN(SetupDiCallClassInstaller),
    W32_FN(SetupDiRemoveDevice),
    W32_FN(SetupDiGetClassDevsW),
    W32_FN(SetupDiGetClassDevsA),
    W32_FN(SetupDiGetClassDevsExW),
    W32_FN(SetupDiGetClassDevsExA),
    W32_FN(SetupDiCreateDeviceInfoList),
    W32_FN(SetupDiCreateDeviceInfoListExW),
    W32_AS("SetupDiCreateDeviceInfoListExA", SetupDiCreateDeviceInfoListExW),
    W32_FN(SetupDiDestroyDeviceInfoList),
    W32_FN(SetupDiEnumDeviceInfo),
    W32_FN(SetupDiGetDeviceInstanceIdW),
    W32_FN(SetupDiGetDeviceInstanceIdA),
    W32_FN(SetupDiGetDeviceRegistryPropertyW),
    W32_FN(SetupDiGetDeviceRegistryPropertyA),
    W32_FN(SetupDiGetDevicePropertyW),
    W32_FN(SetupDiOpenDeviceInfoW),
    W32_FN(SetupDiOpenDeviceInfoA),
    W32_FN(SetupDiEnumDeviceInterfaces),
    W32_FN(SetupDiGetDeviceInterfaceDetailW),
    W32_FN(SetupDiGetDeviceInterfaceDetailA),
    W32_FN(SetupDiClassNameFromGuidW),
    W32_FN(SetupDiClassNameFromGuidA),
    W32_FN(SetupDiGetClassDescriptionW),
    W32_FN(SetupDiGetClassDescriptionA),
    W32_FN(SetupDiClassGuidsFromNameW),
    W32_FN(SetupDiClassGuidsFromNameA),
};

/* setupapi.dll exports the same CM_ functions as cfgmgr32.dll */
static const struct w32_export devtree_setupapi_cm_exports[] = {
    W32_FN(CM_Locate_DevNodeW),
    W32_FN(CM_Locate_DevNodeA),
    W32_FN(CM_Locate_DevNode_ExW),
    W32_FN(CM_Locate_DevNode_ExA),
    W32_FN(CM_Get_Device_IDW),
    W32_FN(CM_Get_Device_IDA),
    W32_AS("CM_Get_Device_ID_ExW", CM_Get_Device_ID_Ex),
    W32_FN(CM_Get_Device_ID_Size),
    W32_FN(CM_Get_Parent),
    W32_FN(CM_Get_Child),
    W32_FN(CM_Get_Sibling),
    W32_FN(CM_Get_DevNode_Status),
    W32_FN(CM_Get_DevNode_Registry_PropertyW),
    W32_FN(CM_Get_DevNode_Registry_PropertyA),
    W32_FN(CM_Get_Device_ID_List_SizeW),
    W32_FN(CM_Get_Device_ID_List_SizeA),
    W32_FN(CM_Get_Device_ID_ListW),
    W32_FN(CM_Get_Device_ID_ListA),
    W32_FN(CM_Get_Device_Interface_List_SizeW),
    W32_FN(CM_Get_Device_Interface_List_SizeA),
    W32_FN(CM_Get_Device_Interface_ListW),
    W32_FN(CM_Get_Device_Interface_ListA),
};

W32_EXPORTS(devtree_setupapi_cm_module, "setupapi.dll", devtree_setupapi_cm_exports);
W32_EXPORTS(devtree_setupapi_module, "setupapi.dll", devtree_setupapi_exports);

static const struct w32_export devtree_cfgmgr32_exports[] = {
    W32_FN(CM_Locate_DevNodeW),
    W32_FN(CM_Locate_DevNodeA),
    W32_FN(CM_Locate_DevNode_ExW),
    W32_FN(CM_Locate_DevNode_ExA),
    W32_FN(CM_Get_Device_IDW),
    W32_FN(CM_Get_Device_IDA),
    W32_AS("CM_Get_Device_ID_ExW", CM_Get_Device_ID_Ex),
    W32_FN(CM_Get_Device_ID_Size),
    W32_FN(CM_Get_Parent),
    W32_FN(CM_Get_Child),
    W32_FN(CM_Get_Sibling),
    W32_FN(CM_Get_DevNode_Status),
    W32_FN(CM_Get_DevNode_Registry_PropertyW),
    W32_FN(CM_Get_DevNode_Registry_PropertyA),
    W32_FN(CM_Get_Device_ID_List_SizeW),
    W32_FN(CM_Get_Device_ID_List_SizeA),
    W32_FN(CM_Get_Device_ID_ListW),
    W32_FN(CM_Get_Device_ID_ListA),
    W32_FN(CM_Get_Device_Interface_List_SizeW),
    W32_FN(CM_Get_Device_Interface_List_SizeA),
    W32_FN(CM_Get_Device_Interface_ListW),
    W32_FN(CM_Get_Device_Interface_ListA),
};

W32_EXPORTS(devtree_cfgmgr32_module, "cfgmgr32.dll", devtree_cfgmgr32_exports);

#endif
