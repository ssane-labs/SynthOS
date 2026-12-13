/* Installs the Kernel-Mode Driver Framework test driver (synthkmdf.sys) from an INF for QEMU's "edu" PCI device,
   the way a vendor's setup does, and drives it: through its device interface (found with SetupDi) and through its
   control device, \\.\SynthKmdf. Requests come back from the driver at once, from its interrupt's DPC, from a
   timer and from a work item; stopping the service removes the device and unloads the driver. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x830, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_RAISE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x831, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TIMER CTL_CODE(FILE_DEVICE_UNKNOWN, 0x832, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WORK CTL_CODE(FILE_DEVICE_UNKNOWN, 0x833, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VERSION CTL_CODE(FILE_DEVICE_UNKNOWN, 0x840, METHOD_BUFFERED, FILE_ANY_ACCESS)

static const GUID guid_synthkmdf = {0x7d1c3e42, 0x9a5b, 0x4f20, {0x8e, 0x11, 0x6c, 0x2d, 0x43, 0x90, 0xab, 0x17}};

static const char inf[] =
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=System\r\nClassGUID={4d36e97d-e325-11ce-bfc1-08002be10318}\r\n"
    "Provider=%Maker%\r\nDriverVer=12/12/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, PCI\\VEN_1234&DEV_11E8\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst.NT]\r\nCopyFiles = Inst.Copy\r\n\r\n[Inst.Copy]\r\nsynthkmdf.sys\r\n\r\n"
    "[Inst.NT.Services]\r\nAddService = SynthKmdf, 0x00000002, Svc\r\n\r\n"
    "[Svc]\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\nServiceBinary = %12%\\synthkmdf.sys\r\n\r\n"
    "[Inst.NT.Wdf]\r\nKmdfService = SynthKmdf, Kmdf\r\n\r\n[Kmdf]\r\nKmdfLibraryVersion = 1.15\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthkmdf.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS KMDF Test Device\"\r\nDisk = \"Disk 1\"\r\n";

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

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
    HDEVINFO set = get(&guid_synthkmdf, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return FALSE;
    SP_DEVICE_INTERFACE_DATA data = {.cbSize = sizeof(data)};
    BOOL ok = en(set, NULL, &guid_synthkmdf, 0, &data);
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

static DWORD param(const char *name)
{
    DWORD v = 77, size = 4;
    RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\SynthKmdf\\Parameters", name,
                 RRF_RT_REG_DWORD, NULL, &v, &size);
    return v;
}

int main(int argc, char **argv)
{
    const char *sys = argc > 1 ? argv[1] : "synthkmdf.sys";
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, sys);
    CreateDirectoryA("C:\\kmdftest", NULL);
    BOOL copied = CopyFileA(path, "C:\\kmdftest\\synthkmdf.sys", FALSE);
    HANDLE f = CreateFileA("C:\\kmdftest\\synthkmdf.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, inf, sizeof(inf) - 1, &done, NULL);
    CloseHandle(f);

    BOOL(WINAPI * update)(HWND, const char *, const char *, DWORD, BOOL *) =
        (void *)proc("newdev.dll", "UpdateDriverForPlugAndPlayDevicesA");
    BOOL reboot = FALSE;
    BOOL installed = update && update(NULL, "PCI\\VEN_1234&DEV_11E8", "C:\\kmdftest\\synthkmdf.inf", 1, &reboot);
    printf("kmdf install %d copied %d err %lu\n", installed, copied, installed ? 0 : GetLastError());

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = OpenServiceA(scm, "SynthKmdf", SERVICE_ALL_ACCESS);
    SERVICE_STATUS st = {0};
    QueryServiceStatus(svc, &st);
    printf("kmdf service %d state %lu loaded %lu globals %lu\n", svc != NULL, st.dwCurrentState, param("Loaded"),
           param("Globals"));

    char ipath[300] = "";
    BOOL found = interface_path(ipath, sizeof(ipath));
    HANDLE h = found ? CreateFileA(ipath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL)
                     : INVALID_HANDLE_VALUE;
    printf("kmdf interface %d edu %d open %d\n", found, strstr(ipath, "ven_1234&dev_11e8") != NULL,
           h != INVALID_HANDLE_VALUE);

    DWORD r[12], n = 0;
    memset(r, 0xff, sizeof(r));
    BOOL ok = DeviceIoControl(h, IOCTL_STATE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("kmdf state %d started %lu memory %lu irq %lu id %lu from %lu creates %lu context %lu stack %lu driver %lu "
           "param %lu target %lu interrupt %lu\n",
           ok, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]);
    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(h, IOCTL_STATE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("kmdf again %d context %lu\n", ok, r[6]); /* each request has a fresh context */

    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(h, IOCTL_RAISE, NULL, 0, r, 8, &n, NULL);
    printf("kmdf raise %d bytes %lu status %lx dpc %lu\n", ok, n, r[0], r[1]);
    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(h, IOCTL_TIMER, NULL, 0, r, 4, &n, NULL);
    printf("kmdf timer %d bytes %lu runs %lu\n", ok, n, r[0]);
    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(h, IOCTL_WORK, NULL, 0, r, 8, &n, NULL);
    printf("kmdf work %d bytes %lu value %lx passive %lu\n", ok, n, r[0], r[1]);
    ok = DeviceIoControl(h, 0x222fff, NULL, 0, r, 8, &n, NULL);
    printf("kmdf unknown %d err %lu\n", ok, ok ? 0 : GetLastError());
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);

    HANDLE c = CreateFileA("\\\\.\\SynthKmdf", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(c, IOCTL_VERSION, NULL, 0, r, 16, &n, NULL);
    printf("kmdf control %d %d v115 %lu v199 %lu memory %lu magic %lx\n", c != INVALID_HANDLE_VALUE, ok, r[0], r[1],
           r[2], r[3]);
    if (c != INVALID_HANDLE_VALUE)
        CloseHandle(c);

    ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    char after[300] = "";
    BOOL still = interface_path(after, sizeof(after));
    HANDLE gone = CreateFileA("\\\\.\\SynthKmdf", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    printf("kmdf stop %d state %lu closed %lu d0exit %lu released %lu cleaned %lu unloaded %lu interface %d control %d\n",
           ok, st.dwCurrentState, param("Closed"), param("D0Exit"), param("Released"), param("Cleaned"),
           param("Unloaded"), still, gone != INVALID_HANDLE_VALUE);
    if (gone != INVALID_HANDLE_VALUE)
        CloseHandle(gone);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
