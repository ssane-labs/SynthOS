/* Loads the hardware-style test driver (synthhw.sys): its system threads and work items. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>

#define IOCTL_THREAD CTL_CODE(FILE_DEVICE_UNKNOWN, 0x810, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HANDSHAKE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x811, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_WORK CTL_CODE(FILE_DEVICE_UNKNOWN, 0x812, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_IRQ CTL_CODE(FILE_DEVICE_UNKNOWN, 0x813, METHOD_BUFFERED, FILE_ANY_ACCESS)

int main(void)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthhw.sys");
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = CreateServiceA(scm, "SynthHw", "Synth hardware test driver", SERVICE_ALL_ACCESS,
                                   SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL,
                                   NULL, NULL, NULL, NULL);
    if (!svc)
        svc = OpenServiceA(scm, "SynthHw", SERVICE_ALL_ACCESS);
    BOOL started = svc && StartServiceA(svc, 0, NULL);
    printf("hwdrv start %d err %lu\n", started, started ? 0 : GetLastError());
    HANDLE h = CreateFileA("\\\\.\\SynthHw", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD r[4] = {0}, n = 0;
    Sleep(300);
    BOOL ok = DeviceIoControl(h, IOCTL_THREAD, NULL, 0, r, sizeof(r), &n, NULL);
    printf("hwdrv thread %d ticks %d system %lu stopped %lu object %lu\n", ok, r[0] >= 3, r[1], r[2], r[3]);
    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(h, IOCTL_HANDSHAKE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("hwdrv handshake %d pong %lx ended %lx ids %lu create %lx\n", ok, r[0], r[1], r[2], r[3]);
    ok = DeviceIoControl(h, IOCTL_HANDSHAKE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("hwdrv again %d pong %lx ended %lx\n", ok, r[0], r[1]);
    memset(r, 0xff, sizeof(r));
    ok = DeviceIoControl(h, IOCTL_WORK, NULL, 0, r, sizeof(r), &n, NULL);
    printf("hwdrv work %d io %lx ex %lx value %lu item %lu\n", ok, r[0], r[1], r[2], r[3]);
    DWORD q[8];
    memset(q, 0xff, sizeof(q));
    ok = DeviceIoControl(h, IOCTL_IRQ, NULL, 0, q, sizeof(q), &n, NULL);
    printf("hwdrv irq %d found %lu line %lu connect %lx isr %lu status %lu dpc %lu wait %lx sync %lu\n", ok, q[0],
           q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
    CloseHandle(h);
    SERVICE_STATUS st;
    ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    DWORD end = 77, size = 4;
    RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\SynthHw", "ThreadEnd", RRF_RT_REG_DWORD,
                 NULL, &end, &size);
    printf("hwdrv stop %d state %lu thread end %lx\n", ok, st.dwCurrentState, end);
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
