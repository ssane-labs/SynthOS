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

int main(void)
{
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
