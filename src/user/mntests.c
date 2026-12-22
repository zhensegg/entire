#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/thread.h"
#include "lib/syscall_raw.h"

#define CHECK(expr) do { if (!(expr)) { print("M:N test failed: " #expr "\n"); exit(1); } } while (0)

static unsigned cpus;

static struct st_stats stats(void) {
    struct st_stats s;
    CHECK(!st_stats(&s));
    return s;
}

static void number(uint64_t n) {
    char digits[21] = {0};
    unsigned i = sizeof(digits) - 1;
    do {
        digits[--i] = '0' + n % 10;
        n /= 10;
    } while (n);
    print(digits + i);
}

static void signal(_Atomic unsigned* word) {
    (*word)++;
    CHECK(futex_wake(word, ~0u) >= 0);
}

static void await(_Atomic unsigned* word, unsigned wanted) {
    unsigned seen;
    while ((seen = *word) < wanted) {
        int result = futex_wait(word, seen, 10000);
        CHECK(!result || result == FUTEX_CHANGED);
    }
}

// Use a native barrier to require N distinct concurrent workers. A single
// worker running the same number of callbacks sequentially cannot pass.
static _Atomic unsigned arrived;
static unsigned apic[ST_MAX_WORKERS];

static void barrier(void* arg) {
    (void)arg;
    unsigned index = st_worker_id();
    CHECK(index < cpus && st_unpin() < 0 && !st_pin() && !st_pin());
    unsigned leaf = 1, id;
    asm volatile("cpuid" : "+a"(leaf), "=b"(id) :: "rcx", "rdx", "memory");
    apic[index] = id >> 24;
    signal(&arrived);
    await(&arrived, cpus);
    int tid = thread_id();
    CHECK(!st_yield() && !st_unpin() && !st_sleep(10));
    CHECK((unsigned)st_worker_id() == index && thread_id() == tid && !st_unpin());
}

static void burst(void* arg) {
    (void)arg;
    // Let idle workers park before a single producer creates all the work.
    CHECK(!st_sleep(20));
    for (unsigned i = 0; i < cpus; i++) CHECK(st_spawn(barrier, NULL));
}

static void topology(void) {
    CHECK(stats().workers == cpus && st_spawn(burst, NULL));
    CHECK(!st_run() && arrived == cpus && stats().active_workers == cpus);
    CHECK(cpus == 1 || stats().stolen >= cpus - 1);
    for (unsigned i = 0; i < cpus; i++)
        for (unsigned j = 0; j < i; j++) CHECK(apic[i] != apic[j]);
    print("MN_CPUS_"); number(cpus); print("_OK\n");
}

// Keep the peer occupied until the original worker has switched off
// migrant's stack and started blocker. Only stealing can break the cycle.
static _Atomic unsigned peer_ready, blocked, moved;

static void peer(void* arg) {
    (void)arg;
    signal(&peer_ready);
    await(&blocked, 1);
}

static void blocker(void* arg) {
    (void)arg;
    signal(&blocked);
    await(&moved, 1);
}

static void migrant(void* arg) {
    (void)arg;
    volatile unsigned char data[16384];
    int from = st_worker_id();
    st_id id = st_current();
    await(&peer_ready, 1);
    CHECK(!st_set_local((void*)data) && st_spawn(blocker, NULL));
    for (unsigned i = 0; i < sizeof(data); i += 83) data[i] = i;
    unsigned short mode = 0xb7f, actual;
    unsigned mxcsr = 0x5f80, after;
    asm volatile("fldcw %0; ldmxcsr %1" :: "m"(mode), "m"(mxcsr));
    CHECK(!st_yield());
    asm volatile("fnstcw %0; stmxcsr %1" : "=m"(actual), "=m"(after));
    CHECK(mode == actual && mxcsr == after && st_current() == id);
    CHECK(st_worker_id() != from && st_local() == data);
    for (unsigned i = 0; i < sizeof(data); i += 83) CHECK(data[i] == (unsigned char)i);
    signal(&moved);
}

static void migration(void) {
    CHECK(st_worker_id() < 0 && st_pin() < 0 && st_unpin() < 0);
    CHECK(!st_init(2) && st_spawn(migrant, NULL) && st_spawn(peer, NULL));
    CHECK(!st_run() && stats().migrations && !st_shutdown());
    print("MN_MIGRATE_OK\n");
}

