#include <synth/string.h>

#include "win32.h"
#include "win64.h"

/* Thread pool I/O (CreateThreadpoolIo, BindIoCompletionCallback): every file or socket bound is associated
   with one completion port of the process, and one thread takes completions off it and calls each I/O's
   callback, the way .NET, libuv and other runtimes expect. */

#define INFINITE 0xffffffffu

struct tp_io {
    void *callback, *context;
    bool legacy; /* BindIoCompletionCallback: (error, bytes, overlapped) */
    volatile LONG pending, running;
    bool closing;
};

static W32_STATE HANDLE io_port;
static W32_STATE bool io_thread;

static void *k32(const char *name)
{
    return w32_builtin_lookup("kernel32.dll", name);
}

static DWORD dos_error(uint32_t status)
{
    if (!status)
        return 0;
    DWORD(WINAPI * conv)
    (DWORD) = (DWORD(WINAPI *)(DWORD))w32_builtin_lookup("ntdll.dll", "RtlNtStatusToDosError");
    return conv ? conv(status) : 31;
}

static void finish(struct tp_io *io, uint32_t ov, uint32_t bytes)
{
    uint32_t status = ov ? *(volatile uint32_t *)(uintptr_t)ov : 0; /* OVERLAPPED.Internal */
    __sync_fetch_and_add(&io->running, 1);
    DWORD error = dos_error(status);
    if (w32->win64) { /* the 64-bit callback straight (a 32-bit kernel has no gate for it) */
        uint64_t a[6] = {error, bytes, w64_high_back(ov)};
        if (!io->legacy) {
            uint64_t full[6] = {
                (uintptr_t)io, w64_high_back((uintptr_t)io->context), w64_high_back(ov), error, bytes,
                (uintptr_t)io};
            memcpy(a, full, sizeof(a));
        }
        w64_call((uintptr_t)io->callback, io->legacy ? 3 : 6, a);
    } else if (io->legacy)
        W32_CALL(void(WINAPI *)(DWORD, DWORD, uint32_t), io->callback, error, bytes, ov);
    else
        W32_CALL(void(WINAPI *)(void *, void *, uint32_t, ULONG, ULONG, void *), io->callback, (void *)io,
                 io->context, ov, error, bytes, (void *)io);
    __sync_fetch_and_sub(&io->running, 1);
    if (io->pending > 0)
        __sync_fetch_and_sub(&io->pending, 1);
    if (io->closing && io->pending <= 0 && io->running <= 0)
        w32_free(io);
}

static DWORD WINAPI dispatcher(void *arg)
{
    UNUSED(arg);
    uint64_t c[3];
    for (;;)
        if (w32_iocp_take(io_port, INFINITE, c, 1) == 1 && c[0])
            finish((struct tp_io *)(uintptr_t)c[0], (uint32_t)c[1], (uint32_t)c[2]);
    return 0;
}

static bool bind(HANDLE file, struct tp_io *io)
{
    if (!io_port && !(io_port = w32_iocp_create(INVALID_HANDLE_VALUE, NULL, 0)))
        return false;
    if (!io_thread) {
        HANDLE(WINAPI * create)(void *, SIZE_T, void *, void *, DWORD, DWORD *) = k32("CreateThread");
        HANDLE t = create(NULL, 0, (void *)dispatcher, NULL, 0, NULL);
        if (!t)
            return false;
        ((BOOL(WINAPI *)(HANDLE))k32("CloseHandle"))(t);
        io_thread = true;
    }
    return w32_iocp_create(file, io_port, (uint64_t)(uintptr_t)io) != NULL;
}

static void *WINAPI CreateThreadpoolIo(HANDLE file, void *callback, void *context, void *env)
{
    UNUSED(env);
    struct tp_io *io = callback ? w32_zalloc(sizeof(*io)) : NULL;
    if (!io) {
        w32_set_error(callback ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER);
        return NULL;
    }
    io->callback = callback;
    io->context = context;
    if (!bind(file, io)) {
        w32_free(io);
        return NULL;
    }
    return io;
}

static void WINAPI StartThreadpoolIo(struct tp_io *io)
{
    if (io)
        __sync_fetch_and_add(&io->pending, 1);
}

/* the operation StartThreadpoolIo announced failed at once: no completion will come */
static void WINAPI CancelThreadpoolIo(struct tp_io *io)
{
    if (io && io->pending > 0)
        __sync_fetch_and_sub(&io->pending, 1);
}

static void WINAPI WaitForThreadpoolIoCallbacks(struct tp_io *io, BOOL cancel)
{
    if (!io)
        return;
    void(WINAPI * sleep)(DWORD) = k32("Sleep");
    if (cancel)
        io->pending = 0;
    while (io->running > 0 || (!cancel && io->pending > 0))
        sleep(1);
}

/* freed now, or by the dispatcher once the operations still out have completed */
static void WINAPI CloseThreadpoolIo(struct tp_io *io)
{
    if (!io)
        return;
    io->closing = true;
    if (io->pending <= 0 && io->running <= 0)
        w32_free(io);
}

static BOOL WINAPI BindIoCompletionCallback(HANDLE file, void *callback, ULONG flags)
{
    UNUSED(flags);
    struct tp_io *io = callback ? w32_zalloc(sizeof(*io)) : NULL;
    if (!io) {
        w32_set_error(callback ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    io->callback = callback;
    io->legacy = true;
    io->pending = 0x40000000; /* bound for the life of the file */
    if (!bind(file, io)) {
        w32_free(io);
        return FALSE;
    }
    return TRUE;
}

static const struct w32_export tpio_exports[] = {
    W32_FN(CreateThreadpoolIo),           W32_FN(StartThreadpoolIo), W32_FN(CancelThreadpoolIo),
    W32_FN(WaitForThreadpoolIoCallbacks), W32_FN(CloseThreadpoolIo), W32_FN(BindIoCompletionCallback),
};

W32_EXPORTS(tpio_module, "kernel32.dll", tpio_exports);
