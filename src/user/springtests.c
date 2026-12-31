#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/thread.h"
#include "lib/syscall_raw.h"

#define CHECK(expr) do { if (!(expr)) { print("Spring test failed: " #expr "\n"); exit(1); } } while (0)

static unsigned used_kib(void) {
    struct system_info info;
    CHECK(!get_system_info(&info));
    return info.memory_used_kib;
}

static struct st_stats stats(void) {
    struct st_stats info;
    CHECK(!st_stats(&info));
    return info;
}

static void increment(void* arg) {
    (*(unsigned*)arg)++;
}

static void context(void* arg) {
    unsigned i = (uintptr_t)arg;
    st_id id = st_current();
    CHECK(id && !st_local() && !st_set_local(arg));
    CHECK(st_run() < 0 && st_shutdown() < 0 && st_join(id) < 0);
    uint16_t cw, want = 0x37f | (i % 4) << 10;
    unsigned mxcsr, control = 0x1f80 | (i % 4) << 13;
    asm volatile("fnstcw %0; stmxcsr %1" : "=m"(cw), "=m"(mxcsr));
    CHECK(cw == 0x37f && mxcsr == 0x1f80);
    asm volatile("fldcw %0; ldmxcsr %1; fildl %2" :: "m"(want), "m"(control), "m"(i) : "st");
    for (unsigned j = 0; j < 80; j++) {
        unsigned actual;
        CHECK(!st_yield());
        asm volatile("fnstcw %0; stmxcsr %1; fistl %2" : "=m"(cw), "=m"(mxcsr), "=m"(actual));
        CHECK(actual == i && cw == want && mxcsr == control);
        CHECK(st_current() == id && st_local() == arg && thread_id() == 0);
    }
    asm volatile("fninit" ::: "st");
}

static void contexts(void) {
    CHECK(st_run() < 0 && !st_current() && !st_spawn(context, NULL));
    CHECK(st_init(ST_MAX_WORKERS + 1) < 0 && !st_init(1) && st_init(1) < 0);
    CHECK(!st_spawn(NULL, NULL) && !st_spawn_sized(context, NULL, 0));
    CHECK(!st_spawn_sized(context, NULL, ST_DEFAULT_STACK + 1));
    CHECK(st_yield() < 0 && st_sleep(1) < 0 && st_set_local(NULL) < 0);
    CHECK(st_join(0) < 0 && st_join(~0ull) < 0 && !st_run());
    for (unsigned i = 1; i <= 16; i++) CHECK(st_spawn(context, (void*)(uintptr_t)i));
    CHECK(!st_run() && stats().yields == 16 * 80);
    CHECK(!st_shutdown());
    print("SPRING_CONTEXT_OK\n");
}

static st_id pair[2];
static unsigned joined, cycle, value;
static void join_peer(void* arg) {
    if (st_join(pair[(uintptr_t)arg ^ 1])) cycle++;
    else joined++;
}

static void fan_in(void* arg) {
    CHECK(!st_join(*(st_id*)arg) && value == 1);
    joined++;
}

static void nested(void* arg) {
    st_id child = st_spawn(increment, arg);
    CHECK(child && !st_join(child));
}

static void joins(void) {
    CHECK(!st_init(1));
    for (uintptr_t i = 0; i < 2; i++) CHECK((pair[i] = st_spawn(join_peer, (void*)i)));
    CHECK(!st_run() && joined == 1 && cycle == 1);
    st_id parent = st_spawn(nested, &value);
    CHECK(parent);
    for (unsigned i = 0; i < 200; i++) CHECK(st_spawn(fan_in, &parent));
    CHECK(!st_join(parent) && value == 1 && stats().ready == 200);
    CHECK(!st_run() && joined == 201 && !stats().waiting);
    st_id previous = 0;
    for (unsigned i = 0; i < 256; i++) {
        st_id next = st_spawn(increment, &value);
        CHECK(next && next != previous);
        if (previous) CHECK(!st_join(previous) && value == i + 1);
        CHECK(!st_join(next) && value == i + 2);
        previous = next;
    }
    CHECK(stats().cache_hits >= 255 && !st_shutdown());
    CHECK(!st_init(1) && st_join(previous) < 0 && !st_shutdown());
    print("SPRING_JOIN_OK\n");
}

