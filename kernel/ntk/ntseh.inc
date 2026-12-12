/* Structured exception handling for drivers: __try / __except / __finally, ExRaiseStatus, ProbeForRead.

   A fault in a driver's code reaches seh_fault() from the processor's fault path before anything else sees it.
   It is turned into an EXCEPTION_RECORD and a CONTEXT, and the driver's frames are walked the way Windows does
   it on x64: each function's RUNTIME_FUNCTION in the image's .pdata says how to undo its prologue, and the
   language handler it names (__C_specific_handler for C) runs the filters of the __try scopes that cover the
   address. A filter that takes the exception makes the handler unwind: every frame between the fault and the
   __try runs its __finally blocks, and the code resumes at the __except block with the exception code in rax.

   Only driver images have unwind data; the host's own C code has none. So a walk that leaves the drivers stops
   there, and the exception goes on to the old fault path (the program that called the driver ends, as before).
   The few host routines drivers often fault inside, memcpy, memmove and memset, are written below as leaf
   routines whose frame the walk knows. Raising an exception (ExRaiseStatus and friends) goes through a small
   routine that records the caller's registers before any C code runs, for the same reason. */

#define SEH_CTX 0x4d0
#define SX_FLAGS 0x30
#define SX_MXCSR 0x34
#define SX_CS 0x38
#define SX_SS 0x42
#define SX_EFLAGS 0x44
#define SX_RAX 0x78
#define SX_RSP 0x98
#define SX_RSI 0xa8
#define SX_RDI 0xb0
#define SX_R9 0xc0
#define SX_R10 0xc8
#define SX_RIP 0xf8
#define SX_XMM 0x1a0
#define SEH_DC 80
#define SEH_DEPTH 4

#define STATUS_ACCESS_VIOLATION 0xc0000005u
#define STATUS_DATATYPE_MISALIGNMENT 0x80000002u
#define STATUS_UNWIND 0xc0000027u
#define STATUS_NONCONTINUABLE_EXCEPTION 0xc0000025u
#define STATUS_INVALID_DISPOSITION 0xc0000026u

enum { SEH_EHANDLER = 1, SEH_UHANDLER = 2, SEH_CHAININFO = 4 };
enum { SEH_NONCONTINUABLE = 1, SEH_UNWINDING = 2, SEH_EXIT_UNWIND = 4, SEH_TARGET_UNWIND = 0x20 };

/* Registers as the fault entry pushed them (arch/x86/io.h struct regs) */
enum { FR_R15, FR_R14, FR_R13, FR_R12, FR_R11, FR_R10, FR_R9, FR_R8, FR_RBP, FR_RDI, FR_RSI, FR_RDX, FR_RCX, FR_RBX,
       FR_RAX, FR_VECTOR, FR_ERROR, FR_RIP, FR_CS, FR_RFLAGS, FR_RSP, FR_SS };

void arch_set_kernel_fault_hook(bool (*fn)(uint64_t *regs, uint64_t cr2));

/* One exception being dispatched: its context where it happened, and room to walk frames. Exceptions can nest
   (a filter that faults), a few deep. Kept out of the stack, which is the driver's and may be small. */
struct seh_state {
    _Alignas(16) uint8_t origin[SEH_CTX];
    _Alignas(16) uint8_t walk[SEH_CTX];
    _Alignas(16) uint8_t prev[SEH_CTX];
    uint8_t record[0x98];
    uint8_t *rec;
    uint64_t sp; /* the stack pointer where it happened: frames below it are the dispatcher's own */
};
static struct seh_state seh_states[SEH_DEPTH];
static int seh_depth;

/* Leaf routines: no stack frame, rdi and rsi parked in r9 and r10 while they run. */
extern char ntk_seh_leaf_begin[], ntk_seh_leaf_end[];
MS void *ntk_seh_memmove(void *d, const void *s, size_t n);
MS void *ntk_seh_memset(void *d, int c, size_t n);
MS void ntk_seh_capture(void *ctx);
MS void ntk_seh_restore(const void *ctx) __attribute__((noreturn));
MS void ntk_seh_raise_exception(void *record);
MS void ntk_seh_raise_status(NTSTATUS s);
MS void ntk_seh_raise_access(void);
MS void ntk_seh_raise_misaligned(void);
MS void ntk_seh_probe_read(const void *p, size_t n, uint32_t align);
MS void ntk_seh_probe_write(void *p, size_t n, uint32_t align);

