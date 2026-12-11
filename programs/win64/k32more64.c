/* Less common kernel32 calls: the Ex/A object forms, GetBinaryType, NUMA, duration formats. */
#define _WIN32_WINNT 0x0a00
#include <stdio.h>
#include <windows.h>

int main(void)
{
    HANDLE e =
        CreateEventExA(NULL, NULL, CREATE_EVENT_MANUAL_RESET | CREATE_EVENT_INITIAL_SET, EVENT_ALL_ACCESS);
    HANDLE m = CreateMutexExA(NULL, NULL, 0, MUTEX_ALL_ACCESS);
    HANDLE s = CreateSemaphoreExA(NULL, 1, 2, NULL, 0, SEMAPHORE_ALL_ACCESS);
    printf("k32more objects %d %d %d signaled %lu\n", e != NULL, m != NULL, s != NULL,
           WaitForSingleObject(e, 0));
    char self[MAX_PATH];
    GetModuleFileNameA(NULL, self, MAX_PATH);
    DWORD type = 99;
    BOOL bt = GetBinaryTypeA(self, &type);
    ULONGLONG mask = 0;
    GROUP_AFFINITY ga;
    memset(&ga, 0xcc, sizeof(ga));
    UCHAR node = 9;
    BOOL nm = GetNumaNodeProcessorMask(0, &mask);
    BOOL nx = GetNumaNodeProcessorMaskEx(0, &ga);
    BOOL pn = GetNumaProcessorNode(0, &node);
    printf("k32more binary %d %lu numa %d %d %d %d group %u node %u large %d\n", bt, type, nm, mask != 0, nx,
           ga.Mask != 0, ga.Group, node, GetLargePageMinimum() == 0x200000);
    ULONGLONG duration = (ULONGLONG)(3600 + 2 * 60 + 5) * 10000000;
    WCHAR text[64] = L"";
    int n = GetDurationFormat(LOCALE_USER_DEFAULT, 0, NULL, duration, L"hh':'mm':'ss", text, 64);
    printf("k32more duration %d %ls\n", n, text);
    return 0;
}
