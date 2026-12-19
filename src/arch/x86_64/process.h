#ifndef X86_64_PROCESS_H
#define X86_64_PROCESS_H

#include "task.h"
#include "lib/process.h"

struct process {
    struct process* next;
    struct task *task, *parent;
    int pid, status;
    uintptr_t heap_start, heap_end;
    unsigned int uid, gid, mask;
    char name[32];
};

int fork_process(const struct interrupt_frame* frame);
int exec_process(struct interrupt_frame* frame, const char* path, const char* args);
int signal_process(unsigned int pid, int signal);
int list_processes(struct process_info* buffer, int capacity);

#endif
