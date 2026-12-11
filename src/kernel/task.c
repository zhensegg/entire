#include "task.h"
#include "syscall.h"
#include "uring.h"
#include "net/net.h"
#include "../drivers/pit/pit.h"
#include "../fs/fs.h"
#include "../lib/lib.h"

extern volatile unsigned int timer_ticks;

struct task* current_task = NULL;
static struct task* ready_queue = NULL;
static unsigned int next_task_id = 1;
static unsigned int console_root_pid;
static void signal_task(struct task* task, int signal);
static struct task* exited_tasks = NULL;
// Tasks that exited but still hold their struct for wait() reaping.
// Singly linked through ->znext (they are outside the ready ring).
static struct task* zombie_list = NULL;

#define CPU_FXSR (1u << 24)
#define CPU_SSE  (1u << 25)
#define CR4_OSFXSR     (1u << 9)
#define CR4_OSXMMEXCPT (1u << 10)
#define CR4_OSXSAVE    (1u << 18)

typedef unsigned char fpu_state_t[FPU_STATE_SIZE];
static fpu_state_t initial_fpu __attribute__((aligned(FPU_STATE_ALIGN)));
static int use_fxsave;
static int amd_fpu_pointers;

static fpu_state_t* task_fpu_state(struct task* task) {
    unsigned int address = (unsigned int)task->fpu_storage;
    return (fpu_state_t*)((address + FPU_STATE_ALIGN - 1) & ~(FPU_STATE_ALIGN - 1));
}

static void save_fpu(fpu_state_t* state) {
    if (use_fxsave) asm volatile("fxsave %0" : "=m"(*state));
    else asm volatile("fnsave %0" : "=m"(*state));
}

static void restore_fpu(const fpu_state_t* state) {
    if (use_fxsave) {
        if (amd_fpu_pointers) {
            // Some AMD CPUs restore x87 pointers only for pending exceptions.
            // Give the live pointers a known value before loading another task.
            static const int zero;
            asm volatile("fnclex; ffree %%st(7); fildl %0" :: "m"(zero));
        }
        asm volatile("fxrstor %0" :: "m"(*state));
    } else {
        asm volatile("frstor %0" :: "m"(*state));
    }
}

static void init_fpu(void) {
    unsigned int eax, ebx, ecx, edx;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(0));
    amd_fpu_pointers = ebx == 0x68747541 && edx == 0x69746e65 && ecx == 0x444d4163; // AuthenticAMD
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(1));
    use_fxsave = (edx & CPU_FXSR) != 0;

    unsigned int cr0, cr4;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1u << 2) | (1u << 3)); // Clear EM and TS.
    cr0 |= (1u << 1) | (1u << 5);   // Set MP and native x87 exceptions.
    asm volatile("mov %0, %%cr0" :: "r"(cr0) : "memory");

    // Enable SSE only with a save format that covers it. AVX needs XSAVE.
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 &= ~(CR4_OSFXSR | CR4_OSXMMEXCPT | CR4_OSXSAVE);
    if (use_fxsave) cr4 |= CR4_OSFXSR;
    if (use_fxsave && (edx & CPU_SSE)) cr4 |= CR4_OSXMMEXCPT;
    asm volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");

    asm volatile("fninit");
    if (use_fxsave && (edx & CPU_SSE)) {
        const unsigned int mxcsr = 0x1f80;
        asm volatile("ldmxcsr %0" :: "m"(mxcsr));
    }
    save_fpu(&initial_fpu);
    // Keep the initialized control state and clear the pointers and registers.
    if (use_fxsave) {
        memset(initial_fpu + 6, 0, 18);
        memset(initial_fpu + 32, 0, FPU_STATE_SIZE - 32);
    } else {
        memset(initial_fpu + 12, 0, FPU_STATE_SIZE - 12);
    }
}

void task_reset_fpu(void) {
    asm volatile("fninit");
    restore_fpu(&initial_fpu);
}

