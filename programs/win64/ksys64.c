/* Loads synthsys.sys, prints what its DriverEntry found, then reads physical memory and pages the driver mapped into
   this program, and lists the loaded drivers with NtQuerySystemInformation as tools like Process Explorer do. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x850, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PHYS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x851, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_UNMAP CTL_CODE(FILE_DEVICE_UNKNOWN, 0x852, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x853, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARED CTL_CODE(FILE_DEVICE_UNKNOWN, 0x854, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef LONG(NTAPI *query_fn)(ULONG, PVOID, ULONG, PULONG);

typedef struct {
    HANDLE Section;
    PVOID MappedBase, ImageBase;
    ULONG ImageSize, Flags;
    USHORT LoadOrderIndex, InitOrderIndex, LoadCount, OffsetToFileName;
    UCHAR FullPathName[256];
} MODULE_INFO;

static const char *names[] = {"secure", "sdsize", "sddacl", "sidtext", "luid", "level", "lookaside",
                              "lookex",  "slist",  "modules", "mz",     "export", "page",  "nodebugger",
                              "dpc",     "etw",    "time",    "guid",   "wdm"};

static void list_modules(void)
{
    query_fn q = (query_fn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation");
    ULONG need = 0;
    LONG st = q ? q(11, NULL, 0, &need) : -1;
    unsigned char *buf = need ? malloc(need) : NULL;
    int ntos = 0, mine = 0;
    ULONG count = 0;
    if (buf && q(11, buf, need, &need) == 0) {
        count = *(ULONG *)buf;
        MODULE_INFO *m = (MODULE_INFO *)(buf + 8);
        for (ULONG i = 0; i < count; i++) {
            const char *file = (const char *)m[i].FullPathName + m[i].OffsetToFileName;
            ntos |= !_stricmp(file, "ntoskrnl.exe") && i == 0;
            mine |= !_stricmp(file, "synthsys.sys") && m[i].ImageBase && m[i].ImageSize;
        }
    }
    printf("ksys user modules %lx short %d count %d ntoskrnl %d synthsys %d\n", (unsigned long)st,
           (unsigned long)st == 0xc0000004ul, count >= 3, ntos, mine);
    free(buf);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthsys.sys");
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = CreateServiceA(scm, "SynthSys", "Synth system calls test driver", SERVICE_ALL_ACCESS,
                                   SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL,
                                   NULL, NULL, NULL, NULL);
    if (!svc)
        svc = OpenServiceA(scm, "SynthSys", SERVICE_ALL_ACCESS);
    BOOL started = svc && StartServiceA(svc, 0, NULL);
    printf("ksys start %d err %lu\n", started, started ? 0 : GetLastError());
    HANDLE h = CreateFileA("\\\\.\\SynthSys", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    ULONG r[19] = {0};
    DWORD n = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_STATE, NULL, 0, r, sizeof(r), &n, NULL);
    printf("ksys state %d", ok);
    for (int i = 0; i < 19; i++)
        printf(" %s %lu", names[i], r[i]);
    printf("\n");

    ULONG64 p[4] = {0};
    ok = DeviceIoControl(h, IOCTL_PHYS, NULL, 0, p, sizeof(p), &n, NULL);
    const unsigned char *view = (const unsigned char *)(ULONG_PTR)p[0];
    int same = ok && view && !memcmp(view, &p[2], 16), jump = ok && view && (view[0] == 0xea || view[0] == 0xe9);
    printf("ksys phys %d size %d same %d jump %d\n", ok, p[1] >= 16, same, jump);
    ok = DeviceIoControl(h, IOCTL_UNMAP, NULL, 0, NULL, 0, &n, NULL);
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T got = view ? VirtualQuery(view, &mbi, sizeof(mbi)) : 0;
    printf("ksys unmap %d gone %d\n", ok, got && mbi.State == MEM_FREE);

    ULONG64 s = 0;
    ok = DeviceIoControl(h, IOCTL_SHARE, NULL, 0, &s, sizeof(s), &n, NULL);
    unsigned char *shared = (unsigned char *)(ULONG_PTR)s;
    int pattern = ok && shared;
    for (int i = 0; pattern && i < 8192; i++)
        pattern = shared[i] == (unsigned char)(i * 7);
    if (shared)
        *(ULONG *)(shared + 4096) = 0x5eed1234;
    ULONG seen = 0;
    BOOL back = DeviceIoControl(h, IOCTL_SHARED, NULL, 0, &seen, sizeof(seen), &n, NULL);
    printf("ksys share %d pattern %d back %d seen %lx\n", ok, pattern, back, seen);

    list_modules();
    CloseHandle(h);
    SERVICE_STATUS st;
    ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    printf("ksys stop %d state %lu\n", ok, st.dwCurrentState);
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
