#include "abi/stack.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CHECK(expr) do { if (!(expr)) { print("service test failed: " #expr "\n"); exit(1); } } while (0)

static unsigned long now(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

static _Atomic unsigned workers;

static int sustained(void* unused) {
    (void)unused;
    workers++;
    for (;;) {
        unsigned long until = now() + 30;
        while (now() < until)
            for (int i = 0; i < 8192; i++) asm volatile("" ::: "memory");
        sleep(80);
    }
    return 0;
}

static int load(void* unused) {
    workers++;
    // Use bounded compute bursts. Polling the clock in a tight loop makes
    // oversubscribed TCG vCPUs spend nearly all their time taking the IRQ lock.
    unsigned long until = now() + 60;
    unsigned long x = (uintptr_t)unused + 1;
    do {
        for (int i = 0; i < 500000; i++) x = x * 1664525 + 1013904223;
        asm volatile("" : "+r"(x));
    } while (now() < until);
    return 0;
}

static int daemon(const char* role) {
    struct service_usage u;
    struct service_info info;
    CHECK(!get_service_usage(&u) && u.fds == 3 && service_identity(getuid()));
    CHECK(getuid() == geteuid() && getuid() == getgid());
    CHECK(service_info(0, &info) == -1 && service_control("base", SERVICE_STOP) == -1);
    if (!strcmp(role, "once")) return 0;
    if (!strcmp(role, "fail")) return 17;
    if (!strcmp(role, "silent")) {
        sleep(60000);
        return 2;
    }
    if (!strcmp(role, "sustained")) {
        unsigned n = thread_cpu_count();
        for (unsigned i = 0; i < n; i++) CHECK(thread_create(sustained, NULL) > 0);
        while (workers != n) sleep(10);
        CHECK(!service_ready());
        for (;;) sleep(1000);
    }
    if (!strcmp(role, "load")) {
        unsigned n = thread_cpu_count();
        int ids[32];
        for (unsigned i = 0; i < n; i++) {
            ids[i] = thread_create(load, (void*)(uintptr_t)i);
            CHECK(ids[i] > 0);
        }
        for (unsigned i = 0; i < n; i++) CHECK(!thread_join(ids[i], NULL));
        CHECK(workers == n && !service_ready());
        for (;;) {
            int pair[2];
            char c;
            CHECK(!pipe(pair) && write(pair[1], "x", 1) == 1);
            CHECK(read(pair[0], &c, 1) == 1 && c == 'x');
            CHECK(!close(pair[0]) && !close(pair[1]));
            sleep(10);
        }
    }
    // A child cannot publish readiness. Keep a second child blocked on a
    // pipe so every generation has to tear down a live process tree.
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) return service_ready() == -1 ? 21 : 22;
    CHECK(wait(pid) == 21);
    if (!strcmp(role, "base")) {
        CHECK(u.fd_limit == 12 && u.page_limit == 1024 && u.cpu_percent == 75);
        CHECK(getuid() == SERVICE_ID_MIN + 3);
        CHECK(raw_syscall1(20, raw_syscall1(20, 0) + 5 * 1024 * 1024) == (uintptr_t)-1);
        sleep(200);
    }
    if (!strcmp(role, "leaf")) {
        pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            while (!service_stopping()) sleep(10);
            sleep(160);
            return 22;
        }
        CHECK(!service_ready());
        while (!service_stopping()) sleep(10);
        CHECK(service_ready() < 0 && wait(pid) == 22);
        return 0;
    }
    int pair[2];
    CHECK(!pipe(pair));
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char c;
        close(pair[1]);
        read(pair[0], &c, 1);
        return 0;
    }
    CHECK(!service_ready() && service_ready() == -1);
    for (;;) {
        int fds[32], n = 0;
        while (n < 32 && (fds[n] = open("/dev/null")) >= 0) n++;
        CHECK(n < 32 && !get_service_usage(&u) && u.fds <= u.fd_limit);
        while (n) CHECK(!close(fds[--n]));
        sleep(40);
    }
}

static struct service_info lookup(const char* name) {
    struct service_info s;
    for (unsigned i = 0; i < SERVICE_MAX && service_info(i, &s) == 1; i++)
        if (!strcmp(s.name, name)) return s;
    print(name);
    print(" missing\n");
    exit(1);
    return (struct service_info){0};
}

static struct service_info await(const char* name, unsigned state, unsigned attempts) {
    unsigned long until = now() + 20000;
    do {
        struct service_info s = lookup(name);
        if (s.state == state && s.attempts >= attempts &&
            (state != SERVICE_RUNNING || s.pid > 0)) return s;
        sleep(20);
    } while (now() < until);
    print("state timeout: ");
    print(name);
    print("\n");
    exit(1);
    return (struct service_info){0};
}

