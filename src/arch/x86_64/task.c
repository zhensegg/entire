#include "task.h"
#include "drivers/pit/pit.h"

// One page for the task, a guard, then four pages for the kernel stack.
#define STACK_PAGES 4
#define TASK_PAGES (2 + STACK_PAGES)

struct fx_state {
    uint16_t control;
    uint8_t reserved[22];
    uint32_t mxcsr;
    uint8_t registers[484];
} __attribute__((aligned(16)));

_Static_assert(sizeof(struct fx_state) == 512, "FXSAVE size");
_Static_assert(offsetof(struct fx_state, mxcsr) == 24, "MXCSR offset");

struct task {
    struct task *prev, *next;
    struct interrupt_frame* frame;
    uintptr_t stack_top;
    pte_t* root;
    void (*entry)(void*);
    void* arg;
    enum { RUNNABLE, SLEEPING, EXITED } state;
    unsigned int deadline;
    struct fx_state fx;
};
_Static_assert(sizeof(struct task) <= PAGE_SIZE, "Task overlaps stack guard");

static struct task boot;
static struct task *current, *idle, *retired;
static int amd_fpu_pointers;

static void restore_fx(const struct task* task) {
    if (amd_fpu_pointers) {
        // Older AMD cores may retain x87 pointers without a pending exception.
        static const int zero;
        asm volatile("fnclex; ffree %%st(7); fildl %0" :: "m"(zero));
    }
    asm volatile("fxrstor64 %0" :: "m"(task->fx));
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
    current->deadline = get_ticks() + (ticks ? ticks : 1);
    current->state = SLEEPING;
    yield();
    irq_restore(flags);
}

static void run_task(void) {
    current->entry(current->arg);
    asm volatile("cli" ::: "memory");
    current->state = EXITED;
    yield();
    __builtin_unreachable();
}

static void free_pages(struct task* task) {
    for (unsigned int i = 0; i < TASK_PAGES; i++)
        pmm_free_page((char*)task + i * PAGE_SIZE);
}

static struct task* allocate_task(void (*entry)(void*), void* arg, pte_t* root) {
    struct task* task = pmm_alloc_pages(TASK_PAGES);
    if (!task) return NULL;
    if (set_stack_guard((char*)task + PAGE_SIZE, 1) < 0) {
        free_pages(task);
        return NULL;
    }
    task->entry = entry;
    task->arg = arg;
    task->root = root ? root : kernel_page_dir;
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

int create_task(void (*entry)(void*), void* arg, pte_t* root) {
    if (!entry) return 0;
    struct task* task = allocate_task(entry, arg, root);
    if (!task) return 0;
    uintptr_t flags = irq_save();
    task->prev = boot.prev;
    task->next = &boot;
    boot.prev->next = task;
    boot.prev = task;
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
    current = &boot;
    boot.stack_top = (uintptr_t)&stack_top;
    boot.root = kernel_page_dir;
    idle = allocate_task(idle_loop, NULL, NULL);
    if (!idle) return 0;
    pit_init(PIT_TICKS_PER_SECOND);
    irq_enable(0);
    asm volatile("sti" ::: "memory");
    return 1;
}

// Called with interrupts disabled. The interrupt return switches stacks,
// so the previous task's memory can only be released on a later entry.
struct interrupt_frame* schedule(struct interrupt_frame* frame) {
    if (retired) {
        if (retired->root != kernel_page_dir) destroy_address_space(retired->root);
        set_stack_guard((char*)retired + PAGE_SIZE, 0);
        free_pages(retired);
        retired = NULL;
    }

    struct task* first = current == idle ? &boot : current->next;
    if (current->state == EXITED) {
        current->prev->next = current->next;
        current->next->prev = current->prev;
        retired = current;
    }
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

    if (next == current) return frame;
    current->frame = frame;
    asm volatile("fxsave64 %0" : "=m"(current->fx));
    restore_fx(next);
    if (next->root != current->root) activate_address_space(next->root);
    set_kernel_stack(next->stack_top);
    current = next;
    return next->frame;
}
