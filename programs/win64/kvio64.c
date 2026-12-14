/* Installs the test driver for a real network card (synthvio.sys) the way a card vendor's setup does: an INF for
   the card's PCI hardware ID, here QEMU's virtio network card, put in with UpdateDriverForPlugAndPlayDevices. The
   system starts the driver on the card; the card's adapter shows up among the computer's network adapters with
   the card's own address, gets an address from the network by DHCP the way any adapter does, and answers a ping
   to the network's gateway, every frame going out and coming in through the card's rings and interrupt. The
   program reads the driver's counters and stops the driver, and the adapter goes away. */
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include <iphlpapi.h>
#include <winioctl.h>

#include <icmpapi.h>

static const char inf[] =
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=Net\r\nClassGUID={4d36e972-e325-11ce-bfc1-08002be10318}\r\n"
    "Provider=%Maker%\r\nDriverVer=12/14/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, PCI\\VEN_1AF4&DEV_1000\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst.NT]\r\nCharacteristics = 0x84\r\nBusType = 5\r\n*IfType = 6\r\n*MediaType = 0\r\n"
    "*PhysicalMediaType = 14\r\nCopyFiles = Inst.Copy\r\n\r\n[Inst.Copy]\r\nsynthvio.sys\r\n\r\n"
    "[Inst.NT.Services]\r\nAddService = SynthVio, 0x00000002, Svc\r\n\r\n"
    "[Svc]\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\nServiceBinary = %12%\\synthvio.sys\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthvio.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS Virtio Network Adapter\"\r\nDisk = \"Disk 1\"\r\n";

/* the card's address, as the test gives it to QEMU */
static const BYTE card_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x58};

enum {
    C_INITS,
    C_PORTS,
    C_IRQ,
    C_VENDOR,
    C_DEVICE,
    C_QUEUE,
    C_MAC,
    C_BELOW4G,
    C_ISRS,
    C_DPCS,
    C_SENT,
    C_SENT_DONE,
    C_PIECES,
    C_RECEIVED,
    C_RETURNED,
    C_RESTARTS,
    C_PAUSES,
    C_HALTS,
    C_FILTER,
    C_COUNT
};

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

/* the card's adapter: its index, or 0; its description and IPv4 address */
static DWORD find_adapter(char *desc, DWORD cap, char *ip, DWORD ipcap)
{
    DWORD(WINAPI * info)(PIP_ADAPTER_INFO, PULONG) = (void *)proc("iphlpapi.dll", "GetAdaptersInfo");
    static BYTE buf[16384];
    ULONG n = sizeof(buf);
    if (!info || info((PIP_ADAPTER_INFO)buf, &n) != NO_ERROR)
        return 0;
    for (PIP_ADAPTER_INFO a = (PIP_ADAPTER_INFO)buf; a; a = a->Next)
        if (a->AddressLength == 6 && !memcmp(a->Address, card_mac, 6)) {
            if (desc)
                lstrcpynA(desc, a->Description, (int)cap);
            if (ip)
                lstrcpynA(ip, a->IpAddressList.IpAddress.String, (int)ipcap);
            return a->Index;
        }
    return 0;
}

static BOOL counters(LONG *c)
{
    HANDLE h = CreateFileA("\\\\.\\SynthVio", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD n = 0;
    BOOL ok = DeviceIoControl(h, CTL_CODE(FILE_DEVICE_NETWORK, 0x800, METHOD_BUFFERED, 0), NULL, 0, c,
                              C_COUNT * sizeof(LONG), &n, NULL);
    CloseHandle(h);
    return ok && n == C_COUNT * sizeof(LONG);
}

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
        char data[200]; /* bigger than a scatter/gather piece is likely to be split at */
        for (int k = 0; k < (int)sizeof(data); k++)
            data[k] = (char)('a' + (k + i) % 26);
        BYTE reply[sizeof(ICMP_ECHO_REPLY) + sizeof(data) + 8 + 64];
        DWORD n = icmp_echo(h, peer, data, sizeof(data), NULL, reply, sizeof(reply), timeout);
        PICMP_ECHO_REPLY r = (PICMP_ECHO_REPLY)reply;
        if (n && r->Status == IP_SUCCESS && r->Address == peer) {
            answered++;
            if (matched)
                *matched += r->DataSize == sizeof(data) && !memcmp(r->Data, data, sizeof(data));
        }
    }
    icmp_close(h);
    return answered;
}

