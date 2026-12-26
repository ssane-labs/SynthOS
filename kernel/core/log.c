#include <synth/config.h>
#include <synth/console.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/keys.h>
#include <synth/log.h>
#include <synth/shell.h>
#include <synth/string.h>

static char ring[CONFIG_LOG_SIZE];
static size_t ring_len;
static bool to_serial;
#ifdef __x86_64__
static uint64_t ring_total; /* every byte ever appended: where a follower of the log has got to */
void (*log_follow)(bool panicking);
#endif

static void ring_append(const char *s, size_t n)
{
    if (n >= sizeof(ring)) {
        s += n - sizeof(ring) + 1;
        n = sizeof(ring) - 1;
    }
    if (ring_len + n >= sizeof(ring)) {
        size_t drop = ring_len + n - sizeof(ring) + 1;
        const char *nl = memchr(ring + drop, '\n', ring_len - drop);
        if (nl)
            drop = (size_t)(nl - ring) + 1;
        memmove(ring, ring + drop, ring_len - drop);
        ring_len -= drop;
    }
    memcpy(ring + ring_len, s, n);
    ring_len += n;
#ifdef __x86_64__
    ring_total += n;
#endif
}

#ifdef __x86_64__
size_t log_since(uint64_t *from, char *buf, size_t cap)
{
    uint64_t first = ring_total - ring_len;
    if (*from < first)
        *from = first; /* lines the ring has dropped by now */
    size_t n = MIN((size_t)(ring_total - *from), cap);
    memcpy(buf, ring + (size_t)(*from - first), n);
    *from += n;
    return n;
}
#endif

void klog(const char *fmt, ...)
{
    char line[256];
    uint64_t ms = hal_ticks_ms();
    int n = ksnprintf(line, sizeof(line), "[%5u.%03u] ", (unsigned)(ms / 1000), (unsigned)(ms % 1000));
    va_list ap;
    va_start(ap, fmt);
    n += kvsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    size_t len = strnlen(line, sizeof(line) - 2);
    line[len++] = '\n';
    ring_append(line, len);
    if (to_serial)
        hal_debug_write(line, len);
}

/* config logserial on: the kernel log also goes to the first serial port, to follow the desktop from outside. */
static void get_logserial(char *buf, size_t cap)
{
    str_copy(buf, to_serial ? "on" : "off", cap);
}

static int set_logserial(struct shell *sh, const char *value)
{
    UNUSED(sh);
    if (strcmp(value, "on") && strcmp(value, "off"))
        return E_INVAL;
    to_serial = !strcmp(value, "on");
    return 0;
}

static const struct setting s_logserial = {"logserial", "on|off", "copy the kernel log to the serial port",
                                           get_logserial, set_logserial};
SETTING(s_logserial);

size_t log_snapshot(char *buf, size_t cap)
{
    size_t n = MIN(ring_len, cap ? cap - 1 : 0);
    memcpy(buf, ring + ring_len - n, n);
    if (cap)
        buf[n] = 0;
    return n;
}

void (*panic_page)(const char *msg, int seconds);

void panic(const char *fmt, ...)
{
    static bool twice;
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    klog("PANIC: %s", msg);
#ifdef __x86_64__
    if (log_follow && !twice)
        log_follow(true);
#endif
    /* the desktop shows a stop page, as Windows does: what happened, a countdown to the restart, Enter to
       restart at once and Esc to hold the countdown (to read or photograph the page) */
    if (panic_page && !twice) {
        twice = true;
        bool held = false;
        for (int left = 15; held || left > 0; left--) {
            panic_page(msg, held ? -1 : left);
            for (int i = 0; i < 100; i++) {
                int key = hal_key_read(0);
                if (key == KEY_ENTER || key == '\r')
                    hal_reboot();
                if (key == KEY_ESC && !held) {
                    held = true;
                    panic_page(msg, -1);
                }
                hal_delay_ms(10);
            }
        }
        hal_reboot();
    }
    con_set_attr(ATTR(COLOR_WHITE, COLOR_RED));
    kprintf("\n *** SynthOS kernel panic *** \n");
    con_reset();
    kprintf(" %s\n The computer restarts in 15 seconds (any key: now). After two failed starts in a row the\n"
            " boot menu picks safe mode.\n", msg);
    con_flush();
    for (int i = 0; i < 1500 && hal_key_read(0) == 0; i++)
        hal_delay_ms(10);
    hal_reboot();
}
