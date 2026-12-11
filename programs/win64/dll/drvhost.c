/* drvhost.exe: the process that holds the Windows kernel drivers programs start (kernel/win32/ntkrnl.c). All the
   work is in the kernel's SynthDriverHost, which returns once no driver is loaded. */
#include <windows.h>

void start(void)
{
    FARPROC host = GetProcAddress(GetModuleHandleA("kernel32.dll"), "SynthDriverHost");
    if (host)
        host();
    ExitProcess(0);
}