static unsigned int start_frame(unsigned int top, unsigned int entry, unsigned int user_stack) {
    unsigned int size = user_stack ? sizeof(struct registers) :
                                    offsetof(struct registers, useresp);
    struct registers* frame = (struct registers*)(top - size);
    unsigned int data = user_stack ? GDT_USER_DATA | 3 : GDT_KERNEL_DATA;
    memset(frame, 0, size);
    frame->gs = frame->fs = frame->es = frame->ds = data;
    frame->eip = entry;
    frame->cs = user_stack ? GDT_USER_CODE | 3 : GDT_KERNEL_CODE;
    frame->eflags = 0x202;
    if (user_stack) {
        frame->useresp = user_stack;
        frame->ss = data;
    }
    return (unsigned int)frame;
}

// Kernel idle thread: keeps the scheduler's "find a runnable task" loop
// finite and parks the CPU with hlt when nothing else is ready.
static void idle_task_entry(void) {
    for (;;) {
        net_update();
        uring_poll();
        asm volatile("hlt");
    }
}

void tasking_init(void) {
    init_fpu();
    // Initialize the currently executing main thread.
    struct task* main_task = (struct task*)kmalloc(sizeof(struct task));
    main_task->id = 0;
    main_task->esp = 0; // Value assigned during the first context switch interrupt.
    main_task->kernel_stack = 0; // Ring 0 execution bypasses initial kernel stack requirement.
    main_task->page_dir = NULL; // Maintain kernel direct map without switching the page directory.
    main_task->state = TASK_RUNNING;
    main_task->sleep_ticks = 0;
    main_task->waiting_for_pid = 0;
    main_task->waiting_for_io = NULL;
    main_task->znext = NULL;
    main_task->pending_signals = 0;
    main_task->fork_in_progress = 0;
    main_task->foreground_child = 0;
    main_task->console_session = 0;
    main_task->ppid = 0;
    main_task->exit_status = 0;
    main_task->uid = 0;
    main_task->euid = 0;
    main_task->gid = 0;
    main_task->egid = 0;
    main_task->umask = 022;
    strcpy(main_task->cwd, "/");
    fs_init_task_files(main_task, NULL);
    strcpy(main_task->name, "kernel");
    main_task->next = main_task; // Circular queue implementation for round-robin scheduling.
    
    current_task = main_task;
    ready_queue = main_task;
    
    // Initialize standard file descriptors (0, 1, 2)
    extern int fs_open(const char* path);
    fs_open("/dev/tty0"); // 0: stdin
    fs_open("/dev/tty0"); // 1: stdout
    fs_open("/dev/tty0"); // 2: stderr
    
    struct task* idle_task = create_task(idle_task_entry);
    if (idle_task) strcpy(idle_task->name, "idle");
    struct task* worker = create_task(uring_disk_worker);
    if (worker) strcpy(worker->name, "uring-disk");
}

// Every process shares the kernel direct map. Reserve the guard frame
// while the stack exists, so neither the PMM nor the heap can use it.
static void* allocate_kernel_stack(void) {
    void* guard = pmm_alloc_pages(KERNEL_STACK_PAGES + 1);
    if (!guard) return NULL;
    vmm_unmap_page((unsigned int)guard);
    return (char*)guard + PAGE_SIZE;
}

static void free_kernel_stack(unsigned int top) {
    if (!top) return;
    unsigned int base = top - KERNEL_STACK_SIZE;
    unsigned int guard = base - PAGE_SIZE;
    // The guard's page table is shared and was allocated at boot.
    vmm_map_page(guard, pmm_physical((void*)guard), PAGE_PRESENT | PAGE_WRITE);
    asm volatile("invlpg (%0)" :: "r"(guard) : "memory");
    for (unsigned int page = guard; page < top; page += PAGE_SIZE)
        pmm_free_page((void*)page);
}

struct task* create_task(void (*entry_point)(void)) {
    // Prevent race conditions by disabling interrupts during task creation.
    unsigned int flags = irq_save();
    
