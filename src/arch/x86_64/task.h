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

#define USER_CS 0x2b
#define USER_SS 0x33
#define EXEC_PATH_SIZE 256
#define EXEC_ARGS_SIZE 1024

struct image {
    pte_t* root;
    uintptr_t heap, entry, stack, argc, argv;
};

int load_image(struct image* image, const char* path, const char* args);
int launch_process(const char* path, const char* args);
int wait_for_task(int pid);
void process_exit(int status) __attribute__((noreturn));
void syscall_dispatch(struct interrupt_frame* frame);

struct fx_state {
    uint16_t control;
    uint8_t reserved[22];
    uint32_t mxcsr;
    uint8_t registers[484];
} __attribute__((aligned(16)));

_Static_assert(sizeof(struct fx_state) == 512, "FXSAVE size");
_Static_assert(offsetof(struct fx_state, mxcsr) == 24, "MXCSR offset");

struct task {
    struct task *prev, *next;
    struct interrupt_frame* frame;
    uintptr_t stack_top;
    pte_t* root;
    void (*entry)(void*);
    void* arg;
    enum { RUNNABLE, SLEEPING, WAITING, EXITED } state;
    unsigned int deadline;
    struct process *process, *waiting;
    volatile unsigned int signal;
    struct fx_state fx;
};
_Static_assert(sizeof(struct task) <= PAGE_SIZE, "Task overlaps stack guard");

extern struct task* current_task;
struct task* allocate_task(void (*entry)(void*), void* arg, pte_t* root);
void enqueue_task(struct task* task);
void discard_task(struct task* task);
void reset_fx(void);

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
