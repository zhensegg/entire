#include "user_stack.h"
#include "kernel/uring.h"
#include "kernel/services.h"
#include "lib/lib.h"

// Retain only the wait record after exit. The scheduler releases the stack,
// page tables and private frames independently of when the parent calls wait.
static struct process* processes;
static _Atomic unsigned int console_pid;
static unsigned int next_pid = 2; // The boot and idle tasks are outside the signal API.

static void install_image(struct process* p, const struct image* image,
                          struct interrupt_frame* frame, const char* path) {
    strncpy(p->name, path, sizeof(p->name) - 1);
    p->name[sizeof(p->name) - 1] = 0;
    p->heap_start = p->heap_end = image->heap;
    if (!p->headless && (image->stat.mode & 04000)) p->task->euid = image->stat.uid;
    if (!p->headless && (image->stat.mode & 02000)) p->task->egid = image->stat.gid;
    *frame = (struct interrupt_frame){
        .cs = USER_CS, .ss = USER_SS, .rip = image->entry, .rsp = image->stack,
        .rflags = 0x202, .rdi = image->argc, .rsi = image->argv,
    };
}

static struct process* new_process(pte_t* root) {
    struct service_quota* quota = pmm_owner(root);
    struct process* p = kmalloc_owned(sizeof(*p), quota);
    struct task* task = p ? allocate_user_task(root, quota) : NULL;
    if (!task) {
        kfree(p);
        destroy_address_space(root);
        return NULL;
    }
    *p = (struct process){.task = task, .parent = current_task};
    task->files = &p->files;
    if (fs_init_context(task->files, current_task->files, task->quota) < 0) {
        release_task(task);
        kfree(p);
        return NULL;
    }
    task->euid = current_task->euid;
    task->egid = current_task->egid;
    p->files.umask = current_task->files->umask;
    task->console_session = current_task->console_session;
    fs_copy_cwd(p->files.cwd);
    if (current_task->process) {
        p->headless = current_task->process->headless;
        p->uid = current_task->process->uid;
        p->gid = current_task->process->gid;
    }
    task->process = p;
    return p;
}

static struct process* find_process(unsigned int pid) {
    for (struct process* p = processes; p; p = p->next)
        if ((unsigned int)p->pid == pid) return p;
    return NULL;
}

static int publish(struct process* p, int console) {
    uintptr_t flags = irq_save();
    int pid;
    do {
        pid = next_pid++;
        if (next_pid > __INT_MAX__) next_pid = 2;
    } while (find_process(pid));
    p->pid = pid;
    struct service_quota* q = p->task->quota;
    if (q) {
        if (!current_task->process) {
            // ELF loading can sleep. A prerequisite may have exited or the
            // administrator may have stopped this group in the meantime.
            if (!services_publish(q, pid)) {
                irq_restore(flags);
                fs_close_context(p->task->files);
                release_task(p->task);
                kfree(p);
                return -1;
            }
            p->task->cpu = q->cpu_base;
        } else if (q->stopping) {
            // A fork already copying its descriptors missed the stop scan.
            p->task->signal = 9;
        }
        q->members++;
    } else {
        if (console) console_pid = p->task->console_session = pid;
        // A logout may have interrupted a fork while it was copying descriptors.
        if (p->task->console_session != console_pid) p->task->signal = 9;
    }
    p->next = processes;
    processes = p;
    // Bounded round robin, including non-power-of-two CPU counts. Keep
    // kernel workers on the BSP and start siblings on the next CPU.
    if (current_task->process) {
        unsigned count = quota_cpus(p->task->quota);
        current_task->child_offset = (current_task->child_offset + 1) % count;
        p->task->cpu = quota_place(q, current_task->cpu, current_task->child_offset);
    }
    enqueue_task(p->task);
    irq_restore(flags);
    return pid;
}