// A sibling must not trim or unmap buffers retained by another worker.
static int pipes[2];
static _Atomic unsigned submitted, drained;

static int borrower(void* arg) {
    int ring = uring_create(1);
    struct uring_sqe sqe = {.op = URING_OP_READ, .fd = pipes[0], .buf = arg, .len = 1};
    CHECK(ring >= 0 && !uring_submit(ring, &sqe));
    signal(&submitted);
    await(&drained, 1);
    struct uring_cqe cqe;
    CHECK(uring_wait(ring, &cqe, 1, 2000) == 1 && cqe.res == 1);
    CHECK(*(char*)arg == 'Z' && !uring_free(ring));
    return 17;
}

static int waiting(void* arg) {
    return futex_wait(arg, 0, 10000);
}

static void pins(void) {
    uintptr_t top = raw_syscall2(SYS_STACK_CREATE, 0, STACK_MAX_BYTES);
    CHECK(top && !pipe(pipes));
    int tid = thread_create(borrower, (void*)(top - 16)), result;
    CHECK(tid > 0);
    await(&submitted, 1);
    CHECK(raw_syscall2(SYS_STACK_RELEASE, top, 1) == (uintptr_t)-1);
    CHECK(raw_syscall2(SYS_STACK_RELEASE, top, 0) == (uintptr_t)-1);
    CHECK(write(pipes[1], "Z", 1) == 1);
    signal(&drained);
    CHECK(!thread_join(tid, &result) && result == 17);
    CHECK(!close(pipes[0]) && !close(pipes[1]));
    _Atomic unsigned* word = (void*)(top - 32);
    tid = thread_create(waiting, word);
    CHECK(tid > 0);
    // Trimming to one page leaves the word mapped before wait starts.
    for (unsigned i = 0; !raw_syscall2(SYS_STACK_RELEASE, top, 1); i++) {
        CHECK(i < 100);
        sleep(10);
    }
    CHECK(raw_syscall2(SYS_STACK_RELEASE, top, 0) == (uintptr_t)-1);
    CHECK(futex_wake(word, 1) == 1 && !thread_join(tid, &result) && !result);
    CHECK(!raw_syscall2(SYS_STACK_RELEASE, top, 0));
    print("MN_PINS_OK\n");
}

#define CHAIN 64
static st_id ids[CHAIN];
static _Atomic unsigned cycles, joined;

static void cycle(void* arg) {
    unsigned i = (uintptr_t)arg;
    if (st_join(ids[(i + 1) % CHAIN])) cycles++;
    else joined++;
}

static void child(void* arg) {
    CHECK(!st_sleep(10));
    *(unsigned*)arg = 123;
}

static void spawn_join(void* arg) {
    (void)arg;
    unsigned value = 0;
    int origin = st_worker_id();
    CHECK(!st_pin());
    st_id id = st_spawn(child, &value);
    CHECK(id && !st_join(id) && value == 123 && !st_join(id));
    CHECK(st_worker_id() == origin && !st_unpin());
}

static void joins(void) {
    for (uintptr_t i = 0; i < CHAIN; i++) CHECK((ids[i] = st_spawn(cycle, (void*)i)));
    CHECK(!st_join(ids[0]) && !st_run() && cycles == 1 && joined == CHAIN - 1);
    for (unsigned i = 0; i < 128; i++) CHECK(st_spawn(spawn_join, NULL));
    CHECK(!st_run() && !stats().live && !stats().waiting && !stats().sleeping);
    print("MN_JOIN_OK\n");
}

static _Atomic unsigned fans, published;
static st_id release_id;

static void release_waiters(void* arg) {
    (void)arg;
    while (fans < 128) CHECK(!st_yield());
    published = 1;
}

static void fan(void* arg) {
    (void)arg;
    fans++;
    CHECK(!st_join(release_id) && published == 1);
}

// Repeatedly stop the pool at an external join with unrelated work
// outstanding. No worker may still be touching callbacks when it returns.
static _Atomic unsigned ticks, finish_loop;

static void loop(void* arg) {
    (void)arg;
    while (!finish_loop) {
        ticks++;
        CHECK(!st_yield());
    }
}

static void once(void* arg) {
    (void)arg;
    while (!ticks) CHECK(!st_yield());
}