    struct task* new_task = (struct task*)kmalloc(sizeof(struct task));
    if (!new_task) {
        irq_restore(flags);
        return NULL;
    }
    unsigned int* stack = allocate_kernel_stack();
    if (!stack) {
        kfree(new_task);
        irq_restore(flags);
        return NULL;
    }
    new_task->id = next_task_id++;
    new_task->page_dir = NULL;
    new_task->state = TASK_READY;
    new_task->sleep_ticks = 0;
    new_task->waiting_for_pid = 0;
    new_task->waiting_for_io = NULL;
    new_task->znext = NULL;
    new_task->pending_signals = 0;
    new_task->fork_in_progress = 0;
    new_task->foreground_child = 0;
    new_task->console_session = current_task ? current_task->console_session : 0;
    new_task->ppid = current_task ? current_task->id : 0;
    new_task->exit_status = 0;
    if (current_task) {
        new_task->uid = current_task->uid;
        new_task->euid = current_task->euid;
        new_task->gid = current_task->gid;
        new_task->egid = current_task->egid;
        new_task->umask = current_task->umask;
    } else {
        new_task->uid = 0;
        new_task->euid = 0;
        new_task->gid = 0;
        new_task->egid = 0;
        new_task->umask = 022;
    }
    strcpy(new_task->cwd, fs_get_cwd());
    fs_init_task_files(new_task, NULL);
    new_task->name[0] = '\0';
    new_task->kernel_stack = (unsigned int)stack + KERNEL_STACK_SIZE;
    // Leave the zeroed return-address slot expected at entry to a C function.
    new_task->esp = start_frame(new_task->kernel_stack - sizeof(unsigned int),
                               (unsigned int)entry_point, 0);
    
    struct task* last = ready_queue;
    while (last->next != ready_queue) {
        last = last->next;
    }
    last->next = new_task;
    new_task->next = ready_queue;
    
    irq_restore(flags);
    return new_task;
}

struct task* create_process(unsigned int* page_dir, unsigned int entry_point, unsigned int ustack_top, unsigned int heap_start) {
    unsigned int flags = irq_save();
    
    struct task* new_task = (struct task*)kmalloc(sizeof(struct task));
    if (!new_task) { irq_restore(flags); return NULL; }
    unsigned int* kstack = allocate_kernel_stack();
    if (!kstack) { kfree(new_task); irq_restore(flags); return NULL; }
    if (fs_init_task_files(new_task, current_task) < 0) {
        free_kernel_stack((unsigned int)kstack + KERNEL_STACK_SIZE);
        kfree(new_task);
        irq_restore(flags);
        return NULL;
    }
    new_task->heap_start = heap_start;
    new_task->heap_end = heap_start;
    new_task->id = next_task_id++;
    new_task->page_dir = page_dir;
    new_task->state = TASK_READY;
    new_task->sleep_ticks = 0;
    new_task->waiting_for_pid = 0;
    new_task->waiting_for_io = NULL;
    new_task->znext = NULL;
    new_task->pending_signals = 0;
    new_task->fork_in_progress = 0;
    new_task->foreground_child = 0;
    new_task->console_session = current_task ? current_task->console_session : 0;
    new_task->ppid = current_task ? current_task->id : 0;
    new_task->exit_status = 0;
    extern struct task* current_task;
    if (current_task) {
        new_task->uid = current_task->uid;
        new_task->euid = current_task->euid;
        new_task->gid = current_task->gid;
        new_task->egid = current_task->egid;
        new_task->umask = current_task->umask;
    } else {
        new_task->uid = 0;
        new_task->euid = 0;
        new_task->gid = 0;
        new_task->egid = 0;
        new_task->umask = 022;
    }
    strcpy(new_task->cwd, fs_get_cwd());
    new_task->name[0] = '\0';
    new_task->kernel_stack = (unsigned int)kstack + KERNEL_STACK_SIZE;
    new_task->esp = start_frame(new_task->kernel_stack, entry_point, ustack_top);
    memcpy(task_fpu_state(new_task), initial_fpu, sizeof(initial_fpu));
    
    struct task* last = ready_queue;
    while (last->next != ready_queue) {
        last = last->next;
    }
    last->next = new_task;
    new_task->next = ready_queue;
    
    irq_restore(flags);
    return new_task;
}

