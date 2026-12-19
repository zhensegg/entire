#ifndef X86_64_TASK_H
#define X86_64_TASK_H

#include "memory/paging.h"

// Stack layout shared with interrupts.asm, including the synthetic error slot.
struct interrupt_frame {
    uintptr_t r15, r14, r13, r12, r11, r10, r9, r8;
    uintptr_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uintptr_t vector, error, rip, cs, rflags, rsp, ss;
};
_Static_assert(sizeof(struct interrupt_frame) == 22 * 8, "Interrupt frame size");

extern char stack_top;
void interrupts_init(void);
void set_kernel_stack(uintptr_t top);
uintptr_t kernel_stack_top(void);
struct interrupt_frame* interrupt_dispatch(struct interrupt_frame* frame);
struct interrupt_frame* schedule(struct interrupt_frame* frame);

int tasking_init(void);
// On success, the task owns its private address space. NULL shares the kernel map.
int create_task(void (*entry)(void*), void* arg, pte_t* root);
void yield(void);
void sleep(unsigned int ms);
int task_tests(void);

#endif
