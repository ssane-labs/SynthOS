#ifndef SYNTH_ARCH_WIN32_H
#define SYNTH_ARCH_WIN32_H

#include <synth/types.h>

#ifdef __x86_64__
struct w32_jump {
    uint64_t rbx, rbp, r12, r13, r14, r15, rsp, rip;
    uint32_t active;
};

/* 64-bit kernel: program threads on the other processors (arch/x86/64/apthread.c). Such a processor runs only the
   program's own code; a thread that calls into the system, faults or is recalled comes back. A thread's registers
   while it is elsewhere are in a context from arch_ap_new. */
int arch_ap_runners(void); /* processors that can take a thread; 0: none */
uint32_t arch_ap_new(void);
void arch_ap_free(uint32_t ctx);
/* from the tick or notify hook, program code interrupted: with a free processor, the interrupted registers go into ctx
   and the thread goes on in park(ctx) on stack_top instead, which calls arch_ap_start */
bool arch_ap_take(uint32_t ctx, uint32_t park, uint32_t stack_top);
void arch_ap_start(uint32_t ctx);
bool arch_ap_done(uint32_t ctx); /* it is back */
bool arch_ap_paid(uint32_t ctx); /* it ran there long enough to make up for the trip */
/* came back because of a fault (a call into the system is one): where it was, its stack, rcx and code segment */
bool arch_ap_faulted(uint32_t ctx, uint64_t *rip, uint64_t *sp, uint64_t *cx, uint32_t *cs);
/* one execution breakpoint on this processor (0: none); fn hears of it, its interrupt frame at hand */
void arch_break_at(uint64_t address);
void arch_set_break_hook(void (*fn)(uint32_t eip));
void arch_ap_recall(uint32_t ctx);
NORETURN void arch_ap_continue(uint32_t ctx); /* once done: the thread goes on here with its registers */
void arch_ap_recall_all(void);
void arch_ap_wait(uint32_t ms); /* halts until a thread comes back or ms pass */
/* called on the first processor when a thread comes back, program code interrupted or not (eip as the tick hook's) */
void arch_set_ap_hook(void (*fn)(uint32_t eip));
/* 64-bit kernel: calls into 32-bit program code (compatibility mode) and back. The program's stack is the current
   one unless stack is given; ebp and ecx are what funclets and thiscall methods expect. Returns edx:eax. */
uint64_t arch_w32_enter(uint32_t fn, int argc, const uint32_t *args, uint32_t stack, uint32_t ebp, uint32_t ecx);
uint32_t arch_native_call(uint32_t (*fn)(uint32_t), uint32_t arg, void *stack_top, struct w32_jump *jump);
#else
struct w32_jump {
    uint32_t ebx;
    uint32_t esi;
    uint32_t edi;
    uint32_t ebp;
    uint32_t esp;
    uint32_t eip;
    uint32_t active;
};
#endif

typedef void (*arch_fault_fn)(int vector, uint32_t eip, uint32_t address);

uint32_t arch_w32_call(void *fn, int argc, const uint32_t *args, void *stack_top, struct w32_jump *jump);
NORETURN void arch_w32_abort(struct w32_jump *jump, uint32_t code);
void arch_w32_set_teb(uint32_t base);
void arch_set_fault_handler(arch_fault_fn fn);
void arch_fault_registers(uint32_t out[8]);
uint32_t arch_fault_address_high(void);
uint32_t arch_fault_rip_high(void);
void arch_set_tick_hook(void (*fn)(uint32_t eip));
bool arch_has_sse(void);
void arch_switch(uint32_t *save_esp, uint32_t new_esp);
int arch_irq_depth(void);
void arch_set_irq_depth(int depth);
/* the FPU and vector registers of a thread: FXSAVE, or XSAVE where AVX is on; 64-byte aligned areas */
#define ARCH_FPU_AREA 2816
uint32_t arch_fpu_area_size(void);
void arch_fpu_save(void *area);
void arch_fpu_restore(const void *area);
void arch_load_teb_selector(void);
uint64_t arch_selector_entry(uint32_t sel);
void arch_w64_set_teb(uint32_t base);
bool arch_long_supported(void);
bool arch_long_enter(void);
void arch_w64_syscall_init(void);
void arch_long_leave(void);
bool arch_long_active(void);
uint64_t arch_w64_call(uint32_t fn, int argc, const uint64_t *args);
uint32_t arch_call_on_stack(uint32_t (*fn)(void *), void *arg, void *stack_top);
uint32_t arch_call_funclet(void *fn, uint32_t ebp);
void arch_thiscall(void *fn, void *self, int argc, uint32_t a, uint32_t b);
NORETURN void arch_continue_at(void *ip, uint32_t ebp, uint32_t esp);

#endif
