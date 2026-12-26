; 64-bit Windows programs on the 64-bit kernel. They run in the kernel's own 64-bit mode with GS at their TEB; a call
; to a built-in function arrives at w64_gate from its import stub (descriptor in r11) and goes to the Windows
; subsystem's dispatcher (x32 code, System V registers), and the subsystem calls their code through arch_w64_call.

TEB64  equ 0x38

default rel

global w64_gate
global w64_syscall
extern w64_service_table
extern w64_service_count
extern w64_service_resolve_fn
global arch_w64_call
global w64_setjmp
global w64_longjmp
global w64_memcpy
global w64_memmove
global w64_memset
global w64_strlen
global w64_dispatch_fn
global w64_capture_context
global w64_restore_context
global w64_raise_exception
global w64_unwind_ex
global w64_raise_hook
global w64_unwind_hook

section .text

[bits 64]

; uint64_t arch_w64_call(uint32_t fn, int argc, const uint64_t *args): the Microsoft x64 convention, four home slots
arch_w64_call:
    push rbp
    mov rbp, rsp
    push rbx
    push r12
    mov ax, TEB64
    mov gs, ax
    mov r12d, edi
    mov ecx, esi
    mov eax, ecx
    cmp eax, 4
    jae .room
    mov eax, 4
.room:
    shl eax, 3
    sub rsp, rax
    and rsp, -16
    xor r8d, r8d
.copy:
    cmp r8d, ecx
    jae .go
    mov rax, [rdx + r8 * 8]
    mov [rsp + r8 * 8], rax
    inc r8d
    jmp .copy
.go:
    mov rcx, [rsp]
    mov rdx, [rsp + 8]
    mov r8, [rsp + 16]
    mov r9, [rsp + 24]
    movq xmm0, rcx
    movq xmm1, rdx
    movq xmm2, r8
    movq xmm3, r9
    cld
    call r12
    lea rsp, [rbp - 16]
    pop r12
    pop rbx
    pop rbp
    ret

; ntdll's system-call stubs (win64ntdll.c): eax is the service, r10 the first argument, rcx where the stub goes on;
; the built-in returns straight to the stub's caller
w64_syscall:
    mov r11d, 0x10
    mov ss, r11w
    mov r11d, eax
    cmp r11d, [rel w64_service_count]
    jae .bad
    shl r11, 4
    mov eax, [rel w64_service_table]
    mov rax, [rax + r11]
    test rax, rax
    jz .resolve
.go:
    mov rcx, r10
    jmp rax
.resolve:
    ; the resolver is System V code: keep what the Microsoft x64 convention lets the caller rely on
    shr r11, 4
    push r10
    push rdx
    push r8
    push r9
    push rsi
    push rdi
    push rbp
    mov rbp, rsp
    and rsp, -16
    sub rsp, 224
%assign i 0
%rep 4
    movdqa [rsp + i * 16], xmm %+ i
%assign i i + 1
%endrep
%assign i 6
%rep 10
    movdqa [rsp + 64 + (i - 6) * 16], xmm %+ i
%assign i i + 1
%endrep
    mov edi, r11d
    cld
    mov eax, [rel w64_service_resolve_fn]
    call rax
    mov cx, TEB64
    mov gs, cx
%assign i 0
%rep 4
    movdqa xmm %+ i, [rsp + i * 16]
%assign i i + 1
%endrep
%assign i 6
%rep 10
    movdqa xmm %+ i, [rsp + 64 + (i - 6) * 16]
%assign i i + 1
%endrep
    mov rsp, rbp
    pop rbp
    pop rdi
    pop rsi
    pop r9
    pop r8
    pop rdx
    pop r10
    mov eax, eax
    test rax, rax
    jnz .go
.bad:
    mov eax, 0xc000001c
    ret

