/* WMI (root\cimv2): the classes programs read about the machine (operating system, computer, processor, BIOS,
   board, display, network, disks, memory, processes), answered from what the system knows when a query runs.
   IWbemLocator::ConnectServer gives IWbemServices; ExecQuery takes simple WQL (SELECT ... FROM class [WHERE
   prop = value [AND ...]]), CreateInstanceEnum and GetObject a class or a path, and the enumerator hands out
   IWbemClassObject instances whose Get and Next give VARIANTs. One implementation serves 32-bit programs (a
   vtable of gate functions) and 64-bit ones (stubs), the pointer size taken from the process. */

#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/log.h>
#include <synth/net.h>
#include <synth/string.h>

#include "win64.h"

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 32-bit kernel has no WMI */

#include <synth/gui.h>

#define S_OK 0u
#define S_FALSE 1u
#define E_NOINTERFACE 0x80004002u
#define E_POINTER 0x80004003u
#define E_OUTOFMEMORY 0x8007000eu
#define WBEM_E_NOT_FOUND 0x80041002u
#define WBEM_E_INVALID_PARAMETER 0x80041008u
#define WBEM_E_INVALID_CLASS 0x80041010u
#define WBEM_E_NOT_SUPPORTED 0x8004100cu
#define WBEM_E_INVALID_QUERY 0x80041017u
#define WBEM_E_INVALID_NAMESPACE 0x8004100eu
#define WBEM_S_NO_MORE_DATA 0x40005u

#define GUID(d1, d2, d3, a, b, c, d, e, f, g, h)                                                             \
    {                                                                                                        \
        (uint8_t)(d1), (uint8_t)((d1) >> 8), (uint8_t)((d1) >> 16), (uint8_t)((d1) >> 24), (uint8_t)(d2),    \
            (uint8_t)((d2) >> 8), (uint8_t)(d3), (uint8_t)((d3) >> 8), a, b, c, d, e, f, g, h                \
    }

static const uint8_t clsid_locator[16] =
    GUID(0x4590f811, 0x1d3a, 0x11d0, 0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24);

/* ---- instances: a class name and its properties */

enum ptype { P_STR = 8, P_BOOL = 11, P_U16 = 18, P_U32 = 19, P_U64 = 21, P_DATE = 101 };
#define P_ARRAY 0x2000

struct prop {
    const char *name;
    uint32_t type; /* CIMTYPE */
    uint64_t num;
    char *text; /* strings; for arrays the items, each ending in '\n' */
};

#define MAX_PROPS 48

struct inst {
    const char *cls;
    int n;
    struct prop p[MAX_PROPS];
};

static void add(struct inst *in, const char *name, uint32_t type, uint64_t num, const char *text)
{
    if (in->n >= MAX_PROPS)
        return;
    struct prop *p = &in->p[in->n++];
    p->name = name;
    p->type = type;
    p->num = num;
    p->text = NULL;
    if (text) {
        size_t len = strlen(text) + 1;
        p->text = w32_alloc(len);
        if (p->text)
            memcpy(p->text, text, len);
    }
}

static void add_str(struct inst *in, const char *name, const char *v)
{
    add(in, name, P_STR, 0, v);
}

static void add_u32(struct inst *in, const char *name, uint32_t v)
{
    add(in, name, P_U32, v, NULL);
}

static void add_bool(struct inst *in, const char *name, bool v)
{
    add(in, name, P_BOOL, v, NULL);
}

static void add_u64(struct inst *in, const char *name, uint64_t v)
{
    char t[24];
    ksnprintf(t, sizeof(t), "%llu", (unsigned long long)v);
    add(in, name, P_U64, v, t);
}

/* a string array: items separated by '\n' (an empty list is NULL) */
static void add_list(struct inst *in, const char *name, const char *items)
{
    add(in, name, P_STR | P_ARRAY, 0, items && *items ? items : NULL);
}

static void inst_free(struct inst *in)
{
    for (int i = 0; i < in->n; i++)
        w32_free(in->p[i].text);
    w32_free(in);
}

static const struct prop *find_prop(const struct inst *in, const char *name)
{
    for (int i = 0; i < in->n; i++)
        if (!str_casecmp(in->p[i].name, name))
            return &in->p[i];
    return NULL;
}

/* ---- what the machine is */

typedef BOOL WINAPI (*name_fn)(char *, DWORD *);
typedef BOOL WINAPI (*memory_fn)(uint32_t *);
typedef BOOL WINAPI (*space_fn)(const char *, uint64_t *, uint64_t *, uint64_t *);
typedef void WINAPI (*filetime_fn)(uint64_t *);

static void computer_name(char *out, DWORD cap)
{
    name_fn fn = (name_fn)w32_builtin_lookup("kernel32.dll", "GetComputerNameA");
    if (!fn || !fn(out, &cap))
        str_copy(out, "SYNTH", cap);
}

static void memory(uint64_t *total, uint64_t *avail)
{
    uint32_t st[16] = {64};
    memory_fn fn = (memory_fn)w32_builtin_lookup("kernel32.dll", "GlobalMemoryStatusEx");
    *total = *avail = 0;
    if (fn && fn(st)) {
        memcpy(total, &st[2], 8);
        memcpy(avail, &st[4], 8);
    }
}

static uint64_t now_filetime(void)
{
    uint64_t ft = 0;
    filetime_fn fn = (filetime_fn)w32_builtin_lookup("kernel32.dll", "GetSystemTimeAsFileTime");
    if (fn)
        fn(&ft);
    return ft;
}

/* CIM_DATETIME: yyyymmddHHMMSS.mmmmmm+UUU, from a FILETIME */
static void cim_date(uint64_t ft, char *out, size_t cap)
{
    uint64_t secs = ft / 10000000u;
    int64_t days = (int64_t)(secs / 86400) - 134774; /* 1601-01-01 to 1970-01-01 */
    uint32_t rest = (uint32_t)(secs % 86400);
    int64_t z = days + 719468, era = z / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    int64_t y = (int64_t)yoe + era * 400 + (m <= 2);
    ksnprintf(out, cap, "%04d%02u%02u%02u%02u%02u.000000+000", (int)y, m, d, rest / 3600, rest / 60 % 60,
              rest % 60);
}

static void cpu_vendor(char *vendor)
{
    uint32_t r[4];
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(0), "c"(0));
    memcpy(vendor, &r[1], 4);
    memcpy(vendor + 4, &r[3], 4);
    memcpy(vendor + 8, &r[2], 4);
    vendor[12] = 0;
}

