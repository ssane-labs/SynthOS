/* Installs the test NDIS miniport (synthvnet.sys) the way a VPN or virtual-adapter setup does: it creates a
   root-enumerated device with SetupDi, gives it the driver's hardware ID, and installs the driver from an
   INF. The adapter then shows up among the computer's network adapters; the program gives it an address,
   pings the computer the driver pretends is on the other end, reads the driver's counters from its control
   device, and removes the device again. In between it starts a lightweight filter (synthlwf.sys) the way
   Npcap's installer does it: the filter's INF staged, then INetCfg's write lock, Install of the NetService by
   its id and Apply. It checks what the filter sees, drops, sends and asks on the way, and what INetCfg reports
   about it, then removes it with DeInstall. */
#define COBJMACROS
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include <iphlpapi.h>
#include <setupapi.h>
#include <winioctl.h>

#include <icmpapi.h>
#include <netcfgx.h>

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

/* the filter's package, as Npcap's (npcap.inf) is laid out: a NetService whose id INetCfg installs */
static const char lwf_inf[] =
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=NetService\r\n"
    "ClassGUID={4D36E974-E325-11CE-BFC1-08002BE10318}\r\nProvider=%Maker%\r\nDriverVer=12/13/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, synth_lwf\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst]\r\nCharacteristics = 0x40000\r\nCopyFiles = Inst.Copy\r\nAddReg = Inst.Reg\r\n\r\n"
    "[Inst.Copy]\r\nsynthlwf.sys\r\n\r\n"
    "[Inst.Reg]\r\nHKR, Ndis, FilterClass,, compression\r\nHKR, Ndis, Service,, \"SynthLwf\"\r\n"
    "HKR, Ndis, FilterType, 0x00010001, 0x1\r\n\r\n"
    "[Inst.Services]\r\nAddService = SynthLwf,, Svc\r\n\r\n"
    "[Svc]\r\nDisplayName = %Desc%\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\n"
    "ServiceBinary = %12%\\synthlwf.sys\r\nLoadOrderGroup = NDIS\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthlwf.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS LWF test filter\"\r\nDisk = \"Disk 1\"\r\n";

/* a protocol's package, as WinPcap's NPF and Microsoft's ndisprot sample are installed: a NetTrans */
static const char prot_inf[] =
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=NetTrans\r\n"
    "ClassGUID={4D36E975-E325-11CE-BFC1-08002BE10318}\r\nProvider=%Maker%\r\nDriverVer=12/13/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, synth_prot\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst]\r\nCharacteristics = 0x0\r\nCopyFiles = Inst.Copy\r\nAddReg = Inst.Reg\r\n\r\n"
    "[Inst.Copy]\r\nsynthprot.sys\r\n\r\n"
    "[Inst.Reg]\r\nHKR, Ndis, Service,, \"SynthProt\"\r\nHKR, Ndis\\Interfaces, UpperRange,, \"noupper\"\r\n"
    "HKR, Ndis\\Interfaces, LowerRange,, \"ndis5\"\r\n\r\n"
    "[Inst.Services]\r\nAddService = SynthProt,, Svc\r\n\r\n"
    "[Svc]\r\nDisplayName = %Desc%\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\n"
    "ServiceBinary = %12%\\synthprot.sys\r\nLoadOrderGroup = NDIS\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthprot.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS test protocol\"\r\nDisk = \"Disk 1\"\r\n";