; Import stubs put their descriptor in r11 and jump here with the Microsoft x64 arguments intact.
w64_gate:
    mov [rsp + 8], rcx
    mov [rsp + 16], rdx
    mov [rsp + 24], r8
    mov [rsp + 32], r9
    push rbp
    mov rbp, rsp
    push rbx
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 200
    movq [rsp], xmm0
    movq [rsp + 8], xmm1
    movq [rsp + 16], xmm2
    movq [rsp + 24], xmm3
    movdqa [rsp + 32], xmm6
    movdqa [rsp + 48], xmm7
    movdqa [rsp + 64], xmm8
    movdqa [rsp + 80], xmm9
    movdqa [rsp + 96], xmm10
    movdqa [rsp + 112], xmm11
    movdqa [rsp + 128], xmm12
    movdqa [rsp + 144], xmm13
    movdqa [rsp + 160], xmm14
    movdqa [rsp + 176], xmm15
    mov rbx, rsp
    mov edi, r11d
    lea rsi, [rbp + 16]
    mov rdx, rbx
    cld
    mov eax, [w64_dispatch_fn]
    call rax
    mov cx, TEB64
    mov gs, cx
    movq xmm0, rax
    movdqa xmm6, [rbx + 32]
    movdqa xmm7, [rbx + 48]
    movdqa xmm8, [rbx + 64]
    movdqa xmm9, [rbx + 80]
    movdqa xmm10, [rbx + 96]
    movdqa xmm11, [rbx + 112]
    movdqa xmm12, [rbx + 128]
    movdqa xmm13, [rbx + 144]
    movdqa xmm14, [rbx + 160]
    movdqa xmm15, [rbx + 176]
    lea rsp, [rbx + 200]
    pop r15
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbx
    pop rbp
    ret

; Microsoft x64 _JUMP_BUFFER: Frame, Rbx, Rsp, Rbp, Rsi, Rdi, R12-R15, Rip, MxCsr, FpCsr, Xmm6-15.
w64_setjmp:
    mov [rcx], rdx
    mov [rcx + 8], rbx
    lea rax, [rsp + 8]
    mov [rcx + 16], rax
    mov [rcx + 24], rbp
    mov [rcx + 32], rsi
    mov [rcx + 40], rdi
    mov [rcx + 48], r12
    mov [rcx + 56], r13
    mov [rcx + 64], r14
    mov [rcx + 72], r15
    mov rax, [rsp]
    mov [rcx + 80], rax
    stmxcsr [rcx + 88]
    fnstcw [rcx + 92]
    movdqu [rcx + 96], xmm6
    movdqu [rcx + 112], xmm7
    movdqu [rcx + 128], xmm8
    movdqu [rcx + 144], xmm9
    movdqu [rcx + 160], xmm10
    movdqu [rcx + 176], xmm11
    movdqu [rcx + 192], xmm12
    movdqu [rcx + 208], xmm13
    movdqu [rcx + 224], xmm14
    movdqu [rcx + 240], xmm15
    xor eax, eax
    ret

w64_longjmp:
    mov eax, edx
    test eax, eax
    jnz .value
    inc eax
.value:
    mov rbx, [rcx + 8]
    mov rsp, [rcx + 16]
    mov rbp, [rcx + 24]
    mov rsi, [rcx + 32]
    mov rdi, [rcx + 40]
    mov r12, [rcx + 48]
    mov r13, [rcx + 56]
    mov r14, [rcx + 64]
    mov r15, [rcx + 72]
    ldmxcsr [rcx + 88]
    fldcw [rcx + 92]
    movdqu xmm6, [rcx + 96]
    movdqu xmm7, [rcx + 112]
    movdqu xmm8, [rcx + 128]
    movdqu xmm9, [rcx + 144]
    movdqu xmm10, [rcx + 160]
    movdqu xmm11, [rcx + 176]
    movdqu xmm12, [rcx + 192]
    movdqu xmm13, [rcx + 208]
    movdqu xmm14, [rcx + 224]
    movdqu xmm15, [rcx + 240]
    jmp [rcx + 80]

; These four touch nothing but the program's own memory: they run on whichever processor the thread is on (.aptext,
; arch/x86/64/apthread.c), so a copy does not bring a thread back to the first one.
section .aptext
w64_memcpy:
    mov rax, rcx
    mov r9, rdi
    mov r10, rsi
    mov rdi, rcx
    mov rsi, rdx
    mov rcx, r8
    shr rcx, 3
    rep movsq
    mov rcx, r8
    and ecx, 7
    rep movsb
    mov rdi, r9
    mov rsi, r10
    ret