static void cli(const char* args) {
    int pid = spawn("/bin/svc.elf", args);
    CHECK(pid > 0 && !wait(pid));
}

static void empty(const char* name, unsigned state) {
    struct service_info s = await(name, state, 0);
    CHECK(!s.members && !s.pid && !s.usage.pages && !s.usage.fds);
}

int main(int argc, char** argv) {
    if (getuid()) return argc == 2 ? daemon(argv[1]) : 1;
    CHECK(argc == 1 && service_ready() < 0 && service_stopping() < 0);
    CHECK(service_control("unknown", SERVICE_START) < 0);
    CHECK(service_control("base", 99) < 0 && service_info(0, NULL) < 0);
    struct service_info s = await("silent", SERVICE_FAILED, 1);
    CHECK(s.status == -2 && s.failures == 1 && s.attempts == 1);
    CHECK(!lookup("blocked").attempts);
    s = await("bad", SERVICE_FAILED, 1);
    CHECK(s.status == -1 && s.attempts == 1);
    s = await("fail", SERVICE_FAILED, 3);
    CHECK(s.attempts == 3 && s.failures == 3 && s.status == 17);
    empty("once", SERVICE_DONE);
    empty("manual", SERVICE_STOPPED);
    print("MANAGER_POLICY_OK\n");

    int independent = await("load", SERVICE_RUNNING, 1).pid;
    s = await("leaf", SERVICE_RUNNING, 1);
    CHECK(s.members == 2 && s.usage.fd_limit == 16 && s.usage.page_limit == 2048);
    CHECK(s.dependencies == 6 && s.attempts == 1);
    cli("svc status leaf");
    for (unsigned round = 1; round <= 3; round++) {
        struct service_info base = lookup("base");
        CHECK(base.members == 2 && base.usage.fd_denials && base.usage.page_denials);
        CHECK(!kill(base.pid, 9));
        empty("leaf", SERVICE_BLOCKED);
        s = await("leaf", SERVICE_RUNNING, round + 1);
        CHECK(s.attempts == round + 1 && !s.failures);
        CHECK(lookup("base").failures == round);
        CHECK(lookup("load").pid == independent);
    }
    print("MANAGER_CRASH_CASCADE_OK\n");

    CHECK(!service_control("base", SERVICE_STOP));
    unsigned long stop = now();
    s = await("leaf", SERVICE_STOPPING, 4);
    CHECK(s.members == 2 && lookup("base").pid);
    empty("leaf", SERVICE_BLOCKED);
    CHECK(lookup("leaf").status == 0 && now() - stop >= 150);
    empty("base", SERVICE_STOPPED);
    CHECK(lookup("base").status == 137);
    empty("left", SERVICE_BLOCKED);
    empty("right", SERVICE_BLOCKED);
    empty("leaf", SERVICE_BLOCKED);
    CHECK(!service_control("leaf", SERVICE_START));
    s = await("leaf", SERVICE_RUNNING, 5);
    int left = lookup("left").pid;
    cli("svc restart right");
    CHECK(await("leaf", SERVICE_RUNNING, 6).pid != s.pid);
    CHECK(lookup("left").pid == left && lookup("load").pid == independent);
    CHECK(!service_control("manual", SERVICE_START));
    await("manual", SERVICE_RUNNING, 1);
    stop = now();
    CHECK(!service_control("manual", SERVICE_STOP));
    s = await("manual", SERVICE_STOPPING, 1);
    CHECK(s.pid && s.members == 2);
    sleep(120);
    CHECK(!service_control("manual", SERVICE_STOP));
    empty("manual", SERVICE_STOPPED);
    CHECK(lookup("manual").status == 137 && now() - stop >= 390);
    print("MANAGER_DRAIN_OK\n");
    CHECK(lookup("once").attempts == 1);
    print("MANAGER_CONTROL_OK\n");

    s = lookup("load");
    unsigned n = thread_cpu_count();
    CHECK(s.usage.cpu_mask == (~0u >> (32 - n)));
    CHECK(!s.failures && s.usage.cpu_ticks && !s.usage.fd_denials);
    CHECK(!service_control("load", SERVICE_STOP));
    CHECK(!service_control("base", SERVICE_STOP));
    empty("load", SERVICE_STOPPED);
    empty("base", SERVICE_STOPPED);
    empty("leaf", SERVICE_BLOCKED);
    print("MANAGER_SMP_CLEANUP_OK\n");
    return 0;
}
