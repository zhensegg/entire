#include "task.h"
#include "../drivers/pit/pit.h"
#include "../fs/fs.h"
#include "../lib/lib.h"

extern volatile unsigned int timer_ticks;

struct task* current_task = NULL;
static struct task* ready_queue = NULL;
static unsigned int next_task_id = 1;
static struct task* task_to_free = NULL;
// Tasks that exited but still hold their struct for wait() reaping.
// Singly linked through ->next (they are outside the ready ring).
static struct task* zombie_list = NULL;

// Kernel idle thread: keeps the scheduler's "find a runnable task" loop
// finite and parks the CPU with hlt when nothing else is ready.
static void idle_task_entry(void) {
    for (;;) {
        asm volatile("hlt");
    }
}

void tasking_init(void) {
    // Initialize the currently executing main thread.
    struct task* main_task = (struct task*)kmalloc(sizeof(struct task));
    main_task->id = 0;
    main_task->esp = 0; // Value assigned during the first context switch interrupt.
    main_task->kernel_stack = 0; // Ring 0 execution bypasses initial kernel stack requirement.
    main_task->page_dir = NULL; // Maintain kernel identity map without switching the page directory.
    main_task->state = TASK_RUNNING;
    main_task->sleep_ticks = 0;
    main_task->waiting_for_pid = 0;
    main_task->waiting_for_io = NULL;
    main_task->znext = NULL;
    main_task->pending_signals = 0;
    main_task->ppid = 0;
    main_task->exit_status = 0;
    main_task->uid = 0;
    main_task->euid = 0;
    main_task->gid = 0;
    main_task->egid = 0;
    main_task->umask = 022;
    for (int i = 0; i < 16; i++) main_task->fd_table[i] = NULL;
    strcpy(main_task->name, "kernel");
    main_task->next = main_task; // Circular queue implementation for round-robin scheduling.
    
    current_task = main_task;
    ready_queue = main_task;
    
    // Initialize standard file descriptors (0, 1, 2)
    extern int fs_open(const char* path);
    fs_open("/dev/tty0"); // 0: stdin
    fs_open("/dev/tty0"); // 1: stdout
    fs_open("/dev/tty0"); // 2: stderr
    
    struct task* idle = create_task(idle_task_entry);
    if (idle) {
        strcpy(idle->name, "idle");
    }
}

struct task* create_task(void (*entry_point)(void)) {
    // Prevent race conditions by disabling interrupts during task creation.
    asm volatile("cli");
    
    struct task* new_task = (struct task*)kmalloc(sizeof(struct task));
    new_task->id = next_task_id++;
    new_task->page_dir = NULL;
    new_task->state = TASK_READY;
    new_task->sleep_ticks = 0;
    new_task->waiting_for_pid = 0;
    new_task->waiting_for_io = NULL;
    new_task->znext = NULL;
    new_task->pending_signals = 0;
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
    for (int i = 0; i < 16; i++) new_task->fd_table[i] = NULL;
    new_task->name[0] = '\0';
    
    unsigned int* stack = (unsigned int*)pmm_alloc_pages(KERNEL_STACK_PAGES);
    
    unsigned int* stack_top = (unsigned int*)((unsigned int)stack + KERNEL_STACK_SIZE);
    
    // Simulate an interrupt context by pushing processor state and registers onto the stack.
    
    *(--stack_top) = 0x202;         // Enable interrupts via EFLAGS IF bit.
    *(--stack_top) = 0x08;         
    *(--stack_top) = (unsigned int)entry_point;
    
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    
    new_task->esp = (unsigned int)stack_top;
    new_task->kernel_stack = (unsigned int)stack + KERNEL_STACK_SIZE;
    
    struct task* last = ready_queue;
    while (last->next != ready_queue) {
        last = last->next;
    }
    last->next = new_task;
    new_task->next = ready_queue;
    
    asm volatile("sti");
    return new_task;
}

void create_user_task(void (*entry_point)(void)) {
    asm volatile("cli");
    
    struct task* new_task = (struct task*)kmalloc(sizeof(struct task));
    new_task->id = next_task_id++;
    new_task->page_dir = NULL;
    new_task->state = TASK_READY;
    new_task->sleep_ticks = 0;
    new_task->waiting_for_pid = 0;
    new_task->waiting_for_io = NULL;
    new_task->znext = NULL;
    new_task->pending_signals = 0;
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
    for (int i = 0; i < 16; i++) new_task->fd_table[i] = NULL;
    new_task->name[0] = '\0';
    
    unsigned int* kstack = (unsigned int*)pmm_alloc_pages(KERNEL_STACK_PAGES);
    unsigned int* ustack = (unsigned int*)pmm_alloc_page();
    
    unsigned int* stack_top = (unsigned int*)((unsigned int)kstack + KERNEL_STACK_SIZE);
    
    // User-mode data segment configuration.
    *(--stack_top) = 0x23;         
    *(--stack_top) = (unsigned int)ustack + 4096;
    *(--stack_top) = 0x202;        
    *(--stack_top) = 0x1B;          // User-mode code segment configuration.
    *(--stack_top) = (unsigned int)entry_point;
    
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    
    new_task->esp = (unsigned int)stack_top;
    new_task->kernel_stack = (unsigned int)kstack + KERNEL_STACK_SIZE;
    
    struct task* last = ready_queue;
    while (last->next != ready_queue) {
        last = last->next;
    }
    last->next = new_task;
    new_task->next = ready_queue;
    
    asm volatile("sti");
}