static unsigned awake;
static void sleeper(void* arg) {
    unsigned ms = (uintptr_t)arg;
    uint64_t start = raw_syscall0(SYS_MONOTONIC_MS);
    CHECK(!st_sleep(ms));
    CHECK(raw_syscall0(SYS_MONOTONIC_MS) >= start + ms);
    awake++;
}

static void producer(void* arg) {
    (void)arg;
    unsigned n = 0;
    // Force table expansion with timers pending.
    for (unsigned i = 0; i < 300; i++) CHECK(st_spawn(increment, &n));
    while (n < 300 || !awake) CHECK(!st_yield());
}

static void timers(void) {
    CHECK(!st_init(1));
    for (unsigned i = 0; i < 50; i++)
        CHECK(st_spawn(sleeper, (void*)(uintptr_t)(10 + (i * 13) % 70)));
    CHECK(st_spawn(producer, NULL));
    CHECK(!st_run() && awake == 50 && !stats().sleeping && !st_shutdown());
    print("SPRING_TIMERS_OK\n");
}

static __attribute__((noinline)) void deep(unsigned n, unsigned seed) {
    volatile unsigned char frame[6144];
    for (unsigned i = 0; i < sizeof(frame); i += 97) frame[i] = seed + i + n;
    if (n) deep(n - 1, seed);
    else CHECK(!st_yield());
    for (unsigned i = 0; i < sizeof(frame); i += 97)
        CHECK(frame[i] == (unsigned char)(seed + i + n));
}

static void grow(void* arg) {
    unsigned char buf[32768];
    int fd = open("/message.txt");
    CHECK(fd >= 0 && read(fd, (char*)buf, 2) == 2 && !close(fd));
    CHECK(buf[0] == 'H' && buf[1] == 'e');
    deep(70, (uintptr_t)arg);
    CHECK(buf[1] == 'e');
}

static int native(void* arg) {
    (void)arg;
    uintptr_t top = raw_syscall2(SYS_STACK_CREATE, STACK_MAX_SLOTS - 1, 4096);
    CHECK(top && !raw_syscall2(SYS_STACK_RELEASE, top, 0));
    return 17;
}

static void untouched(void* arg) {
    (void)arg;
    // No push or store touches the new frame before getcwd validates it.
    uintptr_t result = 14, first;
    asm volatile("sub $16384, %%rsp; mov %%rsp, %%rdi; syscall; "
                 "movzbq (%%rsp), %1; add $16384, %%rsp"
                 : "+a"(result), "=d"(first) : "S"(16)
                 : "rdi", "rcx", "r11", "memory", "cc");
    CHECK(!result && first == '/');
    uintptr_t top;
    asm volatile("mov %%rsp, %0" : "=r"(top));
    top = (top + 4095) & ~4095ul;
    CHECK(raw_syscall2(SYS_STACK_RELEASE, top, 0) == (uintptr_t)-1);
}

