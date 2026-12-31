#include "abi/stack.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CHECK(expr) do { if (!(expr)) { print("quota test failed: " #expr "\n"); exit(1); } } while (0)

enum { PAGE = 4096, LIMIT = 12, WORKERS = 8 };
static _Atomic unsigned ready, release_workers, progressed;
static _Atomic unsigned long deadline;

static struct service_usage usage(void) {
    struct service_usage u;
    CHECK(!get_service_usage(&u));
    CHECK(u.page_limit == 1024 && u.peak_pages <= u.page_limit);
    CHECK(u.fd_limit == LIMIT && u.peak_fds <= LIMIT);
    CHECK(thread_cpu_count() == (u.cpu_percent + 99) / 100);
    return u;
}

static void descriptors(void) {
    int pair[2];
    CHECK(dup2(1, 1000000) == 1000000);
    for (int i = 3; i < LIMIT - 2; i++) CHECK(open("/dev/null") == i);
    CHECK(pipe(pair) < 0 && usage().fds == LIMIT - 1);
    CHECK(open("/dev/null") == LIMIT - 2);
    CHECK(open("/dev/null") < 0 && dup2(1, 1000001) < 0);
    CHECK(dup2(2, 1000000) == 1000000 && usage().fds == LIMIT);
    unsigned long pages = usage().pages;
    CHECK(fork() < 0 && usage().pages == pages);
    CHECK(!close(1000000));
    for (int i = 3; i < LIMIT - 1; i++) CHECK(!close(i));
    CHECK(usage().fds == 3 && usage().fd_denials >= 4);
    CHECK(!pipe(pair) && !close(pair[0]) && !close(pair[1]));
}

static void pressure(uintptr_t base, unsigned long initial) {
    // Leave no page for a pipe arena, a native stack or a new Spring. Each
    // failed operation must leave the process able to shrink and try again.
    uintptr_t end = base;
    while (raw_syscall1(20, end + PAGE) == end + PAGE) end += PAGE;
    unsigned long full = usage().pages;
    CHECK(full >= 1023);
    int pair[2];
    CHECK(pipe(pair) < 0 && usage().fds == 3);
    CHECK(!raw_syscall2(SYS_STACK_CREATE, 0, STACK_MAX_BYTES));
    CHECK(fork() < 0 && usage().pages == full);
    CHECK(raw_syscall1(20, base) == base && usage().pages == initial);
    uintptr_t stack = raw_syscall2(SYS_STACK_CREATE, 0, STACK_MAX_BYTES);
    CHECK(stack && usage().pages > initial);
    CHECK(!raw_syscall2(SYS_STACK_RELEASE, stack, 0) && usage().pages == initial);
    CHECK(!pipe(pair) && usage().pages > initial);
    CHECK(!close(pair[1]) && !close(pair[0]) && usage().pages == initial);
}

static void memory(void) {
    uintptr_t base = raw_syscall1(20, 0);
    unsigned long initial = usage().pages;
    CHECK(raw_syscall1(20, base + 5 * 1024 * 1024) == (uintptr_t)-1);
    CHECK(raw_syscall1(20, 0) == base && usage().pages == initial);
    CHECK(usage().peak_pages == 1024 && usage().page_denials);
    pressure(base, initial);
    uintptr_t end = base + PAGE * 512;
    CHECK(raw_syscall1(20, end) == end);
    volatile char* bytes = (void*)base;
    bytes[0] = 7;
    unsigned long shared = usage().pages;
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        struct service_usage before = usage();
        CHECK(before.fds == 6 && before.pages < shared + 64);
        bytes[0] = 9;
        CHECK(usage().pages == before.pages + 1);
        CHECK(raw_syscall1(20, end + PAGE * 512) == (uintptr_t)-1);
        CHECK(usage().pages == before.pages + 1);
        exec("/bin/quotatests.elf", "quotatests inherited");
        exit(1);
    }
    CHECK(wait(child) == 23 && bytes[0] == 7);
    CHECK(usage().pages == shared && usage().fds == 3);
    CHECK(raw_syscall1(20, base) == base && usage().pages == initial);
    int socket = open("/net/tcp/ctl");
    CHECK(socket >= 0 && usage().pages > initial);
    CHECK(!close(socket) && usage().pages == initial);
}

static unsigned long now(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

static int compete(void* arg) {
    (void)arg;
    int fds[LIMIT], n = 0;
    while (n < LIMIT && (fds[n] = open("/dev/null")) >= 0) n++;
    ready++;
    futex_wake(&ready, ~0u);
    while (!release_workers) futex_wait(&release_workers, 0, 1000);
    // Every CPU-bound sibling must get a turn before the first one stops.
    if (now() < deadline) progressed++;
    while (now() < deadline)
        for (int i = 0; i < 2048; i++) asm volatile("" ::: "memory");
    for (int i = 0; i < n; i++) CHECK(!close(fds[i]));
    return n;
}

static void concurrent(void) {
    int threads[WORKERS];
    for (unsigned i = 0; i < WORKERS; i++) {
        threads[i] = thread_create(compete, NULL);
        CHECK(threads[i] > 0);
    }
    unsigned n;
    while ((n = ready) < WORKERS) futex_wait(&ready, n, 1000);
    struct service_usage before = usage();
    CHECK(before.fds == LIMIT);
    unsigned long start = now();
    deadline = start + 1000;
    release_workers = 1;
    futex_wake(&release_workers, ~0u);
    int total = 0;
    for (unsigned i = 0; i < WORKERS; i++) {
        int status;
        CHECK(!thread_join(threads[i], &status));
        total += status;
    }
    struct service_usage after = usage();
    CHECK(total == LIMIT - 3 && after.fds == 3);
    CHECK(progressed == WORKERS);
    unsigned long ticks = after.cpu_ticks - before.cpu_ticks;
    unsigned long elapsed = (now() - start) / 10;
    // Allow delayed timer delivery and sampling at both ends of the window.
    CHECK(after.cpu_percent == 50 || after.cpu_percent == 150);
    CHECK(after.throttles > before.throttles && ticks > 10);
    CHECK(ticks <= elapsed * after.cpu_percent / 100 + 6);
    CHECK(after.cpu_mask == (1u << thread_cpu_count()) - 1);
}

int main(int argc, char** argv) {
    CHECK(get_service_usage(NULL) < 0);
    if (argc == 2 && !strcmp(argv[1], "inherited")) {
        CHECK(usage().fds == 6 && usage().pages > 512);
        for (int i = 0; i < LIMIT - 6; i++) CHECK(open("/dev/null") >= 0);
        CHECK(open("/dev/null") < 0);
        return 23;
    }
    CHECK(usage().fds == 3 && usage().pages);
    descriptors();
    print("QUOTA_FDS_OK\n");
    memory();
    print("QUOTA_MEMORY_OK\n");
    concurrent();
    print("QUOTA_CPU_OK\n");
    return 0;
}