w64_memmove:
    mov rax, rcx
    cmp rcx, rdx
    jbe w64_memcpy
    lea r9, [rdx + r8]
    cmp rcx, r9
    jae w64_memcpy
    mov r9, rdi
    mov r10, rsi
    lea rdi, [rcx + r8 - 1]
    lea rsi, [rdx + r8 - 1]
    mov rcx, r8
    std
    rep movsb
    cld
    mov rdi, r9
    mov rsi, r10
    ret

w64_memset:
    mov r9, rdi
    mov r10, rcx
    mov rdi, rcx
    movzx eax, dl
    mov rdx, 0x0101010101010101
    imul rax, rdx
    mov rcx, r8
    shr rcx, 3
    rep stosq
    mov rcx, r8
    and ecx, 7
    rep stosb
    mov rdi, r9
    mov rax, r10
    ret

section .text

; CONTEXT (x64): ContextFlags 0x30, MxCsr 0x34, SegCs 0x38, SegSs 0x42, EFlags 0x44, Rax 0x78 .. R15 0xf0,
; Rip 0xf8, Xmm0 0x1a0. RtlCaptureContext describes its caller.
w64_capture_context:
    mov [rcx + 0x78], rax
    pushfq
    pop rax
    mov [rcx + 0x44], eax
    mov [rcx + 0x80], rcx
    mov [rcx + 0x88], rdx
    mov [rcx + 0x90], rbx
    lea rax, [rsp + 8]
    mov [rcx + 0x98], rax
    mov [rcx + 0xa0], rbp
    mov [rcx + 0xa8], rsi
    mov [rcx + 0xb0], rdi
    mov [rcx + 0xb8], r8
    mov [rcx + 0xc0], r9
    mov [rcx + 0xc8], r10
    mov [rcx + 0xd0], r11
    mov [rcx + 0xd8], r12
    mov [rcx + 0xe0], r13
    mov [rcx + 0xe8], r14
    mov [rcx + 0xf0], r15
    mov rax, [rsp]
    mov [rcx + 0xf8], rax
    stmxcsr [rcx + 0x34]
    mov dword [rcx + 0x30], 0x10000b
    mov word [rcx + 0x38], 0x30
    mov word [rcx + 0x42], 0x10
%assign i 0
%rep 16
    movdqu [rcx + 0x1a0 + i * 16], xmm %+ i
%assign i i + 1
%endrep
    mov rax, [rcx + 0x78]
    ret

w64_restore_context:
    mov r11, [rcx + 0x98]
    mov rax, [rcx + 0xf8]
    mov [r11 - 8], rax
    mov rax, [rcx + 0x80]
    mov [r11 - 16], rax
    mov rax, [rcx + 0xd0]
    mov [r11 - 24], rax
    mov eax, [rcx + 0x44]
    or eax, 0x200
    mov [r11 - 32], rax
    ldmxcsr [rcx + 0x34]
%assign i 0
%rep 16
    movdqu xmm %+ i, [rcx + 0x1a0 + i * 16]
%assign i i + 1
%endrep
    mov rax, [rcx + 0x78]
    mov rdx, [rcx + 0x88]
    mov rbx, [rcx + 0x90]
    mov rbp, [rcx + 0xa0]
    mov rsi, [rcx + 0xa8]
    mov rdi, [rcx + 0xb0]
    mov r8, [rcx + 0xb8]
    mov r9, [rcx + 0xc0]
    mov r10, [rcx + 0xc8]
    mov r12, [rcx + 0xd8]
    mov r13, [rcx + 0xe0]
    mov r14, [rcx + 0xe8]
    mov r15, [rcx + 0xf0]
    lea rsp, [r11 - 32]
    popfq
    pop r11
    pop rcx
    ret

; RaiseException(code, flags, count, args): build the record and the caller's context, then dispatch.
w64_raise_exception:
    sub rsp, 0x598
    mov [rsp + 0x20], ecx
    and edx, 1
    mov [rsp + 0x24], edx
    mov qword [rsp + 0x28], 0
    mov rax, [rsp + 0x598]
    mov [rsp + 0x30], rax
    cmp r8d, 15
    jbe .count
    mov r8d, 15
