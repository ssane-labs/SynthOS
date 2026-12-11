/* Loads the test kernel driver (synthtst.sys) through the service manager, talks to \\.\SynthTest with
   DeviceIoControl, ReadFile and WriteFile, and stops it again. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>

#define IOCTL_ECHO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SUM_DIRECT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_NEITHER, FILE_ANY_ACCESS)
#define IOCTL_TIMER CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_REGISTRY CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* \\.\PhysicalDrive0 and \\.\C: the way installers and disk tools read them */
static void raw_disks(void)
{
    HANDLE d = CreateFileA("\\\\.\\PhysicalDrive0", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    DWORD n = 0;
    DISK_GEOMETRY_EX geo;
    GET_LENGTH_INFORMATION length;
    BOOL g = DeviceIoControl(d, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &geo, sizeof(geo), &n, NULL);
    BOOL l = DeviceIoControl(d, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof(length), &n, NULL);
    static unsigned char sector[1024];
    DWORD got = 0;
    BOOL r = ReadFile(d, sector, 512, &got, NULL);
    LARGE_INTEGER at = {.QuadPart = 512}, now;
    BOOL seek = SetFilePointerEx(d, at, &now, FILE_BEGIN);
    BOOL odd = ReadFile(d, sector, 100, &got, NULL);
    DWORD odd_err = GetLastError();
    BOOL w = WriteFile(d, sector, 512, &got, NULL);
    STORAGE_PROPERTY_QUERY q = {StorageDeviceProperty, PropertyStandardQuery};
    static unsigned char desc[512];
    BOOL p = DeviceIoControl(d, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), desc, sizeof(desc), &n, NULL);
    STORAGE_DEVICE_DESCRIPTOR *sd = (STORAGE_DEVICE_DESCRIPTOR *)desc;
    printf("kdrv disk open %d geo %d %lu len %d %d read %d sector %d seek %d %lld odd %d %lu write %d prop "
           "%d %d\n",
           d != INVALID_HANDLE_VALUE, g, geo.Geometry.BytesPerSector, l,
           length.Length.QuadPart == geo.DiskSize.QuadPart && length.Length.QuadPart > 0, r, got == 512 || r,
           seek, now.QuadPart, odd, odd_err, w, p, p && sd->ProductIdOffset && desc[sd->ProductIdOffset]);
    CloseHandle(d);
    HANDLE v = CreateFileA("\\\\.\\C:", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           0, NULL);
    VOLUME_DISK_EXTENTS ext;
    STORAGE_DEVICE_NUMBER num;
    BOOL e = DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &ext, sizeof(ext), &n, NULL);
    BOOL dn = DeviceIoControl(v, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &num, sizeof(num), &n, NULL);
    printf("kdrv volume open %d extents %d %lu disk %lu number %d %lu type %lu\n", v != INVALID_HANDLE_VALUE,
           e, ext.NumberOfDiskExtents, ext.Extents[0].DiskNumber, dn, num.DeviceNumber, num.DeviceType);
    CloseHandle(v);
}