__asm__(".intel_syntax noprefix\n"
        ".text\n"
        ".globl ntk_seh_leaf_begin, ntk_seh_leaf_end, ntk_seh_memmove, ntk_seh_memset\n"
        "ntk_seh_leaf_begin:\n"
        /* void *memmove(rcx d, rdx s, r8 n) */
        "ntk_seh_memmove:\n"
        "    mov r9, rdi\n"
        "    mov r10, rsi\n"
        "    mov rax, rcx\n"
        "    mov rdi, rcx\n"
        "    mov rsi, rdx\n"
        "    mov rcx, r8\n"
        "    cmp rdi, rsi\n"
        "    jbe 1f\n"
        "    lea r11, [rsi + rcx]\n"
        "    cmp rdi, r11\n"
        "    jae 1f\n"
        "    lea rsi, [rsi + rcx - 1]\n"
        "    lea rdi, [rdi + rcx - 1]\n"
        "    std\n"
        "    rep movsb\n"
        "    cld\n"
        "    jmp 2f\n"
        "1:  rep movsb\n"
        "2:  mov rdi, r9\n"
        "    mov rsi, r10\n"
        "    ret\n"
        /* void *memset(rcx d, edx c, r8 n) */
        "ntk_seh_memset:\n"
        "    mov r9, rdi\n"
        "    mov r10, rsi\n"
        "    mov r11, rcx\n"
        "    mov rdi, rcx\n"
        "    movzx eax, dl\n"
        "    mov rcx, r8\n"
        "    rep stosb\n"
        "    mov rdi, r9\n"
        "    mov rax, r11\n"
        "    ret\n"
        "ntk_seh_leaf_end:\n"

        /* RtlCaptureContext(rcx ctx): the caller's registers as they are at the call */
        ".globl ntk_seh_capture\n"
        "ntk_seh_capture:\n"
        "    mov [rcx + 0x78], rax\n"
        "    mov [rcx + 0x80], rcx\n"
        "    mov [rcx + 0x88], rdx\n"
        "    mov [rcx + 0x90], rbx\n"
        "    lea rax, [rsp + 8]\n"
        "    mov [rcx + 0x98], rax\n"
        "    mov [rcx + 0xa0], rbp\n"
        "    mov [rcx + 0xa8], rsi\n"
        "    mov [rcx + 0xb0], rdi\n"
        "    mov [rcx + 0xb8], r8\n"
        "    mov [rcx + 0xc0], r9\n"
        "    mov [rcx + 0xc8], r10\n"
        "    mov [rcx + 0xd0], r11\n"
        "    mov [rcx + 0xd8], r12\n"
        "    mov [rcx + 0xe0], r13\n"
        "    mov [rcx + 0xe8], r14\n"
        "    mov [rcx + 0xf0], r15\n"
        "    mov rax, [rsp]\n"
        "    mov [rcx + 0xf8], rax\n"
        "    pushfq\n"
        "    pop rax\n"
        "    mov [rcx + 0x44], eax\n"
        "    mov [rcx + 0x38], cs\n"
        "    mov [rcx + 0x3a], ds\n"
        "    mov [rcx + 0x3c], es\n"
        "    mov [rcx + 0x3e], fs\n"
        "    mov [rcx + 0x40], gs\n"
        "    mov [rcx + 0x42], ss\n"
        "    mov dword ptr [rcx + 0x30], 0x10000b\n"
        "    stmxcsr [rcx + 0x34]\n"
        "    movdqu [rcx + 0x1a0], xmm0\n"
        "    movdqu [rcx + 0x1b0], xmm1\n"
        "    movdqu [rcx + 0x1c0], xmm2\n"
        "    movdqu [rcx + 0x1d0], xmm3\n"
        "    movdqu [rcx + 0x1e0], xmm4\n"
        "    movdqu [rcx + 0x1f0], xmm5\n"
        "    movdqu [rcx + 0x200], xmm6\n"
        "    movdqu [rcx + 0x210], xmm7\n"
        "    movdqu [rcx + 0x220], xmm8\n"
        "    movdqu [rcx + 0x230], xmm9\n"
        "    movdqu [rcx + 0x240], xmm10\n"
        "    movdqu [rcx + 0x250], xmm11\n"
        "    movdqu [rcx + 0x260], xmm12\n"
        "    movdqu [rcx + 0x270], xmm13\n"
        "    movdqu [rcx + 0x280], xmm14\n"
        "    movdqu [rcx + 0x290], xmm15\n"
        "    mov rax, [rcx + 0x78]\n"
        "    ret\n"

        /* RtlRestoreContext(rcx ctx): every register from the context, by iretq so the flags and the stack
           change at once; the frame for it is built below the current stack, which the context's lies above */
        ".globl ntk_seh_restore\n"
        "ntk_seh_restore:\n"
        "    and rsp, -16\n"
        "    movzx eax, word ptr [rcx + 0x42]\n"
        "    push rax\n"
        "    push qword ptr [rcx + 0x98]\n"
        "    mov eax, [rcx + 0x44]\n"
        "    and eax, 0xfffffbff\n"
        "    push rax\n"
        "    movzx eax, word ptr [rcx + 0x38]\n"
        "    push rax\n"
        "    push qword ptr [rcx + 0xf8]\n"
        "    ldmxcsr [rcx + 0x34]\n"
        "    movdqu xmm0, [rcx + 0x1a0]\n"
        "    movdqu xmm1, [rcx + 0x1b0]\n"
        "    movdqu xmm2, [rcx + 0x1c0]\n"
        "    movdqu xmm3, [rcx + 0x1d0]\n"
        "    movdqu xmm4, [rcx + 0x1e0]\n"
        "    movdqu xmm5, [rcx + 0x1f0]\n"
        "    movdqu xmm6, [rcx + 0x200]\n"
        "    movdqu xmm7, [rcx + 0x210]\n"
        "    movdqu xmm8, [rcx + 0x220]\n"
        "    movdqu xmm9, [rcx + 0x230]\n"
        "    movdqu xmm10, [rcx + 0x240]\n"
        "    movdqu xmm11, [rcx + 0x250]\n"
        "    movdqu xmm12, [rcx + 0x260]\n"
        "    movdqu xmm13, [rcx + 0x270]\n"
        "    movdqu xmm14, [rcx + 0x280]\n"
        "    movdqu xmm15, [rcx + 0x290]\n"
        "    mov rax, [rcx + 0x78]\n"
        "    mov rdx, [rcx + 0x88]\n"
        "    mov rbx, [rcx + 0x90]\n"
        "    mov rbp, [rcx + 0xa0]\n"
        "    mov rsi, [rcx + 0xa8]\n"
        "    mov rdi, [rcx + 0xb0]\n"
        "    mov r8, [rcx + 0xb8]\n"
        "    mov r9, [rcx + 0xc0]\n"
        "    mov r10, [rcx + 0xc8]\n"
        "    mov r11, [rcx + 0xd0]\n"
        "    mov r12, [rcx + 0xd8]\n"
        "    mov r13, [rcx + 0xe0]\n"
        "    mov r14, [rcx + 0xe8]\n"
        "    mov r15, [rcx + 0xf0]\n"
        "    mov rcx, [rcx + 0x80]\n"
        "    iretq\n"

        /* Raising: the caller's registers go into a context on the stack before any C code runs, then
           ntk_seh_raise(argument, context, kind) dispatches. It does not come back here. */
        ".globl ntk_seh_raise_exception, ntk_seh_raise_status, ntk_seh_raise_access, ntk_seh_raise_misaligned\n"
        "ntk_seh_raise_exception:\n"
        "    mov r11d, 0\n"
        "    jmp ntk_seh_raise_common\n"
        "ntk_seh_raise_status:\n"
        "    mov r11d, 1\n"
        "    jmp ntk_seh_raise_common\n"
        "ntk_seh_raise_access:\n"
        "    mov ecx, 0xc0000005\n"
        "    mov r11d, 1\n"
        "    jmp ntk_seh_raise_common\n"
        "ntk_seh_raise_misaligned:\n"
        "    mov ecx, 0x80000002\n"
        "    mov r11d, 1\n"
        "ntk_seh_raise_common:\n"
        "    sub rsp, 0x508\n"
        "    mov [rsp + 0x30 + 0x78], rax\n"
        "    mov [rsp + 0x30 + 0x80], rcx\n"
        "    mov [rsp + 0x30 + 0x88], rdx\n"
        "    mov [rsp + 0x30 + 0x90], rbx\n"
        "    lea rax, [rsp + 0x510]\n"
        "    mov [rsp + 0x30 + 0x98], rax\n"
        "    mov [rsp + 0x30 + 0xa0], rbp\n"
        "    mov [rsp + 0x30 + 0xa8], rsi\n"
        "    mov [rsp + 0x30 + 0xb0], rdi\n"
        "    mov [rsp + 0x30 + 0xb8], r8\n"
        "    mov [rsp + 0x30 + 0xc0], r9\n"
        "    mov [rsp + 0x30 + 0xc8], r10\n"
        "    mov [rsp + 0x30 + 0xd0], r11\n"
        "    mov [rsp + 0x30 + 0xd8], r12\n"
        "    mov [rsp + 0x30 + 0xe0], r13\n"
        "    mov [rsp + 0x30 + 0xe8], r14\n"
        "    mov [rsp + 0x30 + 0xf0], r15\n"
        "    mov rax, [rsp + 0x508]\n"
        "    mov [rsp + 0x30 + 0xf8], rax\n"
        "    pushfq\n"
        "    pop rax\n"
        "    mov [rsp + 0x30 + 0x44], eax\n"
        "    mov [rsp + 0x30 + 0x38], cs\n"
        "    mov [rsp + 0x30 + 0x3a], ds\n"
        "    mov [rsp + 0x30 + 0x3c], es\n"
        "    mov [rsp + 0x30 + 0x3e], fs\n"
        "    mov [rsp + 0x30 + 0x40], gs\n"
        "    mov [rsp + 0x30 + 0x42], ss\n"
        "    mov dword ptr [rsp + 0x30 + 0x30], 0x10000b\n"
        "    stmxcsr [rsp + 0x30 + 0x34]\n"
        "    lea rdx, [rsp + 0x30]\n"
        "    movdqu [rdx + 0x1a0], xmm0\n"
        "    movdqu [rdx + 0x1b0], xmm1\n"
        "    movdqu [rdx + 0x1c0], xmm2\n"
        "    movdqu [rdx + 0x1d0], xmm3\n"
        "    movdqu [rdx + 0x1e0], xmm4\n"
        "    movdqu [rdx + 0x1f0], xmm5\n"
        "    movdqu [rdx + 0x200], xmm6\n"
        "    movdqu [rdx + 0x210], xmm7\n"
        "    movdqu [rdx + 0x220], xmm8\n"
        "    movdqu [rdx + 0x230], xmm9\n"
        "    movdqu [rdx + 0x240], xmm10\n"
        "    movdqu [rdx + 0x250], xmm11\n"
        "    movdqu [rdx + 0x260], xmm12\n"
        "    movdqu [rdx + 0x270], xmm13\n"
        "    movdqu [rdx + 0x280], xmm14\n"
        "    movdqu [rdx + 0x290], xmm15\n"
        "    mov r8d, r11d\n"
        "    call ntk_seh_raise\n"
        "    ud2\n"

        /* ProbeForRead / ProbeForWrite(rcx p, rdx n, r8d align): the check is C; a bad range raises as if
           the driver had called ExRaiseStatus itself, so the walk starts in the driver */
        ".globl ntk_seh_probe_read, ntk_seh_probe_write\n"
        "ntk_seh_probe_read:\n"
        "    sub rsp, 40\n"
        "    call ntk_seh_probe\n"
        "    add rsp, 40\n"
        "    test eax, eax\n"
        "    jnz 3f\n"
        "    ret\n"
        "ntk_seh_probe_write:\n"
        "    sub rsp, 40\n"
        "    call ntk_seh_probe\n"
        "    add rsp, 40\n"
        "    test eax, eax\n"
        "    jnz 3f\n"
        "    ret\n"
        "3:  mov ecx, eax\n"
        "    mov r11d, 1\n"
        "    jmp ntk_seh_raise_common\n"
        ".att_syntax prefix\n");