.count:
    test r9, r9
    jnz .keep
    xor r8d, r8d
.keep:
    mov [rsp + 0x38], r8d
    xor eax, eax
.copy:
    cmp eax, r8d
    jae .copied
    mov r10, [r9 + rax * 8]
    mov [rsp + 0x40 + rax * 8], r10
    inc eax
    jmp .copy
.copied:
    lea rcx, [rsp + 0xc0]
    call w64_capture_context
    mov rax, [rsp + 0x598]
    mov [rsp + 0xc0 + 0xf8], rax
    lea rax, [rsp + 0x5a0]
    mov [rsp + 0xc0 + 0x98], rax
    lea rcx, [rsp + 0x20]
    lea rdx, [rsp + 0xc0]
    mov eax, w64_raise_hook
    call [rax]
    add rsp, 0x598
    ret

; RtlUnwindEx(frame, ip, record, value, context, history): hands the caller's context to the unwinder.
w64_unwind_ex:
    sub rsp, 0x518
    mov [rsp + 0x520], rcx
    mov [rsp + 0x528], rdx
    mov [rsp + 0x530], r8
    mov [rsp + 0x538], r9
    lea rcx, [rsp + 0x40]
    call w64_capture_context
    mov rax, [rsp + 0x518]
    mov [rsp + 0x40 + 0xf8], rax
    lea rax, [rsp + 0x520]
    mov [rsp + 0x40 + 0x98], rax
    mov rcx, [rsp + 0x520]
    mov rdx, [rsp + 0x528]
    mov r8, [rsp + 0x530]
    mov r9, [rsp + 0x538]
    lea rax, [rsp + 0x40]
    mov [rsp + 0x20], rax
    mov rax, [rsp + 0x548]
    mov [rsp + 0x28], rax
    mov eax, w64_unwind_hook
    call [rax]
    add rsp, 0x518
    ret

section .aptext
w64_strlen:
    mov rax, rcx
.scan:
    cmp byte [rax], 0
    je .done
    inc rax
    jmp .scan
.done:
    sub rax, rcx
    ret

; The most frequent tiny functions of kernel32 (kernel/win32/win64.c binds their import stubs here): no mode switches,
; and a thread on another processor stays there through them (arch/x86/64/apthread.c). r11 holds the stub's
; descriptor; with API tracing on, or when the kernel is needed, the call goes on through the gate with it.
; CRITICAL_SECTION is used as kernel/win32/thread.c lays it out: +4 lock count, +8 recursion, +12 owner thread.
extern w32_trace
extern w32_precise_waits
extern w32_word_waiters
extern hal_tick_count
extern hal_tick_rate

%define SPINS 1000  ; looks at a held lock before asking the kernel to wait: its holder is likely on another processor
%define FLS 0xfb4   ; in the 32-bit TEB: the thread's fiber-local slots (kernel/win32/thread.c)

%define TEB32 0x1f00 ; in TEB64 (w64_make_teb): where the thread's 32-bit TEB is, which keeps last error and TLS slots

%macro FAST 1
global %1
%1:
    cmp byte [w32_trace], 0
    jne w64_gate
%endmacro

FAST w64_fast_get_last_error
    mov rax, [gs:TEB32]
    mov eax, [rax + 0x34]
    ret

FAST w64_fast_set_last_error
    mov rax, [gs:TEB32]
    mov [rax + 0x34], ecx
    mov [gs:0x68], ecx
    ret

FAST w64_fast_thread_id
    mov eax, [gs:0x48]
    ret

FAST w64_fast_tls_get
    cmp ecx, 64
    jae w64_gate
    mov ecx, ecx
    mov rax, [gs:TEB32]
    mov dword [rax + 0x34], 0
    mov dword [gs:0x68], 0
    mov eax, [rax + 0xe10 + rcx * 4]
    ret

FAST w64_fast_tls_set
    cmp ecx, 64
    jae w64_gate
    mov ecx, ecx
    mov rax, [gs:TEB32]
    mov [rax + 0xe10 + rcx * 4], edx
    mov eax, 1
    ret

