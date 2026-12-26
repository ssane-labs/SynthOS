#include <synth/arch_win32.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "../io.h"

/* Program threads on the application processors.

   The kernel runs on the first processor only and knows no locks, so another processor never enters it: it runs a
   thread's own code, on page tables in which everything of the kernel but the .aptext section (the way back, and the
   few built-ins that touch nothing but the program's memory) is no-execute. A call into the system, a system call, a
   fault of any kind: each faults there, the processor stores the registers and hands the thread back, and the first
   processor continues it with them - the faulting instruction runs again, now with the kernel behind it.

   The first processor hands threads out from the timer (arch_ap_take rewrites the interrupted frame so that the
   thread goes on in the scheduler's parking function on a stack of its own), takes them back at once with
   arch_ap_recall, and stops the processors around page table changes (arch_ap_pause). */

#define IST_STACK (8u * 1024)
#define MSR_EFER 0xc0000080u
#define EFER_NXE (1u << 11)

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t flags;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

struct table_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

struct tss64 {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3, iomap;
} __attribute__((packed));

#define GDT_ENTRIES 10 /* as cpu.c's: the last two are the task state segment */

enum { THREAD_HERE, THREAD_TAKEN, THREAD_AWAY, THREAD_BACK };

/* a thread's registers while it is somewhere else */
struct ap_thread {
    struct regs regs;
    uint8_t fpu[ARCH_FPU_AREA] __attribute__((aligned(64)));
    uint64_t gdt[GDT_ENTRIES]; /* the thread's TEB segments are in it */
    struct vmm_space *space;
    uint16_t ds, es;
    /* that processor's time stamp counter: when it got there, how long it ran there, when it left, and how long it
       had been gone before getting there */
    uint64_t entered, ran, left, gone;
    volatile int state;
    int runner;
};

struct runner {
    struct ap_thread *volatile thread;
    volatile uint32_t pause, paused; /* the generation asked for and the one stopped at */
    volatile uint32_t recall;
    bool reserved;        /* first processor: taken, not started */
    volatile bool ready;  /* the processor has its tables loaded */
    bool running;         /* that processor: it is in program code */
    uint32_t apic_id;
    uint64_t save_rsp;
    struct regs entry;
    uint64_t gdt[GDT_ENTRIES];
    struct tss64 tss;
    uint8_t *ist;
    uint64_t *view[3]; /* PML4, PDPT, the directory with the kernel in it */
};

extern const uint64_t ap_stubs[35];
void ap_enter(struct regs *r, uint64_t root, uint64_t *save_rsp);
NORETURN void ap_leave(uint64_t save_rsp);
NORETURN void arch_iret_to(const struct regs *r);
void ap_notify_stub(void);
uint64_t ap_trap(struct regs *r);

uint64_t ap_kernel_root __attribute__((used));
static struct runner *volatile runners[MAX_CPUS];
static uint32_t apic_ids[MAX_CPUS];
static volatile uint8_t present[MAX_CPUS];
static struct idt_entry ap_idt[256] __attribute__((aligned(16)));
static uint32_t boot_apic, pause_gen, pause_depth;
static volatile uint32_t backs;
/* A stay elsewhere pays when it is so many times as long as the thread was gone to get there: a trip also costs the
   first processor, which every call of every thread goes through. Gone longer than LONGEST_TRIP (time stamp counter
   cycles) it was waiting, not travelling. */
#define STAY_PER_TRIP 8
#define LONGEST_TRIP 900000u /* threads handed back so far */
static int taken; /* threads reserved or away (first processor's count of them) */

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static void wrmsr(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(msr));
}

static bool nx_supported(void)
{
    uint32_t a = 0x80000001u, b, c, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    return d & (1u << 20);
}

/* On an application processor as it starts, before it checks in. */
void ap_thread_hello(int index)
{
    apic_ids[index] = smp_apic_id();
    __atomic_store_n(&present[index], 1, __ATOMIC_RELEASE);
}

static void gate(int vector, uint64_t handler)
{
    ap_idt[vector] = (struct idt_entry){(uint16_t)handler, 0x30, 1, 0x8e, (uint16_t)(handler >> 16),
                                        (uint32_t)(handler >> 32), 0};
}

