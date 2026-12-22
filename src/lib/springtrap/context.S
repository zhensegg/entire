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
.size st_switch, .-st_switch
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
