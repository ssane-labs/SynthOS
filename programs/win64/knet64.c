/* Installs the test NDIS miniport (synthvnet.sys) the way a VPN or virtual-adapter setup does: it creates a
   root-enumerated device with SetupDi, gives it the driver's hardware ID, and installs the driver from an
   INF. The adapter then shows up among the computer's network adapters; the program gives it an address,
   pings the computer the driver pretends is on the other end, reads the driver's counters from its control
   device, and removes the device again. In between it starts a lightweight filter (synthlwf.sys) the way
   Npcap's or a firewall's is started, and checks what the filter sees, drops, sends and asks on the way. */
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include <iphlpapi.h>
#include <setupapi.h>
#include <winioctl.h>

#include <icmpapi.h>

static const GUID guid_net = {0x4d36e972, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};

static const char inf[] =
    "[Version]\r\nSignature=\"$WINDOWS "
    "NT$\"\r\nClass=Net\r\nClassGUID={4d36e972-e325-11ce-bfc1-08002be10318}\r\n"
    "Provider=%Maker%\r\nDriverVer=12/13/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, Root\\SynthVnet\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst.NT]\r\nCharacteristics = 0x1\r\n*IfType = 6\r\n*MediaType = 0\r\n*PhysicalMediaType = 0\r\n"
    "CopyFiles = Inst.Copy\r\n\r\n[Inst.Copy]\r\nsynthvnet.sys\r\n\r\n"
    "[Inst.NT.Services]\r\nAddService = SynthVnet, 0x00000002, Svc\r\n\r\n"
    "[Svc]\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\nServiceBinary = "
    "%12%\\synthvnet.sys\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthvnet.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS Virtual Ethernet Adapter\"\r\nDisk = \"Disk "
    "1\"\r\n";

static const BYTE own_mac[6] = {0x02, 0x53, 0x59, 0x4e, 0x00, 0x01};

enum {
    C_INITS,
    C_RESTARTS,
    C_PAUSES,
    C_HALTS,
    C_SENT,
    C_ARPS,
    C_ECHOES,
    C_INDICATED,
    C_RETURNED,
    C_FILTER,
    C_OIDS,
    C_TIMERS,
    C_OPENS,
    C_PDO,
    C_RESHAPED,
    C_LINK,
    C_COUNT
};

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

/* the adapter with the driver's address: its index, or 0 */
static DWORD find_adapter(char *desc, DWORD cap, BOOL *up)
{
    DWORD(WINAPI * info)(PIP_ADAPTER_INFO, PULONG) = (void *)proc("iphlpapi.dll", "GetAdaptersInfo");
    static BYTE buf[16384];
    ULONG n = sizeof(buf);
    if (!info || info((PIP_ADAPTER_INFO)buf, &n) != NO_ERROR)
        return 0;
    for (PIP_ADAPTER_INFO a = (PIP_ADAPTER_INFO)buf; a; a = a->Next)
        if (a->AddressLength == 6 && !memcmp(a->Address, own_mac, 6)) {
            if (desc)
                lstrcpynA(desc, a->Description, (int)cap);
            if (up)
                *up = strcmp(a->IpAddressList.IpAddress.String, "0.0.0.0") != 0;
            return a->Index;
        }
    return 0;
}

static BOOL counters(LONG *c)
{
    HANDLE h = CreateFileA("\\\\.\\SynthVnet", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, CTL_CODE(FILE_DEVICE_NETWORK, 0x800, METHOD_BUFFERED, 0), NULL, 0, c,
                              C_COUNT * sizeof(LONG), &got, NULL);
    CloseHandle(h);
    return ok && got == C_COUNT * sizeof(LONG);
}

enum {
    L_ATTACHES,
    L_DETACHES,
    L_RESTARTS,
    L_PAUSES,
    L_MODULES,
    L_VNET,
    L_SENDS,
    L_RECEIVES,
    L_ECHO_OUT,
    L_REPLY_IN,
    L_DROPPED,
    L_INJECTED,
    L_ARP_IN,
    L_STATUS,
    L_OPENS,
    L_NAMED,
    L_COUNT
};

