.code64
.section .rodata
.balign 8
.globl interrupt_vectors
interrupt_vectors:

# Every stub leaves vector and error code before the hardware IRETQ frame.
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
interrupt_entry:
    cld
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

    # Long mode aligns the hardware frame. All 22 slots together
    # preserve SysV stack alignment at the call site.
    movq %rsp, %rdi
    call interrupt_dispatch
    movq %rax, %rsp
    call release_retired_task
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
