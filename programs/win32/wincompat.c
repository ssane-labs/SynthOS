/* wincompat: the system pieces older and packed Windows tools look for: a real export directory in the built-in DLLs,
   the process snapshot, timer queues, activation contexts, the connection tables, ODBC, the service manager,
   multibyte string functions, GDI+, the device tree and driver packages. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <tlhelp32.h>
#include <setupapi.h>

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

/* look a name up the way the Unicode layer for Windows 9x does: through the export directory */
static void *walk_exports(HMODULE m, const char *name)
{
    BYTE *base = (BYTE *)m;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!d.VirtualAddress)
        return NULL;
    IMAGE_EXPORT_DIRECTORY *e = (IMAGE_EXPORT_DIRECTORY *)(base + d.VirtualAddress);
    DWORD *names = (DWORD *)(base + e->AddressOfNames), *funcs = (DWORD *)(base + e->AddressOfFunctions);
    WORD *ords = (WORD *)(base + e->AddressOfNameOrdinals);
    int lo = 0, hi = (int)e->NumberOfNames - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(name, (char *)base + names[mid]);
        if (!c)
            return base + funcs[ords[mid]];
        if (c < 0)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return NULL;
}

static void exports(void)
{
    void *a = walk_exports(GetModuleHandleA("kernel32.dll"), "FindResourceW");
    void *b = walk_exports(GetModuleHandleA("ntdll.dll"), "LdrUnloadDll");
    printf("exports walk=%d match=%d ntdll=%d\n", a != NULL, a == (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "FindResourceW"),
           b != NULL);
}

static void processes(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32 e = {sizeof(e)};
    int n = 0, self = 0;
    for (BOOL ok = Process32First(snap, &e); ok; ok = Process32Next(snap, &e), n++)
        if (e.th32ProcessID == GetCurrentProcessId() && !_stricmp(e.szExeFile, "wincompat.exe"))
            self = 1;
    CloseHandle(snap);
    DWORD pids[64], need = 0;
    BOOL(WINAPI * enum_processes)(DWORD *, DWORD, DWORD *) = (void *)proc("psapi.dll", "EnumProcesses");
    BOOL ok = enum_processes && enum_processes(pids, sizeof(pids), &need);
    printf("processes system=%d self=%d enum=%d\n", n >= 3, self, ok && need / 4 == (DWORD)n);
}

static volatile LONG fired;

static void CALLBACK on_timer(void *param, BOOLEAN timer)
{
    if (timer && param == (void *)7)
        InterlockedIncrement(&fired);
}

static void timer_queue(void)
{
    HANDLE q = CreateTimerQueue(), t = NULL;
    BOOL made = CreateTimerQueueTimer(&t, q, on_timer, (void *)7, 10, 10, 0);
    for (int i = 0; i < 200 && fired < 3; i++)
        Sleep(10);
    DeleteTimerQueueTimer(q, t, INVALID_HANDLE_VALUE);
    LONG after = fired;
    Sleep(50);
    DeleteTimerQueueEx(q, NULL);
    printf("timerqueue made=%d repeats=%d stopped=%d\n", made, fired >= 3, fired == after);
}

static void actctx(void)
{
    struct {
        HANDLE ctx;
        DWORD flags;
    } info = {0};
    BOOL(WINAPI * query)(DWORD, HANDLE, void *, ULONG, void *, SIZE_T, SIZE_T *) = (void *)proc("kernel32.dll", "QueryActCtxW");
    ULONG_PTR cookie = 0;
    HANDLE ctx = NULL;
    BOOL(WINAPI * current)(HANDLE *) = (void *)proc("kernel32.dll", "GetCurrentActCtx");
    BOOL(WINAPI * activate)(HANDLE, ULONG_PTR *) = (void *)proc("kernel32.dll", "ActivateActCtx");
    BOOL(WINAPI * deactivate)(DWORD, ULONG_PTR) = (void *)proc("kernel32.dll", "DeactivateActCtx");
    BOOL q = query && query(0x80000010, GetModuleHandleA(NULL), NULL, 1, &info, sizeof(info), NULL);
    BOOL a = activate && current && current(&ctx) && activate(info.ctx, &cookie) && deactivate(0, cookie);
    printf("actctx query=%d context=%d activate=%d\n", q, info.ctx != NULL, a);
}

