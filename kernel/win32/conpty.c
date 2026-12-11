#include <synth/string.h>

#include "win32.h"

/* Pseudo consoles (ConPTY), which terminals such as VS Code's and Windows Terminal open for a shell: a child
   started with PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE gets the console's pipes as its standard handles, so what
   it writes reaches the terminal and what the terminal writes is its input. */

#define S_OK 0
#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000eu

struct pseudo_console {
    uint32_t magic;
    HANDLE in, out; /* duplicates the console keeps of the terminal's pipe ends */
    uint32_t size;  /* COORD: columns, rows */
};

#define PCON_MAGIC 0x50434f4eu

static void *k32(const char *name)
{
    return w32_builtin_lookup("kernel32.dll", name);
}

static HANDLE dup(HANDLE h)
{
    BOOL(WINAPI * duplicate)(HANDLE, HANDLE, HANDLE, HANDLE *, DWORD, BOOL, DWORD) = k32("DuplicateHandle");
    HANDLE self = W32_PSEUDO_PROCESS, out = NULL;
    return duplicate(self, h, self, &out, 0, TRUE, 2 /* DUPLICATE_SAME_ACCESS */) ? out : NULL;
}

static uint32_t WINAPI CreatePseudoConsole(DWORD size, HANDLE in, HANDLE out, DWORD flags, void **pc)
{
    UNUSED(flags);
    if (!pc || !in || !out || in == INVALID_HANDLE_VALUE || out == INVALID_HANDLE_VALUE)
        return E_INVALIDARG;
    struct pseudo_console *c = w32_zalloc(sizeof(*c));
    if (!c)
        return E_OUTOFMEMORY;
    c->magic = PCON_MAGIC;
    c->in = dup(in);
    c->out = dup(out);
    c->size = size;
    if (!c->in || !c->out) {
        BOOL(WINAPI * close)(HANDLE) = k32("CloseHandle");
        if (c->in)
            close(c->in);
        if (c->out)
            close(c->out);
        w32_free(c);
        return E_INVALIDARG;
    }
    *pc = c;
    return S_OK;
}

static uint32_t WINAPI ResizePseudoConsole(struct pseudo_console *c, DWORD size)
{
    if (!c || c->magic != PCON_MAGIC)
        return E_INVALIDARG;
    c->size = size;
    return S_OK;
}

/* the terminal's reader sees the end of output once the console lets go of its pipe */
static void WINAPI ClosePseudoConsole(struct pseudo_console *c)
{
    if (!c || c->magic != PCON_MAGIC)
        return;
    BOOL(WINAPI * close)(HANDLE) = k32("CloseHandle");
    close(c->in);
    close(c->out);
    c->magic = 0;
    w32_free(c);
}

bool w32_pseudo_console(void *hpc, HANDLE *in, HANDLE *out)
{
    struct pseudo_console *c = hpc;
    if (!c || c->magic != PCON_MAGIC)
        return false;
    *in = c->in;
    *out = c->out;
    return true;
}

static const struct w32_export conpty_exports[] = {
    W32_FN(CreatePseudoConsole),
    W32_FN(ResizePseudoConsole),
    W32_FN(ClosePseudoConsole),
};

W32_EXPORTS(conpty_module, "kernel32.dll", conpty_exports);
