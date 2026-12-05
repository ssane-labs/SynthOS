/* Media Foundation for 64-bit programs: it starts and stops, and has nothing to play or capture with yet, so a
   program that looks for a camera or a decoder finds none and goes on without. */

#include <synth/types.h>

#ifdef SYNTH_X32

#include <synth/string.h>

#include "win64.h"

#define S_OK 0u
#define E_NOTIMPL 0x80004001u
#define E_POINTER 0x80004003u

static uint64_t h_ok(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(a);
    UNUSED(f);
    UNUSED(t);
    return S_OK;
}

/* MFCreateAttributes(out, size) and the other objects: none yet */
static uint64_t h_none(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    if (!a[0])
        return E_POINTER;
    uint64_t zero = 0;
    memcpy(w64_ptr(a[0]), &zero, 8);
    return E_NOTIMPL;
}

static const struct w64_export mfplat_exports[] = {
    W64_FN("MFStartup", h_ok),
    W64_FN("MFShutdown", h_ok),
    W64_FN("MFLockPlatform", h_ok),
    W64_FN("MFUnlockPlatform", h_ok),
    W64_FN("MFCreateAttributes", h_none),
    W64_FN("MFCreateMediaType", h_none),
    W64_FN("MFCreateSample", h_none),
};

W64_EXPORTS(mfplat_module, "mfplat.dll", mfplat_exports);

#endif
