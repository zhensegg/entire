#ifndef X86_64_PROCESS_H
#define X86_64_PROCESS_H

#include "task.h"
#include "lib/process.h"

struct process {
    struct process* next;
    // The leader stays alive until the last worker has switched away.
    struct task *task, *parent, *waiter;
    struct fs_context files;
    struct native_thread* threads;
    struct stack_range** stacks;
    unsigned stack_count;
    unsigned next_tid, live_workers, stack_slots;
    int exiting, heap_busy, headless;
    int pid, status;
    uintptr_t heap_start;
    _Atomic uintptr_t heap_end;
    unsigned int uid, gid;
    char name[32];
};

int thread_create_native(uintptr_t entry, uintptr_t fn, uintptr_t arg);
void thread_exit_native(int status) __attribute__((noreturn));
uintptr_t thread_join_native(int tid);
int thread_id(void);
int stack_in_use(struct process* p, uintptr_t bottom, uintptr_t top);
int futex_wait_native(uintptr_t addr, unsigned expected, unsigned ms);
int futex_wake_native(uintptr_t addr, unsigned count);
process_state_t process_state(const struct process* p);
void stop_workers(struct process* p, unsigned signal);
void free_threads(struct process* p);
int fork_process(const struct interrupt_frame* frame);
int exec_process(struct interrupt_frame* frame, const char* path, const char* args);
int signal_process(unsigned int pid, int signal);
int list_processes(struct process_info* buffer, int capacity);

#endif
