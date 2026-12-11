/* 64-bit layouts of system information: processors, UI language, class info, the device tree. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <commctrl.h>
#include <setupapi.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

#include "../win32/dxgi_probe.h"

static __attribute__((noinline)) int target(int x)
{
    return x + 1;
}

static __attribute__((noinline)) int hook(int x)
{
    return x * 10;
}

/* code hooks the way Delphi libraries patch functions: make the page writable, write a jump, call it */
static void hook_test(void)
{
    unsigned char *code = (unsigned char *)target;
    DWORD old = 0;
    BOOL made = VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
    LONG rel = (LONG)((unsigned char *)hook - (code + 5));
    code[0] = 0xe9;
    memcpy(code + 1, &rel, 4);
    DWORD back = 0;
    VirtualProtect(code, 16, old, &back);
    FlushInstructionCache(GetCurrentProcess(), code, 16);
    int (*volatile fn)(int) = target;
    printf("codehook protect=%d old=%lx rwx=%lx result=%d\n", made, old, back, fn(4));
}

typedef LONG(NTAPI *query_fn)(HANDLE, ULONG, PVOID, ULONG, PULONG);

/* what a browser sandbox does before it starts a child: restricted tokens and the native API seen through ntdll */
static void sandbox_test(void)
{
    HANDLE token = NULL, dup = NULL, restricted = NULL;
    BOOL opened = OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token);
    BOOL duped = DuplicateTokenEx(token, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenImpersonation, &dup);
    BOOL made = CreateRestrictedToken(token, DISABLE_MAX_PRIVILEGE, 0, NULL, 0, NULL, 0, NULL, &restricted);
    BOOL set = SetThreadToken(NULL, dup);
    HANDLE back = NULL;
    BOOL again = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &back);
    RevertToSelf();
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)nt;
    IMAGE_NT_HEADERS64 *pe = dos ? (IMAGE_NT_HEADERS64 *)((char *)nt + dos->e_lfanew) : NULL;
    query_fn query = (query_fn)GetProcAddress(nt, "NtQueryInformationProcess");
    ULONG_PTR basic[6] = {0};
    ULONG got = 0;
    LONG status = query ? query(GetCurrentProcess(), 0, basic, sizeof(basic), &got) : -1;
    /* the sandbox's handle closer lists every handle (ProcessHandleTable) and checks one of its own is there */
    ULONG table[512], listed = 0;
    LONG tstatus = query ? query(GetCurrentProcess(), 58, table, sizeof(table), &listed) : -1;
    int found = 0;
    for (ULONG i = 0; !tstatus && i < listed / 4; i++)
        found |= (HANDLE)(ULONG_PTR)table[i] == token;
    printf("sandbox token=%d dup=%d restricted=%d set=%d thread=%d pe=%x status=%lx size=%lu peb=%d pid=%d handles=%d\n",
           opened, duped, made, set, again, pe ? pe->FileHeader.Machine : 0, (unsigned long)status, got,
           basic[1] != 0, basic[4] == GetCurrentProcessId(), found);
}

static int tab_notify;

static void tab_test(HWND parent)
{
    HWND tc = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD, 0, 0, 200, 100, parent, (HMENU)7, NULL, NULL);
    const WCHAR *names[] = {L"One", L"Two", L"Three"};
    for (int i = 0; i < 3; i++) {
        TCITEMW it = {0};
        it.mask = TCIF_TEXT | TCIF_PARAM;
        it.pszText = (WCHAR *)names[i];
        it.lParam = 11 * (i + 1);
        SendMessageW(tc, TCM_INSERTITEMW, i, (LPARAM)&it);
    }
    BOOL del = (BOOL)SendMessageW(tc, TCM_DELETEITEM, 0, 0);
    SendMessageW(tc, TCM_SETCURSEL, 1, 0);
    WCHAR buf[16] = {0};
    TCITEMW got = {0};
    got.mask = TCIF_TEXT | TCIF_PARAM;
    got.pszText = buf;
    got.cchTextMax = 16;
    SendMessageW(tc, TCM_GETITEMW, 1, (LPARAM)&got);
    RECT page = {0, 0, 200, 100}, first;
    SendMessageW(tc, TCM_ADJUSTRECT, FALSE, (LPARAM)&page);
    SendMessageW(tc, TCM_GETITEMRECT, 0, (LPARAM)&first);
    tab_notify = 0;
    SendMessageW(tc, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(first.left + 3, first.top + 3));
    printf("tabs del=%d count=%d text=%ls param=%d page=%d click=%d notify=%d\n", del,
           (int)SendMessageW(tc, TCM_GETITEMCOUNT, 0, 0), buf, (int)got.lParam, page.top > first.bottom - 4,
           (int)SendMessageW(tc, TCM_GETCURSEL, 0, 0), tab_notify == TCN_SELCHANGE);
}

