/* programs/common/crt0.S — стандартная точка входа статического ELF64.
 *
 * Ядро кладёт на стек стандартный SysV-блок:
 *   argc, argv[0..], NULL, envp NULL, auxv {AT_VITA_VGA, offset}, {AT_NULL,0}
 * (см. paging::setup_user_stack). crt0 разбирает auxv, вызывает `_start` с
 * привычными регистровыми аргументами (argc, argv, vga_offset), а после её
 * возврата вызывает syscall exit с сохранёнными кодом/позицией курсора.
 */
.section .text._vstart, "ax", @progbits
.global _vstart
.type _vstart, @function
_vstart:
    xor %rbp, %rbp
    mov (%rsp), %rdi            /* argc */
    lea 8(%rsp), %rsi           /* argv */
    xor %edx, %edx              /* vga_offset = 0 по умолчанию */
    /* auxv = argv + 8 * (argc + 2): argv..NULL, envp NULL, затем auxv. */
    mov %rdi, %rcx
    add $2, %rcx
    shl $3, %rcx
    lea (%rsi,%rcx), %r8
1:
    mov (%r8), %rax
    test %rax, %rax
    jz 2f
    cmp $0x56544101, %rax       /* AT_VITA_VGA */
    jne 3f
    mov 8(%r8), %rdx
    jmp 2f
3:
    add $16, %r8
    jmp 1b
2:
    call _start
    /* exit(code, row, col): rax=4, rdi=code, rsi=row, rdx=col. */
    mov vita_exit_code(%rip), %edi
    mov vita_exit_row(%rip), %esi
    mov vita_exit_col(%rip), %edx
    mov $4, %eax
    syscall
4:
    hlt
    jmp 4b

.section .data
.global vita_exit_row
.global vita_exit_col
.global vita_exit_code
.type vita_exit_row, @object
.type vita_exit_col, @object
.type vita_exit_code, @object
vita_exit_row:
    .long -1
vita_exit_col:
    .long 0
vita_exit_code:
    .long 0
