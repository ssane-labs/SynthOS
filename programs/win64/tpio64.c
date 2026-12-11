/* Thread pool I/O: overlapped reads of a file complete through CreateThreadpoolIo's callback, the way .NET
   and libuv do file and socket I/O; BindIoCompletionCallback the older way. */
#include <stdio.h>
#include <string.h>
#include <windows.h>

static HANDLE done;
static volatile LONG calls;
static ULONG last_result;
static ULONG_PTR last_bytes;

static VOID CALLBACK on_io(PTP_CALLBACK_INSTANCE instance, PVOID context, PVOID ov, ULONG result,
                           ULONG_PTR bytes, PTP_IO io)
{
    (void)instance, (void)io, (void)ov;
    last_result = result;
    last_bytes = bytes;
    InterlockedIncrement(&calls);
    if (context == (PVOID)0x1234)
        SetEvent(done);
}

static VOID CALLBACK on_bound(DWORD error, DWORD bytes, LPOVERLAPPED ov)
{
    (void)ov;
    last_result = error;
    last_bytes = bytes;
    SetEvent(done);
}

int main(void)
{
    char path[MAX_PATH];
    GetTempPathA(sizeof(path), path);
    strcat(path, "tpio64.txt");
    HANDLE w = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n;
    WriteFile(w, "thread pool io works", 20, &n, NULL);
    CloseHandle(w);

    done = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE f =
        CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    PTP_IO io = CreateThreadpoolIo(f, on_io, (PVOID)0x1234, NULL);
    char buf[64] = {0};
    OVERLAPPED ov = {0};
    ov.Offset = 7;
    StartThreadpoolIo(io);
    BOOL r = ReadFile(f, buf, 13, NULL, &ov);
    DWORD err = r ? 0 : GetLastError();
    DWORD wait = WaitForSingleObject(done, 3000);
    WaitForThreadpoolIoCallbacks(io, FALSE);
    printf("tpio read %d %lu wait %lu calls %ld result %lu bytes %lu data %s\n", io != NULL,
           err == ERROR_IO_PENDING ? 0 : err, wait, calls, last_result, (unsigned long)last_bytes, buf);
    StartThreadpoolIo(io);
    CancelThreadpoolIo(io);
    CloseThreadpoolIo(io);
    CloseHandle(f);

    HANDLE g =
        CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    BOOL bound = BindIoCompletionCallback(g, on_bound, 0);
    OVERLAPPED ov2 = {0};
    memset(buf, 0, sizeof(buf));
    ReadFile(g, buf, 6, NULL, &ov2);
    wait = WaitForSingleObject(done, 3000);
    printf("tpio bind %d wait %lu result %lu bytes %lu data %s\n", bound, wait, last_result,
           (unsigned long)last_bytes, buf);
    CloseHandle(g);
    DeleteFileA(path);
    return 0;
}
