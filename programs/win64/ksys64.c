/* Loads synthsys.sys, prints what its DriverEntry found, then reads physical memory and pages the driver mapped into
   this program, lists the loaded drivers with NtQuerySystemInformation as tools like Process Explorer do, and has
   the driver work with files, with a second copy of this program ("ksys64 child") and with memory here. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winioctl.h>

#define IOCTL_STATE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x850, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PHYS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x851, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_UNMAP CTL_CODE(FILE_DEVICE_UNKNOWN, 0x852, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x853, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SHARED CTL_CODE(FILE_DEVICE_UNKNOWN, 0x854, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_FILES CTL_CODE(FILE_DEVICE_UNKNOWN, 0x855, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PROCESS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x856, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VM CTL_CODE(FILE_DEVICE_UNKNOWN, 0x857, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VM_FREE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x858, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SEH CTL_CODE(FILE_DEVICE_UNKNOWN, 0x859, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_EXTRA CTL_CODE(FILE_DEVICE_UNKNOWN, 0x85a, METHOD_BUFFERED, FILE_ANY_ACCESS)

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

/* the program the driver looks into: known bytes at a known address, and it waits for the driver's mark */
static int child(void)
{
    unsigned char *m = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    FILE *fp = fopen("C:\\Temp\\ksyschild.txt", "w");
    if (!m || !fp)
        return 2;
    memcpy(m, "child memory 1234", 17);
    fprintf(fp, "%p\n", (void *)m);
    fclose(fp);
    for (int i = 0; i < 400 && m[100] != 0x5a; i++)
        Sleep(10);
    return m[100] == 0x5a ? 0 : 1;
}

static void other_tests(HANDLE h)
{
    static const char *const file_names[] = {"create", "append", "size",   "read",   "eof",  "rename",  "attrs",
                                             "delete", "gone",   "inside", "rmdir", "rmgone", "own", "keep"};
    ULONG f[14] = {0};
    DWORD n = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_FILES, NULL, 0, f, sizeof(f), &n, NULL);
    printf("ksys files %d", ok);
    for (int i = 0; i < 14; i++)
        printf(" %s %lu", file_names[i], f[i]);
    char kept[32] = {0};
    FILE *fp = fopen("C:\\Temp\\ksyskeep.txt", "rb");
    if (fp) {
        fread(kept, 1, sizeof(kept) - 1, fp);
        fclose(fp);
        DeleteFileA("C:\\Temp\\ksyskeep.txt");
    }
    printf(" program %d\n", !strcmp(kept, "from the driver"));

    char cmd[MAX_PATH + 16];
    GetModuleFileNameA(NULL, cmd, MAX_PATH);
    strcat(cmd, " child");
    STARTUPINFOA si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    BOOL spawned = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    void *at = NULL;
    for (int i = 0; i < 100 && !at; i++) {
        Sleep(20);
        FILE *fp = fopen("C:\\Temp\\ksyschild.txt", "r");
        if (fp) {
            if (fscanf(fp, "%p", &at) != 1)
                at = NULL;
            fclose(fp);
        }
    }
    DeleteFileA("C:\\Temp\\ksyschild.txt");
    static const char *const proc_names[] = {"found", "id", "name", "copy", "attach", "write", "partial",
                                             "basic", "path", "self", "system"};
    ULONG64 in[2] = {spawned ? pi.dwProcessId : 0, (ULONG64)(ULONG_PTR)at};
    ULONG r[11] = {0};
    ok = DeviceIoControl(h, IOCTL_PROCESS, in, sizeof(in), r, sizeof(r), &n, NULL);
    printf("ksys process %d spawned %d", ok, spawned);
    for (int i = 0; i < 11; i++)
        printf(" %s %lu", proc_names[i], r[i]);
    DWORD code = 99;
    if (spawned) {
        WaitForSingleObject(pi.hProcess, 5000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    printf(" child %lu\n", code);

    ULONG64 v[2] = {0};
    ok = DeviceIoControl(h, IOCTL_VM, NULL, 0, v, sizeof(v), &n, NULL);
    const ULONG *mem = (const ULONG *)(ULONG_PTR)v[0];
    int filled = mem != NULL;
    for (int i = 0; filled && i < 16; i++)
        filled = mem[i * 1024] == 0xab000000u + (ULONG)i * 4096u;
    MEMORY_BASIC_INFORMATION mbi;
    int mine = mem && VirtualQuery(mem, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && mbi.RegionSize >= 65536;
    ULONG gone = 0;
    BOOL freed = DeviceIoControl(h, IOCTL_VM_FREE, NULL, 0, &gone, sizeof(gone), &n, NULL);
    printf("ksys vm %d filled %d query %llu program %d free %d gone %lu\n", ok, filled, v[1], mine, freed, gone);

    ULONG e[12] = {0};
    ok = DeviceIoControl(h, IOCTL_SEH, NULL, 0, e, sizeof(e), &n, NULL);
    printf("ksys seh %d read %lu fault %lu filter %lu continue %lu finally %lu raise %lu probe %lu %lu %lu copy %lu %lu"
           " unwind %lu\n", ok, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8], e[9], e[10], e[11]);

    ULONG x[17] = {0};
    ok = DeviceIoControl(h, IOCTL_EXTRA, NULL, 0, x, sizeof(x), &n, NULL);
    printf("ksys extra %d bitmap %lu avl %lu generic %lu strings %lu rundown %lu event %lu names %lu threads %lu"
           " copy %lu cpus %lu apc %lu csq %lu\n", ok, x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], x[8], x[9], x[10],
           x[11]);
    printf("ksys extra2 registry %lu threads %lu queue %lu compress %lu protect %lu\n", x[12], x[13], x[14], x[15],
           x[16]);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child"))
        return child();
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
    other_tests(h);
    CloseHandle(h);
    SERVICE_STATUS st;
    ok = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    printf("ksys stop %d state %lu\n", ok, st.dwCurrentState);
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