static uint64_t sx64(const uint8_t *ctx, int off)
{
    uint64_t v;
    memcpy(&v, ctx + off, 8);
    return v;
}

static void sx_put(uint8_t *ctx, int off, uint64_t v)
{
    memcpy(ctx + off, &v, 8);
}

static uint64_t *sx_reg(uint8_t *ctx, int index)
{
    return (uint64_t *)(ctx + SX_RAX + index * 8);
}

static uint32_t su32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* The driver image holding an address, if any */
static uint8_t *seh_image(uint64_t pc, uint32_t *size)
{
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (drivers[i].used && drivers[i].image && pc >= (uintptr_t)drivers[i].image &&
            pc - (uintptr_t)drivers[i].image < drivers[i].size) {
            *size = drivers[i].size;
            return drivers[i].image;
        }
    return NULL;
}

static bool seh_leaf(uint64_t pc)
{
    return pc >= (uintptr_t)ntk_seh_leaf_begin && pc < (uintptr_t)ntk_seh_leaf_end;
}

/* The RUNTIME_FUNCTION covering pc in a driver image's .pdata */
static const uint8_t *seh_entry(uint64_t pc, uint64_t *base)
{
    uint32_t size;
    uint8_t *mem = seh_image(pc, &size);
    *base = (uintptr_t)mem;
    if (!mem)
        return NULL;
    uint32_t opt = su32(mem + 0x3c) + 24;
    uint32_t rva = su32(mem + opt + 112 + 3 * 8), bytes = su32(mem + opt + 112 + 3 * 8 + 4);
    if (!rva || rva + bytes > size)
        return NULL;
    uint32_t rel = (uint32_t)(pc - *base), lo = 0, hi = bytes / 12;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        const uint8_t *e = mem + rva + mid * 12;
        if (rel < su32(e))
            hi = mid;
        else if (rel >= su32(e + 4))
            lo = mid + 1;
        else {
            for (int depth = 0; depth < 8 && (su32(e + 8) & 1); depth++)
                e = mem + (su32(e + 8) & ~1u);
            return e;
        }
    }
    return NULL;
}

