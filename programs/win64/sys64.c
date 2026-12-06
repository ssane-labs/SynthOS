/* 64-bit layouts of system information: processors, UI language, class info. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <commctrl.h>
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
    return 0;
}