// Wake every task sleeping in wait_for_task(pid).
static void wake_waiters_for_pid(unsigned int pid) {
    struct task* iter = ready_queue;
    if (!iter) return;
    do {
        if (iter->state == TASK_SLEEPING && iter->waiting_for_pid == pid) {
            iter->state = TASK_READY;
            iter->waiting_for_pid = 0;
        }
        iter = iter->next;
    } while (iter != ready_queue);
}

// Remove a task from the circular ready queue, keeping the ring consistent.
static void unlink_task_from_queue(struct task* t) {
    struct task* prev = t;
    while (prev->next != t) {
        prev = prev->next;
    }
    prev->next = t->next;
    if (ready_queue == t) {
        ready_queue = t->next;
    }
}

static struct task* find_task_any(unsigned int pid) {
    struct task* iter = ready_queue;
    if (iter) {
        do {
            if (iter->id == pid) return iter;
            iter = iter->next;
        } while (iter != ready_queue);
    }
    for (iter = zombie_list; iter; iter = iter->znext) {
        if (iter->id == pid) return iter;
    }
    return NULL;
}

struct task* task_get_by_id(unsigned int pid) {
    unsigned int flags = irq_save();
    struct task* t = find_task_any(pid);
    irq_restore(flags);
    return t;
}

// Only tasks in the ready ring can be a living parent; zombies and dead
// tasks are unlinked from it.
static int task_has_living_parent(unsigned int pid) {
    struct task* iter = ready_queue;
    if (!iter) return 0;
    do {
        if (iter->id == pid && iter != current_task) return 1;
        iter = iter->next;
    } while (iter != ready_queue);
    // The parent may be the caller itself (it cannot wait on itself, but
    // a task's own id must not count as a living parent here).
    return 0;
}

// A detached task's next link belongs to this list until its execution
// resources can be released. Interrupts must be disabled and we must
// never free the stack or address space we are still executing on.
static void cleanup_exited_tasks(void) {
    struct task** link = &exited_tasks;
    while (*link) {
        struct task* t = *link;
        if (t == current_task) {
            link = &t->next;
            continue;
        }

        *link = t->next;
        destroy_address_space(t->page_dir);
        free_kernel_stack(t->kernel_stack);
        if (t->state == TASK_DEAD) {
            kfree(t);
        } else {
            t->page_dir = NULL;
            t->kernel_stack = 0;
            t->next = NULL;
        }
    }
}

// Release the remaining exit record. Caller must hold interrupts disabled.
static int reap_task(struct task* t) {
    struct task** pp = &zombie_list;
    while (*pp && *pp != t) pp = &(*pp)->znext;
    if (!*pp) return -1;

    *pp = t->znext;

    // The parent can run before the next scheduler pass. Drain any
    // pending cleanup before freeing a record that the list may still own.
    cleanup_exited_tasks();
    int status = t->exit_status;
    kfree(t);
    return status;
}

// Reap zombies orphaned by the death of their parent so background jobs
// nobody waits for do not leak their task structs.
static void orphan_sweep(unsigned int ppid) {
    struct task* iter = zombie_list;
    while (iter) {
        struct task* next = iter->znext;
        if (iter->ppid == ppid) reap_task(iter);
        iter = next;
    }
}

// Common exit path: record status, release resources that belong to the
// kernel rather than to scheduling, then either park the task as a
// ZOMBIE for its parent to reap, or hand it to the deferred freer.
// Must be called with t == current_task and interrupts disabled.
static void task_exit_common(struct task* t, int status) {
    t->pending_signals = 0;
    if (t->id == console_root_pid) {
        struct task* iter = t->next;
        while (iter != t) {
            if (iter->console_session == t->id) signal_task(iter, 9);
            iter = iter->next;
        }
        console_root_pid = 0;
    }
    t->exit_status = status;
    uring_release_task(t);
    fs_close_task_files(t);
    orphan_sweep(t->id);

    unlink_task_from_queue(t);

    if (task_has_living_parent(t->ppid)) {
        t->state = TASK_ZOMBIE;
        t->znext = zombie_list;
        zombie_list = t;
        wake_waiters_for_pid(t->id);
    } else {
        t->state = TASK_DEAD;
    }
    t->next = exited_tasks;
    exited_tasks = t;
}