static int seh_slots(const uint8_t *code)
{
    switch (code[1] & 0xf) {
    case 1: return (code[1] >> 4) ? 3 : 2;
    case 4: case 8: return 2;
    case 5: case 9: return 3;
    default: return 1;
    }
}

/* Undo one function's prologue: ctx moves to the caller. Returns the language handler of the kind asked for. */
static uint64_t seh_virtual_unwind(int type, uint64_t base, uint64_t pc, const uint8_t *entry, uint8_t *ctx,
                                   uint64_t *data, uint64_t *frame)
{
    uint64_t handler = 0;
    bool first = true, machine_frame = false;
    *frame = sx64(ctx, SX_RSP);
    for (int chain = 0; chain < 32; chain++) {
        const uint8_t *info = (const uint8_t *)(uintptr_t)(base + su32(entry + 8));
        uint32_t prolog_offset = (uint32_t)(pc - base - su32(entry));
        uint8_t flags = info[0] >> 3, prolog = info[1], count = info[2];
        uint8_t frame_reg = info[3] & 0xf, frame_offset = info[3] >> 4;
        const uint8_t *codes = info + 4;
        uint64_t base_frame = sx64(ctx, SX_RSP);
        if (frame_reg) {
            bool frame_set = prolog_offset >= prolog;
            for (int i = 0; !frame_set && i < count; i += seh_slots(codes + i * 2))
                if ((codes[i * 2 + 1] & 0xf) == 3 && prolog_offset >= codes[i * 2])
                    frame_set = true;
            if (frame_set)
                base_frame = *sx_reg(ctx, frame_reg) - frame_offset * 16u;
        }
        if (first)
            *frame = base_frame;
        for (int i = 0; i < count; i += seh_slots(codes + i * 2)) {
            const uint8_t *c = codes + i * 2;
            if (prolog_offset < c[0])
                continue;
            int op = c[1] & 0xf, op_info = c[1] >> 4;
            uint16_t slot1 = (uint16_t)(c[2] | c[3] << 8);
            uint32_t slot12 = slot1 | (uint32_t)(c[4] | c[5] << 8) << 16;
            uint64_t sp = sx64(ctx, SX_RSP);
            switch (op) {
            case 0:
                *sx_reg(ctx, op_info) = *(uint64_t *)(uintptr_t)sp;
                sx_put(ctx, SX_RSP, sp + 8);
                break;
            case 1:
                sx_put(ctx, SX_RSP, sp + (op_info ? slot12 : slot1 * 8u));
                break;
            case 2:
                sx_put(ctx, SX_RSP, sp + op_info * 8u + 8);
                break;
            case 3:
                sx_put(ctx, SX_RSP, base_frame);
                break;
            case 4:
                *sx_reg(ctx, op_info) = *(uint64_t *)(uintptr_t)(base_frame + slot1 * 8u);
                break;
            case 5:
                *sx_reg(ctx, op_info) = *(uint64_t *)(uintptr_t)(base_frame + slot12);
                break;
            case 8:
                memcpy(ctx + SX_XMM + op_info * 16, (const void *)(uintptr_t)(base_frame + slot1 * 16u), 16);
                break;
            case 9:
                memcpy(ctx + SX_XMM + op_info * 16, (const void *)(uintptr_t)(base_frame + slot12), 16);
                break;
            case 10: {
                uint64_t at = sp + (op_info ? 8 : 0);
                sx_put(ctx, SX_RIP, *(uint64_t *)(uintptr_t)at);
                sx_put(ctx, SX_RSP, *(uint64_t *)(uintptr_t)(at + 24));
                machine_frame = true;
                break;
            }
            default:
                break;
            }
        }
        if (first && (flags & type)) {
            const uint8_t *h = codes + ((count + 1u) & ~1u) * 2;
            handler = base + su32(h);
            *data = (uintptr_t)(h + 4);
        }
        first = false;
        if (!(flags & SEH_CHAININFO))
            break;
        entry = codes + ((count + 1u) & ~1u) * 2;
    }
    if (!machine_frame) {
        uint64_t sp = sx64(ctx, SX_RSP);
        sx_put(ctx, SX_RIP, *(uint64_t *)(uintptr_t)sp);
        sx_put(ctx, SX_RSP, sp + 8);
    }
    return handler;
}