static void tables(void)
{
    DWORD(WINAPI * tcp)(void *, DWORD *, BOOL, ULONG, ULONG, ULONG) = (void *)proc("iphlpapi.dll", "GetExtendedTcpTable");
    DWORD(WINAPI * udp)(void *, DWORD *, BOOL, ULONG, ULONG, ULONG) = (void *)proc("iphlpapi.dll", "GetExtendedUdpTable");
    DWORD size = 0, big[512];
    DWORD r1 = tcp ? tcp(NULL, &size, FALSE, AF_INET, 5, 0) : 1;
    DWORD r2 = tcp ? tcp(big, &size, FALSE, AF_INET, 5, 0) : 1;
    size = sizeof(big);
    DWORD r3 = udp ? udp(big, &size, FALSE, AF_INET, 1, 0) : 1;
    printf("tables size=%lu tcp=%lu udp=%lu\n", r1, r2, r3);
}

static void odbc(void)
{
    SHORT(WINAPI * alloc)(SHORT, void *, void **) = (void *)proc("odbc32.dll", "SQLAllocHandle");
    SHORT(WINAPI * attr)(void *, LONG, void *, LONG) = (void *)proc("odbc32.dll", "SQLSetEnvAttr");
    SHORT(WINAPI * connect)(void *, HWND, char *, SHORT, char *, SHORT, SHORT *, USHORT) = (void *)proc("odbc32.dll", "SQLDriverConnect");
    SHORT(WINAPI * diag)(SHORT, void *, SHORT, char *, LONG *, char *, SHORT, SHORT *) = (void *)proc("odbc32.dll", "SQLGetDiagRec");
    void *env = NULL, *dbc = NULL;
    char state[6] = "", text[256] = "";
    LONG native;
    SHORT len;
    if (!alloc || alloc(1, NULL, &env) || attr(env, 200, (void *)3, 0) || alloc(2, env, &dbc)) {
        printf("odbc no\n");
        return;
    }
    SHORT r = connect(dbc, NULL, "DSN=nothing", -3, NULL, 0, NULL, 0);
    diag(2, dbc, 1, state, &native, text, sizeof(text), &len);
    printf("odbc connect=%d state=%s\n", r, state);
}

static void services(void)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ENUMERATE_SERVICE);
    SC_HANDLE svc = scm ? OpenServiceA(scm, "Everything", SERVICE_QUERY_STATUS) : NULL;
    DWORD err = GetLastError(), need = 0, count = 5, resume = 0;
    BYTE buf[256];
    BOOL listed = scm && EnumServicesStatusA(scm, SERVICE_WIN32, SERVICE_STATE_ALL, (void *)buf, sizeof(buf), &need, &count,
                                            &resume);
    printf("scm open=%d service=%d err=%lu listed=%d count=%lu\n", scm != NULL, svc != NULL, err, listed, count);
    CloseServiceHandle(scm);
}

static void mbs(void)
{
    unsigned char *(__cdecl * cat)(unsigned char *, const unsigned char *, size_t) = (void *)proc("msvcrt.dll", "_mbsnbcat");
    int(__cdecl * cmp)(const unsigned char *, const unsigned char *, size_t) = (void *)proc("msvcrt.dll", "_mbsnbicmp");
    unsigned char buf[32] = "Curr";
    cat(buf, (const unsigned char *)"Portsxyz", 5);
    printf("mbs %s cmp=%d\n", buf, cmp(buf, (const unsigned char *)"CURRPORTS!", 9));
}

