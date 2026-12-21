#ifndef ENTIRE_SMP_H
#define ENTIRE_SMP_H

#include "memory/paging.h"
#include "entry.h"

#define MAX_CPUS 32

struct task;
struct cpu {
    struct cpu* self;
    uintptr_t stack_top, user_rsp;
    struct task *current, *idle, *retired;
    unsigned id, apic_id;
    unsigned ticks, started, tick_pending;
    uintptr_t flush;
} __attribute__((aligned(64)));

_Static_assert(offsetof(struct cpu, stack_top) == CPU_STACK, "SYSCALL stack");
_Static_assert(offsetof(struct cpu, user_rsp) == CPU_USER_RSP, "SYSCALL user RSP");

extern struct cpu cpus[MAX_CPUS];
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
void smp_tlb_interrupt(void);
void smp_invalidate(uintptr_t address, const pte_t* root);
void init_cpu_interrupts(unsigned id, uintptr_t top);
int init_secondary_task(void);

#endif
