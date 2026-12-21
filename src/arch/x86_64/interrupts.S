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
    testb $3, 144(%rsp)             /* saved CS */
    jz 1f
    swapgs
1:
    movq %rsp, %rdi
    call interrupt_dispatch
    /* A mailbox-only IPI acquired no scheduler lock. */
    testq %rax, %rax
    jz .Liret
    movq %rax, %rsp
    call release_retired_task
    /* Release only on the new stack, and only for an IF-enabled frame.
     * An interrupted critical section resumes owning the lock. */
    testq $0x200, 152(%rsp)
    jz .Liret
    call irq_unlock
.Liret:
    testb $3, 144(%rsp)
    jz 1f
    swapgs
1:
    restore_registers
    addq $16, %rsp
    iretq

/* FMASK clears IF before SWAPGS. Each CPU owns its syscall scratch
 * and kernel stack pointer. NMI, #MC and #DF use dedicated IST stacks. */
.balign 16
.globl syscall_entry
syscall_entry:
    swapgs
    movq %rsp, %gs:CPU_USER_RSP
    movq %gs:CPU_STACK, %rsp
    pushq $USER_SS
    pushq %gs:CPU_USER_RSP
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
    swapgs
    movq 40(%rsp), %rsp
    sysretq
