/* Loads the test minifilter synthflt.sys with FilterLoad, as an antivirus or backup service does, connects to
   its communication port, and checks that it sees this program's files: the open it refuses, the write it
   refuses, the delete it refuses, a rename and a delete it lets through, the writes it counts per file, and
   the open it asks this program about (answered from a second thread with an overlapped FilterGetMessage).
   Then it unloads the filter and checks the refused open works again. Each line is one group of checks for
   tests/run.sh. */
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include <fltuser.h> /* after windows.h, which it needs */

enum {
    C_CREATES,
    C_WRITES,
    C_RENAMES,
    C_DELETES,
    C_BLOCKED,
    C_STREAM_WRITES,
    C_RENAMED_TO,
    C_CLEANUPS,
    C_ASKED,
    C_ASK_DENIED,
    C_CONNECTS,
    C_PIDS,
    C_COUNT
};

typedef struct {
    FILTER_MESSAGE_HEADER h;
    WCHAR name[64];
} QUESTION;

typedef struct {
    FILTER_REPLY_HEADER h;
    ULONG verdict;
} ANSWER;

static HANDLE port;
static int heard, pending, replied;

static DWORD WINAPI listener(LPVOID arg)
{
    (void)arg;
    QUESTION q;
    memset(&q, 0, sizeof(q));
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    HRESULT hr = FilterGetMessage(port, &q.h, sizeof(q), &ov);
    pending = hr == HRESULT_FROM_WIN32(ERROR_IO_PENDING);
    if (pending && WaitForSingleObject(ov.hEvent, 15000) != WAIT_OBJECT_0)
        return 1;
    heard = !wcscmp(q.name, L"ask.txt") && q.h.ReplyLength >= sizeof(FILTER_REPLY_HEADER) + sizeof(ULONG);
    ANSWER a;
    memset(&a, 0, sizeof(a));
    a.h.Status = 0;
    a.h.MessageId = q.h.MessageId;
    a.verdict = 1; /* refuse it */
    replied = FilterReplyMessage(port, &a.h, sizeof(FILTER_REPLY_HEADER) + sizeof(ULONG)) == S_OK;
    CloseHandle(ov.hEvent);
    return 0;
}

static int make(const char *name, int writes)
{
    HANDLE f = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    DWORD n;
    int ok = 1;
    for (int i = 0; i < writes; i++)
        ok &= WriteFile(f, "data", 4, &n, NULL) && n == 4;
    CloseHandle(f);
    return ok;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthflt.sys");
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc = CreateServiceA(scm, "SynthFlt", "Synth minifilter test driver", SERVICE_ALL_ACCESS,
                                   SERVICE_FILE_SYSTEM_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                                   path, "FSFilter Activity Monitor", NULL, "FltMgr", NULL, NULL);
    if (!svc)
        svc = OpenServiceA(scm, "SynthFlt", SERVICE_ALL_ACCESS);
    HRESULT hr = FilterLoad(L"SynthFlt");
    printf("kflt load %d hr %lx\n", hr == S_OK, (unsigned long)hr);

    ULONG wrong = 1, right = 0x5eedf17;
    HANDLE bad = INVALID_HANDLE_VALUE;
    HRESULT refused = FilterConnectCommunicationPort(L"\\SynthFltPort", 0, &wrong, sizeof(wrong), NULL, &bad);
    HRESULT none = FilterConnectCommunicationPort(L"\\NoSuchPort", 0, &right, sizeof(right), NULL, &bad);
    hr = FilterConnectCommunicationPort(L"\\SynthFltPort", 0, &right, sizeof(right), NULL, &port);
    printf("kflt connect %d refused %d none %d\n", hr == S_OK, refused == E_ACCESSDENIED, FAILED(none));

    CreateDirectoryA("C:\\kflt", NULL);
    SetCurrentDirectoryA("C:\\kflt");
    HANDLE f = CreateFileA("blocked.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD e = GetLastError();
    printf("kflt blocked %d err %lu absent %d\n", f == INVALID_HANDLE_VALUE, e,
           GetFileAttributesA("blocked.txt") == INVALID_FILE_ATTRIBUTES);

    int counted = make("counted.txt", 3);
    f = CreateFileA("counted.txt", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD n = 0;
    counted &=
        f != INVALID_HANDLE_VALUE && WriteFile(f, "more", 4, &n, NULL) && WriteFile(f, "more", 4, &n, NULL);
    CloseHandle(f);

    make("readonly.txt", 0);
    f = CreateFileA("readonly.txt", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL wrote = WriteFile(f, "x", 1, &n, NULL);
    e = GetLastError();
    CloseHandle(f);
    printf("kflt write %d readonly %d err %lu\n", counted, !wrote, e);

    make("keep.txt", 1);
    BOOL deleted = DeleteFileA("keep.txt");
    e = GetLastError();
    int kept = GetFileAttributesA("keep.txt") != INVALID_FILE_ATTRIBUTES;
    make("a.txt", 1);
    BOOL moved = MoveFileA("a.txt", "renamed.txt");
    int there = GetFileAttributesA("renamed.txt") != INVALID_FILE_ATTRIBUTES;
    BOOL gone = DeleteFileA("renamed.txt");
    printf("kflt change keep %d err %lu kept %d moved %d there %d gone %d\n", !deleted, e, kept, moved, there,
           gone);

    HANDLE t = CreateThread(NULL, 0, listener, NULL, 0, NULL);
    Sleep(50);
    f = CreateFileA("ask.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    e = GetLastError();
    WaitForSingleObject(t, 20000);
    CloseHandle(t);
    printf("kflt ask %d err %lu pending %d heard %d replied %d\n", f == INVALID_HANDLE_VALUE, e, pending,
           heard, replied);

    LONG c[C_COUNT];
    memset(c, 0, sizeof(c));
    DWORD got = 0;
    hr = FilterSendMessage(port, "count", 6, c, sizeof(c), &got);
    printf("kflt counters %d size %d creates %d writes %ld renames %ld deletes %ld blocked %ld stream %ld "
           "renamedto %ld cleanups %d asked %ld denied %ld connects %ld pids %d\n",
           hr == S_OK, got == sizeof(c), c[C_CREATES] >= 10, c[C_WRITES], c[C_RENAMES], c[C_DELETES],
           c[C_BLOCKED], c[C_STREAM_WRITES], c[C_RENAMED_TO], c[C_CLEANUPS] >= 8, c[C_ASKED], c[C_ASK_DENIED],
           c[C_CONNECTS], c[C_PIDS] > 0);

    CloseHandle(port);
    hr = FilterUnload(L"SynthFlt");
    BOOL again = make("blocked.txt", 1);
    printf("kflt unload %d hr %lx again %d\n", hr == S_OK, (unsigned long)hr, again);
    DeleteFileA("blocked.txt");
    DeleteFileA("counted.txt");
    DeleteFileA("readonly.txt");
    DeleteFileA("keep.txt");
    SetCurrentDirectoryA("C:\\");
    RemoveDirectoryA("C:\\kflt");
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
