#include "abi/stack.h"

/* System V AMD64. Enter with RSP % 16 == 8. Six pushes and 520 bytes
 * leave a 16-byte aligned FXSAVE64 area. The return PC stays on the
 * suspended stack. FS belongs to the native thread, GS to the kernel.
 * The initial frame in runtime.c mirrors this exact layout.
 */
.text
.p2align 4
.globl st_switch
.hidden st_switch
.type st_switch,@function
st_switch:
    xorl %eax, %eax
    jmp .Lsave
/* Save the scheduler just as for a cooperative dispatch, but restore
 * all interrupted registers and flags, including RCX, R11 and DF. */
.globl st_resume
.hidden st_resume
.type st_resume,@function
st_resume:
    movl $1, %eax
.Lsave:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $520, %rsp
    fxsave64 (%rsp)
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    testl %eax, %eax
    jnz .Linterrupted
.Lrestore:
    fxrstor64 (%rsp)
    addq $520, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    cld
    ret
.Linterrupted:
    fxrstor64 SPRING_TICK_FX(%rsp)
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp
    iretq
.size st_resume, .-st_resume
.size st_switch, .-st_switch

/* Timer upcall, still at CPL 3. No calls, pushes or writes through the
 * interrupted RSP. The kernel already copied the integer frame to RDI. */
.globl st_tick
.hidden st_tick
.type st_tick,@function
st_tick:
    fxsave64 SPRING_TICK_FX(%rdi)
    movq SPRING_TICK_SP(%rdi), %rsp
    movl $1, %eax
    jmp .Lrestore
.size st_tick, .-st_tick
/* The initial RET leaves RSP aligned as at a call site. Enter C with
 * a real return slot, and trap if the non-returning trampoline returns. */
.globl st_enter
.hidden st_enter
.type st_enter,@function
st_enter:
    call *%r12
    ud2
.size st_enter, .-st_enter
.section .note.GNU-stack,"",@progbits
