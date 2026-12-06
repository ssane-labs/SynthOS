/* Functions programs import but rarely lean on: they answer the way Windows does when the feature is absent or
   unused (no tapes, no hibernation, no other sessions), or do the small job they name. */

#include <synth/string.h>

#include "win32.h"

static BOOL WINAPI IsBadStringPtrA(const char *s, ULONG_PTR max)
{
    return s && max && !w32_readable(s, 1);
}

static BOOL WINAPI IsBadStringPtrW(const WCHAR *s, ULONG_PTR max)
{
    return s && max && !w32_readable(s, 2);
}

static BOOL WINAPI GetProcessWorkingSetSize(HANDLE h, SIZE_T *min, SIZE_T *max)
{
    UNUSED(h);
    if (min)
        *min = 200 * 1024;
    if (max)
        *max = 1380 * 1024;
    return TRUE;
}

/* a fixed block is its own handle */
static void *WINAPI LocalHandle(void *p)
{
    return p;
}

/* PROCESSOR_NUMBER: group, number, reserved */
static BOOL WINAPI GetThreadIdealProcessorEx(HANDLE h, uint8_t *number)
{
    UNUSED(h);
    if (number)
        memset(number, 0, 4);
    return TRUE;
}

static DWORD WINAPI GetWindowModuleFileNameW(HANDLE hwnd, WCHAR *buf, DWORD max)
{
    UNUSED(hwnd);
    typedef DWORD WINAPI (*fn)(HANDLE, WCHAR *, DWORD);
    fn get = (fn)w32_builtin_lookup("kernel32.dll", "GetModuleFileNameW");
    return get ? get(NULL, buf, max) : 0;
}

static int span(const WCHAR *s, const WCHAR *set, bool in)
{
    int n = 0;
    for (; s && s[n]; n++) {
        bool found = false;
        for (const WCHAR *c = set; c && *c && !found; c++)
            found = *c == s[n];
        if (found != in)
            break;
    }
    return n;
}

static int WINAPI StrSpnW(const WCHAR *s, const WCHAR *set)
{
    return span(s, set, true);
}

static int WINAPI StrCSpnW(const WCHAR *s, const WCHAR *set)
{
    return span(s, set, false);
}

static int span_a(const char *s, const char *set, bool in)
{
    int n = 0;
    for (; s && s[n]; n++)
        if ((set && strchr(set, s[n]) != NULL) != in)
            break;
    return n;
}

static int WINAPI StrSpnA(const char *s, const char *set)
{
    return span_a(s, set, true);
}

static int WINAPI StrCSpnA(const char *s, const char *set)
{
    return span_a(s, set, false);
}

/* the last match of sub before last (or the end), ignoring case */
static const WCHAR *WINAPI StrRStrIW(const WCHAR *src, const WCHAR *last, const WCHAR *sub)
{
    if (!src || !sub || !*sub)
        return NULL;
    size_t n = w32_wcslen(sub);
    const WCHAR *end = last ? last : src + w32_wcslen(src), *found = NULL;
    for (const WCHAR *p = src; p + n <= end; p++) {
        size_t k = 0;
        while (k < n && w32_towlower(p[k]) == w32_towlower(sub[k]))
            k++;
        if (k == n)
            found = p;
    }
    return found;
}

static BOOL WINAPI StrIsIntlEqualW(BOOL match_case, const WCHAR *a, const WCHAR *b, int n)
{
    for (int i = 0; n < 0 || i < n; i++) {
        WCHAR x = a[i], y = b[i];
        if (!match_case)
            x = w32_towlower(x), y = w32_towlower(y);
        if (x != y)
            return FALSE;
        if (!x)
            break;
    }
    return TRUE;
}

static BOOL WINAPI StrIsIntlEqualA(BOOL match_case, const char *a, const char *b, int n)
{
    if (n < 0)
        return match_case ? !strcmp(a, b) : !str_casecmp(a, b);
    return match_case ? !strncmp(a, b, (size_t)n) : !str_ncasecmp(a, b, (size_t)n);
}

/* cuts a command line after its program (quoted or up to the first space) */
static void WINAPI PathRemoveArgsW(WCHAR *path)
{
    bool quoted = false;
    for (WCHAR *p = path; p && *p; p++) {
        if (*p == '"')
            quoted = !quoted;
        else if (*p == ' ' && !quoted) {
            *p = 0;
            if (p > path && p[-1] == ' ')
                p[-1] = 0;
            return;
        }
    }
}

