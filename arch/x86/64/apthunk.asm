; Program threads on the application processors (arch/x86/64/apthread.c): the only kernel code a processor can run
; while it runs a program is in .aptext. Its page tables are the program's with everything else of the kernel
; no-execute, so any way into the system faults, and the fault hands the thread back to the first processor.

bits 64
default rel

extern ap_kernel_root
extern ap_trap

section .aptext exec progbits alloc nowrite align=4096

%macro PUSH_REGS 0
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro

%macro POP_REGS 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
%endmacro

; the gates of the processors' IDT, all on the interrupt stack (IST 1): first back to the kernel's page tables
%macro STUB 1
ap_stub%1:
%if %1 == 8 || (%1 >= 10 && %1 <= 14) || %1 == 17 || %1 == 21 || %1 == 29 || %1 == 30
%else
    push qword 0
%endif
    push qword %1
    jmp ap_common
%endmacro

%assign i 0
%rep 32
    STUB i
%assign i i + 1
%endrep
    STUB 240
    STUB 242
    STUB 255

ap_common:
    push rax
    mov rax, [ap_kernel_root]
    mov cr3, rax
    pop rax
    PUSH_REGS
    cld
    mov rdi, rsp
    mov rbx, rsp
    and rsp, -16
    mov rax, ap_trap            ; returns the page table root to go back with, or leaves through ap_leave
    call rax
    mov rsp, rbx

; rsp: struct regs; rax: the page table root the program sees
ap_resume:
    mov cr3, rax
    POP_REGS
    add rsp, 16
    iretq

; void ap_enter(struct regs *r, uint64_t root, uint64_t *save_rsp): runs a program thread; returns through ap_leave
global ap_enter
ap_enter:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rdx], rsp
    mov rsp, rdi
    mov rax, rsi
    jmp ap_resume

; void ap_leave(uint64_t save_rsp): from ap_trap (kernel page tables), back to ap_enter's caller
global ap_leave
ap_leave:
    mov rsp, rdi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

; 32-bit programs' call stubs are built here (kernel/win32/w32gate.c): a processor running a program must be able to
; execute them, for the ones that jump to the functions in .aptext; the others' jumps into the kernel fault
global w32_stub_area
global w32_stub_area_end
align 4096
w32_stub_area:
    times 65536 db 0xcc
w32_stub_area_end:

section .rodata
global ap_stubs
align 8
ap_stubs:
%assign i 0
%rep 32
    dq ap_stub %+ i
%assign i i + 1
%endrep
    dq ap_stub240
    dq ap_stub242
    dq ap_stub255

section .text

; void arch_iret_to(const struct regs *r): the first processor goes on with a thread's registers
global arch_iret_to
arch_iret_to:
    cli
    mov rsp, rdi
    POP_REGS
    add rsp, 16
    iretq

; the notification a processor sends the first one when it hands a thread back
global ap_notify_stub
extern isr_common
ap_notify_stub:
    push qword 0
    push qword 241
    jmp isr_common

section .note.GNU-stack noalloc noexec nowrite progbits