/* One frame of the walk: fills the dispatcher context and moves ctx to the caller. False when pc is in code
   whose frame is unknown (the host's C code), where the walk has to stop. */
static bool seh_step(int type, uint8_t *dc, uint8_t *ctx, uint64_t *handler)
{
    uint64_t pc = sx64(ctx, SX_RIP), base = 0, data = 0, frame = sx64(ctx, SX_RSP);
    const uint8_t *entry = NULL;
    *handler = 0;
    memset(dc, 0, SEH_DC);
    if (seh_leaf(pc)) {
        *sx_reg(ctx, 7) = sx64(ctx, SX_R9); /* rdi */
        *sx_reg(ctx, 6) = sx64(ctx, SX_R10); /* rsi */
    } else {
        uint32_t size;
        if (!seh_image(pc, &size))
            return false;
        entry = seh_entry(pc, &base);
    }
    if (entry) {
        *handler = seh_virtual_unwind(type, base, pc, entry, ctx, &data, &frame);
    } else {
        uint64_t sp = sx64(ctx, SX_RSP);
        sx_put(ctx, SX_RIP, *(uint64_t *)(uintptr_t)sp);
        sx_put(ctx, SX_RSP, sp + 8);
    }
    sx_put(dc, 0, pc);
    sx_put(dc, 8, base);
    sx_put(dc, 16, (uintptr_t)entry);
    sx_put(dc, 24, frame);
    sx_put(dc, 48, *handler);
    sx_put(dc, 56, data);
    return true;
}

typedef uint32_t(MS *seh_handler_fn)(void *rec, uint64_t frame, void *ctx, void *dc);