static LRESULT CALLBACK tab_parent(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_NOTIFY && ((NMHDR *)l)->hwndFrom && ((NMHDR *)l)->code == TCN_SELCHANGE)
        tab_notify = TCN_SELCHANGE;
    return DefWindowProcW(h, m, w, l);
}

static void window_test(void)
{
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = tab_parent;
    wc.lpszClassName = L"tabparent";
    RegisterClassW(&wc);
    HWND parent = CreateWindowExW(0, L"tabparent", L"tabs", WS_OVERLAPPEDWINDOW, 0, 0, 300, 300, NULL, NULL, NULL, NULL);
    if (!parent)
        return;
    tab_test(parent);
    DestroyWindow(parent);
}

static const GUID iid_di8a = {0xbf798030, 0x483a, 0x4da2, {0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00}};
static const GUID sys_keyboard = {0x6f1d2b61, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const GUID sys_mouse = {0x6f1d2b60, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

static BOOL CALLBACK count_device(LPCDIDEVICEINSTANCEA d, LPVOID ctx)
{
    (*(int *)ctx) += d->dwSize == sizeof(*d);
    return DIENUM_CONTINUE;
}

/* DirectInput 8 for the keyboard and the mouse, loaded the way games do it; XInput sees no controller */
static void input_test(void)
{
    HMODULE dll = LoadLibraryA("dinput8.dll");
    typedef HRESULT(WINAPI * create_fn)(HINSTANCE, DWORD, REFIID, void **, IUnknown *);
    create_fn create = dll ? (create_fn)(void *)GetProcAddress(dll, "DirectInput8Create") : NULL;
    IDirectInput8A *di = NULL;
    HRESULT made = create ? create(GetModuleHandleA(NULL), 0x800, &iid_di8a, (void **)&di, NULL) : E_FAIL;
    int devices = 0, events = -1;
    HRESULT kbd = E_FAIL, acq = E_FAIL, state = E_FAIL, mouse = E_FAIL;
    if (di) {
        IDirectInput8_EnumDevices(di, DI8DEVCLASS_ALL, count_device, &devices, DIEDFL_ATTACHEDONLY);
        IDirectInputDevice8A *k = NULL, *m = NULL;
        kbd = IDirectInput8_CreateDevice(di, &sys_keyboard, &k, NULL);
        if (k) {
            DIDATAFORMAT f = {sizeof(f), sizeof(DIOBJECTDATAFORMAT), 0, 256, 0, NULL};
            IDirectInputDevice8_SetDataFormat(k, &f);
            DIPROPDWORD p = {{sizeof(p), sizeof(p.diph), 0, DIPH_DEVICE}, 16};
            IDirectInputDevice8_SetProperty(k, DIPROP_BUFFERSIZE, &p.diph);
            acq = IDirectInputDevice8_Acquire(k);
            BYTE keys[256];
            state = IDirectInputDevice8_GetDeviceState(k, sizeof(keys), keys);
            DIDEVICEOBJECTDATA data[16];
            DWORD n = 16;
            if (IDirectInputDevice8_GetDeviceData(k, sizeof(data[0]), data, &n, 0) == DI_OK)
                events = (int)n;
            IDirectInputDevice8_Unacquire(k);
            IDirectInputDevice8_Release(k);
        }
        if (IDirectInput8_CreateDevice(di, &sys_mouse, &m, NULL) == DI_OK) {
            DIDATAFORMAT f = {sizeof(f), sizeof(DIOBJECTDATAFORMAT), 2, sizeof(DIMOUSESTATE), 0, NULL};
            IDirectInputDevice8_SetDataFormat(m, &f);
            IDirectInputDevice8_Acquire(m);
            DIMOUSESTATE ms;
            mouse = IDirectInputDevice8_GetDeviceState(m, sizeof(ms), &ms);
            IDirectInputDevice8_Release(m);
        }
        IDirectInput8_Release(di);
    }
    HMODULE xi = LoadLibraryA("xinput1_4.dll");
    typedef DWORD(WINAPI * state_fn)(DWORD, void *);
    state_fn get = xi ? (state_fn)(void *)GetProcAddress(xi, "XInputGetState") : NULL;
    BYTE pad[16];
    printf("dinput load=%d create=%lx devices=%d kbd=%lx acquire=%lx state=%lx events=%d mouse=%lx xinput=%lu\n",
           dll != NULL, made, devices, kbd, acq, state, events, mouse, get ? get(0, pad) : 0);
}

/* the device tree through the 64-bit layouts of SP_DEVINFO_DATA and the interface structures */
static void devices_test(void)
{
    static const GUID display_class = {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
    static const GUID display_iface = {0x5b45201d, 0xf2f2, 0x4f3b, {0x85, 0xbb, 0x30, 0xff, 0x1f, 0x95, 0x35, 0x99}};
    HMODULE dll = LoadLibraryA("setupapi.dll");
    typedef HANDLE(WINAPI * get_fn)(const GUID *, const WCHAR *, HWND, DWORD);
    typedef BOOL(WINAPI * enum_fn)(HANDLE, DWORD, SP_DEVINFO_DATA *);
    typedef BOOL(WINAPI * prop_fn)(HANDLE, SP_DEVINFO_DATA *, DWORD, DWORD *, BYTE *, DWORD, DWORD *);
    typedef BOOL(WINAPI * eni_fn)(HANDLE, SP_DEVINFO_DATA *, const GUID *, DWORD, SP_DEVICE_INTERFACE_DATA *);
    typedef BOOL(WINAPI * det_fn)(HANDLE, SP_DEVICE_INTERFACE_DATA *, SP_DEVICE_INTERFACE_DETAIL_DATA_W *, DWORD,
                                  DWORD *, SP_DEVINFO_DATA *);
    get_fn get = dll ? (get_fn)(void *)GetProcAddress(dll, "SetupDiGetClassDevsW") : NULL;
    enum_fn en = dll ? (enum_fn)(void *)GetProcAddress(dll, "SetupDiEnumDeviceInfo") : NULL;
    prop_fn prop = dll ? (prop_fn)(void *)GetProcAddress(dll, "SetupDiGetDeviceRegistryPropertyW") : NULL;
    eni_fn eni = dll ? (eni_fn)(void *)GetProcAddress(dll, "SetupDiEnumDeviceInterfaces") : NULL;
    det_fn det = dll ? (det_fn)(void *)GetProcAddress(dll, "SetupDiGetDeviceInterfaceDetailW") : NULL;
    if (!get || !en || !prop || !eni || !det) {
        printf("devices64 missing\n");
        return;
    }
    HANDLE set = get(&display_class, NULL, NULL, DIGCF_PRESENT);
    SP_DEVINFO_DATA d = {sizeof(d)};
    WCHAR hw[512] = L"";
    BOOL found = en(set, 0, &d);
    if (found)
        prop(set, &d, SPDRP_HARDWAREID, NULL, (BYTE *)hw, sizeof(hw), NULL);
    HANDLE ifs = get(&display_iface, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA f = {sizeof(f)};
    DWORD need = 0;
    WCHAR path[8] = L"";
    if (eni(ifs, NULL, &display_iface, 0, &f)) {
        det(ifs, &f, NULL, 0, &need, NULL);
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *dd = malloc(need);
        dd->cbSize = sizeof(*dd);
        if (det(ifs, &f, dd, need, NULL, NULL))
            lstrcpynW(path, dd->DevicePath, 8);
        free(dd);
    }
    printf("devices64 found=%d devinst=%d hw=%.21ls need>0=%d path=%ls\n", found, d.DevInst > 1, hw, need > 0, path);
}

/* INF files through the 64-bit INFCONTEXT, whose two pointers take 8 bytes each */
static void inf_test(void)
{
    static const char text[] = "[Version]\r\nClass=Net\r\n[Models]\r\nFirst = a, b\r\nSecond = c, 0x10, d\r\n";
    HANDLE f = CreateFileA("C:\\inf64.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done;
    WriteFile(f, text, sizeof(text) - 1, &done, NULL);
    CloseHandle(f);
    HMODULE dll = LoadLibraryA("setupapi.dll");
    typedef HANDLE(WINAPI * open_fn)(const WCHAR *, const WCHAR *, DWORD, UINT *);
    typedef BOOL(WINAPI * first_fn)(HANDLE, const WCHAR *, const WCHAR *, INFCONTEXT *);
    typedef BOOL(WINAPI * next_fn)(INFCONTEXT *, INFCONTEXT *);
    typedef BOOL(WINAPI * str_fn)(INFCONTEXT *, DWORD, WCHAR *, DWORD, DWORD *);
    typedef BOOL(WINAPI * int_fn)(INFCONTEXT *, DWORD, INT *);
    typedef DWORD(WINAPI * count_fn)(INFCONTEXT *);
    open_fn open = dll ? (open_fn)(void *)GetProcAddress(dll, "SetupOpenInfFileW") : NULL;
    first_fn first = dll ? (first_fn)(void *)GetProcAddress(dll, "SetupFindFirstLineW") : NULL;
    next_fn next = dll ? (next_fn)(void *)GetProcAddress(dll, "SetupFindNextLine") : NULL;
    str_fn str = dll ? (str_fn)(void *)GetProcAddress(dll, "SetupGetStringFieldW") : NULL;
    int_fn num = dll ? (int_fn)(void *)GetProcAddress(dll, "SetupGetIntField") : NULL;
    count_fn fields = dll ? (count_fn)(void *)GetProcAddress(dll, "SetupGetFieldCount") : NULL;
    if (!open || !first || !next || !str || !num || !fields) {
        printf("inf64 missing\n");
        return;
    }
    HANDLE inf = open(L"C:\\inf64.inf", NULL, 2, NULL);
    INFCONTEXT c;
    WCHAR cls[16] = L"", key[16] = L"";
    INT n = 0;
    DWORD count = 0;
    if (inf != INVALID_HANDLE_VALUE && first(inf, L"Version", L"Class", &c))
        str(&c, 1, cls, 16, NULL);
    if (inf != INVALID_HANDLE_VALUE && first(inf, L"Models", NULL, &c) && next(&c, &c)) {
        str(&c, 0, key, 16, NULL);
        num(&c, 2, &n);
        count = fields(&c);
    }
    printf("inf64 open=%d class=%ls key=%ls int=%d fields=%lu\n", inf != INVALID_HANDLE_VALUE, cls, key, n, count);
    DeleteFileA("C:\\inf64.inf");
}

/* a kernel driver (programs/win64/dll/synthdrv.c) started as a service, then used through its device */
#define SYNTH_IOCTL(n, method) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800 + (n), method, FILE_ANY_ACCESS)

static void driver_test(void)
{
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof(path));
    while (n && path[n - 1] != '\\')
        n--;
    strcpy(path + n, "synthdrv.sys");
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = CreateServiceA(scm, "synthdrv", "SynthOS test driver", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                                   SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
    if (!svc)
        svc = OpenServiceA(scm, "synthdrv", SERVICE_ALL_ACCESS);
    BOOL started = StartServiceA(svc, 0, NULL);
    DWORD start_err = started ? 0 : GetLastError();
    SERVICE_STATUS st = {0};
    QueryServiceStatus(svc, &st);
    HANDLE dev = CreateFileA("\\\\.\\SynthTest", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    char text[] = "hello", reversed[8] = {0};
    DWORD got = 0;
    DeviceIoControl(dev, SYNTH_IOCTL(0, METHOD_BUFFERED), text, 5, reversed, sizeof(reversed), &got, NULL);
    ULONG numbers[3] = {10, 20, 30}, sum = 0;
    DWORD sum_len = 0;
    DeviceIoControl(dev, SYNTH_IOCTL(1, METHOD_NEITHER), numbers, sizeof(numbers), &sum, sizeof(sum), &sum_len,
                    NULL);
    char filled[5] = {0};
    DWORD fill_len = 0;
    DeviceIoControl(dev, SYNTH_IOCTL(2, METHOD_OUT_DIRECT), NULL, 0, filled, 4, &fill_len, NULL);
    ULONG info[5] = {0};
    DWORD info_len = 0;
    DeviceIoControl(dev, SYNTH_IOCTL(3, METHOD_BUFFERED), NULL, 0, info, sizeof(info), &info_len, NULL);
    /* the native call, as programs that skip kernel32 make it */
    typedef LONG(NTAPI * nt_ioctl)(HANDLE, HANDLE, void *, void *, ULONG_PTR *, ULONG, void *, ULONG, void *,
                                   ULONG);
    nt_ioctl native = (nt_ioctl)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtDeviceIoControlFile");
    ULONG_PTR iosb[2] = {1, 1};
    ULONG native_info[5] = {0};
    LONG native_status = native ? native(dev, NULL, NULL, NULL, iosb, SYNTH_IOCTL(3, METHOD_BUFFERED), NULL, 0,
                                         native_info, sizeof(native_info))
                                : -1;
    DWORD dummy;
    BOOL bad = DeviceIoControl(dev, SYNTH_IOCTL(9, METHOD_BUFFERED), NULL, 0, NULL, 0, &dummy, NULL);
    DWORD bad_err = GetLastError();
    CloseHandle(dev);
    SERVICE_STATUS stopped = {0};
    BOOL stop = ControlService(svc, SERVICE_CONTROL_STOP, &stopped);
    HANDLE again = CreateFileA("\\\\.\\SynthTest", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD again_err = GetLastError();
    typedef struct {
        USHORT Length, MaximumLength;
        PWSTR Buffer;
    } ustr;
    typedef LONG(NTAPI * nt_driver)(ustr *);
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    nt_driver load = (nt_driver)(void *)GetProcAddress(ntdll, "NtLoadDriver");
    nt_driver unload = (nt_driver)(void *)GetProcAddress(ntdll, "NtUnloadDriver");
    WCHAR key[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\synthdrv";
    ustr us = {(USHORT)(wcslen(key) * 2), (USHORT)sizeof(key), key};
    LONG loaded = load ? load(&us) : -1, unloaded = unload ? unload(&us) : -1;
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    printf("driver64 start=%d/%lu state=%lu open=%d reverse=%s/%lu neither=%lu/%lu direct=%s/%lu "
           "info=%lu/%lu/%lu/%lu len=%lu native=%lx/%lu/%lu bad=%d/%lu stop=%d/%lu reopen=%d/%lu ntload=%lx/%lx\n",
           started, start_err, st.dwCurrentState, dev != INVALID_HANDLE_VALUE, reversed, got, sum, sum_len, filled,
           fill_len, info[0], info[1], info[3], info[4], info_len, (unsigned long)native_status,
           (unsigned long)iosb[1], native_info[0], bad, bad_err, stop, stopped.dwCurrentState,
           again != INVALID_HANDLE_VALUE, again_err, (unsigned long)loaded, (unsigned long)unloaded);
}

int main(void)
{
    DWORD len = 0;
    BOOL first = GetLogicalProcessorInformation(NULL, &len);
    DWORD err = GetLastError();
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION *info = malloc(len);
    BOOL ok = GetLogicalProcessorInformation(info, &len);
    int cores = 0, caches = 0, l2 = 0;
    for (DWORD i = 0; ok && i < len / sizeof(*info); i++) {
        cores += info[i].Relationship == RelationProcessorCore;
        if (info[i].Relationship == RelationCache) {
            caches++;
            if (info[i].Cache.Level == 2)
                l2 = (int)(info[i].Cache.Size / 1024);
        }
    }
    printf("cpuinfo first=%d err=%lu ok=%d stride=%d cores=%d caches=%d l2=%dk\n", first, err, ok,
           (int)(len % sizeof(*info)), cores, caches, l2);
    free(info);
    WNDCLASSW wc;
    BOOL cls = GetClassInfoW(NULL, L"Button", &wc);
    printf("uilang thread=%x class=%d proc=%d name=%d\n", GetThreadUILanguage(), cls, wc.lpfnWndProc != NULL,
           wc.lpszClassName != NULL);
    /* ANGLE checks the device context it was given belongs to a window */
    HDC screen = GetDC(NULL), memory = CreateCompatibleDC(screen);
    printf("dcwindow screen=%d memory=%d\n", WindowFromDC(screen) != NULL, WindowFromDC(memory) != NULL);
    DeleteDC(memory);
    ReleaseDC(NULL, screen);
    dxgi_probe();
    hook_test();
    sandbox_test();
    window_test();
    input_test();
    devices_test();
    inf_test();
    driver_test();
    return 0;
}