struct task* create_process(unsigned int* page_dir, unsigned int entry_point, unsigned int ustack_top) {
    asm volatile("cli");
    
    struct task* new_task = (struct task*)kmalloc(sizeof(struct task));
    new_task->id = next_task_id++;
    new_task->page_dir = page_dir;
    new_task->state = TASK_READY;
    new_task->sleep_ticks = 0;
    new_task->waiting_for_pid = 0;
    new_task->waiting_for_io = NULL;
    new_task->znext = NULL;
    new_task->pending_signals = 0;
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
    if (current_task) {
        for (int i = 0; i < 16; i++) {
            new_task->fd_table[i] = current_task->fd_table[i];
            if (new_task->fd_table[i]) {
                ((global_file_descriptor_t*)new_task->fd_table[i])->refcount++;
            }
        }
    } else {
        for (int i = 0; i < 16; i++) new_task->fd_table[i] = NULL;
    }
    new_task->name[0] = '\0';
    
    unsigned int* kstack = (unsigned int*)pmm_alloc_pages(KERNEL_STACK_PAGES);
    unsigned int* stack_top = (unsigned int*)((unsigned int)kstack + KERNEL_STACK_SIZE);
    
    *(--stack_top) = 0x23;         
    *(--stack_top) = ustack_top;   
    *(--stack_top) = 0x202;        
    *(--stack_top) = 0x1B;
    *(--stack_top) = entry_point;  
    
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    *(--stack_top) = 0;
    
    new_task->esp = (unsigned int)stack_top;
    new_task->kernel_stack = (unsigned int)kstack + KERNEL_STACK_SIZE;
    
    struct task* last = ready_queue;
    while (last->next != ready_queue) {
        last = last->next;
    }
    last->next = new_task;
    new_task->next = ready_queue;
    
    asm volatile("sti");
    return new_task;
}