static int termination_signal(const struct task* task) {
    if (task->pending_signals & (1u << 9)) return 9;
    if (task->pending_signals & (1u << 2)) return 2;
    return 0;
}

unsigned int timer_handler(unsigned int esp) {
    cleanup_exited_tasks();

    if (!current_task) {
        return esp;
    }
    
    int signal = termination_signal(current_task);
    if (signal && !current_task->fork_in_progress) {
        // Fully detach the dying task here: close its descriptors, wake up
        // waiters and remove it from the ready queue. Freeing the struct
        // while it is still linked would leave dangling next pointers.
        task_exit_common(current_task, 128 + signal);
    } else {
        current_task->esp = esp;
    }
    
    // A dying current task is no longer part of the ring, and once it became
    // a zombie its ->next must not be trusted as a ring successor. In that
    // case both the sleep walk and the scheduling search start at the ring
    // head instead of current's successor.
    struct task* walk_head = ready_queue;
    if (current_task->state != TASK_DEAD && current_task->state != TASK_ZOMBIE) {
        walk_head = current_task->next;
    }
    
    struct task* next_task = walk_head ? walk_head : NULL;
    
    struct task* iter = walk_head;
    if (iter) do {
        if (iter->state == TASK_SLEEPING) {
            // Only timed sleeps have no wait target at all; tasks blocked
            // on IO or on a pid are woken exclusively by their producer,
            // never by the timer.
            if (iter->waiting_for_pid == 0 && iter->waiting_for_io == NULL) {
                if ((int)(timer_ticks - iter->sleep_ticks) >= 0) iter->state = TASK_READY;
            }
        }
        iter = iter->next;
    } while (iter != walk_head);
    
    while (next_task && next_task->state != TASK_READY && next_task->state != TASK_RUNNING) {
        next_task = next_task->next;
        if (next_task == walk_head) break; // Full circle: nothing runnable.
    }
    
    if (!next_task || (next_task->state != TASK_READY && next_task->state != TASK_RUNNING)) {
        // Nothing runnable right now (should not happen with the idle task,
        // but never return a bogus context): keep the faulting frame and
        // retry on the next tick.
        return esp;
    }
    
    if (current_task != next_task) {
        if (current_task->page_dir) save_fpu(task_fpu_state(current_task));
        if (next_task->page_dir) restore_fpu(task_fpu_state(next_task));
    }
    if (current_task->state == TASK_RUNNING) current_task->state = TASK_READY;
    next_task->state = TASK_RUNNING;
    current_task = next_task;
    
    // Update the TSS stack pointer for privilege level transitions.
    if (current_task->kernel_stack != 0) {
        set_kernel_stack(current_task->kernel_stack);
    }
    
    unsigned int current_pd;
    asm volatile("mov %%cr3, %0" : "=r"(current_pd));
    
    unsigned int target_pd = pmm_physical(current_task->page_dir ? current_task->page_dir : kernel_page_dir);
    
    if (current_pd != target_pd) {
        asm volatile("mov %0, %%cr3" :: "r"(target_pd));
    }
    
    return current_task->esp;
}

void sleep(unsigned int ms) {
    // Calculate sleep ticks based on a 100 Hz timer frequency.
    unsigned int ticks = ms / 10;
    if (ticks == 0) ticks = 1;
    
    unsigned int flags = irq_save();
    current_task->sleep_ticks = timer_ticks + ticks;
    current_task->state = TASK_SLEEPING;
    irq_restore(flags);
    
    yield();
}

void yield(void) {
    asm volatile("int $129"); // Trigger a software interrupt to invoke the scheduler.
    int signal = termination_signal(current_task);
    if (signal && !current_task->fork_in_progress) destroy_current_process(128 + signal);
}

void destroy_current_process(int status) {
    asm volatile("cli" ::: "memory");
    task_exit_common(current_task, status);
    asm volatile("mov %0, %%cr3" :: "r"(pmm_physical(kernel_page_dir)) : "memory");
    asm volatile("int $129" ::: "memory");
    for (;;) asm volatile("hlt");
}