/* On the first processor, once the others have checked in: their memory. */
void ap_threads_setup(void)
{
    if (!nx_supported() || !vmm_ap_init())
        return;
    boot_apic = smp_apic_id();
    ap_kernel_root = vmm_kernel_root();
    cpu_set_gate(AP_NOTIFY_VECTOR, (uintptr_t)ap_notify_stub);
    for (int i = 0; i < 32; i++)
        if (i != 3 && i != 4) /* int3 and into fault (not present) at the instruction, to run again where it came from */
            gate(i, ap_stubs[i]);
    gate(AP_WAKE_VECTOR, ap_stubs[32]);
    gate(AP_CONTROL_VECTOR, ap_stubs[33]);
    gate(AP_SPURIOUS_VECTOR, ap_stubs[34]);
    for (int i = 1; i < MAX_CPUS; i++) {
        if (runners[i] || !__atomic_load_n(&present[i], __ATOMIC_ACQUIRE))
            continue;
        struct runner *r = kzalloc(sizeof(*r));
        uint8_t *ist = kmalloc_pages(IST_STACK);
        uint64_t *v[3] = {kmalloc_pages(4096), kmalloc_pages(4096), kmalloc_pages(4096)};
        if (!r || !ist || !v[0] || !v[1] || !v[2]) {
            kfree(r);
            kfree_pages(ist);
            for (int k = 0; k < 3; k++)
                kfree_pages(v[k]);
            break;
        }
        r->apic_id = apic_ids[i];
        r->ist = ist;
        memcpy(r->view, v, sizeof(v));
        __atomic_store_n(&runners[i], r, __ATOMIC_RELEASE);
        smp_ipi(r->apic_id, AP_WAKE_VECTOR); /* it sleeps: to load its tables */
    }
}

/* after sleep the other processors start over: their tables have to be loaded again */
void ap_threads_reset(void)
{
    for (int i = 1; i < MAX_CPUS; i++)
        if (runners[i]) {
            runners[i]->ready = false;
            runners[i]->running = false;
        }
}

static void runner_load(struct runner *r)
{
    /* NX for the views; no global pages, so that a change of tables forgets everything */
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 & ~(1ull << 7)) : "memory");
    struct table_ptr now;
    __asm__ volatile("sgdt %0" : "=m"(now));
    memcpy(r->gdt, (const void *)(uintptr_t)now.base, 8 * 8);
    uint64_t base = (uint64_t)(uintptr_t)&r->tss, limit = sizeof(r->tss) - 1;
    r->tss.ist[0] = (uint64_t)(uintptr_t)(r->ist + IST_STACK);
    r->tss.iomap = sizeof(r->tss);
    r->gdt[8] = (limit & 0xffff) | (base & 0xffffff) << 16 | 0x89ull << 40 | (base >> 24 & 0xff) << 56;
    r->gdt[9] = base >> 32;
    struct table_ptr gp = {sizeof(r->gdt) - 1, (uint64_t)(uintptr_t)r->gdt};
    struct table_ptr ip = {sizeof(ap_idt) - 1, (uint64_t)(uintptr_t)ap_idt};
    __asm__ volatile("lgdt %0; ltr %w1; lidt %2" : : "m"(gp), "r"(0x40), "m"(ip) : "memory");
    __atomic_store_n(&r->ready, true, __ATOMIC_RELEASE);
}

static uint64_t view_root(struct runner *r, const struct ap_thread *t)
{
    return vmm_ap_view(t->space, r->view[0], r->view[1], r->view[2]);
}

/* stops for a page table change on the first processor */
static void wait_out_pause(struct runner *r)
{
    uint32_t g;
    while ((g = __atomic_load_n(&r->pause, __ATOMIC_ACQUIRE)) != 0) {
        __atomic_store_n(&r->paused, g, __ATOMIC_RELEASE);
        __asm__ volatile("pause");
    }
}

/* the thread's registers go back; nothing of it may be touched after */
static void hand_back(struct runner *r, const struct regs *regs)
{
    struct ap_thread *t = r->thread;
    t->regs = *regs;
    arch_fpu_save(t->fpu);
    t->left = cpu_rdtsc();
    t->ran = r->running ? t->left - t->entered : 0;
    r->running = false;
    __atomic_store_n(&r->thread, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&t->state, THREAD_BACK, __ATOMIC_RELEASE);
    __atomic_add_fetch(&backs, 1, __ATOMIC_RELEASE);
    smp_ipi(boot_apic, AP_NOTIFY_VECTOR);
}

/* On an application processor's idle loop, interrupts off: runs the thread it was given until it goes back. */
bool ap_thread_poll(int index)
{
    struct runner *r = __atomic_load_n(&runners[index], __ATOMIC_ACQUIRE);
    if (!r)
        return false;
    if (!r->ready)
        runner_load(r);
    struct ap_thread *t = __atomic_load_n(&r->thread, __ATOMIC_ACQUIRE);
    if (!t)
        return false;
    memcpy(r->gdt, t->gdt, 8 * 8);
    __asm__ volatile("mov %0, %%ds; mov %1, %%es; mov %2, %%fs; mov %3, %%gs"
                     : : "r"(t->ds), "r"(t->es), "r"((uint16_t)0x18), "r"((uint16_t)0x38) : "memory");
    arch_fpu_restore(t->fpu);
    wait_out_pause(r);
    if (__atomic_load_n(&r->recall, __ATOMIC_ACQUIRE)) {
        hand_back(r, &t->regs);
        return true;
    }
    r->entry = t->regs;
    r->running = true;
    t->entered = cpu_rdtsc();
    t->gone = t->left && t->entered > t->left ? t->entered - t->left : 0;
    ap_enter(&r->entry, view_root(r, t), &r->save_rsp);
    return true;
}

