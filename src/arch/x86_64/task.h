#ifndef X86_64_TASK_H
#define X86_64_TASK_H

#include "smp.h"
#include "kernel/quota.h"
#include "memory/paging.h"
#include "fs/fs.h"

// Stack layout shared with interrupts.S, including the synthetic error slot.
struct interrupt_frame {
    uintptr_t r15, r14, r13, r12, r11, r10, r9, r8;
    uintptr_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uintptr_t vector, error, rip, cs, rflags, rsp, ss;
};
_Static_assert(offsetof(struct interrupt_frame, cs) == 144, "SWAPGS frame offset");
_Static_assert(offsetof(struct interrupt_frame, rflags) == 152, "IRQ lock frame offset");
_Static_assert(sizeof(struct interrupt_frame) == 22 * 8, "Interrupt frame size");

#define EXEC_PATH_SIZE 256
#define EXEC_ARGS_SIZE 1024

struct image {
    pte_t* page_dir;
    struct fs_stat stat;
    uintptr_t heap, entry, stack, argc, argv;
};

int load_image(struct image* image, const char* path, const char* args, struct service_quota* quota);
int launch_process(const char* path, const char* args, int console);
int launch_service(const char* path, const char* args, struct service_quota* quota);
int wait_for_task(int pid);
void process_exit(int status) __attribute__((noreturn));
int syscall_dispatch(struct interrupt_frame* frame);

struct fx_state {
    uint16_t control;
    uint8_t reserved[22];
    uint32_t mxcsr;
    uint8_t registers[484];
} __attribute__((aligned(16)));

_Static_assert(sizeof(struct fx_state) == 512, "FXSAVE size");
_Static_assert(offsetof(struct fx_state, mxcsr) == 24, "MXCSR offset");

struct task {
    struct task *prev, *next, *disk_next;
    struct interrupt_frame* frame;
    uintptr_t stack_top;
    pte_t* page_dir;
    void (*entry)(void*);
    void* arg;
    enum { RUNNABLE, SLEEPING, WAITING, TIMED_WAIT, EXITED } state;
    unsigned int deadline;
    unsigned cpu, running, child_offset;
    struct service_quota* quota;
    struct process* process;
    _Atomic unsigned int signal;
    struct fs_context* files;
    unsigned int euid, egid;
    // A worker borrows its leader's page_dir until it switches away.
    struct native_thread *thread, *joining;
    uintptr_t fs_base;
    // Per-thread Ring 3 timer upcall. Never interpret a user-supplied
    // context as a privileged return frame.
    struct spring_tick {
        uintptr_t first, end, handler, slot;
    } tick;
    // At most three independent buffers today (replace_file). Fail
    // validation rather than retaining an untracked stack pointer.
    uintptr_t stack_pins[4];
    unsigned pin_count;
    int leader_wait;
    int fork_in_progress, foreground_child;
    unsigned int console_session;
    void* waiting_for_io;
    uint64_t uring_watch;
    struct fx_state fx;
};
_Static_assert(sizeof(struct task) <= PAGE_SIZE, "Task overlaps stack guard");

#define current_task (local_cpu()->current)
struct task* allocate_user_task(pte_t* root, struct service_quota* quota);
struct task* allocate_task(void (*entry)(void*), void* arg, pte_t* root);
void enqueue_task(struct task* task);
void discard_task(struct task* task);
void reset_fx(void);
void set_fs_base(uintptr_t base);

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
void sleep_on_io(void* object);
void sleep_on_io_until(void* object, unsigned deadline);
void wakeup_tasks_waiting_for_io(void* object);
void task_interrupt_console(void);
int task_console_can_read_for(const struct task* task);
int task_console_can_write_for(const struct task* task);
int task_console_can_read(void);
int task_console_can_write(void);
void release_task(struct task* task);
void release_retired_task(void);
void sleep(unsigned int ms);
int interrupt_tests(void);
int task_tests(void);
int shootdown_test(void);

#endif
