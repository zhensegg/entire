#include "service_config.h"
#include "services.h"
#include "log.h"
#include "arch/x86_64/process.h"
#include "drivers/pit/pit.h"
#include "drivers/serial/serial.h"
#include "lib/lib.h"

// Stable for the whole boot. Network cleanup can outlive a generation.
// One manager owns launches and reaping. All shared transitions run under
// the scheduler lock, never held over loading an ELF from disk.
static struct service_graph graph;
static int manager_online;
static struct fs_context files = { .cwd = "/", .umask = 0077 };

static uint64_t ticks(unsigned ms) {
    return ((uint64_t)ms * PIT_TICKS_PER_SECOND + 999) / 1000;
}

static void services_changed(void) {
    wakeup_tasks_waiting_for_io(&graph);
}

static int available(const struct service* s) {
    if (!s->wanted || s->recycle) return 0;
    return s->state == SERVICE_DONE || (s->state == SERVICE_RUNNING &&
           s->quota.leader_pid && !s->quota.stopping);
}

static int prerequisites(const struct service* s) {
    for (unsigned bits = s->ancestors; bits; bits &= bits - 1)
        if (!available(&graph.units[__builtin_ctz(bits)])) return 0;
    return 1;
}

static int services_admit(const struct service_quota* q) {
    const struct service* s = q->service;
    return !s || (s->wanted && !s->recycle && prerequisites(s));
}

// Timestamp publication and exit on the CPU performing the transition.
// The manager may be waiting on disk while another service becomes ready.
int services_publish(struct service_quota* q, int pid) {
    if (q->members || !services_admit(q)) return 0;
    q->leader_pid = pid;
    journal_service(q, pid, "started uid", q->uid);
    q->stopping = q->notified = 0;
    struct service* s = q->service;
    if (s) {
        s->pid = pid;
        s->stop_deadline = 0;
        s->started = get_ticks64();
        s->deadline = s->started + ticks(s->timeout_ms);
        s->state = s->type == SIMPLE ? SERVICE_RUNNING : SERVICE_STARTING;
    }
    return 1;
}

void services_exited(struct service_quota* q) {
    struct service* s = q->service;
    if (s && !q->leader_pid) {
        if (s->state == SERVICE_STARTING && get_ticks64() >= s->deadline) s->timed_out = 1;
        s->state = SERVICE_STOPPING;
        services_changed();
    }
}

int services_can_manage(void) {
    if (!current_task->euid) return 1;
    const struct service_quota* q = current_task->quota;
    return q && q->service && q->service->may_manage && current_task->euid == q->uid;
}

int services_stopping(void) {
    uintptr_t flags = irq_save();
    const struct service_quota* q = current_task->quota;
    int state = q ? q->stopping != GROUP_RUNNING : -1;
    irq_restore(flags);
    return state;
}

int services_notify(void) {
    struct service_quota* q = current_task->quota;
    uintptr_t flags = irq_save();
    int ok = q && q->leader_pid == current_task->process->pid &&
             !q->stopping && !q->notified && services_admit(q);
    struct service* s = q ? q->service : NULL;
    if (s && (s->type == ONESHOT || (s->type == NOTIFY && s->deadline &&
                                     get_ticks64() >= s->deadline))) ok = 0;
    if (ok) {
        q->notified = 1;
        journal_service(q, q->leader_pid, "ready uid", q->uid);
        if (s) {
            s->state = SERVICE_RUNNING;
            services_changed();
        }
    }
    irq_restore(flags);
    return ok ? 0 : -1;
}

int services_info(unsigned index, struct service_info* info) {
    if (!graph.count) return -1;
    if (index >= graph.count) return 0;
    uintptr_t flags = irq_save();
    const struct service* s = &graph.units[index];
    *info = (struct service_info){
        .state = s->state, .pid = s->quota.leader_pid, .status = s->status,
        .uid = s->quota.uid, .usage = s->quota.usage, .members = s->quota.members,
        .attempts = s->attempts, .failures = s->failures, .dependencies = s->requires
    };
    strcpy(info->name, s->name);
    irq_restore(flags);
    return 1;
}

int services_control(const char* name, unsigned action) {
    int index = service_index(&graph, name);
    if (index < 0 || action > SERVICE_RESTART) return -1;
    uintptr_t flags = irq_save();
    struct service* target = &graph.units[index];
    const char* command = action == SERVICE_START ? "start" :
                          action == SERVICE_STOP ? "stop" : "restart";
    journal_service(&target->quota, target->pid, command, target->attempts);
    if (action != SERVICE_START) {
        unsigned mask = target->dependents | (1u << index);
        for (; mask; mask &= mask - 1) graph.units[__builtin_ctz(mask)].recycle = 1;
    }
    if (action == SERVICE_STOP) {
        target->wanted = 0;
    } else {
        unsigned mask = target->ancestors | (1u << index);
        for (; mask; mask &= mask - 1) {
            struct service* s = &graph.units[__builtin_ctz(mask)];
            if (!s->wanted || s == target) {
                s->wanted = 1;
                s->streak = 0;
                if (!s->pid && s->state != SERVICE_DONE) s->state = SERVICE_BLOCKED;
            }
        }
    }
    services_changed();
    irq_restore(flags);
    return 0;
}

