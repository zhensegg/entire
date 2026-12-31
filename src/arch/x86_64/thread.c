#include "process.h"
#include "abi/thread.h"
#include "kernel/uring.h"

// All lifecycle transitions run under the scheduler lock. Only the small
// record and its user stack survive a worker's exit until a successful join.
struct native_thread {
    struct native_thread *next;
    struct task *task, *joiner;
    int tid, status;
    unsigned slot;
};

// Called with the scheduler lock held, including during stack teardown.
static int holds_stack(struct task* task, uintptr_t bottom, uintptr_t top) {
    if (!task) return 0;
    if (task->fs_base >= bottom && task->fs_base < top) return 1;
    for (unsigned i = 0; i < task->pin_count; i++)
        if (task->stack_pins[i] == top) return 1;
    return 0;
}

int stack_in_use(struct process* p, uintptr_t bottom, uintptr_t top) {
    if (holds_stack(p->task, bottom, top)) return 1;
    for (struct native_thread* t = p->threads; t; t = t->next)
        if (holds_stack(t->task, bottom, top)) return 1;
    return 0;
}

static int executable(uintptr_t address) {
    if (address < USER_IMAGE_BASE || address >= USER_STACK_TOP) return 0;
    pte_t flags = vmm_lookup(current_task->page_dir, address);
    return (flags & (PAGE_PRESENT | PAGE_USER | PAGE_NX)) == (PAGE_PRESENT | PAGE_USER);
}

static uintptr_t stack_top_for(unsigned slot) {
    return USER_HEAP_LIMIT - slot * (NATIVE_STACK_BYTES + PAGE_SIZE);
}

static void unmap_stack(uintptr_t bottom, uintptr_t top) {
    for (; bottom < top; bottom += PAGE_SIZE)
        vmm_free_user_page(current_task->page_dir, bottom);
}

// Grow a pool downwards, leaving one unmapped page below every stack.
// No sibling can validate a temporary mapping during rollback. Once a slot
// is published we never revoke it under a concurrent syscall's user copy.
static int grow_pool(struct process* p) {
    uintptr_t top = stack_top_for(p->stack_slots);
    if (top < USER_STACK_ARENA + NATIVE_STACK_BYTES + PAGE_SIZE) return -1;
    uintptr_t bottom = top - NATIVE_STACK_BYTES;
    for (uintptr_t addr = bottom; addr < top; addr += PAGE_SIZE) {
        void* page = pmm_alloc_owned(1, current_task->quota);
        if (!page || vmm_map_page_ex(current_task->page_dir, addr, pmm_physical(page),
                                     PAGE_USER | PAGE_WRITE | PAGE_NX) < 0) {
            if (page) pmm_free_page(page);
            unmap_stack(bottom, addr);
            return -1;
        }
    }
    p->stack_slots++;
    return 0;
}

int thread_create_native(uintptr_t entry, uintptr_t fn, uintptr_t arg) {
    struct task* self = current_task;
    struct process* p = self->process;
    if (!executable(entry) || !executable(fn)) return -1;
    struct native_thread* t = kmalloc_owned(sizeof(*t), self->quota);
    if (!t) return -1;
    struct task* task = allocate_user_task(NULL, self->quota);
    uintptr_t flags = irq_save();
    if (!task || self->signal || p->exiting || p->next_tid == __INT_MAX__) goto fail;

    // Ordered by slot. Reuse holes without recycling externally visible IDs.
    struct native_thread** link = &p->threads;
    unsigned slot = 0;
    while (*link && (*link)->slot == slot) {
        slot++;
        link = &(*link)->next;
    }
    if (slot == p->stack_slots && grow_pool(p) < 0) goto fail;
    int tid = ++p->next_tid;
    *t = (struct native_thread){.task = task, .tid = tid, .slot = slot, .next = *link};
    *link = t;
    p->live_workers++;
    task->process = p;
    task->thread = t;
    task->page_dir = self->page_dir;
    task->files = &p->files;
    task->euid = self->euid;
    task->egid = self->egid;
    task->console_session = self->console_session;
    // A dense pool of N-1 workers plus its leader spans N CPUs even
    // after previous pools or forks changed the process creation cursor.
    task->cpu = (p->task->cpu + slot + 1) % quota_cpus(task->quota);
    *task->frame = (struct interrupt_frame){
        .cs = USER_CS, .ss = USER_SS, .rip = entry, .rsp = stack_top_for(slot) - 8,
        .rflags = 0x202, .rdi = fn, .rsi = arg
    };
    enqueue_task(task);
    irq_restore(flags);
    return tid;
fail:
    irq_restore(flags);
    if (task) release_task(task);
    kfree(t);
    return -1;
}

