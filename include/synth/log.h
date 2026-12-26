#ifndef SYNTH_LOG_H
#define SYNTH_LOG_H

#include <synth/types.h>

void klog(const char *fmt, ...) PRINTF_LIKE(1, 2);
size_t log_snapshot(char *buf, size_t cap);
#ifdef __x86_64__
/* the log from *from on (bytes since the start), moved past what is copied; 0 when there is no more */
size_t log_since(uint64_t *from, char *buf, size_t cap);
/* set while the log is being followed into a file (gpudriver): writes out what is new. Called at the points where
   a driver that hangs the machine afterwards must have left its trail, and at a panic. */
extern void (*log_follow)(bool panicking);
#endif
NORETURN void panic(const char *fmt, ...) PRINTF_LIKE(1, 2);
/* Set by the desktop: draws the stop page over the screen; seconds < 0 while the countdown is held */
extern void (*panic_page)(const char *msg, int seconds);

#endif