static int launch(const char* path, const char* args, int console, struct service_quota* service) {
    struct image image;
    if (!load_image(&image, path, args, service ? service : current_task->quota)) return -1;
    if (service && (image.stat.uid || (image.stat.mode & 0177777u) != 0100755u)) {
        destroy_address_space(image.page_dir);
        return -1;
    }
    struct process* p = new_process(image.page_dir);
    if (!p) return -1;
    fs_forget_springs(&p->files);
    install_image(p, &image, p->task->frame, path);
    if (service) {
        // Start unprivileged before the first instruction. Session teardown
        // also stops descendants if the supervised leader dies.
        p->headless = 1;
        p->uid = p->task->euid = service->uid;
        p->gid = p->task->egid = service->uid;
        p->files.umask = 0077;
    }
    return publish(p, console);
}

int launch_process(const char* path, const char* args, int console) {
    return launch(path, args, console, NULL);
}

int launch_service(const char* path, const char* args, struct service_quota* quota) {
    if (!quota || !service_identity(quota->uid)) return -1;
    return launch(path, args, 0, quota);
}

int fork_process(const struct interrupt_frame* frame) {
    uintptr_t flags = irq_save();
    current_task->fork_in_progress = 1;
    irq_restore(flags);
    pte_t* root = clone_address_space(current_task->page_dir, frame->rsp, &current_task->signal);
    flags = irq_save();
    current_task->fork_in_progress = 0;
    irq_restore(flags);
    if (!root) return -1;
    struct process* p = new_process(root);
    if (!p) return -1;
    const struct process* parent = current_task->process;
    if (clone_user_stacks(p, parent) < 0) {
        fs_close_context(p->task->files);
        release_task(p->task);
        kfree(p);
        return -1;
    }
    p->heap_start = parent->heap_start;
    p->heap_end = parent->heap_end;
    p->task->fs_base = current_task->fs_base;
    p->task->tick = current_task->tick;
    memcpy(p->name, parent->name, sizeof(p->name));
    *p->task->frame = *frame;
    p->task->frame->rax = 0;
    asm volatile("fxsave64 %0" : "=m"(p->task->fx));
    p->task->foreground_child = frame->rax == 34;
    return publish(p, 0);
}

int exec_process(struct interrupt_frame* frame, const char* path, const char* args) {
    struct image image;
    if (!load_image(&image, path, args, current_task->quota)) return -1;

    fs_forget_springs(current_task->files);
    // Publish the new image and its return frame in one scheduler-visible step.
    uintptr_t flags = irq_save();
    uring_release_task(current_task);
    forget_user_stacks(current_task->process);
    pte_t* old = current_task->page_dir;
    current_task->page_dir = image.page_dir;
    activate_address_space(image.page_dir);
    install_image(current_task->process, &image, frame, path);
    current_task->tick = (struct spring_tick){0};
    current_task->fs_base = 0;
    set_fs_base(0);
    reset_fx();
    irq_restore(flags);
    destroy_address_space(old);
    return 0;
}

static void reap(struct process* p) {
    struct process** link = &processes;
    while (*link != p) link = &(*link)->next;
    *link = p->next;
    kfree(p);
}

int wait_for_task(int pid) {
    uintptr_t flags = irq_save();
    struct process* child = find_process(pid);
    int status = -1;
    struct task* leader = current_task->process ? current_task->process->task : current_task;
    if (child && child->parent == leader && !child->waiter) {
        child->waiter = current_task;
        while (child->task && !current_task->signal) {
            current_task->state = WAITING;
            yield();
        }
        child->waiter = NULL;
        if (!child->task) {
            status = child->status;
            reap(child);
        }
    }
    irq_restore(flags);
    return status;
}

static void interrupt_task(struct task* task, unsigned int signal) {
    if (task->signal != 9) task->signal = signal;
    task->state = RUNNABLE;
    stop_workers(task->process, signal);
}

void stop_service_group(struct service_quota* q) {
    q->stopping = 1;
    for (struct process* p = processes; p; p = p->next)
        if (p->task && p->task->quota == q) interrupt_task(p->task, 9);
}

static int foreground(struct task* task) {
    while (task && task->process && task->foreground_child) {
        task = task->process->parent;
        if (task && task->process && (unsigned int)task->process->pid == console_pid) return 1;
    }
    return 0;
}

