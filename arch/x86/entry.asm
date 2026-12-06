; SynthOS kernel entry point, loaded at 1 MiB by stage2.

[bits 32]

section .entry
global _start
extern x86_main
extern kernel_sectors
extern __bss_start
extern __bss_end
extern pack_start

PACK_ADDR equ 0x400000

_start:
    jmp short begin
    align 8, db 0
    dd 0x4b4e5953
    dd kernel_sectors

begin:
    ; the UEFI loader puts the pack where the firmware had memory and says where (BOOT_PACK, pack_addr)
    cmp eax, 0x5359424f
    jne .own_pack
    test dword [ebx + 24], 0x40
    jz .own_pack
    mov ecx, [ebx + 172]
    mov [boot_pack], ecx
    jmp .moved
.own_pack:
    cmp dword [pack_start], 0x4b505953
    jne .no_pack
    mov ecx, [pack_start + 4]
    add ecx, 8
    lea esi, [pack_start + ecx - 1]
    lea edi, [PACK_ADDR + ecx - 1]
    std
    rep movsb
    jmp .moved
.no_pack:
    mov dword [PACK_ADDR], 0
.moved:
    cld
    mov esi, eax
    mov edi, __bss_start
    mov ecx, __bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb
    mov esp, stack_top
    push ebx
    push esi
    call x86_main
.hang:
    cli
    hlt
    jmp .hang

global boot_pack
align 4
boot_pack:
    dd PACK_ADDR

section .bss
align 16
stack_bottom:
    resb 65536
stack_top:

section .note.GNU-stack noalloc noexec nowrite progbits