/* GetFileTitle: the name without its folder; returns the size needed when the buffer is short */
static short WINAPI GetFileTitleA(const char *file, char *buf, DWORD cap_arg)
{
    WORD cap = (WORD)cap_arg;
    if (!file)
        return -1;
    const char *name = file;
    for (const char *p = file; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            name = p + 1;
    size_t n = strlen(name) + 1;
    if (!buf || cap < n)
        return (short)n;
    memcpy(buf, name, n);
    return 0;
}

static const struct w32_export kernel32_fillers[] = {
    W32_FN(IsBadStringPtrA),
    W32_FN(IsBadStringPtrW),
    W32_FN(GetProcessWorkingSetSize),
    W32_FN(LocalHandle),
    W32_FN(GetThreadIdealProcessorEx),
    W32_AS("SetThreadGroupAffinity", w32_one3),
    W32_AS("Heap32ListFirst", w32_zero2),
    W32_AS("Heap32ListNext", w32_zero2),
    W32_AS("IdnToAscii", w32_zero5),
    W32_AS("IdnToUnicode", w32_zero5),
    W32_AS("SetVolumeLabelW", w32_zero2),
    W32_AS("SetComputerNameExW", w32_zero2),
    W32_AS("SetCommMask", w32_zero2),
    W32_AS("TransmitCommChar", w32_zero2),
    W32_AS("WaitCommEvent", w32_zero3),
    W32_AS("ReadConsoleOutputW", w32_zero5),
    W32_AS("ReadConsoleOutputAttribute", w32_zero5),
};

static const struct w32_export user32_fillers[] = {
    W32_FN(GetWindowModuleFileNameW),
    W32_AS("GetWindowModuleFileName", GetWindowModuleFileNameW),
    W32_AS("IsHungAppWindow", w32_zero1),
    W32_AS("LockSetForegroundWindow", w32_one1),
    W32_AS("LockWorkStation", w32_zero0),
    W32_AS("EndTask", w32_zero3),
};

static const struct w32_export shlwapi_fillers[] = {
    W32_FN(StrSpnW),  W32_FN(StrCSpnW),        W32_FN(StrSpnA),         W32_FN(StrCSpnA),
    W32_FN(StrRStrIW), W32_FN(StrIsIntlEqualW), W32_FN(StrIsIntlEqualA), W32_FN(PathRemoveArgsW),
};

static const struct w32_export advapi32_fillers[] = {
    W32_AS("ImpersonateSelf", w32_one1),         W32_AS("LookupPrivilegeNameW", w32_zero4),
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("GetServiceDisplayNameW", w32_zero4),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("QueryServiceConfig2W", w32_zero5),
#endif
    W32_AS("LockServiceDatabase", w32_zero1),    W32_AS("UnlockServiceDatabase", w32_zero1),
    W32_AS("EncryptFileA", w32_zero1),           W32_AS("DecryptFileA", w32_zero2),
};

static const struct w32_export power_fillers[] = {
    W32_AS("IsPwrHibernateAllowed", w32_zero0),
    W32_AS("IsPwrSuspendAllowed", w32_zero0),
    W32_AS("SetSuspendState", w32_zero3),
};

static const struct w32_export comdlg32_fillers[] = {
    W32_FN(GetFileTitleA),
};

static const struct w32_export wtsapi32_fillers[] = {
    W32_AS("WTSDisconnectSession", w32_zero3),
    W32_AS("WTSLogoffSession", w32_zero3),
};

/* winsta: the terminal-server calls behind connecting to or watching another session; there is only one */
static const struct w32_export winsta_fillers[] = {
    W32_AS("WinStationConnectW", w32_zero5),
    W32_AS("WinStationShadow", w32_zero5),
    W32_AS("WinStationGetProcessSid", w32_zero6),
    W32_AS("WinStationDisconnect", w32_zero3),
    W32_AS("WinStationQueryInformationW", w32_zero6),
};

W32_EXPORTS(kernel32_fillers_module, "kernel32.dll", kernel32_fillers);
W32_EXPORTS(user32_fillers_module, "user32.dll", user32_fillers);
W32_EXPORTS(shlwapi_fillers_module, "shlwapi.dll", shlwapi_fillers);
W32_EXPORTS(advapi32_fillers_module, "advapi32.dll", advapi32_fillers);
W32_EXPORTS(powrprof_fillers_module, "powrprof.dll", power_fillers);
W32_EXPORTS(comdlg32_fillers_module, "comdlg32.dll", comdlg32_fillers);
W32_EXPORTS(wtsapi32_fillers_module, "wtsapi32.dll", wtsapi32_fillers);
W32_EXPORTS(winsta_module, "winsta.dll", winsta_fillers);
