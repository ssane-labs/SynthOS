#ifndef SYNTH_CONFIG_H
#define SYNTH_CONFIG_H

#define SYNTH_NAME "SynthOS"
#define SYNTH_VERSION "1.3"
#define SYNTH_CODENAME "Quasar"

#ifndef CONFIG_DOS
#define CONFIG_DOS 1
#endif

#ifndef CONFIG_SXVM
#define CONFIG_SXVM 1
#endif

#ifndef CONFIG_EDITOR
#define CONFIG_EDITOR 1
#endif

#ifndef CONFIG_HISTORY
#define CONFIG_HISTORY 128
#endif

#ifndef CONFIG_LINE_MAX
#define CONFIG_LINE_MAX 1024
#endif

#ifndef CONFIG_MAX_COLS
#define CONFIG_MAX_COLS 320
#endif

#ifndef CONFIG_MAX_ROWS
#define CONFIG_MAX_ROWS 120
#endif

/* the kernel log (dmesg); the 64-bit kernel has room for a long one, which tracing Windows programs fills fast */
#ifndef CONFIG_LOG_SIZE
#ifdef __x86_64__
#define CONFIG_LOG_SIZE 65536
#else
#define CONFIG_LOG_SIZE 2048 /* the 32-bit image has only a few bytes left */
#endif
#endif

#ifndef CONFIG_HOSTNAME
#define CONFIG_HOSTNAME "synth"
#endif

#ifndef CONFIG_USER
#define CONFIG_USER "root"
#endif

#endif
