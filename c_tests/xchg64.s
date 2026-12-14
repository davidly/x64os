/* xchg64.s -- x86-64 Linux GAS regression test for the one-byte XCHG/NOP opcodes
 *
 * 90 is NOP (and F3 90 is PAUSE) only without REX.B. With REX.B it is
 * XCHG r8, rAX, so 41 90, 49 90, and 66 41 90 must swap. The other 91-97
 * forms are checked with REX.B and with the 66 operand-size prefix too.
 * Instructions are emitted as raw bytes so the assembler can't pick an
 * equivalent encoding.
 *
 * A successful run prints "xchg64 success" and exits with status 0. A failure
 * exits with the test number.
 */

        .section .text
        .code64
        .globl _start

        .set SYS_write, 1
        .set SYS_exit,  60

.macro FAIL code
        mov     $SYS_exit, %rax
        mov     $\code, %rdi
        syscall
.endm

.macro ASSERT_EQ64 reg, imm64, code
        movabs  $\imm64, %r11
        cmpq    %r11, \reg
        je      1f
        FAIL    \code
1:
.endm

.macro LOAD_RAX_R8
        movabs  $0x1111111122223333, %rax
        movabs  $0x4444444455556666, %r8
.endm

_start:
        /* 90: nop. rax and r8 are unchanged, and rax isn't zero-extended */
        LOAD_RAX_R8
        .byte   0x90
        ASSERT_EQ64 %rax, 0x1111111122223333, 1
        ASSERT_EQ64 %r8,  0x4444444455556666, 2

        /* f3 90: pause */
        LOAD_RAX_R8
        .byte   0xf3, 0x90
        ASSERT_EQ64 %rax, 0x1111111122223333, 3
        ASSERT_EQ64 %r8,  0x4444444455556666, 4

        /* 48 90: REX.W without REX.B is still nop */
        LOAD_RAX_R8
        .byte   0x48, 0x90
        ASSERT_EQ64 %rax, 0x1111111122223333, 5
        ASSERT_EQ64 %r8,  0x4444444455556666, 6

        /* 49 90: xchg r8, rax */
        LOAD_RAX_R8
        .byte   0x49, 0x90
        ASSERT_EQ64 %rax, 0x4444444455556666, 7
        ASSERT_EQ64 %r8,  0x1111111122223333, 8

        /* 41 90: xchg r8d, eax zero-extends both */
        LOAD_RAX_R8
        .byte   0x41, 0x90
        ASSERT_EQ64 %rax, 0x0000000055556666, 9
        ASSERT_EQ64 %r8,  0x0000000022223333, 10

        /* 66 41 90: xchg r8w, ax leaves the upper bits alone */
        LOAD_RAX_R8
        .byte   0x66, 0x41, 0x90
        ASSERT_EQ64 %rax, 0x1111111122226666, 11
        ASSERT_EQ64 %r8,  0x4444444455553333, 12

        /* 66 41 91: xchg r9w, ax */
        movabs  $0x1111111122223333, %rax
        movabs  $0x7777777788889999, %r9
        .byte   0x66, 0x41, 0x91
        ASSERT_EQ64 %rax, 0x1111111122229999, 13
        ASSERT_EQ64 %r9,  0x7777777788883333, 14

        /* 66 93: xchg bx, ax */
        movabs  $0x1111111122223333, %rax
        movabs  $0x5555555566667777, %rbx
        .byte   0x66, 0x93
        ASSERT_EQ64 %rax, 0x1111111122227777, 15
        ASSERT_EQ64 %rbx, 0x5555555566663333, 16

        /* 4f 97: xchg r15, rax */
        movabs  $0x1111111122223333, %rax
        movabs  $0x0123456789abcdef, %r15
        .byte   0x4f, 0x97
        ASSERT_EQ64 %rax, 0x0123456789abcdef, 17
        ASSERT_EQ64 %r15, 0x1111111122223333, 18

        /* 87 /r with a register: xchg rcx, rdx (the ModRM form must still work) */
        movabs  $0x0102030405060708, %rcx
        movabs  $0x1112131415161718, %rdx
        xchg    %rcx, %rdx
        ASSERT_EQ64 %rcx, 0x1112131415161718, 19
        ASSERT_EQ64 %rdx, 0x0102030405060708, 20

        mov     $SYS_write, %rax
        mov     $1, %rdi
        lea     success_msg(%rip), %rsi
        mov     $success_len, %rdx
        syscall

        mov     $SYS_exit, %rax
        xor     %rdi, %rdi
        syscall

        .section .rodata
success_msg:
        .ascii  "xchg64 success\n"
success_len = . - success_msg
