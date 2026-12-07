/* zext64.s -- amd64 Linux GAS tests that 32-bit register writes zero-extend
 *
 * In 64-bit mode every write to a 32-bit general register clears bits 32..63 of the
 * full register, even when the operation leaves the low 32 bits unchanged (a zero
 * shift count, a cmov whose condition is false). 16-bit writes preserve bits 16..63.
 * rep string instructions with a 32-bit address size count with ecx, not rcx.
 * Each case starts with nonzero upper halves and checks the whole 64-bit register.
 * Expected values were verified on real x86-64 hardware.
 *
 * Build:
 *   gcc -static -nostdlib zext64.s -o zext64.elf
 *
 * Run:
 *   ./zext64.elf ; echo $?      (prints "success" and exits 0; else exits with the case number)
 */

.intel_syntax noprefix
.global _start

.section .text

.set SYS_write, 1
.set SYS_exit,  60

.macro FAIL code
    mov eax, SYS_exit
    mov edi, \code
    syscall
.endm

/* rax and rdx start with distinct values in both halves */
.macro SETUP
    movabs rax, 0x123456789abcdef0
    movabs rdx, 0xfedcba9876543210
.endm

.macro ASSERT_EQ64 reg, imm, code
    movabs r11, \imm
    cmp \reg, r11
    je 1f
    FAIL \code
1:
.endm

.macro ASSERT_EQREG reg, expected, code
    cmp \reg, \expected
    je 1f
    FAIL \code
1:
.endm