int main(void)
{
    raw_disks();
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthtst.sys");

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc =
        CreateServiceA(scm, "SynthTst", "Synth test driver", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                       SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
    if (!svc)
        svc = OpenServiceA(scm, "SynthTst", SERVICE_ALL_ACCESS);
    HKEY params;
    DWORD magic = 42;
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\SynthTst\\Parameters", 0,
                        NULL, 0, KEY_ALL_ACCESS, NULL, &params, NULL) == ERROR_SUCCESS) {
        RegSetValueExA(params, "Magic", 0, REG_DWORD, (const BYTE *)&magic, 4);
        RegCloseKey(params);
    }
    BOOL started = svc && StartServiceA(svc, 0, NULL);
    printf("kdrv start %d err %lu\n", started, started ? 0 : GetLastError());
    HANDLE none = CreateFileA("\\\\.\\NoSuchDevice", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    printf("kdrv missing %d err %lu\n", none != INVALID_HANDLE_VALUE, GetLastError());

    HANDLE h = CreateFileA("\\\\.\\SynthTest", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    printf("kdrv open %d\n", h != INVALID_HANDLE_VALUE);
    char buf[32] = "abcdef";
    DWORD n = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_ECHO, buf, 6, buf, sizeof(buf), &n, NULL);
    printf("kdrv echo %d %lu %.6s\n", ok, n, buf);
    unsigned char in[4] = {1, 2, 3, 250};
    DWORD sum = 0;
    ok = DeviceIoControl(h, IOCTL_SUM_DIRECT, in, 4, &sum, 4, &n, NULL);
    printf("kdrv sum %d %lu %lu\n", ok, n, sum);
    DWORD info[4] = {0};
    ok = DeviceIoControl(h, IOCTL_INFO, NULL, 0, info, sizeof(info), &n, NULL);
    printf("kdrv info %d %lu pid %d opens %lu pool %lu time %lu\n", ok, n, info[0] == GetCurrentProcessId(),
           info[1], info[2], info[3]);
    ok = DeviceIoControl(h, 0x12345678, NULL, 0, NULL, 0, &n, NULL);
    printf("kdrv bad %d err %lu\n", ok, GetLastError());
    ok = WriteFile(h, "stored", 6, &n, NULL);
    memset(buf, 0, sizeof(buf));
    DWORD got = 0;
    BOOL rd = ReadFile(h, buf, sizeof(buf), &got, NULL);
    printf("kdrv rw %d %lu %d %lu %s\n", ok, n, rd, got, buf);
    DWORD rv[4] = {0};
    ok = DeviceIoControl(h, IOCTL_REGISTRY, NULL, 0, rv, sizeof(rv), &n, NULL);
    DWORD loaded = 0, size = 4;
    RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\SynthTst", "Loaded",
                 RRF_RT_REG_DWORD, NULL, &loaded, &size);
    printf("kdrv registry %d type %lu params %lu values %d read %lu loaded %lu\n", ok, rv[0], rv[1],
           rv[2] >= 4, rv[3], loaded);
    DWORD t[2] = {0, 0};
    DeviceIoControl(h, IOCTL_TIMER, t, 4, t, 8, &n, NULL);
    Sleep(200);
    t[0] = 1;
    ok = DeviceIoControl(h, IOCTL_TIMER, t, 4, t, 8, &n, NULL);
    printf("kdrv timer %d ticks %d wait %lu\n", ok, t[0] >= 5 && t[0] <= 30, t[1]);
    CloseHandle(h);

    SERVICE_STATUS st;
    ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    printf("kdrv stop %d state %lu\n", ok, st.dwCurrentState);
    h = CreateFileA("\\\\.\\SynthTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    printf("kdrv gone %d\n", h == INVALID_HANDLE_VALUE);
    /* the way hardware tools load their drivers: NtLoadDriver with the service's registry path */
    typedef LONG(NTAPI * load_fn)(void *);
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    load_fn load = (load_fn)(void *)GetProcAddress(ntdll, "NtLoadDriver");
    load_fn unload = (load_fn)(void *)GetProcAddress(ntdll, "NtUnloadDriver");
    WCHAR reg[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\SynthTst";
    struct {
        USHORT length, max;
        WCHAR *buffer;
    } us = {(USHORT)(wcslen(reg) * 2), (USHORT)sizeof(reg), reg};
    LONG ls = load ? load(&us) : -1;
    h = CreateFileA("\\\\.\\SynthTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL there = h != INVALID_HANDLE_VALUE;
    if (there)
        CloseHandle(h);
    LONG us_ = unload ? unload(&us) : -1;
    printf("kdrv ntload %lx open %d unload %lx\n", (unsigned long)ls, there, (unsigned long)us_);
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
