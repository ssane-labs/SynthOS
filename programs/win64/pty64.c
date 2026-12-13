/* A pseudo console the way terminals use one: the child's output arrives on the terminal's pipe, its input
   comes from the terminal's other pipe. */
#define _WIN32_WINNT 0x0a00
#define NTDDI_VERSION 0x0a000006
#include <stdio.h>
#include <string.h>
#include <windows.h>

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) {
        char line[64] = "";
        DWORD n = 0;
        ReadFile(GetStdHandle(STD_INPUT_HANDLE), line, sizeof(line) - 1, &n, NULL);
        line[n] = 0;
        char out[128];
        int len = snprintf(out, sizeof(out), "child got %s", line);
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), out, (DWORD)len, &n, NULL);
        return 0;
    }
    HANDLE in_read, in_write, out_read, out_write;
    CreatePipe(&in_read, &in_write, NULL, 0);
    CreatePipe(&out_read, &out_write, NULL, 0);
    HPCON pc = NULL;
    COORD size = {80, 25};
    HRESULT hr = CreatePseudoConsole(size, in_read, out_write, 0, &pc);
    CloseHandle(in_read);
    CloseHandle(out_write);

    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    STARTUPINFOEXA si;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, bytes);
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, pc, sizeof(pc),
                              NULL, NULL);
    char cmd[MAX_PATH + 16];
    GetModuleFileNameA(NULL, cmd, MAX_PATH);
    strcat(cmd, " child");
    PROCESS_INFORMATION pi;
    BOOL made = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                               &si.StartupInfo, &pi);
    DWORD n = 0;
    WriteFile(in_write, "hello", 5, &n, NULL);
    WaitForSingleObject(pi.hProcess, 5000);
    HRESULT resized = ResizePseudoConsole(pc, (COORD){120, 40});
    ClosePseudoConsole(pc);
    char buf[128] = "";
    DWORD got = 0, total = 0;
    while (total < sizeof(buf) - 1 && ReadFile(out_read, buf + total, sizeof(buf) - 1 - total, &got, NULL) &&
           got)
        total += got;
    buf[total] = 0;
    printf("pty made %ld %d resize %ld output [%s]\n", (long)hr, made, (long)resized, buf);
    return 0;
}
