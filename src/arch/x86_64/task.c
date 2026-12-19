#include "task.h"
#include "drivers/pit/pit.h"

// One page for the task, a guard, then four pages for the kernel stack.
#define STACK_PAGES 4
#define TASK_PAGES (2 + STACK_PAGES)

static struct task boot;
struct task* current_task;
static struct task *idle, *retired;
static int amd_fpu_pointers;

static void restore_fx(const struct task* task) {
    if (amd_fpu_pointers) {
        // Older AMD cores may retain x87 pointers without a pending exception.
        static const int zero;
        asm volatile("fnclex; ffree %%st(7); fildl %0" :: "m"(zero));
    }
    asm volatile("fxrstor64 %0" :: "m"(task->fx));
}

void reset_fx(void) {
    current_task->fx = (struct fx_state){.control = 0x037f, .mxcsr = 0x1f80};
    restore_fx(current_task);
}

static int init_fx(void) {
    unsigned int eax, ebx, ecx, edx;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(0));
    amd_fpu_pointers = ebx == 0x68747541 && edx == 0x69746e65 && ecx == 0x444d4163;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(1));
    const unsigned int required = (1u << 24) | (1u << 25) | (1u << 26);
    if ((edx & required) != required) return 0;

    uintptr_t cr0, cr4;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ul << 2) | (1ul << 3));  // EM and TS
    cr0 |= (1ul << 1) | (1ul << 5);     // MP and NE
    asm volatile("mov %0, %%cr0" :: "r"(cr0) : "memory");
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ul << 9) | (1ul << 10);    // OSFXSR and OSXMMEXCPT
    cr4 &= ~(1ul << 18);                // FXSAVE covers x87 and SSE only
    asm volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");
    boot.fx.control = 0x037f;
    boot.fx.mxcsr = 0x1f80;
    restore_fx(&boot);
    return 1;
}

void yield(void) {
    asm volatile("int $129" ::: "memory");
}

void sleep(unsigned int ms) {
    unsigned int ticks = ((uint64_t)ms * PIT_TICKS_PER_SECOND + 999) / 1000;
    uintptr_t flags = irq_save();
    if (current_task->signal) {
        irq_restore(flags);
        return;
    }
    current_task->deadline = get_ticks() + (ticks ? ticks : 1);
    current_task->state = SLEEPING;
    yield();
    irq_restore(flags);
}

void sleep_on_io(void* object) {
    uintptr_t flags = irq_save();
    if (!current_task->signal) {
        current_task->waiting_for_io = object;
        current_task->state = WAITING;
        yield();
        current_task->waiting_for_io = NULL;
    }
    irq_restore(flags);
}

void wakeup_tasks_waiting_for_io(void* object) {
    uintptr_t flags = irq_save();
    for (struct task* task = boot.next; task != &boot; task = task->next)
        if (task->state == WAITING && task->waiting_for_io == object) task->state = RUNNABLE;
    irq_restore(flags);
}

static void run_task(void) {
    current_task->entry(current_task->arg);
    asm volatile("cli" ::: "memory");
    current_task->state = EXITED;
    yield();
    __builtin_unreachable();
}

static void free_pages(struct task* task) {
    for (unsigned int i = 0; i < TASK_PAGES; i++)
        pmm_free_page((char*)task + i * PAGE_SIZE);
}

struct task* allocate_task(void (*entry)(void*), void* arg, pte_t* root) {
    struct task* task = pmm_alloc_pages(TASK_PAGES);
    if (!task) return NULL;
    if (set_stack_guard((char*)task + PAGE_SIZE, 1) < 0) {
        free_pages(task);
        return NULL;
    }
    task->entry = entry;
    task->arg = arg;
    task->page_dir = root ? root : kernel_page_dir;
    task->fx.control = 0x037f;
    task->fx.mxcsr = 0x1f80;
    task->stack_top = (uintptr_t)task + TASK_PAGES * PAGE_SIZE;
    task->frame = (struct interrupt_frame*)task->stack_top - 1;
    // Simulate a SysV call into the trampoline. It never returns.
    task->frame->rsp = task->stack_top - 8;
    task->frame->rip = (uintptr_t)run_task;
    task->frame->cs = 8;
    task->frame->ss = 16;
    task->frame->rflags = 0x202;
    return task;
}

void enqueue_task(struct task* task) {
    task->prev = boot.prev;
    task->next = &boot;
    boot.prev->next = task;
    boot.prev = task;
}

int create_task(void (*entry)(void*), void* arg, pte_t* root) {
    if (!entry) return 0;
    struct task* task = allocate_task(entry, arg, root);
    if (!task) return 0;
    uintptr_t flags = irq_save();
    enqueue_task(task);
    irq_restore(flags);
    return 1;
}

static void idle_loop(void* arg) {
    (void)arg;
    for (;;) asm volatile("hlt");
}

int tasking_init(void) {
    if (!init_fx()) return 0;
    boot.next = boot.prev = &boot;
    boot.cwd[0] = '/';
    boot.umask = 022;
    current_task = &boot;
    boot.stack_top = (uintptr_t)&stack_top;
    boot.page_dir = kernel_page_dir;
    idle = allocate_task(idle_loop, NULL, NULL);
    if (!idle) return 0;
    pit_init(PIT_TICKS_PER_SECOND);
    irq_enable(0);
    asm volatile("sti" ::: "memory");
    return 1;
}

void release_task(struct task* task) {
    if (task->page_dir != kernel_page_dir) destroy_address_space(task->page_dir);
    set_stack_guard((char*)task + PAGE_SIZE, 0);
    free_pages(task);
}

// Only an inactive task may release its stack immediately.
void discard_task(struct task* task) {
    task->prev->next = task->next;
    task->next->prev = task->prev;
    if (task == current_task) retired = task;
    else release_task(task);
}

// Called on the new stack, after switching CR3 and before a woken parent
// can allocate again. A child may have consumed the last available frame.
void release_retired_task(void) {
    if (retired) {
        release_task(retired);
        retired = NULL;
    }
}

struct interrupt_frame* schedule(struct interrupt_frame* frame) {
    struct task* first = current_task == idle ? &boot : current_task->next;
    if (current_task->state == EXITED) discard_task(current_task);
    struct task* next = idle;
    struct task* candidate = first;
    unsigned int now = get_ticks();
    do {
        if (candidate->state == SLEEPING && (int)(now - candidate->deadline) >= 0)
            candidate->state = RUNNABLE;
        if (candidate->state == RUNNABLE) {
            next = candidate;
            break;
        }
        candidate = candidate->next;
    } while (candidate != first);

    if (next == current_task) return frame;
    current_task->frame = frame;
    asm volatile("fxsave64 %0" : "=m"(current_task->fx));
    restore_fx(next);
    if (next->page_dir != current_task->page_dir) activate_address_space(next->page_dir);
    set_kernel_stack(next->stack_top);
    current_task = next;
    return next->frame;
}