FAST w64_fast_enter_cs
    mov edx, [gs:0x48]
    cmp [rcx + 12], edx
    je .mine
    mov r10d, SPINS
.again:
    xor eax, eax
    lock cmpxchg [rcx + 12], edx
    je .mine
.held:
    dec r10d
    jz w64_gate                 ; held by another for long: the gate waits for it
    pause
    cmp dword [rcx + 12], 0
    jne .held
    jmp .again
.mine:
    inc dword [rcx + 8]
    lock inc dword [rcx + 4]
    ret

FAST w64_fast_try_enter_cs
    mov edx, [gs:0x48]
    cmp [rcx + 12], edx
    je .mine
    xor eax, eax
    lock cmpxchg [rcx + 12], edx
    jne .held
.mine:
    inc dword [rcx + 8]
    lock inc dword [rcx + 4]
    mov eax, 1
    ret
.held:
    xor eax, eax
    ret

FAST w64_fast_leave_cs
    cmp byte [w32_precise_waits], 0
    je w64_gate
    cmp dword [w32_word_waiters], 0
    jne w64_gate                ; a thread may be waiting for this one: the kernel tells it
    mov edx, [gs:0x48]
    cmp [rcx + 12], edx
    jne .done
    cmp dword [rcx + 8], 0
    jle .done
    lock dec dword [rcx + 4]
    dec dword [rcx + 8]
    jnz .done
    xor eax, eax
    xchg [rcx + 12], eax
.done:
    ret

FAST w64_fast_tick_count
    cmp dword [hal_tick_rate], 1000
    jne w64_gate
    mov rax, [hal_tick_count]
    ret

FAST w64_fast_performance_counter
    cmp dword [hal_tick_rate], 1000
    jne w64_gate
    imul rax, [hal_tick_count], 1000
    mov [rcx], rax
    mov eax, 1
    ret

FAST w64_fast_fls_get
    cmp ecx, 64
    jae w64_gate
    mov rax, [gs:TEB32]
    mov eax, [rax + FLS]
    test eax, eax
    jz w64_gate
    mov ecx, ecx
    mov eax, [rax + rcx * 4]
    ret

; SRW locks: bit 0 held exclusively, the rest counts shared holders in steps of 2 (kernel/win32/thread.c)
FAST w64_fast_srw_acquire
    mov r10d, SPINS
    mov edx, 1
.again:
    xor eax, eax
    lock cmpxchg [rcx], edx
    je .done
.held:
    dec r10d
    jz w64_gate
    pause
    cmp dword [rcx], 0
    jne .held
    jmp .again
.done:
    ret

FAST w64_fast_srw_try
    mov edx, 1
    xor eax, eax
    lock cmpxchg [rcx], edx
    sete al
    movzx eax, al
    ret

FAST w64_fast_srw_release
    cmp byte [w32_precise_waits], 0
    je w64_gate
    cmp dword [w32_word_waiters], 0
    jne w64_gate
    mov dword [rcx], 0
    ret

FAST w64_fast_srw_acquire_shared
    mov r10d, SPINS
.again:
    mov eax, [rcx]
    test eax, 1
    jnz .held
    lea edx, [rax + 2]
    lock cmpxchg [rcx], edx
    jne .again
    ret
.held:
    dec r10d
    jz w64_gate
    pause
    jmp .again

FAST w64_fast_srw_try_shared
.again:
    mov eax, [rcx]
    test eax, 1
    jnz .no
    lea edx, [rax + 2]
    lock cmpxchg [rcx], edx
    jne .again
    mov eax, 1
    ret
.no:
    xor eax, eax
    ret

FAST w64_fast_srw_release_shared
    cmp byte [w32_precise_waits], 0
    je w64_gate
    cmp dword [w32_word_waiters], 0
    jne w64_gate
.again:
    mov eax, [rcx]
    cmp eax, 2
    jb .done
    lea edx, [rax - 2]
    lock cmpxchg [rcx], edx
    jne .again
.done:
    ret

section .data
align 4
w64_dispatch_fn:
    dd 0
align 8
w64_raise_hook:
    dq 0
w64_unwind_hook:
    dq 0

section .note.GNU-stack noalloc noexec nowrite progbits
