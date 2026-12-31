; src/boot.asm — Multiboot2 header and 32→64-bit trampoline
; Assembled with: nasm -f elf64 src/boot.asm -o $OUT/boot.o
;
; The kernel is linked at the high-half VMA (0xFFFF800000000000 + phys) but
; loaded at physical ~4 MiB by GRUB. This trampoline stays identity-mapped at
; 2 MiB, builds the page tables (first 1 GiB of physical memory mapped both
; identity and in the high-half window with plain 2 MiB pages), switches to
; long mode and jumps into the high-half kernel via an absolute indirect call.

global _start
extern kernel_main

; ─── Multiboot2 header ───────────────────────────────────────────────────────
section .multiboot_header progbits alloc noexec nowrite align=8

mb_header_start:
    dd 0xE85250D6                       ; magic
    dd 0                                ; architecture (i386)
    dd mb_header_end - mb_header_start  ; header length
    dd 0x100000000 - (0xE85250D6 + 0 + (mb_header_end - mb_header_start)) ; checksum

    ; Information request tag: request memory map + basic meminfo.
    ; Тег 8 (framebuffer) в запрос НЕ добавлять: GRUB 2.16 отвечает
    ; "unsupported tag: 0x8" и отказывается грузить ядро. Режим и кадровый
    ; буфер приходят через header-тег типа 5 ниже.
    align 8
    dw 1                                ; type: information request
    dw 0                                ; flags
    dd info_req_end - info_req_start    ; size
info_req_start:
    dd 4                                ; request basic memory info
    dd 6                                ; request memory map
info_req_end:

    ; Framebuffer request tag (type 5): без него GRUB оставляет ядру только
    ; EGA-текст (80x25), даже если его собственное меню в графике. С нулевыми
    ; width/height/depth GRUB сам подбирает режим (в т.ч. по EDID монитора).
    align 8
    dw 5                                ; type: framebuffer
    dw 0                                ; flags
    dd 20                               ; size
    dd 0                                ; preferred width  (0 = любой)
    dd 0                                ; preferred height (0 = любой)
    dd 0                                ; preferred depth  (0 = любой)

    ; End tag
    align 8
    dw 0                                ; type: end
    dw 0                                ; flags
    dd 8                                ; size
mb_header_end:

; ─── 32-bit entry point ──────────────────────────────────────────────────────
section .boot.text progbits alloc exec nowrite

bits 32
_start:
    mov [saved_mb_info], ebx
    mov [saved_magic], eax

    ; ── Page tables ──────────────────────────────────────────────────────────
    ; One page directory of 512 x 2 MiB pages covers phys 0..1 GiB. It is used
    ; for both pml4[0] (identity: boot code, VGA buffer, multiboot info) and
    ; pml4[256] (high-half window at 0xFFFF800000000000). 2 MiB pages work on
    ; every x86-64 CPU; putting PS=1 directly in a PDPT entry would rely on
    ; 1 GiB pages, which older/cheap CPUs don't have.
    mov eax, pdp_table
    or  eax, 0x3
    mov [pml4_table], eax
    mov [pml4_table + 256*8], eax

    mov eax, pd_table
    or  eax, 0x3
    mov [pdp_table], eax

    mov edi, pd_table
    xor eax, eax
    mov ecx, 512
.fill_pd:
    mov [edi], eax
    or  dword [edi], 0x83
    add eax, 0x200000
    add edi, 8
    dec ecx
    jnz .fill_pd

    ; ── Long-mode setup ──────────────────────────────────────────────────────
    mov eax, pml4_table
    mov cr3, eax

    mov eax, cr4
    or  eax, 1 << 5
    mov cr4, eax

    mov ecx, 0xC0000080
    rdmsr
    or  eax, 1 << 8
    wrmsr

    mov eax, cr0
    or  eax, 1 << 31
    mov cr0, eax

    lgdt [gdt_ptr]
    push dword gdt.code64 - gdt_start
    push dword _start64
    retf

; ─── 64-bit code ─────────────────────────────────────────────────────────────
bits 64
_start64:
    mov ax, gdt.data - gdt_start
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    mov rsp, stack_top

    mov rdi, [rel saved_magic]
    mov rsi, [rel saved_mb_info]
    ; GRUB may place multiboot info above the 4 MiB low identity window; the
    ; kernel reads it through the high-half mapping instead.
    movabs rax, 0xFFFF800000000000
    add rsi, rax
    and rsp, ~15

    ; The kernel lives at 0xFFFF800000000000+ — jump there with an absolute
    ; indirect call (a rel32 direct call would overflow from this low VMA).
    movabs rax, kernel_main
    call rax

.hang:
    cli
    hlt
    jmp .hang

; ─── Page tables (4 KiB-aligned) ──────────────────────────────────────────────
section .boot.data progbits alloc write noexec align=4096

pml4_table:       times 512 dq 0
pdp_table:        times 512 dq 0
pd_table:         times 512 dq 0

; ─── Global Descriptor Table ─────────────────────────────────────────────────
align 16
gdt_start:
    dq 0
gdt.code32:
    dw 0xFFFF, 0
    db 0, 0x9A, 0xCF, 0
gdt.code64:
    dw 0, 0
    db 0, 0x9A, 0x20, 0
gdt.data:
    dw 0xFFFF, 0
    db 0, 0x92, 0xCF, 0
gdt_end:

align 8
gdt_ptr:
    dw gdt_end - gdt_start - 1
    dq gdt_start

; ─── Saved boot info ─────────────────────────────────────────────────────────
align 8
saved_mb_info:  dq 0
saved_magic:    dq 0

; ─── Stack ───────────────────────────────────────────────────────────────────
section .boot.bss nobits alloc write noexec align=16

stack_bottom:
    ; 64 КиБ: слои ФС вкладывают кадры с 4КБ-буферами (dir->file->bcache).
    resb 65536
stack_top:
