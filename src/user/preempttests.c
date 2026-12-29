#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CHECK(expr) do { if (!(expr)) { \
    static const char message[] = "preemption failed: " #expr "\n"; \
    raw_syscall3(7, 1, (uintptr_t)message, sizeof(message) - 1); exit(1); \
} } while (0)

static struct st_stats stats(void) {
    struct st_stats s;
    CHECK(!st_stats(&s));
    return s;
}

static _Atomic unsigned release;
static unsigned saved;

// A sibling must run on this very worker to end the loop. MOV and JRCXZ
// preserve flags. Both CF and DF must survive every timer interruption.
static void registers(void* arg) {
    (void)arg;
    unsigned long flags, v, x, y;
    double fp;
    asm volatile(
        "fld1; movabs $0x1234fedc5678abcd, %%r11; movq %%r11, %%xmm15;"
        "mov $12345, %%r8; std; stc;"
        "1: mov (%[addr]), %%ecx; jrcxz 1b;"
        "pushfq; popq %[flags]; cld;"
        "mov %%r11, %[v]; movq %%xmm15, %[x]; mov %%r8, %[y]; fstpl %[fp]"
        : [flags]"=&r"(flags), [v]"=&r"(v), [x]"=&r"(x), [y]"=&r"(y), [fp]"=m"(fp)
        : [addr]"r"(&release)
        : "r11", "r8", "rcx", "xmm15", "st", "cc", "memory");
    CHECK((flags & 0x401) == 0x401 && v == 0x1234fedc5678abcdul);
    CHECK(x == v && y == 12345 && fp == 1.0);
    saved++;
}

static void clobber(void* arg) {
    (void)arg;
    for (unsigned i = 0; i < 3; i++) {
        asm volatile("pxor %%xmm15, %%xmm15; fninit" ::: "xmm15", "memory");
        CHECK(!st_sleep(20));
    }
    release = 1;
}

extern char __spring_text_begin[], __spring_text_end[];
extern void st_tick(void);

static void registration(void) {
    // Invalid replacements must leave the live worker registration intact.
    static unsigned char slot[SPRING_TICK_SLOT_BYTES] __attribute__((aligned(16)));
    uintptr_t begin = (uintptr_t)__spring_text_begin, end = (uintptr_t)__spring_text_end;
    uintptr_t handler = (uintptr_t)st_tick, buffer = (uintptr_t)slot;
    CHECK(raw_syscall4(SYS_SPRING_TICK, end, begin, handler, buffer) == (uintptr_t)-1);
    CHECK(raw_syscall4(SYS_SPRING_TICK, begin, end, begin, buffer) == (uintptr_t)-1);
    CHECK(raw_syscall4(SYS_SPRING_TICK, begin, end, buffer, buffer) == (uintptr_t)-1);
    CHECK(raw_syscall4(SYS_SPRING_TICK, begin, end, handler, buffer + 1) == (uintptr_t)-1);
    CHECK(raw_syscall4(SYS_SPRING_TICK, begin, end, handler, handler & ~15ul) == (uintptr_t)-1);
    print("PREEMPT_ABI_OK\n");
}

static void context(void) {
    uint64_t before = stats().preemptions;
    release = saved = 0;
    CHECK(st_spawn_sized(registers, NULL, 4096) && st_spawn(clobber, NULL));
    CHECK(!st_run() && saved == 1 && stats().preemptions >= before + 3);
    print("PREEMPT_CONTEXT_OK\n");
}

static void forever(void* arg) {
    (void)arg;
    for (;;) asm volatile("pause");
}

static st_id victim;
static int ends[2];

static void timer_io(void* arg) {
    (void)arg;
    char byte;
    CHECK(st_read_timeout(ends[0], &byte, 1, 30) == ST_TIMEOUT);
    CHECK(!st_sleep(30));
    CHECK(!st_cancel(victim) && !st_join(victim));
    CHECK(st_cancel(victim) == -1);
}

static void single(void) {
    CHECK(!pipe(ends));
    uint64_t before = stats().forced_exits;
    victim = st_spawn(forever, NULL);
    CHECK(victim && st_spawn(timer_io, NULL) && !st_run());
    CHECK(stats().forced_exits == before + 1 && !stats().io_waiting);
    CHECK(!close(ends[0]) && !close(ends[1]));
    print("PREEMPT_IO_OK\n");
}

static thread_mutex gate = THREAD_MUTEX_INIT;
static _Atomic unsigned stage;

static void spin_ticks(void) {
    uint64_t start = raw_syscall0(SYS_MONOTONIC_MS);
    do {
        for (unsigned i = 0; i < 2048; i++) asm volatile("pause");
    } while (raw_syscall0(SYS_MONOTONIC_MS) - start < 70);
}