_start:
    /* 1-4: unary read-modify-write */
    SETUP
    not eax
    ASSERT_EQ64 rax, 0x000000006543210f, 1
    SETUP
    neg eax
    ASSERT_EQ64 rax, 0x0000000065432110, 2
    SETUP
    inc eax
    ASSERT_EQ64 rax, 0x000000009abcdef1, 3
    SETUP
    dec eax
    ASSERT_EQ64 rax, 0x000000009abcdeef, 4

    /* 5-10: bit test and modify, immediate and register bit numbers */
    SETUP
    bts eax, 3
    ASSERT_EQ64 rax, 0x000000009abcdef8, 5
    SETUP
    btr eax, 4
    ASSERT_EQ64 rax, 0x000000009abcdee0, 6
    SETUP
    btc eax, 5
    ASSERT_EQ64 rax, 0x000000009abcded0, 7
    SETUP
    mov ecx, 3
    bts eax, ecx
    ASSERT_EQ64 rax, 0x000000009abcdef8, 8
    SETUP
    mov ecx, 4
    btr eax, ecx
    ASSERT_EQ64 rax, 0x000000009abcdee0, 9
    SETUP
    mov ecx, 5
    btc eax, ecx
    ASSERT_EQ64 rax, 0x000000009abcded0, 10

    /* 11-16: double-precision shifts, including a zero count */
    SETUP
    shld eax, edx, 4
    ASSERT_EQ64 rax, 0x00000000abcdef07, 11
    SETUP
    shrd eax, edx, 4
    ASSERT_EQ64 rax, 0x0000000009abcdef, 12
    SETUP
    mov ecx, 4
    shld eax, edx, cl
    ASSERT_EQ64 rax, 0x00000000abcdef07, 13
    SETUP
    mov ecx, 4
    shrd eax, edx, cl
    ASSERT_EQ64 rax, 0x0000000009abcdef, 14
    SETUP
    xor ecx, ecx
    shld eax, edx, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 15
    SETUP
    mov ecx, 32                      /* masked to 0 for 32-bit operands */
    shrd eax, edx, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 16

    /* 17-18: xadd writes both registers */
    SETUP
    xadd eax, edx
    ASSERT_EQ64 rax, 0x0000000011111100, 17
    ASSERT_EQ64 rdx, 0x000000009abcdef0, 18

    /* 19: mov r32, Sreg zero-extends (the selector value itself is OS dependent) */
    SETUP
    mov eax, ds
    shr rax, 32
    ASSERT_EQ64 rax, 0, 19

    /* 20-24: cmov. 32-bit always zero-extends; 16-bit preserves bits 16..63 */
    SETUP
    xor ecx, ecx                     /* ZF = 1 */
    cmove eax, edx
    ASSERT_EQ64 rax, 0x0000000076543210, 20
    SETUP
    mov ecx, 1
    test ecx, ecx                    /* ZF = 0 */
    cmove eax, edx
    ASSERT_EQ64 rax, 0x000000009abcdef0, 21
    SETUP
    xor ecx, ecx
    cmove ax, dx
    ASSERT_EQ64 rax, 0x123456789abc3210, 22
    SETUP
    mov ecx, 1
    test ecx, ecx
    cmove ax, dx
    ASSERT_EQ64 rax, 0x123456789abcdef0, 23
    SETUP
    mov ecx, 1
    test ecx, ecx
    cmove rax, rdx
    ASSERT_EQ64 rax, 0x123456789abcdef0, 24

    /* 25-31: shifts and rotates by a zero count in cl */
    SETUP
    xor ecx, ecx
    shl eax, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 25
    SETUP
    xor ecx, ecx
    shr eax, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 26
    SETUP
    xor ecx, ecx
    sar eax, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 27
    SETUP
    xor ecx, ecx
    rol eax, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 28
    SETUP
    xor ecx, ecx
    ror eax, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 29
    SETUP
    xor ecx, ecx
    rcl eax, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 30
    SETUP
    xor ecx, ecx
    rcr eax, cl
    ASSERT_EQ64 rax, 0x000000009abcdef0, 31

    /* 32: lodsd zero-extends rax */
    SETUP
    lea rsi, [rip + mem32]
    cld
    lodsd
    ASSERT_EQ64 rax, 0x0000000011223344, 32

    /* 33-41: string instructions with a 32-bit address size use esi/edi and
       zero-extend rsi/rdi. The data is below 4GB; the upper halves are garbage. */
    lea rbx, [rip + mem32]
    movabs r12, 0x5a5a5a5a00000000
    SETUP
    mov rsi, rbx
    or rsi, r12
    addr32 lodsd
    ASSERT_EQ64 rax, 0x0000000011223344, 33
    lea r13, [rbx + 4]
    ASSERT_EQREG rsi, r13, 34

    lea rbx, [rip + scratch32]
    SETUP
    mov rdi, rbx
    or rdi, r12
    addr32 stosd
    lea r13, [rbx + 4]
    ASSERT_EQREG rdi, r13, 35
    mov eax, dword ptr [rbx]
    ASSERT_EQ64 rax, 0x000000009abcdef0, 36

    lea rsi, [rip + mem32]
    lea rdi, [rip + scratch32]
    mov r14, rsi
    mov r15, rdi
    or rsi, r12
    or rdi, r12
    addr32 movsd
    lea r13, [r14 + 4]
    ASSERT_EQREG rsi, r13, 37
    lea r13, [r15 + 4]
    ASSERT_EQREG rdi, r13, 38

    lea rsi, [rip + mem32]
    lea rdi, [rip + mem32]
    mov r14, rsi
    or rsi, r12
    or rdi, r12
    addr32 cmpsd
    lea r13, [r14 + 4]
    ASSERT_EQREG rsi, r13, 39
    ASSERT_EQREG rdi, r13, 40

    lea rdi, [rip + mem32]
    mov r14, rdi
    or rdi, r12
    mov eax, 0x11223344
    addr32 scasd
    lea r13, [r14 + 4]
    ASSERT_EQREG rdi, r13, 41

    /* 42: loop with a 32-bit address size counts down ecx and zero-extends rcx */
    movabs rcx, 0xffffffff00000003
    xor ebx, ebx
