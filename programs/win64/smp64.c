/* Threads of a program on several processors: computing threads at the same time, and what they share with the rest
   of the system while they are spread over the processors (locks, events, memory, stopping one). */
#include <stdio.h>
#include <windows.h>
#include <intrin.h>

#ifndef NAME
#define NAME "smp64"
#endif
#define THREADS 6
#define ROUNDS 40

static volatile LONG processors_seen[256];
static volatile LONG shared;
static int locked_count;
static CRITICAL_SECTION cs;
static HANDLE start;

static int processor(void)
{
    int r[4];
    __cpuid(r, 1);
    return (r[1] >> 24) & 255;
}

/* pure computing, no calls: integers and floating point, the same answer wherever and however often interrupted */
static unsigned work(unsigned seed, double *fp)
{
    unsigned h = seed * 2654435761u + 1;
    double x = 1.0 + seed;
    for (int i = 0; i < 4000000; i++) {
        h ^= h << 13;
        h ^= h >> 17;
        h ^= h << 5;
        x += (double)(h & 1023) * 0.5;
    }
    *fp = x;
    return h;
}

static unsigned expected_hash[THREADS];
static double expected_fp[THREADS];
static volatile LONG wrong;

static DWORD WINAPI compute(void *p)
{
    int me = (int)(INT_PTR)p;
    WaitForSingleObject(start, INFINITE);
    for (int round = 0; round < ROUNDS / THREADS; round++) {
        double fp;
        unsigned h = work((unsigned)me, &fp);
        InterlockedExchange(&processors_seen[processor()], 1);
        if (h != expected_hash[me] || fp != expected_fp[me])
            InterlockedIncrement(&wrong);
    }
    return 0;
}

static DWORD WINAPI compute_forever(void *p)
{
    (void)p;
    double fp;
    for (;;)
        work(2, &fp);
}

/* calls into the system all the time: the lock, the atomics, fresh memory that goes away again */
static DWORD WINAPI busy_calls(void *p)
{
    int me = (int)(INT_PTR)p;
    for (int i = 0; i < 300; i++) {
        EnterCriticalSection(&cs);
        locked_count++;
        LeaveCriticalSection(&cs);
        InterlockedIncrement(&shared);
        for (volatile int spin = 0; spin < 20000; spin++) {
        }
        InterlockedExchangeAdd(&shared, 2);
        if (i % 10 == 0) {
            unsigned char *m = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!m) {
                InterlockedIncrement(&wrong);
                continue;
            }
            for (int k = 0; k < 65536; k += 4096)
                m[k] = (unsigned char)(me + k / 4096);
            for (volatile int spin = 0; spin < 100000; spin++) {
            }
            for (int k = 0; k < 65536; k += 4096)
                if (m[k] != (unsigned char)(me + k / 4096))
                    InterlockedIncrement(&wrong);
            VirtualFree(m, 0, MEM_RELEASE);
        }
    }
    return 0;
}

/* "crash": a thread faults while it computes; the program ends with that, wherever the thread was */
static DWORD WINAPI crashing(void *p)
{
    (void)p;
    double fp;
    for (int i = 0; i < 4; i++)
        work(1, &fp);
    *(volatile int *)0 = 1;
    return 0;
}

/* work between calls of the kind a busy program makes all the time: each thread's own last error, TLS slot and id,
   and a lock shared by all */
#define CALLERS 4
static DWORD slot;
static long long called;

static DWORD WINAPI calling(void *p)
{
    unsigned me = (unsigned)(INT_PTR)p;
    TlsSetValue(slot, (void *)(INT_PTR)(me + 100));
    DWORD id = GetCurrentThreadId();
    for (int i = 0; i < 2000; i++) {
        unsigned h = me;
        for (volatile int spin = 0; spin < 20000; spin++)
            h = h * 31 + (unsigned)spin;
        SetLastError(me * 10000 + i);
        EnterCriticalSection(&cs);
        if (TryEnterCriticalSection(&cs)) {
            called++;
            LeaveCriticalSection(&cs);
        }
        LeaveCriticalSection(&cs);
        if (GetLastError() != me * 10000 + i || GetCurrentThreadId() != id)
            InterlockedIncrement(&wrong);
        if (TlsGetValue(slot) != (void *)(INT_PTR)(me + 100) || GetLastError() != 0)
            InterlockedIncrement(&wrong);
    }
    return 0;
}