static void stacks(void) {
    CHECK(!raw_syscall2(SYS_STACK_CREATE, STACK_MAX_SLOTS, 4096));
    CHECK(!raw_syscall2(SYS_STACK_CREATE, 0, 4097));
    CHECK(!raw_syscall2(SYS_STACK_CREATE, 0, 1ul << 40));
    CHECK(raw_syscall2(SYS_STACK_RELEASE, 0, 0) == (uintptr_t)-1);
    int tid = thread_create(native, NULL), status;
    CHECK(tid > 0 && !thread_join(tid, &status) && status == 17);
    unsigned before = used_kib();
    CHECK(!st_init(1) && st_spawn(untouched, NULL));
    tid = thread_create(native, NULL);
    CHECK(tid > 0 && !thread_join(tid, &status) && status == 17);
    for (unsigned i = 0; i < 4; i++) CHECK(st_spawn(grow, (void*)(uintptr_t)i));
    CHECK(used_kib() < before + 128);
    CHECK(!st_run() && !st_shutdown() && used_kib() < before + 64);
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!st_init(1) && st_spawn_sized(grow, NULL, 64 * 1024));
        st_run();
        exit(1);
    }
    CHECK(wait(pid) == 139);
    // A native stack cannot grow a different stack by writing through a pointer.
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        uintptr_t top = raw_syscall2(SYS_STACK_CREATE, 0, STACK_MAX_BYTES);
        CHECK(top && !raw_syscall2(SYS_STACK_CREATE, 0, 4096));
        *(volatile char*)(top - 4097) = 1;
        exit(1);
    }
    CHECK(wait(pid) == 139);
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        uintptr_t top = raw_syscall2(SYS_STACK_CREATE, STACK_MAX_SLOTS - 1, 4096);
        CHECK(top);
        *(volatile char*)(top - 16) = (char)0xc3;
        ((void (*)(void))(top - 16))();
        exit(1);
    }
    CHECK(wait(pid) == 139); // NX
    print("SPRING_STACK_OK\n");
}

static void clone(void* arg) {
    (void)arg;
    volatile int local = 42;
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        local = 99;
        deep(15, 11);
        CHECK(local == 99);
        exit(27);
    }
    CHECK(wait(pid) == 27 && local == 42);
    deep(15, 55);
}

static int ring, input[2];
static void submit(void* arg) {
    (void)arg;
    // Use a lower page far from the switch frame. Leave a pending read
    // when the callback returns, so this stack must be quarantined.
    char buf[16384];
    struct uring_sqe sqe = {.op = URING_OP_READ, .fd = input[0], .buf = buf, .len = 1};
    CHECK(!uring_submit(ring, &sqe));
}

static void continuous(void* arg) {
    (void)arg;
    for (unsigned i = 0; i < 32; i++) {
        st_id sender = st_spawn(submit, NULL);
        CHECK(sender && !st_join(sender) && stats().retired == 1);
        CHECK(write(input[1], "x", 1) == 1);
        struct uring_cqe cqe;
        CHECK(uring_wait(ring, &cqe, 1, 2000) == 1 && cqe.res == 1);
        unsigned value = 0;
        st_id next = st_spawn(increment, &value);
        CHECK(next && !st_join(next) && value == 1 && !stats().retired);
    }
    print("SPRING_CONTINUOUS_OK\n");
}

static void replace_image(void* arg) {
    (void)arg;
    exec("/bin/springtests.elf", "springtests from-exec");
    exit(1);
}

static void signal_parent(void* arg) {
    (void)arg;
    CHECK(stats().sleeping == 128);
    CHECK(write(input[1], "r", 1) == 1);
    CHECK(!st_sleep(60000));
    exit(1);
}

static void process_cleanup(void) {
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!st_init(1) && st_spawn(replace_image, NULL));
        st_run();
        exit(1);
    }
    CHECK(wait(pid) == 37);
    CHECK(!pipe(input));
    unsigned before = used_kib();
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!close(input[0]) && !st_init(1));
        for (unsigned i = 0; i < 128; i++) CHECK(st_spawn(sleeper, (void*)60000));
        CHECK(st_spawn(signal_parent, NULL) && !st_run());
        exit(1);
    }
    char ready;
    CHECK(!close(input[1]) && read(input[0], &ready, 1) == 1 && ready == 'r');
    CHECK(!kill(pid, 9) && wait(pid) == 137 && !close(input[0]));
    CHECK(used_kib() < before + 64);
    print("SPRING_CLEANUP_OK\n");
}