// Release all file descriptors of a dying task. Must only be called while
// the task being cleaned up is still current_task (fs_close relies on it).
static void close_task_fds(struct task* t) {
    extern int fs_close(int fd);
    for (int i = 0; i < 16; i++) {
        if (t->fd_table[i]) {
            fs_close(i);
        }
    }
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

// True while the task is still linked into the ready queue. Used to make
// cached task pointers (e.g. the foreground TTY reader) safe to touch.
int task_is_alive(struct task* t) {
    if (!t || !ready_queue) return 0;
    struct task* iter = ready_queue;
    do {
        if (iter == t) return 1;
        iter = iter->next;
    } while (iter != ready_queue);
    return 0;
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

// Fully release a zombie: unlink from the zombie list and free every
// resource it still holds (address space, kernel stack, struct).
// Caller must hold interrupts disabled.
static int reap_task(struct task* t) {
    struct task** pp = &zombie_list;
    while (*pp && *pp != t) pp = &(*pp)->znext;
    if (!*pp) return -1;

    *pp = t->znext;

    unsigned int* pd = t->page_dir;
    if (pd) {
        for (int i = 32; i < 1024; i++) {
            if (pde_is_fb_shared(i)) continue;
            if (pd[i] & PAGE_PRESENT) {
                unsigned int* pt = (unsigned int*)(pd[i] & ~0xFFF);
                for (int j = 0; j < 1024; j++) {
                    if (pt[j] & PAGE_PRESENT) {
                        pmm_free_page((void*)(pt[j] & ~0xFFF));
                    }
                }
                pmm_free_page((void*)pt);
            }
        }
        pmm_free_page((void*)pd);
        t->page_dir = NULL;
    }
    if (t->kernel_stack) {
        for (int pg = 0; pg < KERNEL_STACK_PAGES; pg++) {
            pmm_free_page((void*)(t->kernel_stack - (pg + 1) * 4096));
        }
        t->kernel_stack = 0;
    }

    int status = t->exit_status;
    kfree(t);
    return status;
}

// Reap zombies orphaned by the death of their parent so background jobs
// nobody waits for do not leak their task structs.
static void orphan_sweep(unsigned int ppid) {
    struct task* iter = zombie_list;
    struct task* prev = NULL;
    while (iter) {
        struct task* next = iter->znext;
        if (iter->ppid == ppid) {
            if (prev) prev->znext = next;
            else zombie_list = next;
            iter->znext = NULL;
            reap_task(iter);
        } else {
            prev = iter;
        }
        iter = next;
    }
}

// Common exit path: record status, release resources that belong to the
// kernel rather than to scheduling, then either park the task as a
// ZOMBIE for its parent to reap, or hand it to the deferred freer.
// Must be called with t == current_task and interrupts disabled.
static void task_exit_common(struct task* t, int status) {
    t->exit_status = status;
    close_task_fds(t);
    orphan_sweep(t->id);

    unlink_task_from_queue(t);

    if (task_has_living_parent(t->ppid)) {
        t->state = TASK_ZOMBIE;
        t->next = zombie_list;
        zombie_list = t;
        wake_waiters_for_pid(t->id);
    } else {
        t->state = TASK_DEAD;
        task_to_free = t; // Struct freed by the timer handler on a later tick.
    }
}

void task_mark_current_dead(void) {
    struct task* dying = current_task;
    if (!dying) return;

    // 139 = 128 + SIGSEGV, matching Unix exit status conventions.
    task_exit_common(dying, 139);

    // Drop the dying address space before anyone else gets scheduled.
    asm volatile("mov %0, %%cr3" :: "r"(kernel_page_dir));
}

unsigned int timer_handler(unsigned int esp) {
    timer_ticks++;
    
    if (task_to_free && task_to_free != current_task) {
        // Execute task cleanup safely from an independent stack.
        unsigned int* pd = task_to_free->page_dir;
        if (pd) {
            for (int i = 32; i < 1024; i++) {
            if (pde_is_fb_shared(i)) continue;
                if (pd[i] & PAGE_PRESENT) {
                    unsigned int* pt = (unsigned int*)(pd[i] & ~0xFFF);
                    for (int j = 0; j < 1024; j++) {
                        if (pt[j] & PAGE_PRESENT) {
                            pmm_free_page((void*)(pt[j] & ~0xFFF));
                        }
                    }
                    pmm_free_page((void*)pt);
                }
            }
            pmm_free_page((void*)pd);
        }
        if (task_to_free->kernel_stack) {
            for (int pg = 0; pg < KERNEL_STACK_PAGES; pg++) {
                pmm_free_page((void*)(task_to_free->kernel_stack - (pg + 1) * 4096));
            }
        }
        kfree(task_to_free);
        task_to_free = NULL;
    }
    
    if (!current_task) {
        // Acknowledge hardware interrupt early if the scheduler is uninitialized.
        outb(0x20, 0x20);
        return esp;
    }
    
    if (current_task->pending_signals & (1u << 2)) { // SIGINT (bit N = signal N)
        // Fully detach the dying task here: close its descriptors, wake up
        // waiters and remove it from the ready queue. Freeing the struct
        // while it is still linked would leave dangling next pointers.
        task_exit_common(current_task, 130); // 128 + SIGINT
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
                if (iter->sleep_ticks > 0) iter->sleep_ticks--;
                if (iter->sleep_ticks == 0) iter->state = TASK_READY;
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
        outb(0x20, 0x20);
        return esp;
    }
    
    // State modification is omitted as kernel threads default to a ready state unless sleeping.
    
    current_task = next_task;
    
    // Update the TSS stack pointer for privilege level transitions.
    if (current_task->kernel_stack != 0) {
        set_kernel_stack(current_task->kernel_stack);
    }
    
    unsigned int current_pd;
    asm volatile("mov %%cr3, %0" : "=r"(current_pd));
    
    unsigned int target_pd = current_task->page_dir ? (unsigned int)current_task->page_dir : (unsigned int)kernel_page_dir;
    
    if (current_pd != target_pd) {
        asm volatile("mov %0, %%cr3" :: "r"(target_pd));
    }
    
    outb(0x20, 0x20);
    
    return current_task->esp;
}

void sleep(unsigned int ms) {
    // Calculate sleep ticks based on a 100 Hz timer frequency.
    unsigned int ticks = ms / 10;
    if (ticks == 0) ticks = 1;
    
    unsigned int flags = irq_save();
    current_task->sleep_ticks = ticks;
    current_task->state = TASK_SLEEPING;
    irq_restore(flags);
    
    yield();
}

void yield(void) {
    asm volatile("int $32"); // Trigger a software interrupt to invoke the scheduler.
}

void destroy_current_process(int status) {
    asm volatile("cli");
    task_exit_common(current_task, status);
    asm volatile("mov %0, %%cr3" :: "r"(kernel_page_dir));
    asm volatile("int $32");
    while(1);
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

int task_fork(unsigned int esp) {
    asm volatile("cli");
    struct task* parent = current_task;
    
    extern unsigned int* clone_address_space(unsigned int* current_pd);
    unsigned int* new_pd = clone_address_space(parent->page_dir);
    if (!new_pd) {
        asm volatile("sti");
        return -1;
    }
    
    struct task* child = (struct task*)kmalloc(sizeof(struct task));
    child->id = next_task_id++;
    child->page_dir = new_pd;
    child->state = TASK_READY;
    child->sleep_ticks = 0;
    child->waiting_for_pid = 0;
    child->waiting_for_io = NULL;
    child->znext = NULL;
    child->pending_signals = 0;
    child->ppid = parent->id;
    child->exit_status = 0;
    child->uid = parent->uid;
    child->euid = parent->euid;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->umask = parent->umask;
    child->heap_start = parent->heap_start;
    child->heap_end = parent->heap_end;
    
    for (int i = 0; i < 16; i++) {
        child->fd_table[i] = parent->fd_table[i];
        if (child->fd_table[i]) {
            int* refcount = (int*)child->fd_table[i] + 1; // Assuming refcount is the second field (after int used)
            (*refcount)++;
        }
    }
    
    unsigned int new_kstack_phys = (unsigned int)pmm_alloc_pages(KERNEL_STACK_PAGES);
    unsigned int scratch_vaddr = 0xE0000000;
    for (int pg = 0; pg < KERNEL_STACK_PAGES; pg++) {
        vmm_map_page_ex(parent->page_dir, scratch_vaddr + pg * 4096,
                        new_kstack_phys + pg * 4096, PAGE_PRESENT | PAGE_WRITE);
        asm volatile("invlpg (%0)" :: "r"(scratch_vaddr + pg * 4096) : "memory");
    }
    
    unsigned int parent_kstack_start = (parent->kernel_stack - KERNEL_STACK_SIZE);
    
    if (parent_kstack_start >= (128 * 1024 * 1024)) {
        extern void vga_print(const char*);
        vga_print("task_fork: parent_kstack_start is invalid or corrupted!\n");
        kfree(child);
        for (int pg = 0; pg < KERNEL_STACK_PAGES; pg++) {
            pmm_free_page((void*)(new_kstack_phys + pg * 4096));
        }
        for (int i = 32; i < 1024; i++) {
            if (pde_is_fb_shared(i)) continue;
            if (new_pd[i] & PAGE_PRESENT) {
                unsigned int* pt = (unsigned int*)(new_pd[i] & ~0xFFF);
                for (int j = 0; j < 1024; j++) {
                    if (pt[j] & PAGE_PRESENT) pmm_free_page((void*)(pt[j] & ~0xFFF));
                }
                pmm_free_page((void*)pt);
            }
        }
        pmm_free_page((void*)new_pd);
        asm volatile("sti");
        return -1;
    }
    
    extern void* memcpy(void* dest, const void* src, size_t n);
    memcpy((void*)scratch_vaddr, (void*)parent_kstack_start, KERNEL_STACK_SIZE);
    
    unsigned int esp_offset = esp - parent_kstack_start;
    child->kernel_stack = new_kstack_phys + KERNEL_STACK_SIZE;
    child->esp = new_kstack_phys + esp_offset;
    
    unsigned int* child_regs_eax = (unsigned int*)(scratch_vaddr + esp_offset + 28);
    *child_regs_eax = 0;
    
    for (int pg = 0; pg < KERNEL_STACK_PAGES; pg++) {
        vmm_map_page_ex(parent->page_dir, scratch_vaddr + pg * 4096, 0, 0);
        asm volatile("invlpg (%0)" :: "r"(scratch_vaddr + pg * 4096) : "memory");
    }
    
    struct task* last = ready_queue;
    while (last->next != ready_queue) {
        last = last->next;
    }
    last->next = child;
    child->next = ready_queue;
    
    asm volatile("sti");
    return child->id;
}

int task_kill(unsigned int pid, int signal) {
    if (pid == 0) return -1;
    if (signal < 0 || signal > 31) return -1;
    struct task* iter = ready_queue;
    if (!iter) return -1;
    do {
        if (iter->id == pid) {
            // Permission check: only root may signal arbitrary processes,
            // everyone else is restricted to their own processes.
            if (current_task && current_task->euid != 0 &&
                iter->uid != current_task->euid &&
                iter->uid != current_task->uid) {
                return -1;
            }
            iter->pending_signals |= (1 << signal);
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
        info[count].name[i] = '\0';
        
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
        info[count].name[i] = '\0';
        
        count++;
    }
    
    return count;
}
