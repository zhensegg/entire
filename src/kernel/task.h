#ifndef TASK_H
#define TASK_H

#ifdef __x86_64__
#include "../arch/x86_64/task.h"
#else

#include "kernel.h"
#include "../memory/memory.h"
#include "../memory/paging.h"
#include "gdt.h"
#include "../fs/fs.h"

typedef enum {
    TASK_RUNNING,
    TASK_READY,
    TASK_SLEEPING,
    TASK_DEAD,
    TASK_ZOMBIE
} task_state_t;

// Two pages: one page was easily overflowed by kernel code with local
// buffers (deep syscall paths, formatting, fs scratch).
#define KERNEL_STACK_PAGES 2
#define KERNEL_STACK_SIZE (KERNEL_STACK_PAGES * 4096)

#define FPU_STATE_SIZE 512
#define FPU_STATE_ALIGN 16

struct fd_node;

struct task {
    unsigned int id;
    unsigned int ppid;      // Parent pid; zombies are reaped by this parent.
    unsigned int esp;
    unsigned int kernel_stack;
    unsigned int* page_dir;
    task_state_t state;
    unsigned int sleep_ticks;
    unsigned int waiting_for_pid;
    void* waiting_for_io;
    struct task* next;
    struct task* znext; // Separate chain link for TASK_ZOMBIE: reusing ->next
                        // would break the scheduler's ring-successor invariant.
    struct fd_node* fd_root;
    unsigned int* socket_fds;
    unsigned int socket_capacity;
    char cwd[FS_PATH_MAX];
    unsigned int pending_signals;
    int fork_in_progress; // Defer termination and asynchronous writes during the clone.
    int foreground_child;
    unsigned int console_session;
    unsigned int heap_start;
    unsigned int heap_end;
    char name[32];
    unsigned int uid;
    unsigned int euid;
    unsigned int gid;
    unsigned int egid;
    unsigned int umask;
    int exit_status;        // Valid while in TASK_ZOMBIE.
    // The heap aligns to 4 bytes. Leave room to align the FXSAVE area.
    unsigned char fpu_storage[FPU_STATE_SIZE + FPU_STATE_ALIGN - 1];
};

extern struct task* current_task;

void tasking_init(void);
struct task* create_task(void (*entry_point)(void));
struct task* create_process(unsigned int* page_dir, unsigned int entry_point, unsigned int stack_top, unsigned int heap_start);
int wait_for_task(unsigned int pid);
void destroy_current_process(int status) __attribute__((noreturn));
void sleep(unsigned int ms);
void sleep_on_io(void* io_obj);
void wakeup_tasks_waiting_for_io(void* io_obj);
void yield(void);
int task_kill(unsigned int pid, int signal);
int task_get_processes(void* buf, int max_count);
struct registers;
int task_fork(const struct registers* regs, int foreground);
void task_reset_fpu(void);
void task_set_console_root(unsigned int pid);
void task_interrupt_console(void);
int task_console_can_read(void);
int task_console_can_write(void);
struct task* task_get_by_id(unsigned int pid);

unsigned int timer_handler(unsigned int esp);

#endif

static inline int task_interrupted(void) {
#ifdef __x86_64__
    return current_task->signal != 0;
#else
    return current_task->pending_signals != 0;
#endif
}
#endif