// wait(pid): blocks until the child exits and reaps it, returning its
// exit status. Only own children can be waited for; returns -1 when the
// pid does not exist, is not a child, or has already been reaped.
int wait_for_task(unsigned int pid) {
    for (;;) {
        unsigned int flags = irq_save();
        struct task* t = find_task_any(pid);
        if (!t || t->ppid != current_task->id || t->state == TASK_DEAD) {
            irq_restore(flags);
            return -1;
        }
        if (t->state == TASK_ZOMBIE) {
            int status = reap_task(t);
            irq_restore(flags);
            return status;
        }
        current_task->state = TASK_SLEEPING;
        current_task->waiting_for_pid = pid;
        irq_restore(flags);
        yield();
    }
}

void sleep_on_io(void* io_obj) {
    unsigned int flags = irq_save();
    current_task->waiting_for_io = io_obj;
    current_task->state = TASK_SLEEPING;
    irq_restore(flags);
    yield();
}

void wakeup_tasks_waiting_for_io(void* io_obj) {
    if (!ready_queue) return;
    unsigned int flags = irq_save();
    struct task* iter = ready_queue;
    do {
        if (iter->state == TASK_SLEEPING && iter->waiting_for_io == io_obj) {
            iter->state = TASK_READY;
            iter->waiting_for_io = NULL;
        }
        iter = iter->next;
    } while (iter != ready_queue);
    irq_restore(flags);
}

int task_fork(const struct registers* regs, int foreground) {
    unsigned int flags = irq_save();
    struct task* parent = current_task;
    unsigned int start = parent->kernel_stack - KERNEL_STACK_SIZE;
    if (!parent->page_dir || (unsigned int)regs < start ||
        (unsigned int)regs > parent->kernel_stack - sizeof(*regs) || (regs->cs & 3) != 3) {
        irq_restore(flags);
        return -1;
    }

    // Pause asynchronous writes and defer termination while we share the
    // parent's pages with the child. Keep the table walk preemptible.
    parent->fork_in_progress = 1;
    asm volatile("sti" ::: "memory");
    struct task* child = kmalloc(sizeof(*child));
    int files_ready = child && fs_init_task_files(child, parent) == 0;
    void* stack = files_ready ? allocate_kernel_stack() : NULL;
    unsigned int* new_pd = stack ? clone_address_space(parent->page_dir, regs->useresp,
                                                       &parent->pending_signals) : NULL;
    asm volatile("cli" ::: "memory");
    if (!new_pd || termination_signal(parent)) {
        asm volatile("sti" ::: "memory");
        destroy_address_space(new_pd);
        if (stack) free_kernel_stack((unsigned int)stack + KERNEL_STACK_SIZE);
        if (files_ready) fs_close_task_files(child);
        kfree(child);
        asm volatile("cli" ::: "memory");
        parent->fork_in_progress = 0;
        int signal = termination_signal(parent);
        if (signal) destroy_current_process(128 + signal);
        irq_restore(flags);
        return -1;
    }

    child->id = next_task_id++;
    child->page_dir = new_pd;
    child->state = TASK_READY;
    child->sleep_ticks = 0;
    child->waiting_for_pid = 0;
    child->waiting_for_io = NULL;
    child->znext = NULL;
    child->pending_signals = 0;
    child->fork_in_progress = 0;
    child->foreground_child = foreground;
    child->console_session = parent->console_session;
    child->ppid = parent->id;
    child->exit_status = 0;
    child->uid = parent->uid;
    child->euid = parent->euid;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->umask = parent->umask;
    child->heap_start = parent->heap_start;
    child->heap_end = parent->heap_end;
    child->kernel_stack = (unsigned int)stack + KERNEL_STACK_SIZE;
    struct registers* frame = (struct registers*)child->kernel_stack - 1;
    *frame = *regs;
    frame->eax = 0;
    child->esp = (unsigned int)frame;
    fpu_state_t* state = task_fpu_state(child);
    save_fpu(state);
    // The legacy save instruction also resets the live hardware state.
    if (!use_fxsave) restore_fpu(state);
    strcpy(child->name, parent->name);

    struct task* last = ready_queue;
    while (last->next != ready_queue) {
        last = last->next;
    }
    strcpy(child->cwd, parent->cwd);
    last->next = child;
    child->next = ready_queue;
    parent->fork_in_progress = 0;
    int pid = child->id;
    irq_restore(flags);
    return pid;
}

