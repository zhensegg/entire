#include "process.h"
#include "abi/thread.h"
#include "drivers/pit/pit.h"
#include "kernel/syscall.h"

// Process-private futex keys. A waiter lives on the suspended kernel
// stack until it unlinks itself, including on timeout and group shutdown.
struct waiter {
    struct waiter *prev, *next;
    struct task* task;
    uintptr_t addr;
    int woken;
};

#define BUCKETS 64
struct wait_queue {
    struct waiter *head, *tail;
};
static struct wait_queue queues[BUCKETS];

static struct wait_queue* bucket(uintptr_t addr) {
    return &queues[((addr >> 2) ^ (addr >> 12) ^ ((uintptr_t)current_task->process >> 4)) % BUCKETS];
}

static int valid_word(uintptr_t addr) {
    return !(addr & 3) && validate_user_buffer((void*)addr, sizeof(unsigned), 1);
}

int futex_wait_native(uintptr_t addr, unsigned expected, unsigned ms) {
    uintptr_t flags = irq_save();
    int result = -1;
    if (!valid_word(addr) || current_task->signal) goto done;
    // The value check, insertion and transition to sleep are indivisible
    // with respect to wake. The user must still loop on its predicate.
    if (__atomic_load_n((unsigned*)addr, __ATOMIC_ACQUIRE) != expected) {
        result = FUTEX_CHANGED;
        goto done;
    }
    result = FUTEX_TIMEOUT;
    if (!ms) goto done;

    struct wait_queue* q = bucket(addr);
    struct waiter waiter = {.task = current_task, .addr = addr, .prev = q->tail};
    if (q->tail) q->tail->next = &waiter;
    else q->head = &waiter;
    q->tail = &waiter;
    if (ms == FUTEX_FOREVER) {
        current_task->state = WAITING;
    } else {
        unsigned ticks = ((uint64_t)ms * PIT_TICKS_PER_SECOND + 999) / 1000;
        current_task->deadline = get_ticks() + ticks;
        current_task->state = TIMED_WAIT;
    }
    yield();
    if (waiter.prev) waiter.prev->next = waiter.next;
    else q->head = waiter.next;
    if (waiter.next) waiter.next->prev = waiter.prev;
    else q->tail = waiter.prev;
    if (waiter.woken) result = 0;
    if (current_task->signal) result = -1;
done:
    irq_restore(flags);
    return result;
}

int futex_wake_native(uintptr_t addr, unsigned count) {
    uintptr_t flags = irq_save();
    if (!valid_word(addr)) {
        irq_restore(flags);
        return -1;
    }
    unsigned n = 0;
    unsigned now = get_ticks();
    for (struct waiter* w = bucket(addr)->head; w && n < count; w = w->next) {
        if (w->addr != addr || w->task->process != current_task->process ||
            (w->task->state != WAITING && w->task->state != TIMED_WAIT)) continue;
        // A remote CPU might not yet have processed the deadline tick.
        if (w->task->state == TIMED_WAIT && (int)(now - w->task->deadline) >= 0) {
            w->task->state = RUNNABLE;
            continue;
        }
        w->woken = 1;
        w->task->state = RUNNABLE;
        n++;
    }
    irq_restore(flags);
    return n;
}