static uint32_t cpu_mhz(void)
{
    const char *at = strstr(hal_machine(), "@ ");
    uint32_t mhz = at ? (uint32_t)(str_to_long(at + 2, NULL, 10) * 1000) : 2000;
    if (at && strchr(at, '.'))
        mhz += (uint32_t)str_to_long(strchr(at, '.') + 1, NULL, 10) * 10;
    return mhz;
}

struct x32k_net_info {
    uint32_t ip, mask, gateway, dns;
    uint8_t mac[6];
    uint8_t wireless, up, dhcp, configured;
    uint64_t rx_bytes, tx_bytes;
    char name[16];
};
bool x32k_net_info(int index, struct x32k_net_info *out);

/* ---- the classes: each fills up to max instances and says how many */

typedef int (*class_fn)(struct inst **out, int max);

static struct inst *new_inst(const char *cls)
{
    struct inst *in = w32_zalloc(sizeof(*in));
    if (in) {
        in->cls = cls;
        add_str(in, "__CLASS", cls);
        add_str(in, "__NAMESPACE", "ROOT\\cimv2");
    }
    return in;
}

static int c_os(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_OperatingSystem") : NULL;
    if (!in)
        return 0;
    char name[64], t[64];
    uint64_t total, avail;
    computer_name(name, sizeof(name));
    memory(&total, &avail);
    uint64_t now = now_filetime();
    add_str(in, "Caption", "Microsoft Windows 10 Pro");
    add_str(in, "Name", "Microsoft Windows 10 Pro|C:\\Windows|\\Device\\Harddisk0\\Partition1");
    add_str(in, "Version", "10.0.19045");
    add_str(in, "BuildNumber", "19045");
    add_str(in, "BuildType", "Multiprocessor Free");
    add_str(in, "OSArchitecture", "64-bit");
    add_str(in, "Manufacturer", "Microsoft Corporation");
    add_str(in, "CSName", name);
    add_str(in, "CSDVersion", NULL);
    add_u32(in, "OSType", 18);
    add_u32(in, "ProductType", 1);
    add_u32(in, "OSLanguage", 1033);
    add_str(in, "Locale", "0409");
    add_str(in, "CountryCode", "1");
    add_str(in, "CodeSet", "1252");
    add_u32(in, "ServicePackMajorVersion", 0);
    add_u32(in, "ServicePackMinorVersion", 0);
    add_str(in, "SystemDirectory", "C:\\Windows\\system32");
    add_str(in, "WindowsDirectory", "C:\\Windows");
    add_str(in, "SystemDrive", "C:");
    add_str(in, "BootDevice", "\\Device\\HarddiskVolume1");
    add_str(in, "SerialNumber", "00330-80000-00000-AA000");
    add_str(in, "RegisteredUser", "SynthOS");
    add_str(in, "Organization", "");
    add_str(in, "Status", "OK");
    add_bool(in, "Primary", true);
    add_u64(in, "TotalVisibleMemorySize", total / 1024);
    add_u64(in, "FreePhysicalMemory", avail / 1024);
    add_u64(in, "TotalVirtualMemorySize", total / 1024);
    add_u64(in, "FreeVirtualMemory", avail / 1024);
    add_u32(in, "NumberOfProcesses", 1);
    add_u32(in, "NumberOfUsers", 1);
    cim_date(now - hal_ticks_ms() * 10000ull, t, sizeof(t));
    add(in, "LastBootUpTime", P_DATE, 0, t);
    cim_date(now, t, sizeof(t));
    add(in, "LocalDateTime", P_DATE, 0, t);
    add(in, "InstallDate", P_DATE, 0, "20240101000000.000000+000");
    add_u32(in, "CurrentTimeZone", 0);
    out[0] = in;
    return 1;
}

static int c_computer(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_ComputerSystem") : NULL;
    if (!in)
        return 0;
    char name[64];
    uint64_t total, avail;
    computer_name(name, sizeof(name));
    memory(&total, &avail);
    const char *user = w32_getenv("USERNAME");
    char who[96];
    ksnprintf(who, sizeof(who), "%s\\%s", name, user ? user : "root");
    add_str(in, "Name", name);
    add_str(in, "Caption", name);
    add_str(in, "DNSHostName", name);
    add_str(in, "Domain", "WORKGROUP");
    add_str(in, "Workgroup", "WORKGROUP");
    add_bool(in, "PartOfDomain", false);
    add_u32(in, "DomainRole", 0);
    add_str(in, "Manufacturer", "SynthOS");
    add_str(in, "Model", "SynthOS PC");
    add_str(in, "SystemFamily", "SynthOS");
    add_str(in, "SystemType", "x64-based PC");
    add_str(in, "PrimaryOwnerName", "SynthOS");
    add_str(in, "UserName", who);
    add_u64(in, "TotalPhysicalMemory", total);
    add_u32(in, "NumberOfProcessors", 1);
    add_u32(in, "NumberOfLogicalProcessors", (uint32_t)MAX(hal_cpu_count(), 1));
    add_u32(in, "PCSystemType", 1);
    add_bool(in, "HypervisorPresent", false);
    add_str(in, "Status", "OK");
    out[0] = in;
    return 1;
}

static int c_processor(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_Processor") : NULL;
    if (!in)
        return 0;
    char vendor[13], id[40], caption[80];
    uint32_t r[4];
    cpu_vendor(vendor);
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(1), "c"(0));
    uint32_t family = r[0] >> 8 & 15, model = r[0] >> 4 & 15;
    if (family == 15)
        family += r[0] >> 20 & 0xff;
    if (family >= 6)
        model |= (r[0] >> 16 & 15) << 4;
    ksnprintf(id, sizeof(id), "%08X%08X", r[3], r[0]);
    ksnprintf(caption, sizeof(caption), "Intel64 Family %u Model %u Stepping %u", family, model, r[0] & 15);
    uint32_t cpus = (uint32_t)MAX(hal_cpu_count(), 1);
    add_str(in, "Name", hal_machine());
    add_str(in, "Caption", caption);
    add_str(in, "Description", caption);
    add_str(in, "Manufacturer", vendor);
    add_str(in, "DeviceID", "CPU0");
    add_str(in, "ProcessorId", id);
    add_str(in, "SocketDesignation", "CPU 0");
    add(in, "Architecture", P_U16, 9, NULL);
    add(in, "AddressWidth", P_U16, 64, NULL);
    add(in, "DataWidth", P_U16, 64, NULL);
    add(in, "Family", P_U16, family == 6 ? 198 : 2, NULL);
    add(in, "Level", P_U16, family, NULL);
    add(in, "ProcessorType", P_U16, 3, NULL);
    add_u32(in, "NumberOfCores", cpus);
    add_u32(in, "NumberOfEnabledCore", cpus);
    add_u32(in, "NumberOfLogicalProcessors", cpus);
    add_u32(in, "ThreadCount", cpus);
    add_u32(in, "MaxClockSpeed", cpu_mhz());
    add_u32(in, "CurrentClockSpeed", cpu_mhz());
    add_u32(in, "L2CacheSize", 1024);
    add_u32(in, "L3CacheSize", 8192);
    add(in, "LoadPercentage", P_U16, 5, NULL);
    add_bool(in, "VirtualizationFirmwareEnabled", false);
    add_str(in, "Status", "OK");
    out[0] = in;
    return 1;
}

