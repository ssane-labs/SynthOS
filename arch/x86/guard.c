#include <synth/arch_win32.h>
#include <synth/hal.h>
#include <synth/input.h>
#include <synth/log.h>

#include "io.h"

/* hal_guard: a CPU fault in kernel code called through it (a desktop app drawing or handling an event) unwinds
   back to it instead of stopping the system. Not inside interrupt handlers: those may hold hardware state. */
struct guard {
    void *buf[5];
    struct guard *prev;
    uint64_t start;
    uint32_t ticks, in_app;
};

static struct guard *current;
static volatile int caught;

int hal_guard(void (*fn)(void *ctx), void *ctx)
{
    struct guard g = {.prev = current, .start = hal_ticks_ms()};
    uint32_t flags = cpu_irq_save();
    cpu_irq_restore(flags);
    if (__builtin_setjmp(g.buf)) {
        current = g.prev;
        cpu_irq_restore(flags);
        return caught;
    }
    current = &g;
    fn(ctx);
    current = g.prev;
    return 0;
}

void arch_guard_catch(int vector, uintptr_t pc, uintptr_t address)
{
    if (!current || arch_irq_depth() > 0 || vector == 2 || vector == 8 || vector == 18)
        return;
    klog("guard: CPU exception %d at %lx (address %lx) caught, the app is closed", vector, (unsigned long)pc,
         (unsigned long)address);
    caught = vector;
    struct guard *g = current;
    __builtin_longjmp(g->buf, 1);
}

/* An app that has not returned for HANG_MS and spent most of that time in its own code (not waiting for the
   disk or inside the kernel's heap or files) is stuck in a loop: the timer interrupt resumes it at
   arch_guard_escape, which unwinds to the guard like a fault does. Any other code under a guard (the
   desktop's own drawing, a driver waiting for hardware that never answers) is stuck when the desktop has not
   had a turn for HANG_ANY_MS, or for HANG_SAS_MS once Ctrl+Alt+Del was pressed during the freeze. Long work
   gives the desktop turns (input_yield). */
#define HANG_MS 6000
#define HANG_ANY_MS 15000
#define HANG_SAS_MS 2000

extern char __apps_text_start[], __apps_text_end[];
volatile uint64_t guard_sas_at;

#ifdef __x86_64__
/* An app stuck that long is asked about, as Windows does, instead of being closed at once: the timer
   interrupt sends it to guard_ask_entry (isr.asm), which saves its registers and calls arch_guard_ask. The
   desktop shows "not responding" there (guard_hang_ask): Close unwinds to the guard as before, Wait returns
   into the app where it was, and the question comes again after WAIT_MS if it is still stuck. */
#define WAIT_MS 30000
bool (*guard_hang_ask)(void);
uintptr_t guard_resume_pc;
static volatile bool asking;
static uint64_t quiet_until;
#endif

bool arch_guard_tick(uintptr_t pc)
{
    uint64_t now = hal_ticks_ms();
#ifdef __x86_64__
    if (asking)
        return false;
#endif
#ifdef __x86_64__
    static uint64_t prev, fresh;
    if (now - prev > 1000) /* the clock jumped: back from sleep */
        fresh = now;
    prev = now;
#endif
    struct guard *g = current;
#ifdef __x86_64__
    /* frozen outside any guard (a driver, the system's own loop): Ctrl+Alt+Del brings the stop page and a
       restart instead of a screen that never answers */
    if (!g && arch_irq_depth() == 1 && input_pump_at && guard_sas_at > input_pump_at &&
        now - input_pump_at > HANG_SAS_MS && now - guard_sas_at < 1000) {
        guard_sas_at = 0;
        return true;
    }
#endif
    if (!g || arch_irq_depth() != 1)
        return false;
#ifdef __x86_64__ /* the 32-bit kernel has no room below 3.5 MiB for this */
    uint64_t beat = MAX(MAX(input_pump_at, g->start), fresh);
    if (now - beat > HANG_SAS_MS && guard_sas_at > beat)
        return true; /* Ctrl+Alt+Del asks at once, even while waiting */
    if (now < quiet_until)
        return false;
    if (now - beat > HANG_ANY_MS)
        return true;
#endif
    g->ticks++;
    if (pc >= (uintptr_t)__apps_text_start && pc < (uintptr_t)__apps_text_end)
        g->in_app++;
    else
        return false;
    return now - g->start > HANG_MS && g->in_app * 4 >= g->ticks * 3;
}

#ifdef __x86_64__
extern char guard_ask_entry[];

/* where the timer interrupt resumes a stuck app: the question, or the unwind */
uintptr_t arch_guard_redirect(uintptr_t pc)
{
    if (current && guard_hang_ask) {
        guard_resume_pc = pc;
        asking = true;
        return (uintptr_t)guard_ask_entry;
    }
    return (uintptr_t)arch_guard_escape;
}

/* called by guard_ask_entry, in the stuck app's place with interrupts on */
void arch_guard_ask(void)
{
    bool close = !current || guard_hang_ask();
    uint64_t now = hal_ticks_ms();
    guard_sas_at = 0;
    if (close) {
        asking = false;
        arch_guard_escape();
    }
    klog("guard: an app stopped responding, the user chose to wait");
    quiet_until = now + WAIT_MS;
    current->start = now;
    current->ticks = current->in_app = 0;
    asking = false;
}
#endif

void arch_guard_escape(void)
{
    if (!current)
        panic("the system stopped responding and Ctrl+Alt+Del was pressed");
    klog("guard: an app stopped responding, it is closed");
    caught = HAL_GUARD_HUNG;
    __builtin_longjmp(current->buf, 1);
}