static void completed(struct service* s, int status, uint64_t now) {
    journal_service(&s->quota, s->pid, "exit status", status);
    s->pid = 0;
    s->status = status;
    if (!s->wanted || s->recycle) {
        s->state = SERVICE_STOPPED;
        return;
    }
    int failed = status != 0 || (s->type == NOTIFY && !s->quota.notified);
    if (failed) s->failures++;
    if (now - s->started >= 60 * PIT_TICKS_PER_SECOND) s->streak = 0;
    if (!failed && s->type == ONESHOT) {
        s->state = SERVICE_DONE;
        return;
    }
    if (s->restart == NEVER || (!failed && s->restart == ON_FAILURE) ||
        s->streak >= s->retries) {
        s->wanted = 0;
        s->state = failed ? SERVICE_FAILED : SERVICE_STOPPED;
        return;
    }
    unsigned delay = 250u << (s->streak < 6 ? s->streak : 6);
    if (s->streak < __UINT32_MAX__ - 1) s->streak++;
    journal_service(&s->quota, 0, "restart delay_ms", delay);
    s->deadline = now + ticks(delay);
    s->state = SERVICE_BACKOFF;
}

// Enforce deadlines even when the manager is waiting on an ELF or disk I/O.
void services_watchdog(void) {
    uintptr_t flags = irq_save();
    if (!manager_online) { irq_restore(flags); return; }
    uint64_t now = get_ticks64();
    for (unsigned i = 0; i < graph.count; i++) {
        struct service* s = &graph.units[i];
        if (s->quota.stopping == GROUP_DRAINING && now >= s->stop_deadline) {
            journal_service(&s->quota, s->pid, "stop timeout_ms", s->stop_timeout_ms);
            stop_service_group(&s->quota);
        }
    }
    irq_restore(flags);
}

static void collect(uint64_t now) {
    for (unsigned i = 0; i < graph.count; i++) {
        struct service* s = &graph.units[i];
        if (!s->pid) continue;
        if (!s->quota.members) {
            // The leader is a zombie and all descendants have unwound.
            // wait_for_task cannot block here.
            int status = wait_for_task(s->pid);
            completed(s, s->timed_out ? -2 : status, now);
        } else if (s->state == SERVICE_STARTING && now >= s->deadline) {
            journal_service(&s->quota, s->pid, "startup timeout_ms", s->timeout_ms);
            s->timed_out = 1;
            s->state = SERVICE_STOPPING;
            stop_service_group(&s->quota);
        }
    }
}

// Mark the whole affected subtree in reverse order. A requested stop waits
// for dependents to drain before signalling their provider. A crashed
// provider also waits for the old consumers before it can be relaunched.
static unsigned drain(uint64_t now) {
    unsigned active = 0;
    for (unsigned n = graph.count; n; n--) {
        unsigned i = graph.order[n - 1];
        struct service* s = &graph.units[i];
        if (s->pid) active |= 1u << i;
        if (!s->recycle && (!s->wanted || prerequisites(s))) continue;
        if (s->pid) {
            s->recycle = 1;
            s->state = SERVICE_STOPPING;
            if (!(s->dependents & active) && !s->quota.stopping) {
                journal_service(&s->quota, s->pid, "stopping members", s->quota.members);
                s->quota.stopping = GROUP_DRAINING;
                s->stop_deadline = now + ticks(s->stop_timeout_ms);
            }
        } else if (s->recycle || s->state == SERVICE_DONE) {
            s->state = s->wanted ? SERVICE_BLOCKED : SERVICE_STOPPED;
            s->recycle = 0;
        }
    }
    return active;
}

static void manage(void* unused) {
    (void)unused;
    for (;;) {
        uintptr_t flags = irq_save();
        uint64_t now = get_ticks64(), next = 0;
        collect(now);
        unsigned active = drain(now);
        struct service* launch = NULL;
        for (unsigned n = 0; n < graph.count; n++) {
            struct service* s = &graph.units[graph.order[n]];
            if (!s->wanted || s->state == SERVICE_DONE) continue;
            if (s->state == SERVICE_STARTING ||
                (s->state == SERVICE_BACKOFF && now < s->deadline)) {
                if (!next || next > s->deadline) next = s->deadline;
                continue;
            }
            if (s->pid) continue;
            if (!prerequisites(s) || (s->dependents & active)) {
                s->state = SERVICE_BLOCKED;
                continue;
            }
            launch = s;
            break;
        }
        if (!launch) {
            // The lock spans the predicate and park. A concurrent ready,
            // exit or control request can never slip between the two.
            if (next) sleep_on_io_until(&graph, (unsigned)next);
            else sleep_on_io(&graph);
            irq_restore(flags);
            continue;
        }
        launch->state = SERVICE_STARTING;
        launch->attempts++;
        launch->timed_out = 0;
        launch->started = now;
        launch->deadline = 0;
        launch->quota.notified = 0;
        irq_restore(flags);

        int pid = launch_service(launch->path, launch->args, &launch->quota);
        if (pid < 0) {
            flags = irq_save();
            if (!services_admit(&launch->quota)) launch->recycle = 1;
            completed(launch, -1, get_ticks64());
            irq_restore(flags);
        }
    }
}

int services_start(void) {
    if (read_services(&graph) < 0) return -1;
    // Keep service descriptors independent of the login console and of any
    // transient files opened by the boot task while loading another ELF.
    struct fs_context* saved = current_task->files;
    current_task->files = &files;
    int ok = fs_service_console() == 0;
    current_task->files = saved;
    struct task* manager = ok ? allocate_task(manage, NULL, NULL) : NULL;
    if (!manager) {
        fs_close_context(&files);
        return -1;
    }
    for (unsigned i = 0; i < graph.count; i++)
        journal_register(&graph.units[i].quota, graph.units[i].name);
    journal_system("service manager started");
    manager->files = &files;
    uintptr_t flags = irq_save();
    manager_online = 1;
    enqueue_task(manager);
    irq_restore(flags);
    serial_write("entire: service manager started\n");
    return 0;
}