static int c_bios(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_BIOS") : NULL;
    if (!in)
        return 0;
    add_str(in, "Manufacturer", "SynthOS");
    add_str(in, "Name", "SynthOS firmware");
    add_str(in, "Caption", "SynthOS firmware");
    add_str(in, "Version", "SYNTH  - 1");
    add_str(in, "SMBIOSBIOSVersion", "1.0");
    add(in, "SMBIOSMajorVersion", P_U16, 3, NULL);
    add(in, "SMBIOSMinorVersion", P_U16, 0, NULL);
    add_str(in, "SerialNumber", "SYNTH-0001");
    add(in, "ReleaseDate", P_DATE, 0, "20240101000000.000000+000");
    add_bool(in, "PrimaryBIOS", true);
    add_str(in, "Status", "OK");
    out[0] = in;
    return 1;
}

static int c_board(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_BaseBoard") : NULL;
    if (!in)
        return 0;
    add_str(in, "Manufacturer", "SynthOS");
    add_str(in, "Product", "SynthOS PC");
    add_str(in, "SerialNumber", "SYNTH-0001");
    add_str(in, "Version", "1.0");
    add_str(in, "Tag", "Base Board");
    add_str(in, "Status", "OK");
    out[0] = in;
    return 1;
}

static int c_product(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_ComputerSystemProduct") : NULL;
    if (!in)
        return 0;
    add_str(in, "Name", "SynthOS PC");
    add_str(in, "Vendor", "SynthOS");
    add_str(in, "Version", "1.0");
    add_str(in, "IdentifyingNumber", "SYNTH-0001");
    add_str(in, "UUID", "5A1E0000-0000-4000-8000-000000000001");
    out[0] = in;
    return 1;
}

static int c_video(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_VideoController") : NULL;
    if (!in)
        return 0;
    int w = 0, h = 0;
    wm_screen_size(&w, &h);
    char mode[48];
    ksnprintf(mode, sizeof(mode), "%d x %d x 4294967296 colors", w, h);
    add_str(in, "Name", "Microsoft Basic Display Adapter");
    add_str(in, "Caption", "Microsoft Basic Display Adapter");
    add_str(in, "Description", "Microsoft Basic Display Adapter");
    add_str(in, "VideoProcessor", "Microsoft Basic Display Adapter");
    add_str(in, "AdapterCompatibility", "(Standard display types)");
    add_str(in, "AdapterDACType", "Internal");
    add_str(in, "DeviceID", "VideoController1");
    add_str(in, "PNPDeviceID", "PCI\\VEN_1414&DEV_008C&SUBSYS_00000000&REV_00\\3&0&0&10");
    add_str(in, "DriverVersion", "10.0.19041.1");
    add(in, "DriverDate", P_DATE, 0, "20060621000000.000000-000");
    add_str(in, "InfFilename", "display.inf");
    add_u32(in, "AdapterRAM", 256u << 20);
    add_u32(in, "CurrentHorizontalResolution", (uint32_t)w);
    add_u32(in, "CurrentVerticalResolution", (uint32_t)h);
    add_u32(in, "CurrentBitsPerPixel", 32);
    add_u32(in, "CurrentRefreshRate", 60);
    add_u32(in, "MaxRefreshRate", 60);
    add_u64(in, "CurrentNumberOfColors", 4294967296ull);
    add_str(in, "VideoModeDescription", mode);
    add(in, "Availability", P_U16, 3, NULL);
    add_str(in, "Status", "OK");
    out[0] = in;
    return 1;
}

static void ip_list(char *out, size_t cap, uint32_t ip)
{
    out[0] = 0;
    if (ip) {
        net_format_ip(ip, out, cap);
        size_t n = strlen(out);
        if (n + 1 < cap)
            out[n] = '\n', out[n + 1] = 0;
    }
}

