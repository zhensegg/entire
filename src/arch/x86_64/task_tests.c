#include "task.h"
#include "drivers/pit/pit.h"
#include "drivers/serial/serial.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        serial_write("task test failed: " #condition "\n"); \
        return 0; \
    } \
} while (0)

#define ROUNDS 16
#define PRIVATE_ADDRESS (USER_IMAGE_BASE + (1ul << 32))
static volatile unsigned int timer_irqs;

static void count_irq(void) {
    timer_irqs++;
}

static int timer_test(void) {
    uintptr_t flags = irq_save();
    irq_register_handler(0, count_irq);
    unsigned int start = get_ticks();
    // A software reschedule must preserve IF and DF and never advance time.
    uintptr_t resumed;
    asm volatile("std; int $129; pushfq; popq %0; cld" : "=r"(resumed) :: "memory", "cc");
    int preserved = (resumed & 0x600) == 0x400 && get_ticks() == start;
    irq_restore(flags);
    CHECK(preserved);
    sleep(31);
    flags = irq_save();
    unsigned int elapsed = get_ticks() - start;
    irq_register_handler(0, NULL);
    irq_restore(flags);
    CHECK(elapsed >= 4 && elapsed == timer_irqs);
    serial_write("PIT_TIMER_OK\n");
    return 1;
}

struct worker {
    uintptr_t cr3;
    int value;
    unsigned cpu;
    _Atomic unsigned int round;
    _Atomic int result;
    struct worker* peer;
};

struct vector {
    uint64_t low, high;
};

static int exercise_context(struct worker* self) {
    uint16_t control, status;
    uint32_t mxcsr;
    struct vector first, last;
    asm volatile("fnstcw %0; fnstsw %1; stmxcsr %2; movdqu %%xmm15, %3"
                 : "=m"(control), "=m"(status), "=m"(mxcsr), "=m"(last));
    CHECK(control == 0x037f && status == 0 && mxcsr == 0x1f80);
    CHECK(!last.low && !last.high);

    uint16_t expected_control = 0x037f | (self->value << 10);
    uint32_t expected_mxcsr = 0x1f80 | (self->value << 13);
    const struct vector a = {0x1122334455667788ul + self->value, ~self->cr3};
    const struct vector b = {self->cr3, 0x8877665544332211ul - self->value};
    asm volatile("fldcw %0; fildl %1; ldmxcsr %2; movdqu %3, %%xmm0; movdqu %4, %%xmm15"
                 :: "m"(expected_control), "m"(self->value), "m"(expected_mxcsr),
                    "m"(a), "m"(b) : "memory");

    volatile int* local = (void*)PRIVATE_ADDRESS;
    *local = self->value;
    for (unsigned int round = 1; round <= ROUNDS; round++) {
        // Neither worker yields in this loop. Each needs the other to run.
        self->round = round;
        while (self->peer->round < round) {
            if (self->peer->result < 0) return 0;
            asm volatile("pause");
        }
        uintptr_t cr3, rsp;
        asm volatile("mov %%cr3, %0; mov %%rsp, %1" : "=r"(cr3), "=r"(rsp));
        CHECK(local_cpu()->id == self->cpu);
        CHECK(cr3 == self->cr3 && *local == self->value);
        CHECK(kernel_stack_top() == ((rsp + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ul)));

        int value;
        asm volatile("fistl %0; fnstcw %1; stmxcsr %2; movdqu %%xmm0, %3; movdqu %%xmm15, %4"
                     : "=m"(value), "=m"(control), "=m"(mxcsr), "=m"(first), "=m"(last));
        CHECK(value == self->value && control == expected_control);
        CHECK(mxcsr == expected_mxcsr && first.low == a.low && first.high == a.high);
        CHECK(last.low == b.low && last.high == b.high);
    }
    return 1;
}

static void worker_entry(void* arg) {
    struct worker* self = arg;
    self->result = exercise_context(self) ? 1 : -1;
}

static int start_worker(struct worker* worker) {
    pte_t* root = create_address_space();
    if (!root) return 0;
    void* page = pmm_alloc_page();
    if (!page || vmm_map_page_ex(root, PRIVATE_ADDRESS, pmm_physical(page),
                                 PAGE_USER | PAGE_WRITE | PAGE_NX) < 0) {
        if (page) pmm_free_page(page);
        destroy_address_space(root);
        return 0;
    }
    worker->cr3 = pmm_physical(root);
    struct task* task = allocate_task(worker_entry, worker, root);
    if (task) {
        task->cpu = worker->cpu;
        enqueue_task(task);
        return 1;
    }
    destroy_address_space(root);
    return 0;
}

int task_tests(void) {
    CHECK(interrupt_tests());
    serial_write("IDT_TSS_OK\n");
    CHECK(timer_test());
    CHECK(shootdown_test());
    size_t before = memory_get_used();
    unsigned count = 2 * cpu_count();
    static struct worker workers[2 * MAX_CPUS];
    uintptr_t flags = irq_save();
    for (unsigned i = 0; i < count; i++) {
        workers[i].cpu = i / 2;
        workers[i].peer = &workers[i ^ 1];
        workers[i].value = (i & 1) + 1;
        if (!start_worker(&workers[i])) {
            workers[i].result = -1;
            irq_restore(flags);
            serial_write("task test failed to start worker\n");
            return 0;
        }
    }
    unsigned int start = get_ticks();
    irq_restore(flags);
    for (unsigned i = 0; i < count; i++) {
        while (!workers[i].result) {
            CHECK(get_ticks() - start < 10 * PIT_TICKS_PER_SECOND);
            sleep(20);
        }
        CHECK(workers[i].result == 1);
    }
    CHECK(get_ticks() - start >= ROUNDS - 1);
    // A worker can be preempted between publishing its result and returning.
    while (memory_get_used() != before) {
        CHECK(get_ticks() - start < 10 * PIT_TICKS_PER_SECOND);
        yield();
    }
    CHECK(kernel_stack_top() == (uintptr_t)&stack_top);
    serial_write("PREEMPTION_OK\n");
    serial_write("X87_SSE_CONTEXT_OK\n");
    return 1;
}