/* pings, each with its own data: the answers that came back */
static int ping(IPAddr peer, int count, DWORD timeout, int *matched)
{
    HANDLE(WINAPI * icmp_open)(void) = (void *)proc("iphlpapi.dll", "IcmpCreateFile");
    DWORD(WINAPI * icmp_echo)
    (HANDLE, IPAddr, LPVOID, WORD, PIP_OPTION_INFORMATION, LPVOID, DWORD, DWORD) =
        (void *)proc("iphlpapi.dll", "IcmpSendEcho");
    BOOL(WINAPI * icmp_close)(HANDLE) = (void *)proc("iphlpapi.dll", "IcmpCloseHandle");
    int answered = 0;
    if (!icmp_open || !icmp_echo || !icmp_close)
        return 0;
    HANDLE h = icmp_open();
    for (int i = 0; i < count; i++) {
        char data[32];
        for (int k = 0; k < (int)sizeof(data); k++)
            data[k] = (char)('a' + (k + i) % 26);
        BYTE reply[sizeof(ICMP_ECHO_REPLY) + sizeof(data) + 8 + 64];
        DWORD n = icmp_echo(h, peer, data, sizeof(data), NULL, reply, sizeof(reply), timeout);
        PICMP_ECHO_REPLY r = (PICMP_ECHO_REPLY)reply;
        if (n && r->Status == IP_SUCCESS && r->Address == peer) {
            answered++;
            if (matched)
                *matched += r->DataSize == sizeof(data) && !memcmp(r->Data, data, sizeof(data)) &&
                            r->Options.Ttl == 64;
        }
    }
    icmp_close(h);
    return answered;
}