static void mac_text(const uint8_t *mac, char *out, size_t cap)
{
    ksnprintf(out, cap, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* Win32_NetworkAdapterConfiguration (config) or Win32_NetworkAdapter */
static int network(struct inst **out, int max, bool config)
{
    int n = 0;
    struct x32k_net_info net;
    char name[64];
    computer_name(name, sizeof(name));
    for (int i = 0; n < max && i < 8 && x32k_net_info(i, &net); i++) {
        struct inst *in = new_inst(config ? "Win32_NetworkAdapterConfiguration" : "Win32_NetworkAdapter");
        if (!in)
            break;
        char t[64], guid[48];
        const char *desc = net.wireless ? "SynthOS Wi-Fi adapter" : "SynthOS Ethernet adapter";
        ksnprintf(guid, sizeof(guid), "{5A1E0000-0000-4000-8000-0000000000%02X}", i + 1);
        add_str(in, config ? "Description" : "Name", desc);
        add_str(in, config ? "Caption" : "Description", desc);
        add_u32(in, config ? "Index" : "DeviceID", (uint32_t)i + 1);
        add_u32(in, "InterfaceIndex", (uint32_t)i + 1);
        mac_text(net.mac, t, sizeof(t));
        add_str(in, "MACAddress", t);
        add_str(in, config ? "SettingID" : "GUID", guid);
        add_str(in, "ServiceName", net.wireless ? "SynthWlan" : "SynthNet");
        if (config) {
            bool on = net.up && net.ip;
            add_bool(in, "IPEnabled", on);
            add_bool(in, "DHCPEnabled", net.dhcp);
            ip_list(t, sizeof(t), net.ip);
            add_list(in, "IPAddress", t);
            ip_list(t, sizeof(t), net.ip ? net.mask : 0);
            add_list(in, "IPSubnet", t);
            ip_list(t, sizeof(t), net.gateway);
            add_list(in, "DefaultIPGateway", t);
            ip_list(t, sizeof(t), net.dns);
            add_list(in, "DNSServerSearchOrder", t);
            if (net.dhcp && net.gateway) {
                net_format_ip(net.gateway, t, sizeof(t));
                add_str(in, "DHCPServer", t);
            }
            add_str(in, "DNSHostName", name);
            add_str(in, "DNSDomain", NULL);
            add_u32(in, "IPConnectionMetric", 25);
            add_u32(in, "MTU", 1500);
        } else {
            add_str(in, "NetConnectionID", net.wireless ? "Wi-Fi" : "Ethernet");
            add_str(in, "AdapterType", "Ethernet 802.3");
            add(in, "AdapterTypeId", P_U16, net.wireless ? 9 : 0, NULL);
            add_str(in, "Manufacturer", "SynthOS");
            add_str(in, "ProductName", desc);
            add_str(in, "PNPDeviceID", net.wireless ? "PCI\\VEN_8086&DEV_2723" : "PCI\\VEN_8086&DEV_100E");
            add_bool(in, "NetEnabled", net.up);
            add_bool(in, "PhysicalAdapter", true);
            add(in, "NetConnectionStatus", P_U16, net.up && net.ip ? 2 : 7, NULL);
            add_u64(in, "Speed", 1000000000ull);
        }
        out[n++] = in;
    }
    return n;
}

static int c_netconfig(struct inst **out, int max)
{
    return network(out, max, true);
}

static int c_netadapter(struct inst **out, int max)
{
    return network(out, max, false);
}

/* fixed disks: C: and each /mnt/<letter> the system has */
static int c_logical_disk(struct inst **out, int max)
{
    int n = 0;
    DWORD mask = w32_drive_mask();
    space_fn space = (space_fn)w32_builtin_lookup("kernel32.dll", "GetDiskFreeSpaceExA");
    for (int d = 2; d < 26 && n < max; d++) {
        if (!(mask & (1u << d)))
            continue;
        struct inst *in = new_inst("Win32_LogicalDisk");
        if (!in)
            break;
        char id[4] = {(char)('A' + d), ':', 0}, root[4] = {(char)('A' + d), ':', '\\', 0};
        uint64_t avail = 0, total = 0, free = 0;
        if (space)
            space(root, &avail, &total, &free);
        add_str(in, "DeviceID", id);
        add_str(in, "Caption", id);
        add_str(in, "Name", id);
        add_u32(in, "DriveType", 3);
        add_u32(in, "MediaType", 12);
        add_str(in, "FileSystem", "NTFS");
        add_str(in, "VolumeName", d == 2 ? "SynthOS" : "");
        add_str(in, "VolumeSerialNumber", "5A1E0001");
        add_u64(in, "Size", total);
        add_u64(in, "FreeSpace", free);
        out[n++] = in;
    }
    return n;
}

static int c_disk_drive(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_DiskDrive") : NULL;
    if (!in)
        return 0;
    uint64_t avail = 0, total = 0, free = 0;
    space_fn space = (space_fn)w32_builtin_lookup("kernel32.dll", "GetDiskFreeSpaceExA");
    if (space)
        space("C:\\", &avail, &total, &free);
    add_str(in, "Model", "SynthOS Virtual Disk");
    add_str(in, "Caption", "SynthOS Virtual Disk");
    add_str(in, "DeviceID", "\\\\.\\PHYSICALDRIVE0");
    add_str(in, "InterfaceType", "IDE");
    add_str(in, "MediaType", "Fixed hard disk media");
    add_str(in, "SerialNumber", "SYNTH0001");
    add_str(in, "FirmwareRevision", "1.0");
    add_u32(in, "Index", 0);
    add_u32(in, "Partitions", 1);
    add_u64(in, "Size", total);
    add_str(in, "Status", "OK");
    out[0] = in;
    return 1;
}

static int c_memory(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_PhysicalMemory") : NULL;
    if (!in)
        return 0;
    uint64_t total, avail;
    memory(&total, &avail);
    add_str(in, "BankLabel", "BANK 0");
    add_str(in, "DeviceLocator", "DIMM 0");
    add_str(in, "Manufacturer", "SynthOS");
    add_str(in, "PartNumber", "SYNTH-RAM");
    add_str(in, "Tag", "Physical Memory 0");
    add_u64(in, "Capacity", total);
    add_u32(in, "Speed", 3200);
    add_u32(in, "ConfiguredClockSpeed", 3200);
    add(in, "FormFactor", P_U16, 8, NULL);
    add(in, "MemoryType", P_U16, 0, NULL);
    add_u32(in, "SMBIOSMemoryType", 26);
    out[0] = in;
    return 1;
}

static int c_process(struct inst **out, int max)
{
    struct inst *in = max ? new_inst("Win32_Process") : NULL;
    if (!in)
        return 0;
    const struct w32_image *img = w32->images;
    while (img && img->dll)
        img = img->next;
    const char *self = img ? img->path : "program.exe", *base = self;
    for (const char *p = self; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p + 1;
    add_str(in, "Name", base);
    add_str(in, "Caption", base);
    add_str(in, "ExecutablePath", self);
    add_u32(in, "ProcessId", w32_current_pid());
    add_u32(in, "ParentProcessId", 4);
    add_u32(in, "ThreadCount", 1);
    add_u32(in, "SessionId", 1);
    out[0] = in;
    return 1;
}

/* classes that exist but have nothing on this machine */
static int c_none(struct inst **out, int max)
{
    UNUSED(out);
    UNUSED(max);
    return 0;
}

static const struct wclass {
    const char *name;
    class_fn fn;
} classes[] = {
    {"Win32_OperatingSystem", c_os},
    {"Win32_ComputerSystem", c_computer},
    {"Win32_Processor", c_processor},
    {"Win32_BIOS", c_bios},
    {"Win32_BaseBoard", c_board},
    {"Win32_ComputerSystemProduct", c_product},
    {"Win32_VideoController", c_video},
    {"Win32_NetworkAdapterConfiguration", c_netconfig},
    {"Win32_NetworkAdapter", c_netadapter},
    {"Win32_LogicalDisk", c_logical_disk},
    {"Win32_DiskDrive", c_disk_drive},
    {"Win32_PhysicalMemory", c_memory},
    {"Win32_Process", c_process},
    {"Win32_SoundDevice", c_none},
    {"Win32_PnPEntity", c_none},
    {"Win32_Battery", c_none},
    {"Win32_QuickFixEngineering", c_none},
    {"Win32_Service", c_none},
    {"Win32_StartupCommand", c_none},
    {"Win32_Printer", c_none},
    {"Win32_PointingDevice", c_none},
    {"Win32_Keyboard", c_none},
    {"Win32_DesktopMonitor", c_none},
    {"Win32_CDROMDrive", c_none},
    {"Win32_USBController", c_none},
    {"Win32_NTLogEvent", c_none},
    {"Win32_UserAccount", c_none},
    {"Win32_Fan", c_none},
    {"Win32_TemperatureProbe", c_none},
    {"MSAcpi_ThermalZoneTemperature", c_none},
    {"AntiVirusProduct", c_none},
    {"FirewallProduct", c_none},
};

static const struct wclass *class_named(const char *name, size_t len)
{
    for (size_t i = 0; i < ARRAY_SIZE(classes); i++)
        if (strlen(classes[i].name) == len && !str_ncasecmp(classes[i].name, name, len))
            return &classes[i];
    return NULL;
}

/* ---- WQL */

#define MAX_ROWS 16
#define MAX_TERMS 4

struct term {
    char name[40];
    char value[96];
    bool not_equal;
};

static const char *skip_space(const char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    return s;
}

static bool keyword(const char **s, const char *word)
{
    const char *p = skip_space(*s);
    size_t n = strlen(word);
    if (str_ncasecmp(p, word, n) || ((p[n] | 0x20) >= 'a' && (p[n] | 0x20) <= 'z') || p[n] == '_')
        return false;
    *s = p + n;
    return true;
}

static size_t word(const char **s, char *out, size_t cap)
{
    const char *p = skip_space(*s);
    size_t n = 0;
    while ((((*p | 0x20) >= 'a' && (*p | 0x20) <= 'z') || (*p >= '0' && *p <= '9') || *p == '_') &&
           n + 1 < cap)
        out[n++] = *p++;
    out[n] = 0;
    *s = p;
    return n;
}

/* WHERE name = 'text' | number | TRUE | FALSE [AND ...]; false when the condition is beyond this */
static bool parse_where(const char *s, struct term *t, int *count)
{
    *count = 0;
    while (*count < MAX_TERMS) {
        struct term *x = &t[*count];
        if (!word(&s, x->name, sizeof(x->name)))
            return false;
        s = skip_space(s);
        x->not_equal = s[0] == '!' || s[0] == '<';
        if (x->not_equal && (s[1] == '=' || s[1] == '>'))
            s += 2;
        else if (*s == '=')
            s++;
        else
            return false;
        s = skip_space(s);
        size_t n = 0;
        if (*s == '\'' || *s == '"') {
            char q = *s++;
            while (*s && *s != q && n + 1 < sizeof(x->value)) {
                if (*s == '\\' && s[1])
                    s++;
                x->value[n++] = *s++;
            }
            if (*s == q)
                s++;
        } else {
            while (*s && *s != ' ' && *s != ')' && n + 1 < sizeof(x->value))
                x->value[n++] = *s++;
        }
        x->value[n] = 0;
        (*count)++;
        if (!keyword(&s, "AND"))
            return !*skip_space(s);
    }
    return false;
}

static bool term_holds(const struct inst *in, const struct term *t)
{
    const struct prop *p = find_prop(in, t->name);
    bool eq;
    if (!p)
        eq = !str_casecmp(t->value, "NULL");
    else if (p->type == P_BOOL)
        eq = (!str_casecmp(t->value, "TRUE") || !strcmp(t->value, "1")) == (p->num != 0);
    else if (p->type == P_U32 || p->type == P_U16)
        eq = (uint64_t)str_to_long(t->value, NULL, 10) == p->num;
    else
        eq = p->text ? !str_casecmp(p->text, t->value) : !str_casecmp(t->value, "NULL");
    return eq != t->not_equal;
}

/* the instances a query (or a class name) selects; *rows gets how many */
static uint32_t run_query(const char *q, bool query, struct inst **out, int *rows)
{
    *rows = 0;
    const char *s = q, *cls_at;
    char cls[64];
    if (query) {
        if (!keyword(&s, "SELECT"))
            return WBEM_E_INVALID_QUERY;
        const char *from = s;
        while (*from && !(str_ncasecmp(from, " FROM ", 6) == 0))
            from++;
        if (!*from)
            return WBEM_E_INVALID_QUERY;
        s = from + 5;
    }
    cls_at = skip_space(s);
    size_t len = word(&s, cls, sizeof(cls));
    const struct wclass *c = len ? class_named(cls_at, len) : NULL;
    if (!c) {
        klog("wmi: no class %s in \"%s\"", cls, q);
        return WBEM_E_INVALID_CLASS;
    }
    struct term terms[MAX_TERMS];
    int nterms = 0;
    if (query && keyword(&s, "WHERE") && !parse_where(s, terms, &nterms))
        nterms = 0; /* a condition beyond simple equality: every instance */
    struct inst *all[MAX_ROWS];
    int n = c->fn(all, MAX_ROWS);
    for (int i = 0; i < n; i++) {
        bool keep = true;
        for (int k = 0; k < nterms && keep; k++)
            keep = term_holds(all[i], &terms[k]);
        if (keep)
            out[(*rows)++] = all[i];
        else
            inst_free(all[i]);
    }
    return S_OK;
}

/* GetObject paths: Class, Class=@ or Class.Key="value" (the first instance whose key matches) */
static uint32_t get_object(const char *path, struct inst **out)
{
    *out = NULL;
    const char *s = path, *at;
    while (*s && *s != ':')
        s++;
    s = *s ? s + 1 : path;
    at = s;
    char cls[64];
    size_t len = word(&s, cls, sizeof(cls));
    const struct wclass *c = len ? class_named(at, len) : NULL;
    if (!c)
        return WBEM_E_INVALID_CLASS;
    struct inst *all[MAX_ROWS];
    int n = c->fn(all, MAX_ROWS), pick = n ? 0 : -1;
    if (*s == '.') {
        struct term t[MAX_TERMS];
        int count;
        s++;
        pick = -1;
        if (parse_where(s, t, &count))
            for (int i = 0; i < n && pick < 0; i++)
                if (term_holds(all[i], &t[0]))
                    pick = i;
    }
    for (int i = 0; i < n; i++)
        if (i != pick)
            inst_free(all[i]);
    if (pick < 0) {
        /* a class with no instance: the class object itself */
        *out = n ? NULL : new_inst(c->name);
        return *out ? S_OK : WBEM_E_NOT_FOUND;
    }
    *out = all[pick];
    return S_OK;
}

/* ---- COM objects */

enum kind { K_LOCATOR, K_SERVICES, K_ENUM, K_OBJECT, K_COUNT };

struct wobj {
    uint64_t vt; /* the first 4 bytes for 32-bit programs */
    int32_t refs;
    enum kind kind;
    struct inst *rows[MAX_ROWS]; /* an enumerator's instances */
    int count, at;
    struct inst *in; /* an object's instance */
    int next_prop;   /* BeginEnumeration/Next */
    bool skip_system;
};

static void *ptr(uint64_t v)
{
    return w32->win64 ? w64_ptr(v) : (void *)(uintptr_t)(uint32_t)v;
}

static void put_ptr(uint64_t at, uint64_t v)
{
    if (at)
        memcpy(ptr(at), &v, w32->win64 ? 8 : 4);
}

static void put32(uint64_t at, uint32_t v)
{
    if (at)
        memcpy(ptr(at), &v, 4);
}

static uint64_t vtable(enum kind k);

static struct wobj *wnew(enum kind k)
{
    struct wobj *o = w32_zalloc(sizeof(*o));
    if (!o)
        return NULL;
    o->vt = vtable(k);
    if (!o->vt) {
        w32_free(o);
        return NULL;
    }
    o->refs = 1;
    o->kind = k;
    return o;
}

static uint32_t give(uint64_t out, struct wobj *o)
{
    put_ptr(out, (uintptr_t)o);
    return o ? S_OK : E_OUTOFMEMORY;
}

static void wfree(struct wobj *o)
{
    for (int i = o->at; i < o->count; i++)
        inst_free(o->rows[i]);
    if (o->in)
        inst_free(o->in);
    w32_free(o);
}

/* a BSTR or a WCHAR string argument as UTF-8 */
static void narrow(uint64_t at, char *out, size_t cap)
{
    const WCHAR *w = at ? ptr(at) : NULL;
    size_t n = 0;
    while (w && w[n] && n + 1 < cap) {
        out[n] = w[n] < 0x80 ? (char)w[n] : '?';
        n++;
    }
    out[n] = 0;
}

static uint64_t bstr(const char *s)
{
    typedef WCHAR *WINAPI (*alloc_fn)(const WCHAR *, UINT);
    alloc_fn alloc = (alloc_fn)w32_builtin_lookup("oleaut32.dll", "SysAllocStringLen");
    WCHAR *w = s ? w32_widen(s) : NULL;
    size_t n = 0;
    while (w && w[n])
        n++;
    WCHAR *b = alloc && (w || !s) ? alloc(w ? w : (const WCHAR *)L"", (UINT)n) : NULL;
    w32_free(w);
    return (uintptr_t)b;
}

/* a string array as a SAFEARRAY of BSTRs */
static uint64_t bstr_array(const char *items)
{
    typedef void *WINAPI (*create_fn)(DWORD, int32_t, uint32_t);
    typedef uint32_t WINAPI (*access_fn)(void *, void **);
    typedef uint32_t WINAPI (*unaccess_fn)(void *);
    create_fn create = (create_fn)w32_builtin_lookup("oleaut32.dll", "SafeArrayCreateVector");
    access_fn access = (access_fn)w32_builtin_lookup("oleaut32.dll", "SafeArrayAccessData");
    unaccess_fn unaccess = (unaccess_fn)w32_builtin_lookup("oleaut32.dll", "SafeArrayUnaccessData");
    uint32_t n = 0;
    for (const char *p = items; p && *p; p++)
        n += *p == '\n';
    void *sa = create && access && unaccess ? create(8, 0, n) : NULL, *data;
    if (!sa || access(sa, &data))
        return (uintptr_t)sa;
    const char *p = items;
    for (uint32_t i = 0; i < n; i++) {
        char item[64];
        size_t k = 0;
        while (*p && *p != '\n' && k + 1 < sizeof(item))
            item[k++] = *p++;
        item[k] = 0;
        p += *p == '\n';
        uint64_t b = bstr(item);
        memcpy((uint8_t *)data + i * (w32->win64 ? 8 : 4), &b, w32->win64 ? 8 : 4);
    }
    unaccess(sa);
    return (uintptr_t)sa;
}

/* a property's value as a VARIANT (uint64 and dates are strings, as in WMI) and its CIMTYPE */
static void put_value(const struct prop *p, uint64_t var, uint64_t type)
{
    if (var) {
        uint8_t *v = ptr(var);
        memset(v, 0, w32->win64 ? 24 : 16);
        uint16_t vt = 1; /* VT_NULL */
        uint64_t value = 0;
        if (p->type & P_ARRAY) {
            if (p->text) {
                vt = 0x2008;
                value = bstr_array(p->text);
            }
        } else if (p->type == P_BOOL) {
            vt = 11;
            value = p->num ? 0xffff : 0;
        } else if (p->type == P_U32 || p->type == P_U16) {
            vt = 3;
            value = p->num;
        } else if (p->text) {
            vt = 8;
            value = bstr(p->text);
        }
        memcpy(v, &vt, 2);
        memcpy(v + 8, &value, w32->win64 ? 8 : 4);
    }
    put32(type, p->type);
}

static uint32_t m_qi(struct wobj *o, const uint64_t *a)
{
    if (!a[2])
        return E_POINTER;
    o->refs++;
    put_ptr(a[2], (uintptr_t)o);
    return S_OK;
}

/* IWbemLocator::ConnectServer(resource, user, password, locale, flags, authority, context, services) */
static uint32_t m_connect(const uint64_t *a)
{
    char ns[128];
    narrow(a[1], ns, sizeof(ns));
    const char *tail = ns;
    for (const char *p = ns; *p; p++)
        if (*p == '\\' || *p == '/')
            tail = p + 1;
    if (str_casecmp(tail, "cimv2") && str_casecmp(tail, "SecurityCenter2") && str_casecmp(tail, "wmi") &&
        str_casecmp(tail, "default") && str_casecmp(tail, "StandardCimv2")) {
        put_ptr(a[8], 0);
        klog("wmi: no namespace %s", ns);
        return WBEM_E_INVALID_NAMESPACE;
    }
    return give(a[8], wnew(K_SERVICES));
}

static uint32_t enum_of(struct inst **rows, int n, uint64_t out)
{
    struct wobj *e = wnew(K_ENUM);
    if (!e) {
        for (int i = 0; i < n; i++)
            inst_free(rows[i]);
        put_ptr(out, 0);
        return E_OUTOFMEMORY;
    }
    memcpy(e->rows, rows, sizeof(*rows) * (size_t)n);
    e->count = n;
    return give(out, e);
}

static uint32_t m_services(int slot, const uint64_t *a)
{
    char text[512];
    struct inst *rows[MAX_ROWS];
    int n;
    uint32_t hr;
    switch (slot) {
    case 6: { /* GetObject(path, flags, context, object, call result) */
        struct inst *in;
        narrow(a[1], text, sizeof(text));
        put_ptr(a[5], 0);
        if (!a[4])
            return S_OK; /* only the call */
        if ((hr = get_object(text, &in))) {
            put_ptr(a[4], 0);
            return hr;
        }
        struct wobj *o = wnew(K_OBJECT);
        if (!o) {
            inst_free(in);
            put_ptr(a[4], 0);
            return E_OUTOFMEMORY;
        }
        o->in = in;
        return give(a[4], o);
    }
    case 18: /* CreateInstanceEnum(class, flags, context, enum) */
        narrow(a[1], text, sizeof(text));
        if ((hr = run_query(text, false, rows, &n))) {
            put_ptr(a[4], 0);
            return hr;
        }
        return enum_of(rows, n, a[4]);
    case 20: /* ExecQuery(language, query, flags, context, enum) */
        narrow(a[2], text, sizeof(text));
        if ((hr = run_query(text, true, rows, &n))) {
            put_ptr(a[5], 0);
            return hr;
        }
        return enum_of(rows, n, a[5]);
    case 3: /* OpenNamespace */
        put_ptr(a[4], 0);
        return WBEM_E_NOT_SUPPORTED;
    case 12: /* CreateClassEnum */
    case 22: /* ExecNotificationQuery */
        put_ptr(slot == 12 ? a[4] : a[5], 0);
        return WBEM_E_NOT_SUPPORTED;
    default:
        return WBEM_E_NOT_SUPPORTED;
    }
}

static uint32_t m_enum(struct wobj *o, int slot, const uint64_t *a)
{
    switch (slot) {
    case 3:
        return S_OK; /* Reset: what was handed out is gone */
    case 4: {        /* Next(timeout, count, objects, returned) */
        uint32_t want = (uint32_t)a[2], got = 0;
        if (!a[3] || !a[4])
            return WBEM_E_INVALID_PARAMETER;
        while (got < want && o->at < o->count) {
            struct wobj *x = wnew(K_OBJECT);
            if (!x)
                break;
            x->in = o->rows[o->at++];
            put_ptr(a[3] + got * (w32->win64 ? 8 : 4), (uintptr_t)x);
            got++;
        }
        put32(a[4], got);
        return got == want ? S_OK : S_FALSE;
    }
    case 7: { /* Skip(timeout, count) */
        uint32_t skip = (uint32_t)a[2];
        while (skip && o->at < o->count) {
            inst_free(o->rows[o->at++]);
            skip--;
        }
        return skip ? S_FALSE : S_OK;
    }
    case 6:
        put_ptr(a[1], 0);
        return WBEM_E_NOT_SUPPORTED; /* Clone */
    default:
        return WBEM_E_NOT_SUPPORTED;
    }
}

static uint32_t m_object(struct wobj *o, int slot, const uint64_t *a)
{
    char name[64];
    switch (slot) {
    case 4: { /* Get(name, flags, value, type, flavor) */
        narrow(a[1], name, sizeof(name));
        const struct prop *p = find_prop(o->in, name);
        if (!p)
            return WBEM_E_NOT_FOUND;
        put_value(p, a[3], a[4]);
        put32(a[5], name[0] == '_' ? 0x40 : 0);
        return S_OK;
    }
    case 8: /* BeginEnumeration(flags): WBEM_FLAG_NONSYSTEM_ONLY is 0x40 */
        o->next_prop = 0;
        o->skip_system = (uint32_t)a[1] & 0x40;
        return S_OK;
    case 9: /* Next(flags, name, value, type, flavor) */
        while (o->next_prop < o->in->n && o->skip_system && o->in->p[o->next_prop].name[0] == '_')
            o->next_prop++;
        if (o->next_prop >= o->in->n)
            return WBEM_S_NO_MORE_DATA;
        put_ptr(a[2], bstr(o->in->p[o->next_prop].name));
        put_value(&o->in->p[o->next_prop], a[3], a[4]);
        put32(a[5], 0);
        o->next_prop++;
        return S_OK;
    case 10:
        return S_OK; /* EndEnumeration */
    case 7: {        /* GetNames(qualifier, flags, value, names) */
        size_t len = 0;
        for (int i = 0; i < o->in->n; i++)
            len += strlen(o->in->p[i].name) + 1;
        char *all = w32_alloc(len + 1), *w = all;
        if (!all)
            return E_OUTOFMEMORY;
        for (int i = 0; i < o->in->n; i++)
            if (!((uint32_t)a[2] & 0x40) || o->in->p[i].name[0] != '_') {
                size_t k = strlen(o->in->p[i].name);
                memcpy(w, o->in->p[i].name, k);
                w += k;
                *w++ = '\n';
            }
        *w = 0;
        put_ptr(a[4], bstr_array(all));
        w32_free(all);
        return S_OK;
    }
    case 13: { /* GetObjectText(flags, text) */
        put_ptr(a[2], bstr(o->in->cls));
        return S_OK;
    }
    case 12: { /* Clone */
        struct wobj *c = wnew(K_OBJECT);
        struct inst *in = c ? w32_zalloc(sizeof(*in)) : NULL;
        if (!in) {
            w32_free(c);
            put_ptr(a[1], 0);
            return E_OUTOFMEMORY;
        }
        in->cls = o->in->cls;
        for (int i = 0; i < o->in->n; i++)
            add(in, o->in->p[i].name, o->in->p[i].type, o->in->p[i].num, o->in->p[i].text);
        c->in = in;
        return give(a[1], c);
    }
    case 18: { /* InheritsFrom(ancestor) */
        narrow(a[1], name, sizeof(name));
        return !str_casecmp(name, "CIM_ManagedSystemElement") || !str_ncasecmp(name, "CIM_", 4) ? S_OK
                                                                                                : S_FALSE;
    }
    case 3:  /* GetQualifierSet */
    case 14: /* SpawnDerivedClass */
    case 15: /* SpawnInstance */
        put_ptr(slot == 3 ? a[1] : a[2], 0);
        return WBEM_E_NOT_SUPPORTED;
    default:
        return WBEM_E_NOT_SUPPORTED;
    }
}

/* every method of every interface comes here: slot 0-2 are IUnknown's */
static uint32_t dispatch(int kind, int slot, const uint64_t *a)
{
    struct wobj *o = ptr(a[0]);
    if (!o)
        return E_POINTER;
    if (slot == 0)
        return m_qi(o, a);
    if (slot == 1)
        return (uint32_t)++o->refs;
    if (slot == 2) {
        int32_t left = --o->refs;
        if (left <= 0)
            wfree(o);
        return (uint32_t)MAX(left, 0);
    }
    switch (kind) {
    case K_LOCATOR:
        return slot == 3 ? m_connect(a) : WBEM_E_NOT_SUPPORTED;
    case K_SERVICES:
        return m_services(slot, a);
    case K_ENUM:
        return m_enum(o, slot, a);
    default:
        return m_object(o, slot, a);
    }
}

/* ---- 32-bit programs: a gate function for each slot, with the slot's argument count */

#define P0 uint32_t t
#define P1 P0, uint32_t a1
#define P2 P1, uint32_t a2
#define P3 P2, uint32_t a3
#define P4 P3, uint32_t a4
#define P5 P4, uint32_t a5
#define P6 P5, uint32_t a6
#define P7 P6, uint32_t a7
#define P8 P7, uint32_t a8
#define V0 t
#define V1 V0, a1
#define V2 V1, a2
#define V3 V2, a3
#define V4 V3, a4
#define V5 V4, a5
#define V6 V5, a6
#define V7 V6, a7
#define V8 V7, a8
#define M(k, s, n)                                                                                           \
    static uint32_t WINAPI k##_##s(P##n)                                                                     \
    {                                                                                                        \
        const uint64_t a[] = {V##n};                                                                         \
        return dispatch(k, s, a);                                                                            \
    }
#define UNK(k) M(k, 0, 2) M(k, 1, 0) M(k, 2, 0)

UNK(K_LOCATOR)
M(K_LOCATOR, 3, 8)
static const void *const locator_vt[] W32_VTABLE = {K_LOCATOR_0, K_LOCATOR_1, K_LOCATOR_2, K_LOCATOR_3};

UNK(K_SERVICES)
M(K_SERVICES, 3, 5)
M(K_SERVICES, 4, 1)
M(K_SERVICES, 5, 2) M(K_SERVICES, 6, 5) M(K_SERVICES, 7, 4) M(K_SERVICES, 8, 4) M(K_SERVICES, 9, 4)
    M(K_SERVICES, 10, 4) M(K_SERVICES, 11, 4) M(K_SERVICES, 12, 4) M(K_SERVICES, 13, 4) M(K_SERVICES, 14, 4)
        M(K_SERVICES, 15, 4) M(K_SERVICES, 16, 4) M(K_SERVICES, 17, 4) M(K_SERVICES, 18, 4)
            M(K_SERVICES, 19, 4) M(K_SERVICES, 20, 5) M(K_SERVICES, 21, 5) M(K_SERVICES, 22, 5)
                M(K_SERVICES, 23, 5) M(K_SERVICES, 24, 7) M(K_SERVICES, 25, 6) static const
    void *const services_vt[] W32_VTABLE = {
        K_SERVICES_0,  K_SERVICES_1,  K_SERVICES_2,  K_SERVICES_3,  K_SERVICES_4,  K_SERVICES_5,
        K_SERVICES_6,  K_SERVICES_7,  K_SERVICES_8,  K_SERVICES_9,  K_SERVICES_10, K_SERVICES_11,
        K_SERVICES_12, K_SERVICES_13, K_SERVICES_14, K_SERVICES_15, K_SERVICES_16, K_SERVICES_17,
        K_SERVICES_18, K_SERVICES_19, K_SERVICES_20, K_SERVICES_21, K_SERVICES_22, K_SERVICES_23,
        K_SERVICES_24, K_SERVICES_25};

UNK(K_ENUM)
M(K_ENUM, 3, 0)
M(K_ENUM, 4, 4)
M(K_ENUM, 5, 2) M(K_ENUM, 6, 1) M(K_ENUM, 7, 2) static const void *const enum_vt[] W32_VTABLE = {
    K_ENUM_0, K_ENUM_1, K_ENUM_2, K_ENUM_3, K_ENUM_4, K_ENUM_5, K_ENUM_6, K_ENUM_7};

UNK(K_OBJECT)
M(K_OBJECT, 3, 1)
M(K_OBJECT, 4, 5)
M(K_OBJECT, 5, 4) M(K_OBJECT, 6, 1) M(K_OBJECT, 7, 4) M(K_OBJECT, 8, 1) M(K_OBJECT, 9, 5) M(K_OBJECT, 10, 0)
    M(K_OBJECT, 11, 2) M(K_OBJECT, 12, 1) M(K_OBJECT, 13, 2) M(K_OBJECT, 14, 2) M(K_OBJECT, 15, 2)
        M(K_OBJECT, 16, 2) M(K_OBJECT, 17, 2) M(K_OBJECT, 18, 1) M(K_OBJECT, 19, 4) M(K_OBJECT, 20, 4)
            M(K_OBJECT, 21, 1) M(K_OBJECT, 22, 1) M(K_OBJECT, 23, 4) M(K_OBJECT, 24, 0) M(K_OBJECT, 25, 2)
                M(K_OBJECT, 26, 2) static const void *const object_vt[] W32_VTABLE = {
                    K_OBJECT_0,  K_OBJECT_1,  K_OBJECT_2,  K_OBJECT_3,  K_OBJECT_4,  K_OBJECT_5,  K_OBJECT_6,
                    K_OBJECT_7,  K_OBJECT_8,  K_OBJECT_9,  K_OBJECT_10, K_OBJECT_11, K_OBJECT_12, K_OBJECT_13,
                    K_OBJECT_14, K_OBJECT_15, K_OBJECT_16, K_OBJECT_17, K_OBJECT_18, K_OBJECT_19, K_OBJECT_20,
                    K_OBJECT_21, K_OBJECT_22, K_OBJECT_23, K_OBJECT_24, K_OBJECT_25, K_OBJECT_26};

/* ---- 64-bit programs: a stub per slot that names the interface and the slot */

static uint64_t h_slot(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    uint32_t code = (uint32_t)(uintptr_t)t;
    return dispatch((int)(code >> 8), (int)(code & 255), a);
}

static W32_STATE uint64_t *vt64[K_COUNT];

static uint64_t vtable(enum kind k)
{
    static const uint8_t slots[K_COUNT] = {4, 26, 8, 27};
    static const void *const *const vt32[K_COUNT] = {locator_vt, services_vt, enum_vt, object_vt};
    if (!w32->win64)
        return (uintptr_t)vt32[k];
    if (vt64[k])
        return (uintptr_t)vt64[k];
    uint64_t *t = w32_zalloc(sizeof(uint64_t) * slots[k]);
    for (int i = 0; t && i < slots[k]; i++) {
        void *stub = w64_target_stub(h_slot, (void *)(uintptr_t)((uint32_t)k << 8 | (uint32_t)i));
        if (!stub) {
            w32_free(t);
            return 0;
        }
        t[i] = (uintptr_t)stub;
    }
    vt64[k] = t;
    return (uintptr_t)t;
}

/* CoCreateInstance(CLSID_WbemLocator): true when the class is WMI's, with the result in *hr */
bool w32_wmi_create(const void *clsid, uint64_t out, uint32_t *hr)
{
    if (!clsid || memcmp(clsid, clsid_locator, 16))
        return false;
    *hr = out ? give(out, wnew(K_LOCATOR)) : E_POINTER;
    return true;
}

#else

bool w32_wmi_create(const void *clsid, uint64_t out, uint32_t *hr)
{
    UNUSED(clsid);
    UNUSED(out);
    UNUSED(hr);
    return false;
}

#endif