/* Every interrupt and fault of a processor that runs threads, on its interrupt stack and the kernel's tables.
   Returns the page tables to go back with. */
uint64_t ap_trap(struct regs *regs)
{
    struct runner *r = NULL;
    for (int i = 1; i < MAX_CPUS && !r; i++)
        if (runners[i] && (uintptr_t)regs >= (uintptr_t)runners[i]->ist &&
            (uintptr_t)regs < (uintptr_t)runners[i]->ist + IST_STACK)
            r = runners[i];
    uint64_t v = regs->vector;
    if (v == AP_WAKE_VECTOR || v == AP_CONTROL_VECTOR)
        smp_eoi_local();
    bool fault = v < 32 && v != 2;
    if (!r || !r->running) {
        if (fault) /* in the kernel's own code (a drawing job) */
            panic("CPU exception %u on another processor at %016llx", (unsigned)v, (unsigned long long)regs->rip);
        return ap_kernel_root;
    }
    if (fault) {
        if (v == 8 || v == 18)
            panic("CPU exception %u on a processor running a program, at %016llx", (unsigned)v,
                  (unsigned long long)regs->rip);
        regs->rflags &= ~(1ull << 16); /* RF */
        hand_back(r, regs);
        ap_leave(r->save_rsp);
    }
    wait_out_pause(r);
    if (__atomic_load_n(&r->recall, __ATOMIC_ACQUIRE)) {
        hand_back(r, regs);
        ap_leave(r->save_rsp);
    }
    return view_root(r, r->thread);
}

/* ---- the first processor's side ---- */

int arch_ap_runners(void)
{
    int n = 0;
    for (int i = 1; i < MAX_CPUS; i++)
        n += runners[i] && runners[i]->ready;
    return n;
}

uint32_t arch_ap_new(void)
{
    struct ap_thread *t = kmalloc_pages(sizeof(*t));
    if (t)
        memset(t, 0, sizeof(*t));
    return (uint32_t)(uintptr_t)t;
}

static struct ap_thread *thread_at(uint32_t ctx)
{
    return (struct ap_thread *)(uintptr_t)ctx;
}

bool arch_ap_take(uint32_t ctx, uint32_t park, uint32_t stack_top)
{
    static int next;
    struct regs *f = cpu_irq_frame();
    /* interrupts on and no single stepping: what a program always has, unless a debugger is at work */
    if (!ctx || !f || !(f->rflags & 0x200) || (f->rflags & 0x100))
        return false;
    int at = 0;
    for (int k = 0; k < MAX_CPUS && !at; k++) {
        int i = (next + k) % MAX_CPUS;
        struct runner *r = runners[i];
        if (r && r->ready && !r->reserved && !__atomic_load_n(&r->thread, __ATOMIC_ACQUIRE))
            at = i;
    }
    if (!at)
        return false;
    next = at + 1;
    runners[at]->reserved = true;
    taken++;
    struct ap_thread *t = thread_at(ctx);
    t->regs = *f;
    t->runner = at;
    t->state = THREAD_TAKEN;
    uint64_t sp = ((uint64_t)stack_top & ~15ull) - 8;
    *(uint64_t *)(uintptr_t)sp = 0;
    f->rip = park;
    f->rdi = ctx;
    f->cs = 0x30;
    f->ss = 0x10;
    f->rsp = sp;
    f->rflags = 0x202;
    return true;
}

void arch_ap_start(uint32_t ctx)
{
    struct ap_thread *t = thread_at(ctx);
    struct runner *r = runners[t->runner];
    uint32_t flags = cpu_irq_save();
    arch_fpu_save(t->fpu);
    struct table_ptr now;
    __asm__ volatile("sgdt %0" : "=m"(now));
    memcpy(t->gdt, (const void *)(uintptr_t)now.base, 8 * 8);
    __asm__ volatile("mov %%ds, %0; mov %%es, %1" : "=r"(t->ds), "=r"(t->es));
    t->space = vmm_space_current();
    t->state = THREAD_AWAY;
    r->recall = 0;
    r->reserved = false;
    __atomic_store_n(&r->thread, t, __ATOMIC_RELEASE);
    smp_ipi(r->apic_id, AP_WAKE_VECTOR);
    cpu_irq_restore(flags);
}