typedef struct {
    UINT32 version;
    void *callback;
    BOOL no_thread, no_codecs;
} startup_input;

static void gdiplus(void)
{
    int(WINAPI * startup)(ULONG_PTR *, const startup_input *, void *) = (void *)proc("gdiplus.dll", "GdiplusStartup");
    int(WINAPI * create)(INT, INT, INT, INT, BYTE *, void **) = (void *)proc("gdiplus.dll", "GdipCreateBitmapFromScan0");
    int(WINAPI * context)(void *, void **) = (void *)proc("gdiplus.dll", "GdipGetImageGraphicsContext");
    int(WINAPI * brush)(DWORD, void **) = (void *)proc("gdiplus.dll", "GdipCreateSolidFill");
    int(WINAPI * fill)(void *, void *, INT, INT, INT, INT) = (void *)proc("gdiplus.dll", "GdipFillRectangleI");
    int(WINAPI * pixel)(void *, INT, INT, DWORD *) = (void *)proc("gdiplus.dll", "GdipBitmapGetPixel");
    ULONG_PTR token;
    startup_input in = {1, NULL, FALSE, FALSE};
    void *bmp = NULL, *g = NULL, *b = NULL;
    DWORD inside = 0, outside = 0;
    int ok = startup && !startup(&token, &in, NULL) && !create(16, 16, 0, 0x26200a, NULL, &bmp) && !context(bmp, &g) &&
             !brush(0xff336699, &b) && !fill(g, b, 2, 2, 4, 4) && !pixel(bmp, 3, 3, &inside) && !pixel(bmp, 10, 10, &outside);
    printf("gdiplus ok=%d inside=%08lx outside=%08lx\n", ok, inside, outside);
}

/* what device managers and vendor installers read: the PCI devices through setupapi and cfgmgr32 */
typedef struct {
    DWORD cbSize;
    GUID ClassGuid;
    DWORD DevInst;
    ULONG_PTR Reserved;
} devinfo_data;

typedef struct {
    DWORD cbSize;
    GUID InterfaceClassGuid;
    DWORD Flags;
    ULONG_PTR Reserved;
} iface_data;