static __attribute__((noreturn)) void seh_resume(uint8_t *ctx)
{
    uint64_t target = sx64(ctx, SX_RSP);
    while (seh_depth > 0 && seh_states[seh_depth - 1].sp <= target)
        seh_depth--;
    uint16_t cs, ss;
    __asm__ volatile("mov %%cs, %0; mov %%ss, %1" : "=r"(cs), "=r"(ss));
    memcpy(ctx + SX_CS, &cs, 2);
    memcpy(ctx + SX_SS, &ss, 2);
    ntk_seh_restore(ctx);
}

/* Phase 1: offer the exception to each frame's handler, innermost first. Returns only when nothing took it. */
static bool seh_dispatch(struct seh_state *st)
{
    uint8_t dc[SEH_DC] __attribute__((aligned(16)));
    memcpy(st->walk, st->origin, SEH_CTX);
    for (int n = 0; n < 512; n++) {
        memcpy(st->prev, st->walk, SEH_CTX);
        uint64_t handler;
        if (!seh_step(SEH_EHANDLER, dc, st->walk, &handler))
            return false;
        uint64_t frame = sx64(dc, 24);
        if (frame < st->sp || (frame & 7))
            return false;
        if (handler) {
            sx_put(dc, 40, (uintptr_t)st->walk); /* ContextRecord */
            uint32_t r = ((seh_handler_fn)(uintptr_t)handler)(st->rec, frame, st->origin, dc);
            if (r == 0) { /* ExceptionContinueExecution */
                if (su32(st->rec + 4) & SEH_NONCONTINUABLE)
                    return false;
                seh_resume(st->origin);
            }
        }
        if (sx64(st->walk, SX_RSP) <= sx64(st->prev, SX_RSP) && !handler)
            return false;
    }
    return false;
}

/* Phase 2: run every frame's unwind handler (the __finally blocks) up to the target frame, then go on in it at
   target_ip with rax = value. Starts from where the exception being dispatched happened. */
static void seh_unwind(uint64_t target_frame, uint64_t target_ip, uint8_t *rec, uint64_t value)
{
    if (seh_depth == 0) {
        klog("ntk: a driver unwound with no exception being handled");
        return;
    }
    struct seh_state *st = &seh_states[seh_depth - 1];
    uint8_t local[0x98] = {0};
    if (!rec) {
        rec = local;
        uint32_t code = STATUS_UNWIND;
        memcpy(rec, &code, 4);
        sx_put(rec, 0x10, target_ip);
    }
    uint32_t flags = su32(rec + 4) | SEH_UNWINDING;
    if (!target_frame)
        flags |= SEH_EXIT_UNWIND;
    memcpy(rec + 4, &flags, 4);
    uint8_t dc[SEH_DC] __attribute__((aligned(16)));
    memcpy(st->walk, st->origin, SEH_CTX);
    for (int n = 0; n < 512; n++) {
        memcpy(st->prev, st->walk, SEH_CTX);
        uint64_t handler;
        if (!seh_step(SEH_UHANDLER, dc, st->walk, &handler))
            break;
        uint64_t frame = sx64(dc, 24);
        if (target_frame && frame > target_frame)
            break;
        if (frame == target_frame) {
            flags |= SEH_TARGET_UNWIND;
            memcpy(rec + 4, &flags, 4);
        }
        if (handler) {
            sx_put(dc, 32, target_ip);
            sx_put(dc, 40, (uintptr_t)st->prev);
            ((seh_handler_fn)(uintptr_t)handler)(rec, frame, st->prev, dc);
        }
        if (frame == target_frame) {
            sx_put(st->prev, SX_RAX, value);
            sx_put(st->prev, SX_RIP, target_ip);
            seh_resume(st->prev);
        }
    }
    KeBugCheckEx(0x1e, su32(rec), target_ip, target_frame, 0);
}

static struct seh_state *seh_begin(uint64_t sp)
{
    if (seh_depth >= SEH_DEPTH)
        return NULL;
    struct seh_state *st = &seh_states[seh_depth++];
    memset(st->record, 0, sizeof(st->record));
    st->rec = st->record;
    st->sp = sp;
    return st;
}

/* Called by the fault path for a fault in kernel mode. Only driver code (and the leaf routines it calls) is
   taken; a fault that no __try takes goes back to the old path unchanged. */