/* more of what busy programs call all the time: the clocks, fiber-local slots, reader-writer locks, the heap */
static SRWLOCK srw;
static DWORD fls;
static volatile long long written;

static DWORD WINAPI reading(void *p)
{
    unsigned me = (unsigned)(INT_PTR)p;
    HANDLE heap = GetProcessHeap();
    ULONGLONG last = 0;
    FlsSetValue(fls, p);
    for (int i = 0; i < 2000; i++) {
        unsigned h = me;
        for (volatile int spin = 0; spin < 5000; spin++)
            h = h * 31 + (unsigned)spin;
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        ULONGLONG ms = GetTickCount64();
        if (ms < last || q.QuadPart / 1000 > (LONGLONG)ms || FlsGetValue(fls) != p)
            InterlockedIncrement(&wrong);
        last = ms;
        if (i % 4) {
            AcquireSRWLockShared(&srw);
            long long seen = written;
            for (volatile int spin = 0; spin < 1000; spin++) {
            }
            if (seen != written)
                InterlockedIncrement(&wrong);
            ReleaseSRWLockShared(&srw);
        } else {
            AcquireSRWLockExclusive(&srw);
            written++;
            ReleaseSRWLockExclusive(&srw);
        }
        if (i % 20 == 0) {
            unsigned *m = HeapAlloc(heap, 0, 256);
            if (!m) {
                InterlockedIncrement(&wrong);
                continue;
            }
            m[0] = me;
            m[63] = (unsigned)i;
            for (volatile int spin = 0; spin < 5000; spin++) {
            }
            if (m[0] != me || m[63] != (unsigned)i)
                InterlockedIncrement(&wrong);
            HeapFree(heap, 0, m);
        }
    }
    return 0;
}

/* more threads than processors: every one of them gets its turns */
#define CROWD 24
static volatile unsigned long long turns[CROWD];
static volatile int stop;

static DWORD WINAPI crowded(void *p)
{
    int me = (int)(INT_PTR)p;
    while (!stop)
        turns[me]++;
    return 0;
}

static volatile unsigned long long spins;

static DWORD WINAPI spinner(void *p)
{
    (void)p;
    for (;;)
        spins++;
}

static DWORD WINAPI other(void *p)
{
    (void)p;
    for (volatile int i = 0; i < 2000000; i++) {
    }
    return 0;
}