2:
    inc ebx
    addr32 loop 2b
    ASSERT_EQ64 rcx, 0, 42
    ASSERT_EQ64 rbx, 3, 43

    /* 44-45: a failed cmpxchg8b loads edx:eax, zero-extending both */
    SETUP
    xor ebx, ebx
    xor ecx, ecx
    lea rdi, [rip + mem32]
    cmpxchg8b qword ptr [rdi + 8]
    ASSERT_EQ64 rax, 0x0000000099aabbcc, 44
    ASSERT_EQ64 rdx, 0x00000000ddeeff00, 45

    /* 46-68: rep string instructions with a 32-bit address size count with ecx, not rcx,
       and zero-extend rcx and the index registers they use, even for a zero count.
       r12 holds garbage for the upper halves. */
    cld
    lea r14, [rip + rsrc]
    lea r15, [rip + rdst]

    movabs rcx, 0xffffffff00000003        /* 3 iterations, not 2^64 - 2^32 + 3 */
    mov rsi, r14
    or rsi, r12
    mov rdi, r15
    or rdi, r12
    addr32 rep movsd
    ASSERT_EQ64 rcx, 0, 46
    lea r13, [r14 + 12]
    ASSERT_EQREG rsi, r13, 47
    lea r13, [r15 + 12]
    ASSERT_EQREG rdi, r13, 48
    mov eax, dword ptr [r15 + 8]
    ASSERT_EQ64 rax, 3, 49
    mov eax, dword ptr [r15 + 12]         /* the fourth element is untouched */
    ASSERT_EQ64 rax, 0, 50

    movabs rcx, 0xffffffff00000000        /* zero count: no iterations, still zero-extended */
    mov rsi, r14
    or rsi, r12
    mov rdi, r15
    or rdi, r12
    addr32 rep movsd
    ASSERT_EQ64 rcx, 0, 51
    ASSERT_EQREG rsi, r14, 52
    ASSERT_EQREG rdi, r15, 53

    SETUP                                 /* stosd uses rdi only; rsi keeps its garbage */
    movabs rcx, 0xffffffff00000002
    mov rsi, r12
    mov rdi, r15
    or rdi, r12
    addr32 rep stosd
    ASSERT_EQ64 rcx, 0, 54
    lea r13, [r15 + 8]
    ASSERT_EQREG rdi, r13, 55
    ASSERT_EQREG rsi, r12, 56
    mov eax, dword ptr [r15 + 4]
    ASSERT_EQ64 rax, 0x9abcdef0, 57

    SETUP
    movabs rcx, 0xffffffff00000002
    mov rsi, r14
    or rsi, r12
    addr32 rep lodsd
    ASSERT_EQ64 rcx, 0, 58
    ASSERT_EQ64 rax, 2, 59
    lea r13, [r14 + 8]
    ASSERT_EQREG rsi, r13, 60

    movabs rcx, 0xffffffff00000005        /* stops after the mismatch at element 2 */
    lea rdi, [rip + rsame]
    mov rbx, rdi
    or rdi, r12
    mov rsi, r14
    or rsi, r12
    addr32 repe cmpsd
    ASSERT_EQ64 rcx, 2, 61
    lea r13, [r14 + 12]
    ASSERT_EQREG rsi, r13, 62
    lea r13, [rbx + 12]
    ASSERT_EQREG rdi, r13, 63

    movabs rcx, 0xffffffff00000006        /* finds 3 at element 2 */
    mov eax, 3
    mov rdi, r14
    or rdi, r12
    addr32 repne scasd
    ASSERT_EQ64 rcx, 3, 64
    lea r13, [r14 + 12]
    ASSERT_EQREG rdi, r13, 65

    mov ecx, 3                            /* control: a 64-bit rep counts with rcx */
    mov rsi, r14
    mov rdi, r15
    rep movsd
    ASSERT_EQ64 rcx, 0, 66
    lea r13, [r14 + 12]
    ASSERT_EQREG rsi, r13, 67
    lea r13, [r15 + 12]
    ASSERT_EQREG rdi, r13, 68

    /* success */
    mov eax, SYS_write
    mov edi, 1
    lea rsi, [rip + success_msg]
    mov edx, 8
    syscall

    mov eax, SYS_exit
    xor edi, edi
    syscall


.section .data
.align 8
mem32:
    .long 0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00

.align 8
scratch32:
    .long 0, 0, 0, 0

.align 8
rsrc:
    .long 1, 2, 3, 4, 5, 6, 7, 8

.align 8
rsame:
    .long 1, 2, 9, 4, 5, 6, 7, 8

.align 8
rdst:
    .long 0, 0, 0, 0, 0, 0, 0, 0

.section .rodata
success_msg:
    .ascii "success\n"