static void lifetime(void) {
    CHECK(!st_init(1) && st_spawn(clone, NULL));
    CHECK(!st_run() && !st_shutdown());
    print("SPRING_COW_OK\n");
    CHECK(!pipe(input) && (ring = uring_create(1)) >= 0);
    CHECK(!st_init(1) && st_spawn(submit, NULL) && !st_run());
    CHECK(stats().retired == 1 && !stats().cached && st_shutdown() < 0);
    CHECK(st_spawn(increment, &value) && !st_run() && !stats().cache_hits);
    struct uring_cqe cqe;
    CHECK(uring_wait(ring, &cqe, 1, 10) == 0 && st_shutdown() < 0);
    CHECK(write(input[1], "x", 1) == 1);
    CHECK(uring_wait(ring, &cqe, 1, 2000) == 1 && cqe.res == 1);
    CHECK(st_spawn(continuous, NULL) && !st_run());
    CHECK(!st_shutdown() && !uring_free(ring));
    CHECK(!close(input[0]) && !close(input[1]));
    print("SPRING_URING_OK\n");
}

static unsigned tasks, rounds, progress;
static void runner(void* arg) {
    unsigned i = (uintptr_t)arg;
    volatile unsigned cookie = i ^ 0x51aff1;
    // This test checks exact FIFO order at voluntary suspension points.
    // The guard belongs to this Spring and must survive explicit yields.
    CHECK(!st_preempt_disable());
    for (unsigned n = 0; n < rounds; n++) {
        CHECK(progress++ == n * tasks + i);
        CHECK(!st_yield() && cookie == (i ^ 0x51aff1));
    }
    CHECK(!st_preempt_enable());
}

static void number(unsigned value) {
    char text[12] = {0};
    unsigned cursor = sizeof(text) - 1;
    do {
        text[--cursor] = '0' + value % 10;
        value /= 10;
    } while (value);
    print(text + cursor);
}

static void stress(unsigned memory) {
    tasks = memory > 900 * 1024 ? 100000 : memory > 100 * 1024 ? 10000 : 512;
    rounds = tasks == 512 ? 200 : 1000000 / tasks;
    unsigned baseline = used_kib();
    CHECK(!st_init(1));
    for (unsigned i = 0; i < tasks; i++) CHECK(st_spawn(runner, (void*)(uintptr_t)i));
    CHECK(stats().ready == tasks && !progress);
    unsigned cost = used_kib() - baseline;
    CHECK(cost < tasks * 8 + 128);
    CHECK(!st_run());
    struct st_stats s = stats();
    CHECK(s.completed == tasks && s.peak == tasks && !s.live && !s.retired);
    CHECK(s.yields == tasks * rounds && s.dispatches == s.yields + tasks);
    CHECK(progress == s.yields && !st_shutdown());
    CHECK(used_kib() <= baseline + 128 + tasks / 8);
    print("Springtrap live="); number(tasks);
    print(" yields="); number(progress);
    print(" growth_kib="); number(cost);
    print("\n");
    if (tasks == 100000) {
        // Put every task through the deadline heap at least once.
        awake = 0;
        CHECK(!st_init(1));
        for (unsigned i = 0; i < tasks; i++)
            CHECK(st_spawn(sleeper, (void*)(uintptr_t)(10 + i % 80)));
        CHECK(!st_run() && awake == tasks && !st_shutdown());
        print("SPRING_100000_OK\n");
    }
    print("SPRING_LOAD_OK\n");
}

static void pressure(void) {
    CHECK(!st_init(1));
    unsigned count = 0;
    while (st_spawn(increment, &count)) {}
    unsigned total = stats().live;
    CHECK(total > 100 && !st_spawn(increment, &count));
    CHECK(!st_run() && total == count && !st_shutdown());
    CHECK(!st_init(1) && st_spawn(grow, NULL) && !st_run() && !st_shutdown());
    print("SPRING_OOM_OK\n");
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "from-exec")) {
        CHECK(!st_init(1) && st_spawn(increment, &value) && !st_run());
        CHECK(value == 1 && !st_shutdown());
        return 37;
    }
    struct system_info info;
    CHECK(!get_system_info(&info));
    contexts();
    joins();
    timers();
    stacks();
    lifetime();
    process_cleanup();
    stress(info.memory_total_kib);
    if (info.memory_total_kib <= 16384) pressure();
    return 0;
}
