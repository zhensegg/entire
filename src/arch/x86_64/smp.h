#ifndef ENTIRE_SMP_H
#define ENTIRE_SMP_H

#include "kernel/kernel.h"
#include "entry.h"

struct task;
struct cpu {
    struct cpu* self;
    uintptr_t stack_top, user_rsp;
    struct task *current, *idle, *retired;
    unsigned id;
    unsigned flush;
    unsigned ticks;
} __attribute__((aligned(64)));

_Static_assert(offsetof(struct cpu, stack_top) == CPU_STACK, "SYSCALL stack");
_Static_assert(offsetof(struct cpu, user_rsp) == CPU_USER_RSP, "SYSCALL user RSP");

extern struct cpu cpus[2];
static inline struct cpu* local_cpu(void) {
    struct cpu* cpu;
    asm volatile("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

void prepare_ap(void);
int smp_init(void);
unsigned cpu_count(void);
void smp_tick(void);
void smp_eoi(void);
void smp_flush_peer(void);
void init_cpu_interrupts(unsigned id, uintptr_t top);
int init_secondary_task(void);

#endif