static void phases(void) {
    release_id = st_spawn(release_waiters, NULL);
    CHECK(release_id);
    for (unsigned i = 0; i < 128; i++) CHECK(st_spawn(fan, NULL));
    CHECK(!st_run() && published && fans == 128);
    CHECK(st_spawn(loop, NULL));
    for (unsigned i = 0; i < 8; i++) {
        st_id target = st_spawn(once, NULL);
        CHECK(target && !st_join(target));
        unsigned saved = ticks;
        CHECK(stats().live == 1 && stats().ready == 1);
        if (!i) sleep(20);
        CHECK(saved == ticks);
    }
    finish_loop = 1;
    CHECK(!st_run() && !stats().live);
    print("MN_PHASES_OK\n");
}

static void wait_forever(void* arg) {
    (void)arg;
    CHECK(!st_sleep(60000));
    exit(1);
}

static void announce(void* arg) {
    (void)arg;
    while (stats().sleeping != 128) CHECK(!st_yield());
    CHECK(write(pipes[1], "x", 1) == 1);
    wait_forever(NULL);
}

static void terminate(void) {
    CHECK(!pipe(pipes));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!close(pipes[0]) && !st_init(ST_AUTO));
        for (unsigned i = 0; i < 128; i++) CHECK(st_spawn(wait_forever, NULL));
        CHECK(st_spawn(announce, NULL) && !st_run());
        exit(1);
    }
    char byte;
    CHECK(!close(pipes[1]) && read(pipes[0], &byte, 1) == 1 && byte == 'x');
    CHECK(!kill(pid, 9) && wait(pid) == 137 && !close(pipes[0]));
}

static void partial_start(void) {
    struct system_info info;
    CHECK(!get_system_info(&info));
    if (info.memory_total_kib > 16384) return;
    // Leave room for a few workers, force a partial launch, then demand
    // both a successful brk shrink and a new pool in the same process.
    uintptr_t base = raw_syscall1(20, 0), end = base;
    while (info.memory_total_kib - info.memory_used_kib > 192) {
        unsigned left = info.memory_total_kib - info.memory_used_kib;
        end += left > 464 ? 256 * 1024 : 4096;
        CHECK(raw_syscall1(20, end) == end && !get_system_info(&info));
    }
    CHECK(st_init(16) < 0 && raw_syscall1(20, base) == base);
    CHECK(!st_init(2) && !st_shutdown());
    print("MN_PARTIAL_OK\n");
}

#define TASKS 1024
#define ROUNDS 1024
static _Atomic unsigned progress[TASKS], participants;
static void run(void* arg) {
    uintptr_t i = (uintptr_t)arg;
    st_id id = st_current();
    volatile unsigned cookie = i ^ 0xfedcb;
    unsigned seen = 0;
    CHECK(!st_set_local(&progress[i]));
    for (unsigned j = 0; j < ROUNDS; j++) {
        CHECK(progress[i]++ == j);
        CHECK(!st_yield() && st_current() == id && st_local() == &progress[i]);
        CHECK(cookie == (i ^ 0xfedcb));
        unsigned worker = st_worker_id();
        CHECK(worker < cpus);
        seen |= 1u << worker;
    }
    participants |= seen;
}

static void load(void) {
    struct st_stats before = stats();
    for (uintptr_t i = 0; i < TASKS; i++) CHECK(st_spawn(run, (void*)i));
    CHECK(stats().ready == TASKS);
    CHECK(!st_run());
    struct st_stats after = stats();
    CHECK(after.yields - before.yields == TASKS * ROUNDS);
    CHECK(after.completed - before.completed == TASKS && !after.live && !after.ready);
    CHECK(after.dispatches - before.dispatches == TASKS * (ROUNDS + 1));
    for (unsigned i = 0; i < TASKS; i++) CHECK(progress[i] == ROUNDS);
    unsigned active = 0;
    for (unsigned mask = participants; mask; mask &= mask - 1) active++;
    CHECK(active && (cpus == 1 || (active > 1 && after.stolen > before.stolen)));
    print("workers="); number(active);
    print(" stolen="); number(after.stolen - before.stolen);
    print(" migrations="); number(after.migrations - before.migrations);
    print(" yields="); number(after.yields - before.yields); print("\nMN_LOAD_OK\n");
}

int main(void) {
    cpus = thread_cpu_count();
    pins();
    migration();
    CHECK(!st_init(ST_AUTO));
    topology();
    joins();
    phases();
    load();
    CHECK(!st_shutdown());
    terminate();
    partial_start();
    print("MN_STOP_OK\n");
    return 0;
}
