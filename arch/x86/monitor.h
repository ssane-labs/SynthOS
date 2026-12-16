#ifndef ARCH_X86_MONITOR_H
#define ARCH_X86_MONITOR_H

#include <synth/types.h>

/* the EDID in the first KB of the MMIO bar of QEMU's standard VGA and bochs-display: its length, E_NOENT when the
   device has none (edid=off) */
int monitor_bochs_edid(const volatile uint8_t *mmio, uint8_t *buf, int cap);

#endif