int main(void)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthvio.sys");
    CreateDirectoryA("C:\\viotest", NULL);
    BOOL copied = CopyFileA(path, "C:\\viotest\\synthvio.sys", FALSE);
    HANDLE f = CreateFileA("C:\\viotest\\synthvio.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, inf, sizeof(inf) - 1, &done, NULL);
    CloseHandle(f);

    BOOL(WINAPI * update)(HWND, const char *, const char *, DWORD, BOOL *) =
        (void *)proc("newdev.dll", "UpdateDriverForPlugAndPlayDevicesA");
    BOOL reboot = FALSE;
    BOOL installed = update && update(NULL, "PCI\\VEN_1AF4&DEV_1000", "C:\\viotest\\synthvio.inf", 1, &reboot);
    printf("kvio install %d copied %d err %lu\n", installed, copied, installed ? 0 : GetLastError());

    char desc[132] = "", ip[16] = "";
    DWORD index = find_adapter(desc, sizeof(desc), ip, sizeof(ip));
    printf("kvio adapter %s \"%s\"\n", index ? "found" : "missing", desc);

    /* the address the network hands out by DHCP: QEMU's user network gives the first one 10.0.3.15 */
    for (int i = 0; i < 100 && index && strcmp(ip, "10.0.3.15"); i++) {
        Sleep(100);
        find_adapter(NULL, 0, ip, sizeof(ip));
    }
    printf("kvio dhcp %s\n", ip);

    IPAddr gateway = 10 | 0 << 8 | 3 << 16 | 2u << 24;
    int matched = 0;
    int answered = ping(gateway, 3, 2000, &matched);
    printf("kvio ping answered %d matched %d\n", answered, matched);

    Sleep(50); /* the system gives the last answer's buffers back to the driver */
    LONG c[C_COUNT] = {0};
    BOOL read = counters(c);
    printf("kvio card read %d inits %ld ports %ld irq %ld vendor %lx device %lx queue %d mac %ld below4g %ld\n", read,
           c[C_INITS], c[C_PORTS], c[C_IRQ], c[C_VENDOR], c[C_DEVICE], c[C_QUEUE] >= 64, c[C_MAC], c[C_BELOW4G]);
    printf("kvio traffic interrupts %d dpcs %d sent %d done %d received %d returned %d pieces %d restarts %ld\n",
           c[C_ISRS] >= 4, c[C_DPCS] >= 4, c[C_SENT] >= 4, c[C_SENT_DONE] == c[C_SENT],
           c[C_RECEIVED] >= 4, c[C_RETURNED] == c[C_RECEIVED], c[C_PIECES] >= 1, c[C_RESTARTS]);
    fprintf(stderr, "kvio counts isrs %ld dpcs %ld sent %ld done %ld received %ld returned %ld pieces %ld\n",
            c[C_ISRS], c[C_DPCS], c[C_SENT], c[C_SENT_DONE], c[C_RECEIVED], c[C_RETURNED], c[C_PIECES]);

    /* stopping the driver takes the card's adapter away, as disabling it does */
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = OpenServiceA(scm, "SynthVio", SERVICE_ALL_ACCESS);
    SERVICE_STATUS st = {0};
    BOOL stopped = svc && ControlService(svc, SERVICE_CONTROL_STOP, &st);
    BOOL gone = !find_adapter(NULL, 0, NULL, 0);
    HANDLE h = CreateFileA("\\\\.\\SynthVio", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL control_gone = h == INVALID_HANDLE_VALUE;
    if (!control_gone)
        CloseHandle(h);
    printf("kvio stopped %d adapter gone %d control gone %d\n", stopped, gone, control_gone);
    if (svc)
        CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