int thread_id(void) {
    return current_task->thread ? current_task->thread->tid : 0;
}

// ps reports one row per PID. A sleeping leader may still own busy workers.
process_state_t process_state(const struct process* p) {
    if (!p->task) return TASK_ZOMBIE;
    if (p->task->running) return TASK_RUNNING;
    int ready = p->task->state == RUNNABLE;
    for (struct native_thread* t = p->threads; t; t = t->next) {
        if (!t->task) continue;
        if (t->task->running) return TASK_RUNNING;
        if (t->task->state == RUNNABLE) ready = 1;
    }
    return ready ? TASK_READY : TASK_SLEEPING;
}

void stop_workers(struct process* p, unsigned signal) {
    for (struct native_thread* t = p->threads; t; t = t->next) {
        if (!t->task) continue;
        if (t->task->signal != 9) t->task->signal = signal;
        t->task->state = RUNNABLE;
    }
}

void free_threads(struct process* p) {
    while (p->threads) {
        struct native_thread* t = p->threads;
        p->threads = t->next;
        kfree(t);
    }
}

void thread_exit_native(int status) {
    (void)irq_save();
    struct task* self = current_task;
    struct process* p = self->process;
    struct native_thread* t = self->thread;
    uring_release_task(self);
    if (!t) {
        // Keep the leader as the parent/console anchor until the last exit.
        self->leader_wait = 1;
        while (p->live_workers && !self->signal) {
            self->state = WAITING;
            yield();
        }
        process_exit(self->signal ? 128 + (int)self->signal : status);
    }
    t->task = NULL;
    t->status = status;
    if (t->joiner) t->joiner->state = RUNNABLE;
    if (!--p->live_workers && (p->exiting || p->task->leader_wait))
        p->task->state = RUNNABLE;
    self->state = EXITED;
    yield();
    __builtin_unreachable();
}

uintptr_t thread_join_native(int tid) {
    struct task* self = current_task;
    struct process* p = self->process;
    uintptr_t flags = irq_save();
    uintptr_t result = (uintptr_t)-1;
    struct native_thread* t = p->threads;
    while (t && t->tid != tid) t = t->next;
    if (!t || t->joiner) goto done;
    // Include indirect cycles. Every edge below is protected by this lock.
    for (struct native_thread* it = t; it && it->task; it = it->task->joining)
        if (it->task == self) goto done;
    t->joiner = self;
    self->joining = t;
    while (t->task && !self->signal) {
        self->state = WAITING;
        yield();
    }
    self->joining = NULL;
    t->joiner = NULL;
    if (!t->task) {
        // A sleep may have changed the predecessor, not our claimed target.
        struct native_thread** link = &p->threads;
        while (*link != t) link = &(*link)->next;
        *link = t->next;
        result = (unsigned)t->status;
        kfree(t);
        if (!p->threads) {
            // Only the leader remains. No other user syscall can hold a
            // pointer into a stack that is about to be unmapped.
            unsigned slots = p->stack_slots;
            p->stack_slots = 0;
            irq_restore(flags);
            while (slots) {
                uintptr_t top = stack_top_for(--slots);
                unmap_stack(top - NATIVE_STACK_BYTES, top);
            }
            return result;
        }
    }
done:
    irq_restore(flags);
    return result;
}