static void guarded(void* arg) {
    (void)arg;
    CHECK(st_preempt_enable() == -1);
    CHECK(!st_preempt_disable() && !st_preempt_disable() && !st_preempt_enable());
    stage = 1;
    spin_ticks();
    CHECK(stage == 1);
    thread_mutex_lock(&gate);
    CHECK(!st_preempt_enable());
    spin_ticks();
    CHECK(stage == 1);
    stage = 2;
    thread_mutex_unlock(&gate);
    while (stage != 3) asm volatile("pause");
}

static void contender(void* arg) {
    (void)arg;
    thread_mutex_lock(&gate);
    CHECK(stage == 2);
    stage = 3;
    thread_mutex_unlock(&gate);
}

static void guards(void) {
    CHECK(st_preempt_enable() < 0 && st_preempt_disable() < 0);
    CHECK(st_spawn(guarded, NULL) && st_spawn(contender, NULL));
    thread_mutex_lock(&gate);
    CHECK(st_run() < 0);
    thread_mutex_unlock(&gate);
    CHECK(!st_run());
    CHECK(stage == 3 && !thread_mutex_held());
    print("PREEMPT_GUARD_OK\n");
}

static void quick(void* arg) {
    (void)arg;
    CHECK(!st_sleep(20));
}

// An external join pauses the whole drive. Retain the interrupted stack
// across that pause, then accept cancellation from the idle leader.
static void paused(void) {
    uint64_t count = stats().forced_exits;
    victim = st_spawn(forever, NULL);
    st_id short_job = st_spawn(quick, NULL);
    CHECK(victim && short_job && !st_join(short_job));
    CHECK(stats().live == 1 && stats().ready == 1 && !st_cancel(victim));
    CHECK(!st_run() && stats().forced_exits == count + 1);
    print("PREEMPT_PAUSE_OK\n");
}

static void branch(void* arg) {
    (void)arg;
    CHECK(st_spawn(forever, NULL));
    forever(NULL);
}

static void parent(void* arg) {
    (void)arg;
    CHECK(st_scope(branch, NULL) == ST_CANCELLED);
}

static void scope_stop(void* arg) {
    (void)arg;
    CHECK(!st_sleep(40));
    CHECK(!st_cancel(victim) && !st_join(victim));
}

static void scope(void) {
    uint64_t count = stats().forced_exits;
    victim = st_spawn(parent, NULL);
    CHECK(victim && st_spawn(scope_stop, NULL) && !st_run());
    CHECK(!stats().scope_waiting && stats().forced_exits == count + 2);
    print("PREEMPT_SCOPE_OK\n");
}

static void cow(void) {
    // Fork an idle one-worker pool. Each process must get a private
    // capture slot and keep its upcall after COW faults.
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        context();
        CHECK(!st_shutdown());
        exit(23);
    }
    context();
    CHECK(wait(pid) == 23);
    print("PREEMPT_FORK_OK\n");
}

static unsigned cpus;
static _Atomic unsigned arrived, started, seen;
static st_id spinners[ST_MAX_WORKERS];

// No controller exists until each worker has entered the barrier. Once
// released every worker runs an infinite, pinned loop with no calls.
static void stop_all(void* arg) {
    (void)arg;
    while (started != cpus) CHECK(!st_yield());
    CHECK(!st_sleep(40));
    for (unsigned i = 0; i < cpus; i++) CHECK(!st_cancel(spinners[i]));
    for (unsigned i = 0; i < cpus; i++) CHECK(!st_join(spinners[i]));
}

static void occupy(void* arg) {
    (void)arg;
    unsigned worker = st_worker_id();
    CHECK(worker < cpus && !st_pin());
    seen |= 1u << worker;
    if (++arrived == cpus) {
        CHECK(st_spawn(stop_all, NULL));
        CHECK(futex_wake(&arrived, ~0u) >= 0);
    } else {
        unsigned n;
        while ((n = arrived) < cpus) {
            int r = futex_wait(&arrived, n, 10000);
            CHECK(!r || r == FUTEX_CHANGED);
        }
    }
    started++;
    forever(NULL);
}

static void load(void) {
    cpus = thread_cpu_count();
    CHECK(!st_init(ST_AUTO) && stats().workers == cpus);
    for (unsigned round = 0; round < 4; round++) {
        struct st_stats before = stats();
        started = arrived = seen = 0;
        for (unsigned i = 0; i < cpus; i++) CHECK((spinners[i] = st_spawn(occupy, NULL)));
        CHECK(!st_run() && started == cpus && seen == (~0u >> (32 - cpus)));
        struct st_stats after = stats();
        CHECK(after.forced_exits - before.forced_exits == cpus);
        CHECK(after.preemptions - before.preemptions >= 2 * cpus);
        CHECK(after.cancellations - before.cancellations == cpus);
        CHECK(!after.live && !after.ready && !after.waiting && !after.retired);
        CHECK(after.spawned == after.completed);
    }
    CHECK(!st_shutdown());
    print("PREEMPT_LOAD_OK\n");
}

int main(void) {
    CHECK(!st_init(1));
    registration();
    context();
    guards();
    paused();
    single();
    scope();
    cow();
    CHECK(!st_shutdown());
    load();
    return 0;
}
