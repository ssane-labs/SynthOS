#include <synth/hal.h>
#include <synth/string.h>
#include <synth/time.h>

#include "io.h"
#include "usb.h"

#define PIT_FREQUENCY 1193182u

/* read by the Windows programs' fast functions too (arch/x86/64/w64.asm, win32.asm) */
volatile uint64_t hal_tick_count;
uint32_t hal_tick_rate = 1000;

static void (*hooks[6])(void);
static int hook_count;

void timer_hook(void (*fn)(void))
{
    if (hook_count < (int)ARRAY_SIZE(hooks))
        hooks[hook_count++] = fn;
}

static uint32_t *prof_buf;
static volatile uint32_t prof_len, prof_cap;
static bool prof_callers;
static volatile const uint64_t *prof_gate;
static uint32_t prof_gate_ms;
extern const uint8_t __text_end[];

void hal_profile_callers(bool on)
{
    prof_callers = on;
}

/* For a sample in kernel code: the first return address on the interrupted stack, which names the caller of a
   leaf function such as memcpy. */
static uint32_t caller_of(struct regs *r)
{
    uintptr_t end = (uintptr_t)__text_end;
    if (r->eip < KERNEL_OFFSET + 0x100000u || r->eip >= end)
        return (uint32_t)r->eip;
#ifdef __x86_64__
    const uint64_t *sp = (const uint64_t *)r->rsp;
#else
    const uint32_t *sp = &r->eflags + 1;
#endif
    for (int i = 0; i < 24; i++)
        if (sp[i] >= KERNEL_OFFSET + 0x100000u && sp[i] < end)
            return (uint32_t)sp[i];
    return (uint32_t)r->eip;
}

void hal_profile_gate(volatile const uint64_t *since, uint32_t ms)
{
    prof_gate = since;
    prof_gate_ms = ms;
}

void hal_profile_start(uint32_t *buf, uint32_t cap)
{
    prof_len = 0;
    prof_cap = cap;
    prof_buf = buf;
}

uint32_t hal_profile_stop(void)
{
    prof_buf = NULL;
    return prof_len;
}

static void pit_tick(struct regs *r)
{
    if (prof_buf && prof_len < prof_cap && (!prof_gate || hal_ticks_ms() - *prof_gate >= prof_gate_ms))
        prof_buf[prof_len++] = prof_callers ? caller_of(r) : (uint32_t)r->eip;
    hal_tick_count++;
    if (hal_tick_count * 1000u / hal_tick_rate % 2 == 0)
        for (int i = 0; i < hook_count; i++)
            hooks[i]();
}

static void pit_divisor(uint32_t divisor)
{
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(divisor & 0xff));
    outb(0x40, (uint8_t)(divisor >> 8));
}

void pit_init(uint32_t hz)
{
    hal_tick_rate = hz;
    pit_divisor(PIT_FREQUENCY / hz);
    irq_install(0, pit_tick);
}

void pit_resume(void)
{
    pit_divisor(PIT_FREQUENCY / hal_tick_rate);
}

void pit_bios_mode(bool bios)
{
    pit_divisor(bios ? 0 : PIT_FREQUENCY / hal_tick_rate);
}

void pit_advance_ms(uint32_t ms)
{
    hal_tick_count += (uint64_t)ms * hal_tick_rate / 1000u;
}

uint64_t hal_ticks_ms(void)
{
    const volatile uint32_t *half = (const volatile uint32_t *)&hal_tick_count;
    uint32_t hi, lo;
    do {
        hi = half[1];
        lo = half[0];
    } while (hi != half[1]);
    uint64_t t = (uint64_t)hi << 32 | lo;
    return hal_tick_rate == 1000 ? t : t * 1000u / hal_tick_rate;
}

void hal_sleep_ms(uint32_t ms)
{
    uint64_t end = hal_ticks_ms() + ms;
    while (hal_ticks_ms() < end)
        cpu_halt();
}

void hal_beep(uint32_t hz, uint32_t ms)
{
    if (hz < 20)
        hz = 20;
    uint32_t divisor = PIT_FREQUENCY / hz;
    outb(0x43, 0xb6);
    outb(0x42, (uint8_t)(divisor & 0xff));
    outb(0x42, (uint8_t)(divisor >> 8));
    outb(0x61, inb(0x61) | 3);
    hal_sleep_ms(ms);
    outb(0x61, inb(0x61) & 0xfc);
}

static uint8_t cmos(uint8_t reg)
{
    outb(0x70, reg);
    return inb(0x71);
}

static uint8_t bcd(uint8_t v, bool binary)
{
    return binary ? v : (uint8_t)((v >> 4) * 10 + (v & 0x0f));
}

struct cmos_clock {
    uint8_t second, minute, hour, day, month, year, status;
};

static void cmos_read(struct cmos_clock *c)
{
    while (cmos(0x0a) & 0x80) /* an update in progress: the registers are half new */
        ;
    c->second = cmos(0x00);
    c->minute = cmos(0x02);
    c->hour = cmos(0x04);
    c->day = cmos(0x07);
    c->month = cmos(0x08);
    c->year = cmos(0x09);
    c->status = cmos(0x0b);
}

/* The clock chip answers through one index port: two processors asking at once (a Windows program's threads
   ask the time all the time) would read each other's registers, and the clock would jump by hours. One reader
   at a time, interrupts off, and the same values twice in a row so an update in between cannot tear them. */
static volatile int rtc_busy;

void hal_rtc(struct rtc_time *t)
{
    uint32_t flags = hal_irq_save();
    while (__atomic_exchange_n(&rtc_busy, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    struct cmos_clock a;
    cmos_read(&a);
#ifdef __x86_64__ /* the 32-bit kernel has no room for the second look */
    struct cmos_clock b;
    for (int tries = 0; tries < 5; tries++) {
        cmos_read(&b);
        if (!memcmp(&a, &b, sizeof(a)))
            break;
        a = b;
    }
#endif
    __atomic_store_n(&rtc_busy, 0, __ATOMIC_RELEASE);
    hal_irq_restore(flags);
    bool binary = a.status & 0x04;
    bool pm = !(a.status & 0x02) && (a.hour & 0x80);
    t->second = bcd(a.second, binary);
    t->minute = bcd(a.minute, binary);
    t->hour = bcd(a.hour & 0x7f, binary);
    t->day = bcd(a.day, binary);
    t->month = bcd(a.month, binary);
    t->year = (uint16_t)(2000 + bcd(a.year, binary));
    if (pm)
        t->hour = (uint8_t)((t->hour + 12) % 24);
    if (hal_rtc_shift)
        time_to_rtc((uint32_t)((int64_t)time_from_rtc(t) - hal_rtc_shift * 60), t);
}

int hal_rtc_shift;

uint16_t pit_counter(void)
{
    outb(0x43, 0x00);
    uint8_t lo = inb(0x40);
    uint8_t hi = inb(0x40);
    return (uint16_t)(lo | hi << 8);
}

/* Busy wait on the PIT counter, which runs with interrupts off too (a panic inside an interrupt handler). */
void hal_delay_ms(uint32_t ms)
{
    uint32_t reload = PIT_FREQUENCY / hal_tick_rate, prev = pit_counter();
    uint64_t want = (uint64_t)ms * PIT_FREQUENCY / 1000u, done = 0;
    while (done < want) {
        uint32_t now = pit_counter();
        done += prev >= now ? prev - now : prev + reload - now;
        prev = now;
        __asm__ volatile("pause");
    }
}