int task_console_can_read_for(const struct task* task) {
    if (!task->process) return 1;
    uintptr_t flags = irq_save();
    int allowed = !task->process->headless && console_pid && task->console_session == console_pid &&
                  ((unsigned int)task->process->pid == console_pid || foreground(task->process->task));
    irq_restore(flags);
    return allowed;
}

int task_console_can_write_for(const struct task* task) {
    return !task->process || (!task->process->headless && task->console_session == console_pid);
}

int task_console_can_read(void) {
    return task_console_can_read_for(current_task);
}

int task_console_can_write(void) {
    return task_console_can_write_for(current_task);
}

// Called by IRQ1. Interrupt the leaves of the foreground pipeline only.
void task_interrupt_console(void) {
    if (!console_pid) return;
    for (struct process* p = processes; p; p = p->next) {
        if (!foreground(p->task)) continue;
        struct process* child = processes;
        while (child && !(child->parent == p->task && child->task && child->task->foreground_child))
            child = child->next;
        if (!child) interrupt_task(p->task, 2);
    }
}

// Interrupts are disabled while updating the family and run queue.
static void finish(struct process* p, int status) {
    struct task* task = p->task;
    uring_release_task(task);
    free_threads(p);
    forget_user_stacks(p);
    fs_close_context(task->files);
    if ((unsigned int)p->pid == console_pid) {
        for (struct process* job = processes; job; job = job->next)
            if (job->task && job->task != task && job->task->console_session == console_pid)
                interrupt_task(job->task, 9);
        console_pid = 0;
    }
    for (struct process* child = processes; child; ) {
        struct process* next = child->next;
        if (child->parent == task) {
            child->parent = NULL;
            if (!child->task) reap(child);
        }
        child = next;
    }
    p->status = status;
    p->task = NULL;
    struct service_quota* q = task->quota;
    if (q) {
        q->members--;
        if (q->leader_pid == p->pid) {
            q->leader_pid = 0;
            stop_service_group(q);
        }
        services_exited(q);
        if (!q->members) wakeup_tasks_waiting_for_io(q);
    }
    task->process = NULL;
    task->state = EXITED;
    if (!p->parent) reap(p);
    else if (p->waiter) p->waiter->state = RUNNABLE;
}

void process_exit(int status) {
    (void)irq_save();
    struct process* p = current_task->process;
    if (!p->exiting) {
        p->exiting = 1;
        p->status = status;
        interrupt_task(p->task, 9);
    }
    if (current_task != p->task) thread_exit_native(status);
    // Suspended syscalls own their stacks and file references. Never tear
    // down a remote address space or free a worker out from under them.
    while (p->live_workers) {
        current_task->state = WAITING;
        yield();
    }
    finish(p, p->status);
    yield();
    __builtin_unreachable();
}

int signal_process(unsigned int pid, int signal) {
    if (signal != 0 && signal != 2 && signal != 9) return -1;
    uintptr_t flags = irq_save();
    struct process* p = find_process(pid);
    unsigned int uid = current_task->process->uid;
    if (!p || !p->task || (current_task->euid &&
        (current_task->quota != p->task->quota || (current_task->euid != p->uid && uid != p->uid)))) {
        irq_restore(flags);
        return -1;
    }
    struct task* target = p->task;
    if (signal && !p->threads && !target->running && target->frame->cs == USER_CS) {
        finish(p, 128 + signal);
        discard_task(target);
    } else if (signal) {
        // A blocked or preempted syscall must unwind its own kernel stack.
        interrupt_task(target, signal);
    }
    irq_restore(flags);
    return 0;
}

int list_processes(struct process_info* buffer, int capacity) {
    uintptr_t flags = irq_save();
    int count = 0;
    for (struct process* p = processes; p && count < capacity; p = p->next) {
        struct process_info* info = &buffer[count++];
        info->id = p->pid;
        info->state = process_state(p);
        memcpy(info->name, p->name, sizeof(info->name));
    }
    irq_restore(flags);
    return count;
}
