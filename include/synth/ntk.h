#ifndef SYNTH_NTK_H
#define SYNTH_NTK_H

#include <synth/types.h>

/* Windows kernel drivers (.sys, x64) in the 64-bit kernel (kernel/ntk/ntk.c). Results are NTSTATUS values. */
int ntk_load(const char *service, const char *path); /* path in the SynthOS file system */
int ntk_unload(const char *service);
void ntk_pnp_add(const char *service); /* the devices installed for a loaded driver: AddDevice, START_DEVICE */
bool ntk_loaded(const char *service);
bool ntk_device_exists(
    const char *name); /* \\.\Name, \DosDevices\Name or Name; also \\.\PhysicalDriveN, \\.\C: */
void ntk_caller(uint32_t pid, uint32_t tid, bool is32);
int ntk_open(const char *name); /* a handle from 1, or a negative NTSTATUS */
void ntk_close(int h);
int ntk_ioctl(int h, uint32_t code, uint64_t in, uint32_t in_len, uint64_t out, uint32_t out_len,
              uint32_t *done);
void ntk_service(void); /* fires the timers drivers set; called from the kernel's waits */
int ntk_seek(int h, int64_t distance, uint32_t method, uint64_t *pos); /* the new file pointer */
int ntk_rw(int h, bool write, uint64_t buf, uint32_t len, uint32_t *done);
/* RTL_PROCESS_MODULES (SystemModuleInformation) for a 64-bit (wide) or 32-bit caller: the size it needs */
uint32_t ntk_modules(void *out, uint32_t len, bool wide);

#endif