static const GUID clsid_netcfg = {0x5b035261, 0x40f9, 0x11d1, {0xaa, 0xec, 0x00, 0x80, 0x5f, 0xc1, 0x27, 0x0e}};
static const GUID iid_netcfg = {0xc0e8ae93, 0x306e, 0x11d1, {0xaa, 0xcf, 0x00, 0x80, 0x5f, 0xc1, 0x27, 0x0e}};
static const GUID iid_lock = {0xc0e8ae9f, 0x306e, 0x11d1, {0xaa, 0xcf, 0x00, 0x80, 0x5f, 0xc1, 0x27, 0x0e}};
static const GUID iid_setup = {0xc0e8ae9d, 0x306e, 0x11d1, {0xaa, 0xcf, 0x00, 0x80, 0x5f, 0xc1, 0x27, 0x0e}};
static const GUID guid_service = {0x4d36e974, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
static const GUID guid_trans = {0x4d36e975, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};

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

/* the filter installed the way Npcap's installer does it, on every card, then put through its paces on the
   driver's adapter, then removed the same way */
static void filter_test(IPAddr peer)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthlwf.sys");
    CopyFileA(path, "C:\\nettest\\synthlwf.sys", FALSE);
    HANDLE f = CreateFileA("C:\\nettest\\synthlwf.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, lwf_inf, sizeof(lwf_inf) - 1, &done, NULL);
    CloseHandle(f);
    BOOL(WINAPI * copy_oem)
    (PCSTR, PCSTR, DWORD, DWORD, PSTR, DWORD, PDWORD, PSTR *) = (void *)proc("setupapi.dll", "SetupCopyOEMInfA");
    BOOL(WINAPI * uninstall_oem)(PCSTR, DWORD, PVOID) = (void *)proc("setupapi.dll", "SetupUninstallOEMInfA");
    char staged[MAX_PATH] = "";
    BOOL oem = copy_oem && copy_oem("C:\\nettest\\synthlwf.inf", "C:\\nettest\\", SPOST_PATH, 0, staged,
                                    sizeof(staged), NULL, NULL);
    char *oem_name = strrchr(staged, '\\');

    HRESULT(WINAPI * co_init)(LPVOID, DWORD) = (void *)proc("ole32.dll", "CoInitializeEx");
    HRESULT(WINAPI * co_create)
    (REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *) = (void *)proc("ole32.dll", "CoCreateInstance");
    void(WINAPI * co_free)(LPVOID) = (void *)proc("ole32.dll", "CoTaskMemFree");
    if (co_init)
        co_init(NULL, COINIT_APARTMENTTHREADED);
    INetCfg *nc = NULL;
    INetCfgLock *lock = NULL;
    INetCfgClassSetup *setup = NULL;
    INetCfgComponent *comp = NULL;
    LPWSTR holder = NULL;
    HRESULT hr = co_create ? co_create(&clsid_netcfg, NULL, CLSCTX_INPROC_SERVER, &iid_netcfg, (void **)&nc) : E_FAIL;
    BOOL locked = SUCCEEDED(hr) && SUCCEEDED(INetCfg_QueryInterface(nc, &iid_lock, (void **)&lock)) &&
                  INetCfgLock_AcquireWriteLock(lock, 5000, L"knet64", &holder) == S_OK;
    BOOL init = locked && INetCfg_Initialize(nc, NULL) == S_OK;
    HRESULT installed = init ? INetCfg_QueryNetCfgClass(nc, &guid_service, &iid_setup, (void **)&setup) : E_FAIL;
    OBO_TOKEN obo = {.Type = OBO_USER};
    if (SUCCEEDED(installed))
        installed = INetCfgClassSetup_Install(setup, L"synth_lwf", &obo, 0, 0, NULL, NULL, &comp);
    HRESULT applied = SUCCEEDED(installed) ? INetCfg_Apply(nc) : E_FAIL;
    printf("knet netcfg staged %d locked %d init %d install 0x%lx apply 0x%lx component %d\n",
           oem && oem_name && !_strnicmp(oem_name + 1, "oem", 3), locked, init, installed, applied, comp != NULL);
    BOOL started = installed == S_OK && applied == S_OK;

    /* what INetCfg tells about it now: the component found by id, its key with the INF's HKR values */
    INetCfgComponent *found = NULL;
    LPWSTR id = NULL, name = NULL, bind = NULL;
    DWORD chars = 0;
    GUID cls = {0};
    BOOL find = init && INetCfg_FindComponent(nc, L"synth_lwf", &found) == S_OK && found;
    BOOL id_ok = find && INetCfgComponent_GetId(found, &id) == S_OK && id && !wcscmp(id, L"synth_lwf");
    BOOL name_ok = find && INetCfgComponent_GetDisplayName(found, &name) == S_OK && name &&
                   !wcscmp(name, L"SynthOS LWF test filter");
    BOOL class_ok = find && INetCfgComponent_GetClassGuid(found, &cls) == S_OK && IsEqualGUID(&cls, &guid_service);
    if (find)
        INetCfgComponent_GetCharacteristics(found, &chars);
    BOOL bound = find && INetCfgComponent_GetBindName(found, &bind) == S_OK && bind && bind[0] == L'{';
    char key[200] = "", filter_class[32] = "";
    if (bound) {
        snprintf(key, sizeof(key),
                 "SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E974-E325-11CE-BFC1-08002BE10318}\\%ls\\Ndis", bind);
        DWORD size = sizeof(filter_class);
        RegGetValueA(HKEY_LOCAL_MACHINE, key, "FilterClass", RRF_RT_REG_SZ, NULL, filter_class, &size);
    }
    int cards = 0;
    IEnumNetCfgComponent *e = NULL;
    if (init && INetCfg_EnumComponents(nc, &guid_net, &e) == S_OK && e) {
        INetCfgComponent *one = NULL;
        ULONG got = 0;
        while (IEnumNetCfgComponent_Next(e, 1, &one, &got) == S_OK && got == 1) {
            cards++;
            INetCfgComponent_Release(one);
        }
        IEnumNetCfgComponent_Release(e);
    }
    printf("knet netcfg find %d id %d name %d class %d chars 0x%lx hkr %s cards %d\n", find, id_ok, name_ok,
           class_ok, chars, filter_class, cards >= 2);
    if (co_free) {
        co_free(id);
        co_free(name);
        co_free(bind);
    }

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

    /* removed the way Npcap's uninstaller does it: DeInstall stops and deletes the driver's service */
    HRESULT removed = setup && found ? INetCfgClassSetup_DeInstall(setup, found, &obo, NULL) : E_FAIL;
    HRESULT reapplied = SUCCEEDED(removed) ? INetCfg_Apply(nc) : E_FAIL;
    HANDLE h = CreateFileA("\\\\.\\SynthLwf", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL control_gone = h == INVALID_HANDLE_VALUE;
    if (!control_gone)
        CloseHandle(h);
    printf("knet filter stopped %d control gone %d ping %d\n", removed == S_OK, control_gone,
           ping(peer, 1, 2000, NULL));
    INetCfgComponent *after = NULL;
    BOOL absent = init && INetCfg_FindComponent(nc, L"synth_lwf", &after) == S_FALSE && !after;
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = scm ? OpenServiceA(scm, "SynthLwf", SERVICE_QUERY_STATUS) : NULL;
    BOOL service_gone = scm && !svc;
    if (svc)
        CloseServiceHandle(svc);
    if (scm)
        CloseServiceHandle(scm);
    if (found)
        INetCfgComponent_Release(found);
    if (comp)
        INetCfgComponent_Release(comp);
    if (setup)
        INetCfgClassSetup_Release(setup);
    BOOL unlocked = FALSE;
    if (init)
        INetCfg_Uninitialize(nc);
    if (lock) {
        unlocked = INetCfgLock_ReleaseWriteLock(lock) == S_OK;
        INetCfgLock_Release(lock);
    }
    if (nc)
        INetCfg_Release(nc);
    BOOL unstaged = oem_name && uninstall_oem && uninstall_oem(oem_name + 1, 0, NULL);
    printf("knet netcfg removed %d apply 0x%lx absent %d service gone %d unlocked %d unstaged %d\n",
           removed == S_OK, reapplied, absent, service_gone, unlocked, unstaged);
}

/* the protocol's counters, in synthprot.c's order */
enum {
    P_BINDS,
    P_UNBINDS,
    P_VNET,
    P_RECEIVES,
    P_ECHO_IN,
    P_ARP_IN,
    P_SENT,
    P_COMPLETED,
    P_STATUS,
    P_PAUSES,
    P_NAMED,
    P_OPENS,
    P_COUNT
};

static BOOL prot(DWORD fn, const void *in, DWORD in_len, void *out, DWORD out_len, DWORD *got)
{
    HANDLE h = CreateFileA("\\\\.\\SynthProt", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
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

static BOOL prot_counters(LONG *c)
{
    DWORD got = 0;
    return prot(0x800, NULL, 0, c, P_COUNT * sizeof(LONG), &got) && got == P_COUNT * sizeof(LONG);
}

/* a packet driver of the kind WinPcap, Wireshark's older capture and VPN clients install: a NetTrans that
   NDIS binds to every card, which sees the frames beside the system's own stack and sends its own */
static void protocol_test(IPAddr peer)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthprot.sys");
    CopyFileA(path, "C:\\nettest\\synthprot.sys", FALSE);
    HANDLE f = CreateFileA("C:\\nettest\\synthprot.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, prot_inf, sizeof(prot_inf) - 1, &done, NULL);
    CloseHandle(f);
    BOOL(WINAPI * copy_oem)
    (PCSTR, PCSTR, DWORD, DWORD, PSTR, DWORD, PDWORD, PSTR *) = (void *)proc("setupapi.dll", "SetupCopyOEMInfA");
    BOOL(WINAPI * uninstall_oem)(PCSTR, DWORD, PVOID) = (void *)proc("setupapi.dll", "SetupUninstallOEMInfA");
    char staged[MAX_PATH] = "";
    BOOL oem = copy_oem && copy_oem("C:\\nettest\\synthprot.inf", "C:\\nettest\\", SPOST_PATH, 0, staged,
                                    sizeof(staged), NULL, NULL);
    char *oem_name = strrchr(staged, '\\');

    HRESULT(WINAPI * co_create)
    (REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *) = (void *)proc("ole32.dll", "CoCreateInstance");
    INetCfg *nc = NULL;
    INetCfgLock *lock = NULL;
    INetCfgClassSetup *setup = NULL;
    INetCfgComponent *comp = NULL;
    LPWSTR holder = NULL;
    HRESULT hr = co_create ? co_create(&clsid_netcfg, NULL, CLSCTX_INPROC_SERVER, &iid_netcfg, (void **)&nc) : E_FAIL;
    BOOL locked = SUCCEEDED(hr) && SUCCEEDED(INetCfg_QueryInterface(nc, &iid_lock, (void **)&lock)) &&
                  INetCfgLock_AcquireWriteLock(lock, 5000, L"knet64", &holder) == S_OK;
    BOOL init = locked && INetCfg_Initialize(nc, NULL) == S_OK;
    HRESULT installed = init ? INetCfg_QueryNetCfgClass(nc, &guid_trans, &iid_setup, (void **)&setup) : E_FAIL;
    OBO_TOKEN obo = {.Type = OBO_USER};
    if (SUCCEEDED(installed))
        installed = INetCfgClassSetup_Install(setup, L"synth_prot", &obo, 0, 0, NULL, NULL, &comp);
    HRESULT applied = SUCCEEDED(installed) ? INetCfg_Apply(nc) : E_FAIL;

    LONG c[P_COUNT] = {0}, b[P_COUNT];
    for (int i = 0; i < 100 && !(prot_counters(c) && c[P_VNET] && c[P_BINDS] >= 2); i++)
        Sleep(20); /* NDIS binds the protocol once the driver has started */
    printf("knet protocol installed %d staged %d bound %d vnet %ld cards %d named %ld control %d\n",
           installed == S_OK && applied == S_OK, oem && oem_name, c[P_BINDS] >= 2, c[P_VNET],
           c[P_BINDS] - c[P_UNBINDS] >= 2, c[P_NAMED], c[P_OPENS] >= 1);

    /* the system's own pings: the replies reach the protocol too, and the system still gets them */
    memcpy(b, c, sizeof(b));
    int answered = ping(peer, 3, 2000, NULL);
    Sleep(50);
    prot_counters(c);
    printf("knet protocol ping answered %d seen %d\n", answered, c[P_ECHO_IN] - b[P_ECHO_IN] >= 3);

    /* a frame of its own: the miniport answers the ARP request, the answer comes back to the protocol */
    LONG v0[C_COUNT] = {0}, v1[C_COUNT] = {0};
    counters(v0);
    memcpy(b, c, sizeof(b));
    BOOL sent = prot(0x801, NULL, 0, NULL, 0, NULL);
    for (int i = 0; i < 50 && prot_counters(c) && c[P_ARP_IN] == b[P_ARP_IN]; i++)
        Sleep(10);
    counters(v1);
    printf("knet protocol arp sent %d completed %ld driver %d answer %d\n", sent, c[P_COMPLETED] - b[P_COMPLETED],
           v1[C_ARPS] - v0[C_ARPS] == 1, c[P_ARP_IN] - b[P_ARP_IN] == 1);

    /* its own packet filter: off, it sees nothing, while the system's ping goes on as before */
    LONG fr[2] = {0};
    LONG zero = 0, normal = 9;
    memcpy(fr, &zero, 4);
    BOOL set = prot(0x802, fr, 4, fr, sizeof(fr), NULL);
    LONG set_st = fr[0], back = fr[1];
    memcpy(b, c, sizeof(b));
    answered = ping(peer, 1, 2000, NULL);
    prot(0x801, NULL, 0, NULL, 0, NULL);
    Sleep(100);
    prot_counters(c);
    printf("knet protocol mute set %d status 0x%lx back 0x%lx answered %d seen %ld\n", set, set_st, back, answered,
           c[P_RECEIVES] - b[P_RECEIVES]);
    memcpy(fr, &normal, 4);
    prot(0x802, fr, 4, fr, sizeof(fr), NULL);
    printf("knet protocol filter restored 0x%lx\n", fr[1]);

    LONG r[4] = {0};
    DWORD got = 0;
    BOOL asked = prot(0x803, NULL, 0, r, sizeof(r), &got);
    printf("knet protocol oid %d status 0x%lx bytes %ld mac %d\n", asked && got == sizeof(r), r[0], r[1],
           !memcmp(&r[2], own_mac, 6));

    /* it leaves the card itself, as a capture program closing does; NDIS pauses and unbinds it there only */
    memcpy(b, c, sizeof(b));
    BOOL left = prot(0x804, NULL, 0, NULL, 0, NULL);
    for (int i = 0; i < 100 && prot_counters(c) && c[P_VNET]; i++)
        Sleep(20);
    Sleep(100);
    prot_counters(c);
    printf("knet protocol unbind %d unbound %ld paused %ld vnet %ld others %d ping %d\n", left,
           c[P_UNBINDS] - b[P_UNBINDS], c[P_PAUSES] - b[P_PAUSES], c[P_VNET], c[P_BINDS] - c[P_UNBINDS] >= 1,
           ping(peer, 1, 2000, NULL));

    /* removed the way its uninstaller does it */
    INetCfgComponent *found = NULL;
    BOOL find = init && INetCfg_FindComponent(nc, L"synth_prot", &found) == S_OK && found;
    HRESULT removed = setup && found ? INetCfgClassSetup_DeInstall(setup, found, &obo, NULL) : E_FAIL;
    HRESULT reapplied = SUCCEEDED(removed) ? INetCfg_Apply(nc) : E_FAIL;
    HANDLE h = CreateFileA("\\\\.\\SynthProt", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL control_gone = h == INVALID_HANDLE_VALUE;
    if (!control_gone)
        CloseHandle(h);
    if (found)
        INetCfgComponent_Release(found);
    if (comp)
        INetCfgComponent_Release(comp);
    if (setup)
        INetCfgClassSetup_Release(setup);
    if (init)
        INetCfg_Uninitialize(nc);
    if (lock) {
        INetCfgLock_ReleaseWriteLock(lock);
        INetCfgLock_Release(lock);
    }
    if (nc)
        INetCfg_Release(nc);
    BOOL unstaged = oem_name && uninstall_oem && uninstall_oem(oem_name + 1, 0, NULL);
    printf("knet protocol removed %d find %d apply 0x%lx control gone %d ping %d unstaged %d\n", removed == S_OK,
           find, reapplied, control_gone, ping(peer, 1, 2000, NULL), unstaged);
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
    protocol_test(peer);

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
