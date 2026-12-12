/* Installs the Plug and Play test driver (synthpnp.sys) from an INF for QEMU's "edu" PCI device, the way a
   vendor's setup does: the system starts the driver, it adds its device on top of the PCI one, gets the device's
   memory and interrupt, and turns on its interface, which programs find with SetupDi. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x820, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_RAISE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_DMA CTL_CODE(FILE_DEVICE_UNKNOWN, 0x822, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_DMA_RESULT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x823, METHOD_BUFFERED, FILE_ANY_ACCESS)

static const GUID guid_synthpnp = {0x5b2a7e10, 0x4c1d, 0x4f6e, {0x9a, 0x2b, 0x31, 0x7c, 0x55, 0x0e, 0x8d, 0x42}};

static const char inf[] =
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=System\r\nClassGUID={4d36e97d-e325-11ce-bfc1-08002be10318}\r\n"
    "Provider=%Maker%\r\nDriverVer=12/01/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, PCI\\VEN_1234&DEV_11E8\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst.NT]\r\nCopyFiles = Inst.Copy\r\n\r\n[Inst.Copy]\r\nsynthpnp.sys\r\n\r\n"
    "[Inst.NT.Services]\r\nAddService = SynthPnp, 0x00000002, Svc\r\n\r\n"
    "[Svc]\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\nServiceBinary = %12%\\synthpnp.sys\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthpnp.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS PnP Test Device\"\r\nDisk = \"Disk 1\"\r\n";

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

/* the device's interface path, as programs look it up */
static BOOL interface_path(char *out, DWORD cap)
{
    HDEVINFO(WINAPI * get)(const GUID *, PCSTR, HWND, DWORD) = (void *)proc("setupapi.dll", "SetupDiGetClassDevsA");
    BOOL(WINAPI * en)(HDEVINFO, PSP_DEVINFO_DATA, const GUID *, DWORD, PSP_DEVICE_INTERFACE_DATA) =
        (void *)proc("setupapi.dll", "SetupDiEnumDeviceInterfaces");
    BOOL(WINAPI * detail)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_A, DWORD, DWORD *,
                          PSP_DEVINFO_DATA) = (void *)proc("setupapi.dll", "SetupDiGetDeviceInterfaceDetailA");
    BOOL(WINAPI * destroy)(HDEVINFO) = (void *)proc("setupapi.dll", "SetupDiDestroyDeviceInfoList");
    if (!get || !en || !detail || !destroy)
        return FALSE;
    HDEVINFO set = get(&guid_synthpnp, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return FALSE;
    SP_DEVICE_INTERFACE_DATA data = {.cbSize = sizeof(data)};
    BOOL ok = en(set, NULL, &guid_synthpnp, 0, &data);
    if (ok) {
        char buf[300];
        PSP_DEVICE_INTERFACE_DETAIL_DATA_A d = (void *)buf;
        d->cbSize = sizeof(*d);
        ok = detail(set, &data, d, sizeof(buf), NULL, NULL);
        if (ok)
            lstrcpynA(out, d->DevicePath, (int)cap);
    }
    destroy(set);
    return ok;
}

int main(void)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthpnp.sys");
    CreateDirectoryA("C:\\pnptest", NULL);
    BOOL copied = CopyFileA(path, "C:\\pnptest\\synthpnp.sys", FALSE);
    HANDLE f = CreateFileA("C:\\pnptest\\synthpnp.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, inf, sizeof(inf) - 1, &done, NULL);
    CloseHandle(f);

    BOOL(WINAPI * update)(HWND, const char *, const char *, DWORD, BOOL *) =
        (void *)proc("newdev.dll", "UpdateDriverForPlugAndPlayDevicesA");
    BOOL reboot = FALSE;
    BOOL installed = update && update(NULL, "PCI\\VEN_1234&DEV_11E8", "C:\\pnptest\\synthpnp.inf", 1, &reboot);
    printf("pnp install %d copied %d err %lu reboot %d\n", installed, copied, installed ? 0 : GetLastError(), reboot);

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = OpenServiceA(scm, "SynthPnp", SERVICE_ALL_ACCESS);
    SERVICE_STATUS st = {0};
    QueryServiceStatus(svc, &st);
    printf("pnp service %d state %lu\n", svc != NULL, st.dwCurrentState);

    HANDLE h = CreateFileA("\\\\.\\SynthPnp", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD r[8], n = 0;
    memset(r, 0xff, sizeof(r));
    BOOL ok = DeviceIoControl(h, IOCTL_STATE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("pnp state %d started %lu memory %lu irq %lu id %lu connect %lx iface %lx stack %lu hwid %lu\n", ok, r[0],
           r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(h, IOCTL_RAISE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("pnp raise %d wait %lx isr %lu dpc %lu\n", ok, r[0], r[1], r[2]);

    /* DMA: the card writes a pattern into 4 KiB of this buffer that starts mid-page, so it spans two pages: one
       scatter/gather element when their frames happen to be adjacent, two when not */
    unsigned char *page = VirtualAlloc(NULL, 0x3000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    unsigned char *buf = page + 0x800;
    memset(buf, 0, 0x1000);
    ok = page && DeviceIoControl(h, IOCTL_DMA, NULL, 0, buf, 0x1000, &n, NULL);
    int same = 0;
    for (int i = 0; page && i < 0x1000; i++)
        same += buf[i] == (unsigned char)(i * 7 + 3);
    memset(r, 0xff, sizeof(r));
    BOOL got = DeviceIoControl(h, IOCTL_DMA_RESULT, NULL, 0, r, sizeof(r), &n, NULL);
    printf("pnp dma %d %d bus %lx config %lu regs %lu to card %lu elements %d back %lu high %lu align %lu same %d\n",
           ok, got, r[0], r[1], r[2], r[3], r[4] == 1 || r[4] == 2, r[5], r[6], r[7], same);
    if (page)
        VirtualFree(page, 0, MEM_RELEASE);
    CloseHandle(h);

    char ipath[300] = "";
    BOOL found = interface_path(ipath, sizeof(ipath));
    HANDLE hi = found ? CreateFileA(ipath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL)
                      : INVALID_HANDLE_VALUE;
    memset(r, 0xff, sizeof(r));
    ok = hi != INVALID_HANDLE_VALUE && DeviceIoControl(hi, IOCTL_STATE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("pnp interface %d edu %d open %d started %lu\n", found, strstr(ipath, "ven_1234&dev_11e8") != NULL,
           hi != INVALID_HANDLE_VALUE, ok ? r[0] : 99);
    if (hi != INVALID_HANDLE_VALUE)
        CloseHandle(hi);

    ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    DWORD removed = 77, size = 4;
    RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\SynthPnp", "Removed", RRF_RT_REG_DWORD,
                 NULL, &removed, &size);
    char after[300] = "";
    BOOL still = interface_path(after, sizeof(after));
    printf("pnp stop %d state %lu removed %lu interface %d\n", ok, st.dwCurrentState, removed, still);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