int main(int argc, char **argv)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    LARGE_INTEGER freq, a, b, c;
    QueryPerformanceFrequency(&freq);
    if (argc > 1 && !lstrcmpA(argv[1], "crash")) {
        HANDLE c = CreateThread(NULL, 0, crashing, NULL, 0, NULL);
        for (int i = 0; i < 3; i++)
            CreateThread(NULL, 0, compute_forever, NULL, 0, NULL);
        WaitForSingleObject(c, INFINITE);
        printf(NAME " still here\n");
        return 1;
    }
    for (int i = 0; i < THREADS; i++)
        expected_hash[i] = work((unsigned)i, &expected_fp[i]);

    QueryPerformanceCounter(&a);
    for (int round = 0; round < ROUNDS / THREADS * THREADS; round++) {
        double fp;
        unsigned h = work((unsigned)(round % THREADS), &fp);
        if (h != expected_hash[round % THREADS] || fp != expected_fp[round % THREADS])
            wrong++;
    }
    QueryPerformanceCounter(&b);
    start = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t[THREADS];
    for (int i = 0; i < THREADS; i++)
        t[i] = CreateThread(NULL, 0, compute, (void *)(INT_PTR)i, 0, NULL);
    SetEvent(start);
    WaitForMultipleObjects(THREADS, t, TRUE, INFINITE);
    QueryPerformanceCounter(&c);
    int cpus = 0;
    for (int i = 0; i < 256; i++)
        cpus += processors_seen[i] != 0;
    double one = (double)(b.QuadPart - a.QuadPart), many = (double)(c.QuadPart - b.QuadPart);
    printf(NAME " processors=%lu used=%d speedup=%.1f (%.0f ms in one thread, %.0f ms in %d)\n",
           si.dwNumberOfProcessors, cpus, one / many, one * 1000 / freq.QuadPart,
           (double)(c.QuadPart - b.QuadPart) * 1000 / freq.QuadPart, THREADS);
    printf(NAME " computed %s\n", wrong ? "wrong" : "right");
    printf(NAME " ran on %s\n", cpus > 1 ? "several processors" : "one processor");

    InitializeCriticalSection(&cs);
    wrong = 0;
    QueryPerformanceCounter(&a);
    for (int i = 0; i < THREADS; i++)
        t[i] = CreateThread(NULL, 0, busy_calls, (void *)(INT_PTR)i, 0, NULL);
    WaitForMultipleObjects(THREADS, t, TRUE, INFINITE);
    QueryPerformanceCounter(&b);
    printf(NAME " shared locked=%d atomic=%ld memory=%s\n", locked_count, shared, wrong ? "wrong" : "right");
    printf(NAME " calls took %.0f ms\n", (double)(b.QuadPart - a.QuadPart) * 1000 / freq.QuadPart);

    wrong = 0;
    slot = TlsAlloc();
    QueryPerformanceCounter(&a);
    for (int i = 0; i < CALLERS; i++)
        t[i] = CreateThread(NULL, 0, calling, (void *)(INT_PTR)i, 0, NULL);
    WaitForMultipleObjects(CALLERS, t, TRUE, INFINITE);
    QueryPerformanceCounter(&b);
    printf(NAME " locked=%lld tls, ids and last errors %s (%.0f ms)\n", called, wrong ? "wrong" : "right",
           (double)(b.QuadPart - a.QuadPart) * 1000 / freq.QuadPart);

    wrong = 0;
    fls = FlsAlloc(NULL);
    QueryPerformanceCounter(&a);
    for (int i = 0; i < CALLERS; i++)
        t[i] = CreateThread(NULL, 0, reading, (void *)(INT_PTR)(i + 100), 0, NULL);
    WaitForMultipleObjects(CALLERS, t, TRUE, INFINITE);
    QueryPerformanceCounter(&b);
    printf(NAME " written=%lld clocks, fls, shared locks and heap %s (%.0f ms)\n", written, wrong ? "wrong" : "right",
           (double)(b.QuadPart - a.QuadPart) * 1000 / freq.QuadPart);

    HANDLE all[CROWD];
    for (int i = 0; i < CROWD; i++)
        all[i] = CreateThread(NULL, 0, crowded, (void *)(INT_PTR)i, 0, NULL);
    Sleep(2000);
    stop = 1;
    WaitForMultipleObjects(CROWD, all, TRUE, INFINITE);
    int ran = 0;
    for (int i = 0; i < CROWD; i++)
        ran += turns[i] != 0;
    unsigned long long least = turns[0], most = turns[0];
    for (int i = 1; i < CROWD; i++) {
        least = turns[i] < least ? turns[i] : least;
        most = turns[i] > most ? turns[i] : most;
    }
    printf(NAME " crowd of %d ran=%d (least %llu%% of most)\n", CROWD, ran, least * 100 / (most ? most : 1));

    /* a thread that never calls anything, stopped, looked at and ended from outside */
    HANDLE s = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    HANDLE o = CreateThread(NULL, 0, other, NULL, 0, NULL);
    Sleep(200);
    SuspendThread(s);
    unsigned long long held = spins;
    Sleep(100);
    int stopped = held != 0 && spins == held;
    ResumeThread(s);
    Sleep(100);
    int resumed = spins > held;
    TerminateThread(s, 5);
    held = spins;
    Sleep(100);
    DWORD code = 0;
    GetExitCodeThread(s, &code);
    printf(NAME " thread stopped=%d resumed=%d ended=%d code=%lu\n", stopped, resumed, spins == held, code);
    WaitForSingleObject(o, INFINITE);

    /* the program ends while threads of it still run on the other processors */
    stop = 0;
    for (int i = 0; i < THREADS; i++)
        CreateThread(NULL, 0, crowded, (void *)(INT_PTR)i, 0, NULL);
    Sleep(100);
    printf(NAME " leaving\n");
    return 0;
}