static bool seh_fault(uint64_t *r, uint64_t cr2)
{
    uint64_t pc = r[FR_RIP];
    uint32_t size;
    if (!seh_leaf(pc) && !seh_image(pc, &size))
        return false;
    struct seh_state *st = seh_begin(r[FR_RSP]);
    if (!st)
        return false;
    uint8_t *c = st->origin;
    memset(c, 0, SEH_CTX);
    static const int order[16] = {FR_RAX, FR_RCX, FR_RDX, FR_RBX, -1, FR_RBP, FR_RSI, FR_RDI,
                                  FR_R8, FR_R9, FR_R10, FR_R11, FR_R12, FR_R13, FR_R14, FR_R15};
    for (int i = 0; i < 16; i++)
        *sx_reg(c, i) = order[i] < 0 ? r[FR_RSP] : r[order[i]];
    sx_put(c, SX_RIP, pc);
    uint32_t eflags = (uint32_t)r[FR_RFLAGS], cflags = 0x10000b;
    memcpy(c + SX_EFLAGS, &eflags, 4);
    memcpy(c + SX_FLAGS, &cflags, 4);
    __asm__ volatile("stmxcsr %0" : "=m"(*(uint32_t *)(c + SX_MXCSR)));
    /* the kernel itself never touches the vector registers, so they still hold the driver's */
    __asm__ volatile("movdqu %%xmm0, 0x00(%0); movdqu %%xmm1, 0x10(%0); movdqu %%xmm2, 0x20(%0);"
                     "movdqu %%xmm3, 0x30(%0); movdqu %%xmm4, 0x40(%0); movdqu %%xmm5, 0x50(%0);"
                     "movdqu %%xmm6, 0x60(%0); movdqu %%xmm7, 0x70(%0); movdqu %%xmm8, 0x80(%0);"
                     "movdqu %%xmm9, 0x90(%0); movdqu %%xmm10, 0xa0(%0); movdqu %%xmm11, 0xb0(%0);"
                     "movdqu %%xmm12, 0xc0(%0); movdqu %%xmm13, 0xd0(%0); movdqu %%xmm14, 0xe0(%0);"
                     "movdqu %%xmm15, 0xf0(%0)"
                     : : "r"(c + SX_XMM) : "memory");
    uint8_t *rec = st->rec;
    uint32_t code, n = 0;
    uint64_t info0 = 0, info1 = 0;
    switch (r[FR_VECTOR]) {
    case 0: code = 0xc0000094u; break; /* integer divide by zero */
    case 1: code = 0x80000004u; break; /* single step */
    case 3: code = 0x80000003u; pc--; sx_put(c, SX_RIP, pc); break; /* breakpoint: at the int3 */
    case 4: code = 0xc0000095u; break; /* integer overflow */
    case 5: code = 0xc000008cu; break; /* array bounds */
    case 6: code = 0xc000001du; break; /* illegal instruction */
    case 16: code = 0xc0000090u; break; /* x87: invalid operation */
    case 17: code = STATUS_DATATYPE_MISALIGNMENT; break;
    case 19: code = 0xc00002b5u; break; /* SSE */
    case 14:
        code = STATUS_ACCESS_VIOLATION, n = 2;
        info0 = (r[FR_ERROR] & 16) ? 8 : (r[FR_ERROR] & 2) ? 1 : 0;
        info1 = cr2;
        break;
    default: /* #GP, #SS and the rest: an address that cannot be reached */
        code = STATUS_ACCESS_VIOLATION, n = 2, info1 = ~0ull;
        break;
    }
    memcpy(rec, &code, 4);
    sx_put(rec, 0x10, pc);
    memcpy(rec + 0x18, &n, 4);
    sx_put(rec, 0x20, info0);
    sx_put(rec, 0x28, info1);
    seh_dispatch(st);
    seh_depth--;
    klog("ntk: no handler in the driver took exception %08x at %llx", code, (unsigned long long)pc);
    return false;
}

/* Raised exceptions, with the caller's registers captured by the stub. kind 0: arg is an EXCEPTION_RECORD;
   kind 1: arg is a status. */
MS __attribute__((used)) void ntk_seh_raise(uint64_t arg, uint8_t *ctx, uint32_t kind)
{
    struct seh_state *st = seh_begin(sx64(ctx, SX_RSP));
    if (!st)
        KeBugCheckEx(0x1e, kind ? (uint32_t)arg : su32((void *)(uintptr_t)arg), sx64(ctx, SX_RIP), 0, 0);
    memcpy(st->origin, ctx, SEH_CTX);
    if (kind == 0) {
        st->rec = (uint8_t *)(uintptr_t)arg; /* handlers see the driver's own record */
    } else {
        uint32_t code = (uint32_t)arg, flags = SEH_NONCONTINUABLE;
        memcpy(st->record, &code, 4);
        memcpy(st->record + 4, &flags, 4);
        sx_put(st->record, 0x10, sx64(ctx, SX_RIP));
    }
    if (!sx64(st->rec, 0x10))
        sx_put(st->rec, 0x10, sx64(ctx, SX_RIP));
    seh_dispatch(st);
    seh_depth--;
    KeBugCheckEx(0x1e, su32(st->rec), sx64(st->rec, 0x10), 0, 0);
}

/* What ProbeForRead and ProbeForWrite check: programs live below VMM_USER_END and, for 64-bit programs, above
   4 GiB up to MmUserProbeAddress; the host's own memory between them is not a program's. */
MS __attribute__((used)) uint32_t ntk_seh_probe(uint64_t p, uint64_t n, uint32_t align)
{
    if (!n)
        return 0;
    if (align > 1 && (p & (align - 1)))
        return STATUS_DATATYPE_MISALIGNMENT;
    uint64_t end = p + n;
    if (end < p || end > 0x7fffffff0000ull || (p < 0x100000000ull && end > VMM_USER_END))
        return STATUS_ACCESS_VIOLATION;
    return 0;
}