bool arch_ap_done(uint32_t ctx)
{
    return __atomic_load_n(&thread_at(ctx)->state, __ATOMIC_ACQUIRE) != THREAD_AWAY;
}

bool arch_ap_paid(uint32_t ctx)
{
    const struct ap_thread *t = thread_at(ctx);
    return t->ran >= (t->gone < LONGEST_TRIP / STAY_PER_TRIP ? STAY_PER_TRIP * t->gone : LONGEST_TRIP);
}

bool arch_ap_faulted(uint32_t ctx, uint64_t *rip, uint64_t *sp, uint64_t *cx, uint32_t *cs)
{
    const struct regs *r = &thread_at(ctx)->regs;
    if (r->vector >= 32)
        return false;
    *rip = r->rip;
    *sp = r->rsp;
    *cx = r->rcx;
    *cs = (uint32_t)r->cs;
    return true;
}

/* waits for another processor to react; one that does not (it runs with interrupts off) gets an NMI */
static void relax(uint32_t *spins, uint32_t apic_id)
{
    __asm__ volatile("pause");
    if (++*spins % 50000000u == 0)
        smp_nmi(apic_id);
}

void arch_ap_recall(uint32_t ctx)
{
    struct ap_thread *t = thread_at(ctx);
    if (!ctx || __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != THREAD_AWAY)
        return;
    struct runner *r = runners[t->runner];
    __atomic_store_n(&r->recall, 1, __ATOMIC_RELEASE);
    smp_ipi(r->apic_id, AP_CONTROL_VECTOR);
    uint32_t spins = 0;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_AWAY)
        relax(&spins, r->apic_id);
}

/* the thread is this processor's again: its registers as it left them */
NORETURN void arch_ap_continue(uint32_t ctx)
{
    struct ap_thread *t = thread_at(ctx);
    cpu_irq_save();
    arch_fpu_restore(t->fpu);
    t->state = THREAD_HERE;
    taken--;
    arch_iret_to(&t->regs);
}

void arch_ap_free(uint32_t ctx)
{
    struct ap_thread *t = thread_at(ctx);
    if (!ctx)
        return;
    arch_ap_recall(ctx);
    if (t->state != THREAD_HERE) {
        if (t->state == THREAD_TAKEN)
            runners[t->runner]->reserved = false;
        taken--;
    }
    kfree_pages(t);
}

/* Page table changes: the processors running threads stop until arch_ap_unpause, then load their tables anew. */
void arch_ap_pause(void)
{
    if (pause_depth++ || !taken)
        return;
    if (++pause_gen == 0)
        pause_gen = 1;
    for (int i = 1; i < MAX_CPUS; i++) {
        struct runner *r = runners[i];
        if (r && __atomic_load_n(&r->thread, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&r->pause, pause_gen, __ATOMIC_SEQ_CST);
            smp_ipi(r->apic_id, AP_CONTROL_VECTOR);
        }
    }
    for (int i = 1; i < MAX_CPUS; i++) {
        struct runner *r = runners[i];
        uint32_t spins = 0;
        while (r && r->pause && __atomic_load_n(&r->thread, __ATOMIC_ACQUIRE) &&
               __atomic_load_n(&r->paused, __ATOMIC_ACQUIRE) != pause_gen)
            relax(&spins, r->apic_id);
    }
}

void arch_ap_unpause(void)
{
    if (--pause_depth)
        return;
    for (int i = 1; i < MAX_CPUS; i++)
        if (runners[i])
            __atomic_store_n(&runners[i]->pause, 0, __ATOMIC_RELEASE);
}

void arch_ap_wait(uint32_t ms)
{
    uint32_t seen = __atomic_load_n(&backs, __ATOMIC_ACQUIRE);
    uint64_t end = hal_ticks_ms() + ms;
    /* calls come back within microseconds while threads run elsewhere: look for a while before halting */
    for (uint64_t start = cpu_rdtsc(); taken && cpu_rdtsc() - start < 600000;) {
        if (__atomic_load_n(&backs, __ATOMIC_ACQUIRE) != seen)
            return;
        __asm__ volatile("pause");
    }
    while (hal_ticks_ms() < end) {
        __asm__ volatile("cli");
        if (__atomic_load_n(&backs, __ATOMIC_ACQUIRE) != seen) {
            __asm__ volatile("sti");
            break;
        }
        __asm__ volatile("sti; hlt");
    }
}

/* before sleep: every thread back */
void arch_ap_recall_all(void)
{
    for (int i = 1; i < MAX_CPUS; i++) {
        struct runner *r = runners[i];
        struct ap_thread *t = r ? __atomic_load_n(&r->thread, __ATOMIC_ACQUIRE) : NULL;
        if (t)
            arch_ap_recall((uint32_t)(uintptr_t)t);
    }
}