// The keyboard IRQ and kill() share the same wakeup for terminating signals.
static void signal_task(struct task* task, int signal) {
    task->pending_signals |= 1u << signal;
    if (task->state == TASK_SLEEPING) {
        task->waiting_for_io = NULL;
        task->waiting_for_pid = 0;
        task->state = TASK_READY;
    }
}

void task_set_console_root(unsigned int pid) {
    unsigned int flags = irq_save();
    struct task* task = find_task_any(pid);
    if (task && task->page_dir) {
        console_root_pid = pid;
        task->console_session = pid;
    }
    irq_restore(flags);
}

static int is_console_foreground(struct task* task) {
    while (task && task->foreground_child && task->page_dir && task->state != TASK_ZOMBIE) {
        if (task->ppid == console_root_pid) return 1;
        task = find_task_any(task->ppid);
    }
    return 0;
}

int task_console_can_read(void) {
    if (!current_task || !current_task->page_dir) return 1;
    return console_root_pid && current_task->console_session == console_root_pid &&
           (current_task->id == console_root_pid || is_console_foreground(current_task));
}

int task_console_can_write(void) {
    return !current_task || !current_task->page_dir || current_task->console_session == console_root_pid;
}

void task_interrupt_console(void) {
    if (!console_root_pid || !ready_queue) return;

    struct task* task = ready_queue;
    do {
        if (is_console_foreground(task)) {
            // While a nested shell waits for a job, interrupt its commands.
            struct task* child = ready_queue;
            do {
                if (child->ppid == task->id && child->foreground_child) break;
                child = child->next;
            } while (child != ready_queue);
            if (child->ppid != task->id || !child->foreground_child)
                signal_task(task, 2);
        }
        task = task->next;
    } while (task != ready_queue);
}

int task_kill(unsigned int pid, int signal) {
    if (pid == 0) return -1;
    if (signal != 0 && signal != 2 && signal != 9) return -1;
    struct task* iter = ready_queue;
    if (!iter) return -1;
    do {
        if (iter->id == pid) {
            if (!iter->page_dir) return -1; // Kernel threads are outside the user signal API.
            // Permission check: only root may signal arbitrary processes,
            // everyone else is restricted to their own processes.
            if (current_task && current_task->euid != 0 &&
                iter->uid != current_task->euid &&
                iter->uid != current_task->uid) {
                return -1;
            }
            if (signal == 0) return 0;
            unsigned int flags = irq_save();
            signal_task(iter, signal);
            irq_restore(flags);
            return 0;
        }
        iter = iter->next;
    } while (iter != ready_queue);
    return -1;
}

struct process_info {
    unsigned int id;
    int state;
    char name[32];
};

int task_get_processes(void* buffer, int max_count) {
    struct process_info* info = (struct process_info*)buffer;
    if (!info || max_count <= 0) return -1;
    
    struct task* iter = ready_queue;
    if (!iter) return 0;
    
    int count = 0;
    do {
        info[count].id = iter->id;
        info[count].state = iter->state;
        
        int i;
        for (i = 0; i < 31 && iter->name[i]; i++) {
            info[count].name[i] = iter->name[i];
        }
        while (i < 32) info[count].name[i++] = '\0';
        
        count++;
        iter = iter->next;
    } while (iter != ready_queue && count < max_count);
    
    // Zombies live outside the ready ring but are still visible to ps.
    for (iter = zombie_list; iter && count < max_count; iter = iter->znext) {
        info[count].id = iter->id;
        info[count].state = iter->state;
        
        int i;
        for (i = 0; i < 31 && iter->name[i]; i++) {
            info[count].name[i] = iter->name[i];
        }
        while (i < 32) info[count].name[i++] = '\0';
        
        count++;
    }
    
    return count;
}