/* __C_specific_handler: the language handler C compilers name for functions with __try */
static MS uint32_t seh_c_handler(uint8_t *rec, uint64_t frame, uint8_t *ctx, uint8_t *dc)
{
    uint64_t base = sx64(dc, 8), pc = sx64(dc, 0) - base;
    const uint8_t *table = (const uint8_t *)(uintptr_t)sx64(dc, 56);
    uint32_t count = su32(table), flags = su32(rec + 4);
    uint32_t *index = (uint32_t *)(dc + 72);
    if (flags & (SEH_UNWINDING | SEH_EXIT_UNWIND)) {
        uint64_t target = sx64(dc, 32) - base;
        for (uint32_t i = *index; i < count; i++) {
            const uint8_t *s = table + 4 + i * 16;
            if (pc < su32(s) || pc >= su32(s + 4))
                continue;
            if ((flags & SEH_TARGET_UNWIND) && target >= su32(s) && target < su32(s + 4))
                break;
            if (su32(s + 12)) { /* an __except: the unwind ends at its block */
                if ((flags & SEH_TARGET_UNWIND) && target == su32(s + 12))
                    break;
                continue;
            }
            *index = i + 1;
            ((void(MS *)(uint64_t, uint64_t))(uintptr_t)(base + su32(s + 8)))(1, frame);
        }
        return 1;
    }
    for (uint32_t i = *index; i < count; i++) {
        const uint8_t *s = table + 4 + i * 16;
        if (pc < su32(s) || pc >= su32(s + 4) || !su32(s + 12))
            continue;
        int32_t verdict = 1;
        if (su32(s + 8) != 1) {
            void *pointers[2] = {rec, ctx};
            verdict = ((int32_t(MS *)(void *, uint64_t))(uintptr_t)(base + su32(s + 8)))(pointers, frame);
        }
        if (verdict < 0)
            return 0; /* ExceptionContinueExecution */
        if (verdict > 0)
            seh_unwind(frame, base + su32(s + 12), rec, su32(rec));
    }
    return 1; /* ExceptionContinueSearch */
}

static MS void seh_rtl_unwind_ex(uint64_t frame, uint64_t target_ip, uint8_t *rec, uint64_t value, void *ctx,
                                 void *history)
{
    (void)ctx, (void)history;
    seh_unwind(frame, target_ip, rec, value);
}

static MS void seh_rtl_unwind(uint64_t frame, uint64_t target_ip, uint8_t *rec, uint64_t value)
{
    seh_unwind(frame, target_ip, rec, value);
}

static MS void seh_rtl_restore(uint8_t *ctx, void *rec)
{
    (void)rec;
    seh_resume(ctx);
}

static MS const void *seh_lookup_entry(uint64_t pc, uint64_t *base, void *history)
{
    (void)history;
    const uint8_t *e = seh_entry(pc, base);
    return e;
}

static MS uint64_t seh_rtl_virtual_unwind(uint32_t type, uint64_t base, uint64_t pc, const uint8_t *entry,
                                          uint8_t *ctx, uint64_t *data, uint64_t *frame, void *pointers)
{
    (void)pointers;
    uint64_t d = 0, f = 0;
    uint64_t h = seh_virtual_unwind((int)type, base, pc, entry, ctx, &d, &f);
    if (data)
        *data = d;
    if (frame)
        *frame = f;
    return h;
}

static MS void *seh_pc_to_header(uint64_t pc, void **base)
{
    uint32_t size;
    uint8_t *img = seh_image(pc, &size);
    if (base)
        *base = img;
    return img;
}

static void seh_init(void)
{
    arch_set_kernel_fault_hook(seh_fault);
}

#define NTSEH_EXPORTS                                                                                               \
    A("memcpy", ntk_seh_memmove), A("memmove", ntk_seh_memmove), A("memset", ntk_seh_memset),                     \
    A("RtlCopyMemory", ntk_seh_memmove), A("RtlMoveMemory", ntk_seh_memmove),                                       \
    A("__C_specific_handler", seh_c_handler), A("RtlCaptureContext", ntk_seh_capture),                             \
    A("RtlRestoreContext", seh_rtl_restore), A("RtlUnwindEx", seh_rtl_unwind_ex), A("RtlUnwind", seh_rtl_unwind), \
    A("RtlLookupFunctionEntry", seh_lookup_entry), A("RtlVirtualUnwind", seh_rtl_virtual_unwind),                \
    A("RtlPcToFileHeader", seh_pc_to_header), A("RtlRaiseException", ntk_seh_raise_exception),                    \
    A("ExRaiseStatus", ntk_seh_raise_status), A("RtlRaiseStatus", ntk_seh_raise_status),                          \
    A("ExRaiseAccessViolation", ntk_seh_raise_access),                                                           \
    A("ExRaiseDatatypeMisalignment", ntk_seh_raise_misaligned), A("ProbeForRead", ntk_seh_probe_read),            \
    A("ProbeForWrite", ntk_seh_probe_write)
