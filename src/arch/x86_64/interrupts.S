#include "entry.h"

.code64
.section .rodata
.balign 8
.globl interrupt_vectors
interrupt_vectors:

/* Every stub leaves vector and error code before the hardware IRETQ frame. */
.altmacro
.macro vector_stub number
    .quad vector_\number
    .pushsection .text
vector_\number:
    .if (\number != 8) && (\number < 10 || \number > 14) && (\number != 17) && (\number != 21) && (\number != 29) && (\number != 30)
        pushq $0
    .endif
    pushq $\number
    jmp interrupt_entry
    .popsection
.endm
.set n, 0
.rept 256
    vector_stub %n
    .set n, n + 1
.endr

.section .text
.macro save_registers
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
.endm

.macro restore_registers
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
.endm

interrupt_entry:
    cld
    save_registers
    movq %rsp, %rdi
    call interrupt_dispatch
    movq %rax, %rsp
    call release_retired_task
.Liret:
    restore_registers
    addq $16, %rsp
    iretq

/* SYSCALL leaves RSP untouched. FMASK disables interrupts and single-step
 * before entry. This scratch slot belongs to the single CPU, like its TSS.
 * Consume it before enabling preemption. NMI, #MC and #DF use IST stacks. */
.bss
.balign 8
.Luser_rsp:
    .quad 0

.text
.balign 16
.globl syscall_entry
syscall_entry:
    movq %rsp, .Luser_rsp(%rip)
    movq x86_tss+TSS_RSP0(%rip), %rsp
    pushq $USER_SS
    pushq .Luser_rsp(%rip)
    pushq %r11
    pushq $USER_CS
    pushq %rcx
    pushq $0
    pushq $SYSCALL_VECTOR
    save_registers

    /* Same 22 slots as an interrupt, with a 16-byte aligned call site.
     * A fork child resumes via .Liret on its own stack. */
    movq %rsp, %rdi
    call syscall_dispatch
    testl %eax, %eax
    jz .Liret
    restore_registers
    /* RCX and R11 match the checked RIP and RFLAGS. No stack access
     * is permitted once the user stack pointer has been restored. */
    movq 40(%rsp), %rsp
    sysretq