static const GUID display_class = {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
static const GUID display_iface = {0x5b45201d, 0xf2f2, 0x4f3b, {0x85, 0xbb, 0x30, 0xff, 0x1f, 0x95, 0x35, 0x99}};

static void devices(void)
{
    HANDLE(WINAPI * get)(const GUID *, const char *, HWND, DWORD) = (void *)proc("setupapi.dll", "SetupDiGetClassDevsA");
    BOOL(WINAPI * en)(HANDLE, DWORD, devinfo_data *) = (void *)proc("setupapi.dll", "SetupDiEnumDeviceInfo");
    BOOL(WINAPI * prop)(HANDLE, devinfo_data *, DWORD, DWORD *, BYTE *, DWORD, DWORD *) =
        (void *)proc("setupapi.dll", "SetupDiGetDeviceRegistryPropertyA");
    BOOL(WINAPI * inst)(HANDLE, devinfo_data *, char *, DWORD, DWORD *) =
        (void *)proc("setupapi.dll", "SetupDiGetDeviceInstanceIdA");
    BOOL(WINAPI * eni)(HANDLE, devinfo_data *, const GUID *, DWORD, iface_data *) =
        (void *)proc("setupapi.dll", "SetupDiEnumDeviceInterfaces");
    BOOL(WINAPI * detail)(HANDLE, iface_data *, void *, DWORD, DWORD *, devinfo_data *) =
        (void *)proc("setupapi.dll", "SetupDiGetDeviceInterfaceDetailA");
    BOOL(WINAPI * destroy)(HANDLE) = (void *)proc("setupapi.dll", "SetupDiDestroyDeviceInfoList");
    DWORD(WINAPI * locate)(DWORD *, const char *, ULONG) = (void *)proc("cfgmgr32.dll", "CM_Locate_DevNodeA");
    DWORD(WINAPI * child)(DWORD *, DWORD, ULONG) = (void *)proc("cfgmgr32.dll", "CM_Get_Child");
    DWORD(WINAPI * id)(DWORD, char *, ULONG, ULONG) = (void *)proc("cfgmgr32.dll", "CM_Get_Device_IDA");
    DWORD(WINAPI * status)(ULONG *, ULONG *, DWORD, ULONG) = (void *)proc("cfgmgr32.dll", "CM_Get_DevNode_Status");
    DWORD(WINAPI * isize)(ULONG *, const GUID *, const char *, ULONG) =
        (void *)proc("cfgmgr32.dll", "CM_Get_Device_Interface_List_SizeA");
    if (!get || !en || !prop || !inst || !eni || !detail || !destroy || !locate || !child || !id || !status || !isize) {
        printf("devices missing functions\n");
        return;
    }
    HANDLE all = get(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    devinfo_data d = {sizeof(d)};
    int count = 0;
    while (en(all, count, &d))
        count++;
    destroy(all);

    HANDLE disp = get(&display_class, NULL, NULL, DIGCF_PRESENT);
    char hw[256] = "", cls[64] = "", iid[200] = "", path[300] = "";
    d.cbSize = sizeof(d);
    if (en(disp, 0, &d)) {
        prop(disp, &d, SPDRP_HARDWAREID, NULL, (BYTE *)hw, sizeof(hw), NULL);
        prop(disp, &d, SPDRP_CLASS, NULL, (BYTE *)cls, sizeof(cls), NULL);
        inst(disp, &d, iid, sizeof(iid), NULL);
    }
    destroy(disp);

    HANDLE ifs = get(&display_iface, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    iface_data f = {sizeof(f)};
    if (eni(ifs, NULL, &display_iface, 0, &f)) {
        struct {
            DWORD cbSize;
            char path[300];
        } det = {sizeof(DWORD) + sizeof(char)};
        if (detail(ifs, &f, &det, sizeof(det), NULL, NULL))
            strcpy(path, det.path);
    }
    destroy(ifs);

    DWORD root = 0, first = 0;
    ULONG st = 0, problem = 0, len = 0;
    char rootid[64] = "";
    int cm = !locate(&root, NULL, 0) && !id(root, rootid, sizeof(rootid), 0) && !child(&first, root, 0) &&
             !status(&st, &problem, first, 0) && !isize(&len, &display_iface, NULL, 0);
    printf("devices count>0=%d display=%s class=%s instance=%.21s iface=%.24s cm=%d root=%s started=%d listed=%d\n",
           count > 0, hw, cls, iid, path, cm, rootid, (st & 8) != 0, len > 1);
}

/* a driver package the way vendor installers put one in: the INF read through setupapi, staged as oemN.inf and
   installed on the display adapter with newdev's UpdateDriverForPlugAndPlayDevices */
static const char test_inf[] =
    "; a test driver package\r\n"
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=Display\r\nClassGUID={4d36e968-e325-11ce-bfc1-08002be10318}\r\n"
    "Provider=%Maker%\r\nDriverVer=06/01/2026,1.2.3.4\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64,NTamd64.10.0...99999\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, PCI\\VEN_1234&DEV_1111\r\n\r\n"
    "[Models.NTamd64.10.0...99999]\r\n%Desc% = Wrong, PCI\\VEN_1234&DEV_1111\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst.NT]\r\nCopyFiles = Inst.Copy\r\nAddReg = Inst.Reg\r\n\r\n"
    "[Inst.Copy]\r\nsynthtst.sys\r\n\r\n"
    "[Inst.Reg]\r\nHKR,,TestValue,0x00010001,42\r\nHKR,,TestText,,\"hello, \\\r\n  world\"\r\n\r\n"
    "[Inst.NT.Services]\r\nAddService = synthtst, 0x00000002, Svc\r\n\r\n"
    "[Svc]\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\nServiceBinary = %12%\\synthtst.sys\r\n"
    "DisplayName = %Desc%\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthtst.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS Test Display\" ; the name shown\r\nDisk = \"Disk 1\"\r\n";

static void write_file(const char *path, const void *data, DWORD n)
{
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done;
    WriteFile(h, data, n, &done, NULL);
    CloseHandle(h);
}

static void inf_install(void)
{
    HANDLE(WINAPI * open)(const char *, const char *, DWORD, UINT *) = (void *)proc("setupapi.dll", "SetupOpenInfFileA");
    void(WINAPI * close)(HANDLE) = (void *)proc("setupapi.dll", "SetupCloseInfFile");
    BOOL(WINAPI * first)(HANDLE, const char *, const char *, INFCONTEXT *) =
        (void *)proc("setupapi.dll", "SetupFindFirstLineA");
    BOOL(WINAPI * str)(INFCONTEXT *, DWORD, char *, DWORD, DWORD *) = (void *)proc("setupapi.dll", "SetupGetStringFieldA");
    BOOL(WINAPI * num)(INFCONTEXT *, DWORD, INT *) = (void *)proc("setupapi.dll", "SetupGetIntField");
    LONG(WINAPI * count)(HANDLE, const char *) = (void *)proc("setupapi.dll", "SetupGetLineCountA");
    BOOL(WINAPI * stage)(const char *, const char *, DWORD, DWORD, char *, DWORD, DWORD *, char **) =
        (void *)proc("setupapi.dll", "SetupCopyOEMInfA");
    BOOL(WINAPI * unstage)(const char *, DWORD, void *) = (void *)proc("setupapi.dll", "SetupUninstallOEMInfA");
    BOOL(WINAPI * update)(HWND, const char *, const char *, DWORD, BOOL *) =
        (void *)proc("newdev.dll", "UpdateDriverForPlugAndPlayDevicesA");
    HANDLE(WINAPI * get)(const GUID *, const char *, HWND, DWORD) = (void *)proc("setupapi.dll", "SetupDiGetClassDevsA");
    BOOL(WINAPI * en)(HANDLE, DWORD, devinfo_data *) = (void *)proc("setupapi.dll", "SetupDiEnumDeviceInfo");
    BOOL(WINAPI * prop)(HANDLE, devinfo_data *, DWORD, DWORD *, BYTE *, DWORD, DWORD *) =
        (void *)proc("setupapi.dll", "SetupDiGetDeviceRegistryPropertyA");
    BOOL(WINAPI * destroy)(HANDLE) = (void *)proc("setupapi.dll", "SetupDiDestroyDeviceInfoList");
    if (!open || !close || !first || !str || !num || !count || !stage || !unstage || !update || !get || !en || !prop ||
        !destroy) {
        printf("inf missing functions\n");
        return;
    }
    CreateDirectoryA("C:\\drvtest", NULL);
    write_file("C:\\drvtest\\synthtst.inf", test_inf, sizeof(test_inf) - 1);
    write_file("C:\\drvtest\\synthtst.sys", "MZ driver", 9);

    char cls[64] = "", desc[64] = "", text[64] = "";
    INT value = 0;
    INFCONTEXT c;
    HANDLE inf = open("C:\\drvtest\\synthtst.inf", NULL, 0x2, NULL);
    if (inf != INVALID_HANDLE_VALUE) {
        if (first(inf, "Version", "Class", &c))
            str(&c, 1, cls, sizeof(cls), NULL);
        if (first(inf, "Models.NTamd64", NULL, &c))
            str(&c, 0, desc, sizeof(desc), NULL);
        if (first(inf, "Inst.Reg", "", &c) || first(inf, "Inst.Reg", NULL, &c))
            num(&c, 5, &value);
        BOOL(WINAPI * next)(INFCONTEXT *, INFCONTEXT *) = (void *)proc("setupapi.dll", "SetupFindNextLine");
        if (next && next(&c, &c))
            str(&c, 5, text, sizeof(text), NULL);
    }
    LONG lines = inf != INVALID_HANDLE_VALUE ? count(inf, "Strings") : -2;
    if (inf != INVALID_HANDLE_VALUE)
        close(inf);

    char oem[MAX_PATH] = "", *part = NULL;
    BOOL staged = stage("C:\\drvtest\\synthtst.inf", NULL, SPOST_PATH, 0, oem, sizeof(oem), NULL, &part);
    BOOL reboot = TRUE;
    BOOL installed = update(NULL, "PCI\\VEN_1234&DEV_1111", "C:\\drvtest\\synthtst.inf", 0, &reboot);
    DWORD installed_err = GetLastError();
    BOOL none = update(NULL, "PCI\\VEN_FFFF&DEV_0001", "C:\\drvtest\\synthtst.inf", 0, NULL);
    DWORD none_err = GetLastError();

    char devdesc[64] = "", service[32] = "";
    HANDLE disp = get(&display_class, NULL, NULL, DIGCF_PRESENT);
    devinfo_data d = {sizeof(d)};
    if (en(disp, 0, &d)) {
        prop(disp, &d, SPDRP_DEVICEDESC, NULL, (BYTE *)devdesc, sizeof(devdesc), NULL);
        prop(disp, &d, SPDRP_SERVICE, NULL, (BYTE *)service, sizeof(service), NULL);
    }
    destroy(disp);

    DWORD type = 0, reg = 0, n = sizeof(type);
    char image[MAX_PATH] = "";
    HKEY k;
    if (!RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\synthtst", 0, KEY_READ, &k)) {
        RegQueryValueExA(k, "Type", NULL, NULL, (BYTE *)&type, &n);
        n = sizeof(image);
        RegQueryValueExA(k, "ImagePath", NULL, NULL, (BYTE *)image, &n);
        RegCloseKey(k);
    }
    if (!RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                       "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000", 0,
                       KEY_READ, &k)) {
        n = sizeof(reg);
        RegQueryValueExA(k, "TestValue", NULL, NULL, (BYTE *)&reg, &n);
        RegCloseKey(k);
    }
    BOOL file = GetFileAttributesA("C:\\Windows\\System32\\drivers\\synthtst.sys") != INVALID_FILE_ATTRIBUTES;
    printf("inf class=%s desc=%s int=%d text=%s strings=%ld oem=%d/%.3s part=%d update=%d/%lu reboot=%d "
           "devdesc=%s service=%s file=%d type=%lu value=%lu image=%s none=%d/%lx\n",
           cls, desc, value, text, lines, staged, oem + (strlen(oem) > 15 ? 15 : 0), part != NULL, installed,
           installed_err, reboot, devdesc, service, file, type, reg, image, none, none_err);

    /* leave the system as it was */
    unstage(oem, 0, NULL);
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\synthtst");
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000");
    char key[200] = "SYSTEM\\CurrentControlSet\\Enum\\";
    if (en && (disp = get(&display_class, NULL, NULL, DIGCF_PRESENT)) && en(disp, 0, &d)) {
        BOOL(WINAPI * inst)(HANDLE, devinfo_data *, char *, DWORD, DWORD *) =
            (void *)proc("setupapi.dll", "SetupDiGetDeviceInstanceIdA");
        inst(disp, &d, key + strlen(key), sizeof(key) - strlen(key), NULL);
        RegDeleteKeyA(HKEY_LOCAL_MACHINE, key);
        destroy(disp);
    }
    DeleteFileA("C:\\Windows\\System32\\drivers\\synthtst.sys");
}

/* a 64-bit kernel driver (synthdrv.sys, built with sys64) started and used by this 32-bit program: the driver runs
   in the driver host, as on Windows it runs in the kernel */
#define SYNTH_IOCTL(n, method) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800 + (n), method, FILE_ANY_ACCESS)

typedef struct {
    USHORT Length, MaximumLength;
    PWSTR Buffer;
} ustr;

static void driver(void)
{
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof(path));
    while (n && path[n - 1] != '\\')
        n--;
    strcpy(path + n, "synthdrv.sys");
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = CreateServiceA(scm, "synthdrv32", "SynthOS test driver", SERVICE_ALL_ACCESS,
                                   SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL,
                                   NULL, NULL, NULL);
    BOOL started = StartServiceA(svc, 0, NULL);
    DWORD start_err = started ? 0 : GetLastError();
    HANDLE dev = CreateFileA("\\\\.\\SynthTest", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    char reversed[8] = {0};
    DWORD got = 0;
    DeviceIoControl(dev, SYNTH_IOCTL(0, METHOD_BUFFERED), "driver", 6, reversed, sizeof(reversed), &got, NULL);
    ULONG numbers[2] = {5, 7}, sum = 0;
    DWORD sum_len = 0;
    DeviceIoControl(dev, SYNTH_IOCTL(1, METHOD_NEITHER), numbers, sizeof(numbers), &sum, sizeof(sum), &sum_len,
                    NULL);
    /* a second handle, through the native name */
    HANDLE dev2 = CreateFileA("\\\\.\\Global\\SynthTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    ULONG info[5] = {0};
    DWORD info_len = 0;
    DeviceIoControl(dev2, SYNTH_IOCTL(3, METHOD_BUFFERED), NULL, 0, info, sizeof(info), &info_len, NULL);
    CloseHandle(dev2);
    CloseHandle(dev);
    SERVICE_STATUS st = {0};
    BOOL stop = ControlService(svc, SERVICE_CONTROL_STOP, &st);
    /* NtLoadDriver and NtUnloadDriver by the service's key */
    typedef LONG(NTAPI * nt_driver)(ustr *);
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    nt_driver load = (nt_driver)(void *)GetProcAddress(ntdll, "NtLoadDriver");
    nt_driver unload = (nt_driver)(void *)GetProcAddress(ntdll, "NtUnloadDriver");
    WCHAR key[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\synthdrv32";
    ustr us = {(USHORT)(wcslen(key) * 2), (USHORT)sizeof(key), key};
    LONG loaded = load ? load(&us) : -1;
    HANDLE dev3 = CreateFileA("\\\\.\\SynthTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    CloseHandle(dev3);
    LONG unloaded = unload ? unload(&us) : -1, again = unload ? unload(&us) : -1;
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    printf("driver start=%d/%lu open=%d reverse=%s/%lu neither=%lu/%lu global=%d opens=%lu/%lu stop=%d/%lu "
           "ntload=%lx/%d ntunload=%lx/%lx\n",
           started, start_err, dev != INVALID_HANDLE_VALUE, reversed, got, sum, sum_len,
           dev2 != INVALID_HANDLE_VALUE, info[0], info[1], stop, st.dwCurrentState, (unsigned long)loaded,
           dev3 != INVALID_HANDLE_VALUE, (unsigned long)unloaded, (unsigned long)again);
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "all";
    struct {
        const char *name;
        void (*fn)(void);
    } parts[] = {{"exports", exports}, {"processes", processes}, {"timerqueue", timer_queue}, {"actctx", actctx},
                 {"tables", tables},   {"odbc", odbc},           {"scm", services},           {"mbs", mbs},
                 {"gdiplus", gdiplus}, {"devices", devices}, {"inf", inf_install}, {"driver", driver}};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        if (!strcmp(what, "all") || !strcmp(what, parts[i].name))
            parts[i].fn();
    return 0;
}
