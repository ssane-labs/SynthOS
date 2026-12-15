/* Installs the USB test driver (synthusb.sys) from an INF for an FTDI FT232 USB-to-serial adapter (QEMU's
   usb-serial), the way the adapter's setup does: the device shows up under the USB enumerator with its hardware
   and compatible IDs, the system starts the driver on it, and the driver's echo request sends bytes through the
   adapter and reads them back. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x830, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ECHO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x831, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_IDLE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x832, METHOD_BUFFERED, FILE_ANY_ACCESS)

static const char inf[] =
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=Ports\r\nClassGUID={4d36e978-e325-11ce-bfc1-08002be10318}\r\n"
    "Provider=%Maker%\r\nDriverVer=12/15/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, USB\\VID_0403&PID_6001\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst.NT]\r\nCopyFiles = Inst.Copy\r\n\r\n[Inst.Copy]\r\nsynthusb.sys\r\n\r\n"
    "[Inst.NT.Services]\r\nAddService = SynthUsb, 0x00000002, Svc\r\n\r\n"
    "[Svc]\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\nServiceBinary = %12%\\synthusb.sys\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthusb.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS USB Serial Port\"\r\nDisk = \"Disk 1\"\r\n";

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

/* the adapter as Device Manager lists it: present devices of the USB enumerator */
static void list_usb(void)
{
    HDEVINFO(WINAPI * get)(const GUID *, PCSTR, HWND, DWORD) = (void *)proc("setupapi.dll", "SetupDiGetClassDevsA");
    BOOL(WINAPI * en)(HDEVINFO, DWORD, PSP_DEVINFO_DATA) = (void *)proc("setupapi.dll", "SetupDiEnumDeviceInfo");
    BOOL(WINAPI * prop)(HDEVINFO, PSP_DEVINFO_DATA, DWORD, PDWORD, PBYTE, DWORD, PDWORD) =
        (void *)proc("setupapi.dll", "SetupDiGetDeviceRegistryPropertyA");
    BOOL(WINAPI * id)(HDEVINFO, PSP_DEVINFO_DATA, PSTR, DWORD, PDWORD) =
        (void *)proc("setupapi.dll", "SetupDiGetDeviceInstanceIdA");
    BOOL(WINAPI * destroy)(HDEVINFO) = (void *)proc("setupapi.dll", "SetupDiDestroyDeviceInfoList");
    if (!get || !en || !prop || !id || !destroy)
        return;
    HDEVINFO set = get(NULL, "USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (set == INVALID_HANDLE_VALUE) {
        printf("usb list failed %lu\n", GetLastError());
        return;
    }
    SP_DEVINFO_DATA d = {.cbSize = sizeof(d)};
    int found = 0, count = 0;
    for (DWORD i = 0; en(set, i, &d); i++) {
        count++;
        char instance[200] = "", hw[400] = "", compat[400] = "", cls[64] = "", service[64] = "";
        id(set, &d, instance, sizeof(instance), NULL);
        if (strncmp(instance, "USB\\VID_0403&PID_6001\\", 22))
            continue;
        found++;
        prop(set, &d, SPDRP_HARDWAREID, NULL, (BYTE *)hw, sizeof(hw), NULL);
        prop(set, &d, SPDRP_COMPATIBLEIDS, NULL, (BYTE *)compat, sizeof(compat), NULL);
        prop(set, &d, SPDRP_CLASS, NULL, (BYTE *)cls, sizeof(cls), NULL);
        prop(set, &d, SPDRP_SERVICE, NULL, (BYTE *)service, sizeof(service), NULL);
        printf("usb device %s compat %s class %s service %s\n", hw, compat, cls, service[0] ? service : "-");
    }
    printf("usb list %d\n", found);
    destroy(set);
}

int main(void)
{
    list_usb();
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthusb.sys");
    CreateDirectoryA("C:\\usbtest", NULL);
    BOOL copied = CopyFileA(path, "C:\\usbtest\\synthusb.sys", FALSE);
    HANDLE f = CreateFileA("C:\\usbtest\\synthusb.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, inf, sizeof(inf) - 1, &done, NULL);
    CloseHandle(f);

    BOOL(WINAPI * update)(HWND, const char *, const char *, DWORD, BOOL *) =
        (void *)proc("newdev.dll", "UpdateDriverForPlugAndPlayDevicesA");
    BOOL reboot = FALSE;
    BOOL installed = update && update(NULL, "USB\\VID_0403&PID_6001", "C:\\usbtest\\synthusb.inf", 1, &reboot);
    printf("usb install %d copied %d err %lu reboot %d\n", installed, copied, installed ? 0 : GetLastError(), reboot);
    list_usb();

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = OpenServiceA(scm, "SynthUsb", SERVICE_ALL_ACCESS);
    SERVICE_STATUS st = {0};
    QueryServiceStatus(svc, &st);
    printf("usb service %d state %lu\n", svc != NULL, st.dwCurrentState);

    HANDLE h = CreateFileA("\\\\.\\SynthUsb", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD r[16], n = 0;
    memset(r, 0xff, sizeof(r));
    BOOL ok = DeviceIoControl(h, IOCTL_STATE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("usb state %d started %lu ids %lu select %lx pipes %lu vendor %lu high %lu port %lu product %lu\n", ok,
           r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    printf("usb bus %lx frame %lu hwid %lu type %lu\n", r[8], r[9], r[10], r[11]);

    static const char msg[] = "hello usb, and a line longer than one packet of sixty-four bytes to read back";
    char back[256] = "";
    n = 0;
    ok = DeviceIoControl(h, IOCTL_ECHO, (void *)msg, sizeof(msg) - 1, back, sizeof(back), &n, NULL);
    printf("usb echo %d bytes %lu same %d\n", ok, n, n == sizeof(msg) - 1 && !memcmp(back, msg, n));
    memset(r, 0xff, sizeof(r));
    DeviceIoControl(h, IOCTL_STATE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("usb reads %d timeouts %lu status bytes %d\n", r[12] >= 2, r[13], r[14] >= 4);
    DWORD idle[3] = {9, 9, 9};
    ok = DeviceIoControl(h, IOCTL_IDLE, NULL, 0, idle, sizeof(idle), &n, NULL);
    printf("usb idle %d status %lx length %lu cancelled %lu\n", ok, idle[0], idle[1], idle[2]);

    /* the adapter pulled out while its driver runs: the far end of its line hangs up on this word, and QEMU then
       unplugs it; the system tells the driver, which takes its device down, and the device leaves the list */
    ok = DeviceIoControl(h, IOCTL_ECHO, "UNPLUG", 6, back, sizeof(back), &n, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
    int waited = 0;
    for (; waited < 100; waited++) {
        h = CreateFileA("\\\\.\\SynthUsb", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE)
            break;
        CloseHandle(h);
        Sleep(50);
    }
    printf("usb unplug echo %d error %d gone %d\n", ok, err != 0, waited < 100);
    list_usb();

    ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    DWORD removed = 77, size = 4;
    RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\SynthUsb", "Removed", RRF_RT_REG_DWORD,
                 NULL, &removed, &size);
    h = CreateFileA("\\\\.\\SynthUsb", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    printf("usb stop %d state %lu removed %lu gone %d\n", ok, st.dwCurrentState, removed, h == INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