/* a request to the filter's control device */
static BOOL lwf(DWORD fn, const void *in, DWORD in_len, void *out, DWORD out_len, DWORD *got)
{
    HANDLE h = CreateFileA("\\\\.\\SynthLwf", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD n = 0;
    BOOL ok = DeviceIoControl(h, CTL_CODE(FILE_DEVICE_NETWORK, fn, METHOD_BUFFERED, 0), (void *)in, in_len,
                              out, out_len, &n, NULL);
    CloseHandle(h);
    if (got)
        *got = n;
    return ok;
}

static BOOL lwf_counters(LONG *c)
{
    DWORD got = 0;
    return lwf(0x800, NULL, 0, c, L_COUNT * sizeof(LONG), &got) && got == L_COUNT * sizeof(LONG);
}

/* the filter started as a service, on every card, then put through its paces on the driver's adapter */
static void filter_test(IPAddr peer)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthlwf.sys");
    CopyFileA(path, "C:\\nettest\\synthlwf.sys", FALSE);
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = scm ? CreateServiceA(scm, "SynthLwf", "SynthOS LWF test filter", SERVICE_ALL_ACCESS,
                                         SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                                         "C:\\nettest\\synthlwf.sys", "NDIS", NULL, NULL, NULL, NULL)
                        : NULL;
    if (!svc && scm)
        svc = OpenServiceA(scm, "SynthLwf", SERVICE_ALL_ACCESS);
    BOOL started = svc && StartServiceA(svc, 0, NULL);
    LONG c[L_COUNT] = {0}, b[L_COUNT];
    for (int i = 0; i < 100 && !(lwf_counters(c) && c[L_VNET] && c[L_RESTARTS] >= c[L_ATTACHES]); i++)
        Sleep(20); /* NDIS attaches the modules once the driver has started */
    printf("knet filter started %d vnet %ld cards %d restarted %d named %ld\n", started, c[L_VNET],
           c[L_MODULES] >= 2, c[L_RESTARTS] == c[L_ATTACHES] && c[L_ATTACHES] >= 2, c[L_NAMED]);

    memcpy(b, c, sizeof(b));
    int answered = ping(peer, 3, 2000, NULL);
    Sleep(50);
    lwf_counters(c);
    printf("knet filter ping answered %d out %ld in %ld\n", answered, c[L_ECHO_OUT] - b[L_ECHO_OUT],
           c[L_REPLY_IN] - b[L_REPLY_IN]);

    LONG on = 1, off = 0;
    memcpy(b, c, sizeof(b));
    lwf(0x801, &on, 4, NULL, 0, NULL);
    answered = ping(peer, 2, 300, NULL);
    lwf(0x801, &off, 4, NULL, 0, NULL);
    Sleep(50);
    lwf_counters(c);
    printf("knet filter drop answered %d dropped %ld\n", answered, c[L_DROPPED] - b[L_DROPPED]);
    printf("knet filter pass answered %d\n", ping(peer, 1, 2000, NULL));

    lwf_counters(b);
    LONG v0[C_COUNT] = {0}, v1[C_COUNT] = {0};
    counters(v0);
    BOOL sent = lwf(0x802, NULL, 0, NULL, 0, NULL);
    Sleep(50);
    lwf_counters(c);
    counters(v1);
    printf("knet filter inject sent %d completed %ld driver %d answer %d\n", sent,
           c[L_INJECTED] - b[L_INJECTED], v1[C_ARPS] - v0[C_ARPS] == 1, c[L_ARP_IN] - b[L_ARP_IN] >= 1);

    LONG r[8] = {0};
    DWORD got = 0;
    BOOL asked = lwf(0x803, NULL, 0, r, sizeof(r), &got);
    counters(v1);
    printf("knet filter oid %d address %ld mac %d frame %ld %ld set %ld filter 0x%lx link %ld\n",
           asked && got == sizeof(r), r[0], r[1] == 6 && !memcmp(&r[2], own_mac, 6), r[4], r[5], r[6],
           v1[C_FILTER], r[7]);

    /* the built-in card still works with the filter on it: the gateway of QEMU's user network answers */
    lwf_counters(b);
    int gw = ping(10 | 2 << 16 | 2 << 24, 1, 2000, NULL); /* 10.0.2.2 */
    lwf_counters(c);
    fprintf(stderr, "knet filter gateway %d sends %ld receives %ld\n", gw, c[L_SENDS] - b[L_SENDS],
            c[L_RECEIVES] - b[L_RECEIVES]);

    SERVICE_STATUS st;
    BOOL stopped = svc && ControlService(svc, SERVICE_CONTROL_STOP, &st);
    HANDLE h = CreateFileA("\\\\.\\SynthLwf", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL control_gone = h == INVALID_HANDLE_VALUE;
    if (!control_gone)
        CloseHandle(h);
    printf("knet filter stopped %d control gone %d ping %d\n", stopped, control_gone,
           ping(peer, 1, 2000, NULL));
    if (svc) {
        DeleteService(svc);
        CloseServiceHandle(svc);
    }
    if (scm)
        CloseServiceHandle(scm);
}

int main(void)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthvnet.sys");
    CreateDirectoryA("C:\\nettest", NULL);
    BOOL copied = CopyFileA(path, "C:\\nettest\\synthvnet.sys", FALSE);
    HANDLE f = CreateFileA("C:\\nettest\\synthvnet.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, inf, sizeof(inf) - 1, &done, NULL);
    CloseHandle(f);

    /* the device, as devcon or a VPN's setup creates it */
    HDEVINFO(WINAPI * create_list)
    (const GUID *, HWND) = (void *)proc("setupapi.dll", "SetupDiCreateDeviceInfoList");
    BOOL(WINAPI * create_info)
    (HDEVINFO, PCSTR, const GUID *, PCSTR, HWND, DWORD, PSP_DEVINFO_DATA) =
        (void *)proc("setupapi.dll", "SetupDiCreateDeviceInfoA");
    BOOL(WINAPI * set_prop)
    (HDEVINFO, PSP_DEVINFO_DATA, DWORD, const BYTE *, DWORD) =
        (void *)proc("setupapi.dll", "SetupDiSetDeviceRegistryPropertyA");
    BOOL(WINAPI * call)
    (DI_FUNCTION, HDEVINFO, PSP_DEVINFO_DATA) = (void *)proc("setupapi.dll", "SetupDiCallClassInstaller");
    BOOL(WINAPI * destroy)(HDEVINFO) = (void *)proc("setupapi.dll", "SetupDiDestroyDeviceInfoList");
    if (!create_list || !create_info || !set_prop || !call || !destroy) {
        printf("knet setupapi missing\n");
        return 1;
    }
    HDEVINFO set = create_list(&guid_net, NULL);
    SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
    BOOL created = create_info(set, "Net", &guid_net, NULL, NULL, DICD_GENERATE_ID, &dev);
    static const char hwid[] = "Root\\SynthVnet\0";
    BOOL prop = created && set_prop(set, &dev, SPDRP_HARDWAREID, (const BYTE *)hwid, sizeof(hwid));
    BOOL registered = prop && call(DIF_REGISTERDEVICE, set, &dev);
    printf("knet device created %d hwid %d registered %d copied %d\n", created, prop, registered, copied);

    BOOL(WINAPI * update)
    (HWND, const char *, const char *, DWORD, BOOL *) =
        (void *)proc("newdev.dll", "UpdateDriverForPlugAndPlayDevicesA");
    BOOL reboot = FALSE;
    BOOL installed = update && update(NULL, "Root\\SynthVnet", "C:\\nettest\\synthvnet.inf", 1, &reboot);
    printf("knet install %d err %lu reboot %d\n", installed, installed ? 0 : GetLastError(), reboot);

    char desc[132] = "";
    DWORD index = find_adapter(desc, sizeof(desc), NULL);
    printf("knet adapter %s \"%s\"\n", index ? "found" : "missing", desc);

    /* 10.77.0.1/24 on it, then a ping to the other end, 10.77.0.2 */
    DWORD(WINAPI * add_ip)
    (IPAddr, IPMask, DWORD, PULONG, PULONG) = (void *)proc("iphlpapi.dll", "AddIPAddress");
    DWORD(WINAPI * del_ip)(ULONG) = (void *)proc("iphlpapi.dll", "DeleteIPAddress");
    ULONG context = 0, instance = 0;
    IPAddr own = 10 | 77 << 8 | 0 << 16 | 1u << 24, peer = 10 | 77 << 8 | 0 << 16 | 2u << 24;
    DWORD added = add_ip && index ? add_ip(own, 0x00ffffff, index, &context, &instance) : ERROR_NOT_FOUND;
    BOOL up = FALSE;
    find_adapter(NULL, 0, &up);
    printf("knet address %lu up %d\n", added, up);

    int matched = 0;
    int answered = ping(peer, 3, 2000, &matched);
    printf("knet ping answered %d matched %d\n", answered, matched);

    Sleep(50); /* the system gives the last answer's buffers back to the driver */
    LONG c[C_COUNT] = {0};
    BOOL read = counters(c);
    printf("knet driver read %d inits %ld restarts %ld link %ld filter 0x%lx pdo %ld opens %ld\n", read,
           c[C_INITS], c[C_RESTARTS], c[C_LINK], c[C_FILTER], c[C_PDO], c[C_OPENS]);
    printf("knet traffic arps %d echoes %d indicated %d returned %d reshaped %d\n", c[C_ARPS] >= 1,
           c[C_ECHOES] >= 3, c[C_INDICATED] >= 4, c[C_INDICATED] == c[C_RETURNED],
           c[C_RESHAPED] == c[C_SENT] && c[C_SENT] >= 4);
    fprintf(stderr, "knet counts sent %ld arps %ld echoes %ld indicated %ld returned %ld timers %ld\n",
            c[C_SENT], c[C_ARPS], c[C_ECHOES], c[C_INDICATED], c[C_RETURNED], c[C_TIMERS]);

    filter_test(peer);

    DWORD deleted = del_ip ? del_ip(context) : ERROR_NOT_FOUND;
    find_adapter(NULL, 0, &up);
    printf("knet address deleted %lu up %d\n", deleted, up);

    /* the device goes away the way devcon remove does it; the driver halts */
    BOOL removed = call(DIF_REMOVE, set, &dev);
    destroy(set);
    BOOL gone = !find_adapter(NULL, 0, NULL);
    HANDLE h = CreateFileA("\\\\.\\SynthVnet", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL control_gone = h == INVALID_HANDLE_VALUE;
    if (!control_gone)
        CloseHandle(h);
    printf("knet removed %d adapter gone %d control gone %d\n", removed, gone, control_gone);
    return 0;
}
