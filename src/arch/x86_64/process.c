#include "process.h"
#include "lib/lib.h"

// Retain only the wait record after exit. The scheduler releases the stack,
// page tables and private frames independently of when the parent calls wait.
static struct process* processes;
static unsigned int next_pid = 2; // The boot and idle tasks are outside the signal API.

static void install_image(struct process* p, const struct image* image,
                          struct interrupt_frame* frame, const char* path) {
    strncpy(p->name, path, sizeof(p->name) - 1);
    p->name[sizeof(p->name) - 1] = 0;
    p->heap_start = p->heap_end = image->heap;
    *frame = (struct interrupt_frame){
        .cs = USER_CS, .ss = USER_SS, .rip = image->entry, .rsp = image->stack,
        .rflags = 0x202, .rdi = image->argc, .rsi = image->argv,
    };
}

static struct process* new_process(pte_t* root) {
    struct process* p = kmalloc(sizeof(*p));
    struct task* task = p ? allocate_task(NULL, NULL, root) : NULL;
    if (!task) {
        kfree(p);
        destroy_address_space(root);
        return NULL;
    }
    *p = (struct process){.task = task, .parent = current_task, .mask = 022};
    if (current_task->process) {
        p->uid = current_task->process->uid;
        p->gid = current_task->process->gid;
        p->mask = current_task->process->mask;
    }
    task->process = p;
    return p;
}

static struct process* find_process(unsigned int pid) {
    for (struct process* p = processes; p; p = p->next)
        if ((unsigned int)p->pid == pid) return p;
    return NULL;
}

static int publish(struct process* p) {
    uintptr_t flags = irq_save();
    int pid;
    do {
        pid = next_pid++;
        if (next_pid > __INT_MAX__) next_pid = 2;
    } while (find_process(pid));
    p->pid = pid;
    p->next = processes;
    processes = p;
    enqueue_task(p->task);
    irq_restore(flags);
    return pid;
}

int launch_process(const char* path, const char* args) {
    struct image image;
    if (!load_image(&image, path, args)) return -1;
    struct process* p = new_process(image.root);
    if (!p) return -1;
    install_image(p, &image, p->task->frame, path);
    return publish(p);
}

int fork_process(const struct interrupt_frame* frame) {
    pte_t* root = clone_address_space(current_task->root, frame->rsp, &current_task->signal);
    if (!root) return -1;
    struct process* p = new_process(root);
    if (!p) return -1;
    const struct process* parent = current_task->process;
    p->heap_start = parent->heap_start;
    p->heap_end = parent->heap_end;
    memcpy(p->name, parent->name, sizeof(p->name));
    *p->task->frame = *frame;
    p->task->frame->rax = 0;
    asm volatile("fxsave64 %0" : "=m"(p->task->fx));
    return publish(p);
}

int exec_process(struct interrupt_frame* frame, const char* path, const char* args) {
    struct image image;
    if (!load_image(&image, path, args)) return -1;

    // Publish the new image and its return frame in one scheduler-visible step.
    uintptr_t flags = irq_save();
    pte_t* old = current_task->root;
    current_task->root = image.root;
    activate_address_space(image.root);
    install_image(current_task->process, &image, frame, path);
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
    if (child && child->parent == current_task) {
        while (child->task && !current_task->signal) {
            current_task->waiting = child;
            current_task->state = WAITING;
            yield();
            current_task->waiting = NULL;
        }
        if (!child->task) {
            status = child->status;
            reap(child);
        }
    }
    irq_restore(flags);
    return status;
}

// Interrupts are disabled while updating the family and run queue.
static void finish(struct process* p, int status) {
    struct task* task = p->task;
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
    task->process = NULL;
    task->state = EXITED;
    if (!p->parent) reap(p);
    else if (p->parent->waiting == p) p->parent->state = RUNNABLE;
}

void process_exit(int status) {
    asm volatile("cli" ::: "memory");
    finish(current_task->process, status);
    yield();
    __builtin_unreachable();
}

int signal_process(unsigned int pid, int signal) {
    if (signal != 0 && signal != 2 && signal != 9) return -1;
    uintptr_t flags = irq_save();
    struct process* p = find_process(pid);
    unsigned int uid = current_task->process->uid;
    if (!p || !p->task || (uid && uid != p->uid)) {
        irq_restore(flags);
        return -1;
    }
    struct task* target = p->task;
    if (signal && target != current_task && target->frame->cs == USER_CS) {
        finish(p, 128 + signal);
        discard_task(target);
    } else if (signal) {
        // A blocked or preempted syscall must unwind its own kernel stack.
        if (target->signal != 9) target->signal = signal;
        target->state = RUNNABLE;
    }
    irq_restore(flags);
    return 0;
}

int list_processes(struct process_info* buffer, int capacity) {
    uintptr_t flags = irq_save();
    int count = 0;
    for (struct process* p = processes; p && count < capacity; p = p->next) {
        if (!p->task) continue;
        struct process_info* info = &buffer[count++];
        info->id = p->pid;
        if (p->task == current_task) info->state = TASK_RUNNING;
        else info->state = p->task->state == RUNNABLE ? TASK_READY : TASK_SLEEPING;
        memcpy(info->name, p->name, sizeof(info->name));
    }
    irq_restore(flags);
    return count;
}
