/* Loads the stand-in display miniport (synthdxg.sys) through the service manager and stops it again. */
#include <stdio.h>
#include <string.h>
#include <windows.h>

int main(void)
{
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthdxg.sys");

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = CreateServiceA(scm, "SynthDxg", "Synth display miniport", SERVICE_ALL_ACCESS,
                                   SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL,
                                   NULL, NULL, NULL, NULL);
    if (!svc)
        svc = OpenServiceA(scm, "SynthDxg", SERVICE_ALL_ACCESS);
    BOOL started = svc && StartServiceA(svc, 0, NULL);
    printf("kdxg start %d err %lu\n", started, started ? 0 : GetLastError());
    SERVICE_STATUS status;
    BOOL stopped = started && ControlService(svc, SERVICE_CONTROL_STOP, &status);
    printf("kdxg stop %d\n", stopped);
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
