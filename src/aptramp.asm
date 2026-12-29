; src/aptramp.asm — real-mode -> long-mode trampoline для secondary CPU.
;
; Копируется BSP в физическую страницу 0x6000 перед INIT-SIPI-SIPI. AP
; стартует с CS=0x6000, IP=0, поэтому первым делом делаем дальний прыжок
; в сегмент 0, чтобы метки (org 0x6000) совпали с физическими адресами.
;
; Данные для конкретного AP лежат по физическому адресу 0x6800:
;   +0x00 u64 cr3
;   +0x08 u64 stack_top (виртуальный адрес высокого полупространства)
;   +0x10 u64 entry (виртуальный адрес ap_main)
;   +0x18 u64 gs_base (указатель на PerCpu)
;   +0x20 u64 cr0 BSP
;   +0x28 u64 cr4 BSP
;   +0x30 u64 cpu_id
;
; Код должен поместиться до 0x800 байт; GDT лежит в этой же странице.

bits 16
org 0x6000

ap_entry:
    jmp 0x0000:ap_start

ap_start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x6F00
    lgdt [gdt_desc]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm32

bits 32
pm32:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov eax, [0x6828]
    or eax, 1 << 5
    mov cr4, eax
    mov ecx, 0xC0000080
    rdmsr
    or eax, 1 << 8
    wrmsr
    mov eax, [0x6800]
    mov cr3, eax
    mov eax, [0x6820]
    or eax, 0x80000001
    mov cr0, eax
    jmp 0x10:lm64

bits 64
lm64:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rsp, [0x6808]
    mov rax, [0x6818]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000101
    wrmsr
    mov rdi, [0x6830]
    mov rax, [0x6810]
    jmp rax

hang:
    cli
    hlt
    jmp hang

align 8
gdt_start:
    dq 0
    ; 0x08: 32-битный code (flat)
    dw 0xFFFF, 0
    db 0, 0x9A, 0xCF, 0
    ; 0x10: 64-битный code
    dw 0, 0
    db 0, 0x9A, 0x20, 0
    ; 0x18: 32/64-битный data (flat)
    dw 0xFFFF, 0
    db 0, 0x92, 0xCF, 0
gdt_end:
gdt_desc:
    dw gdt_end - gdt_start - 1
    dd gdt_start

; Область патча начинается ровно с физического 0x6800.
times 0x800-($-$$) db 0
    dq 0    ; +0x00 cr3
    dq 0    ; +0x08 stack_top
    dq 0    ; +0x10 entry
    dq 0    ; +0x18 gs_base
    dq 0    ; +0x20 cr0
    dq 0    ; +0x28 cr4
    dq 0    ; +0x30 cpu_id
