#include "lib/lib.h"
#include "lib/thread.h"
#include "lib/syscall_raw.h"
#include "abi/stack.h"

#define CHECK(expr) do { if (!(expr)) { print("log test failed: " #expr "\n"); exit(1); } } while (0)

static unsigned long now(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

static _Atomic unsigned ready, go;

static int reporter(void* arg) {
    unsigned id = (uintptr_t)arg;
    char line[] = "WORKER-00-END\n";
    line[7] += id / 10;
    line[8] += id % 10;
    ready++;
    futex_wake(&ready, ~0u);
    while (!go) futex_wait(&go, 0, 1000);
    CHECK(write(1, line, sizeof(line) - 1) == sizeof(line) - 1);
    return 0;
}

static void fanout(void) {
    unsigned n = thread_cpu_count();
    int threads[32];
    for (unsigned i = 0; i < n; i++) {
        threads[i] = thread_create(reporter, (void*)(uintptr_t)i);
        CHECK(threads[i] > 0);
    }
    unsigned seen;
    while ((seen = ready) < n) futex_wait(&ready, seen, 1000);
    go = 1;
    futex_wake(&go, ~0u);
    for (unsigned i = 0; i < n; i++) CHECK(!thread_join(threads[i], NULL));

    CHECK(dup2(2, 9) == 9);
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char data[] = "CHILD\nFAKE\033\0END\n";
        CHECK(write(9, data, sizeof(data) - 1) == sizeof(data) - 1);
        exit(0);
    }
    CHECK(!wait(pid));
    char data[] = "ASYNC-STDERR\n";
    int ring = uring_create(2);
    struct uring_sqe sqe = {.op = URING_OP_WRITE, .fd = 9, .buf = data, .len = sizeof(data) - 1};
    struct uring_cqe cqe;
    CHECK(ring >= 0 && !uring_submit(ring, &sqe) && !close(9));
    CHECK(uring_wait(ring, &cqe, 1, 5000) == 1 && cqe.res == (int)sqe.len);
    CHECK(!uring_free(ring));
}

static int service(const char* role) {
    struct log_info info;
    CHECK(log_info(0, &info) == -1 && log_sync() == -1);
    CHECK(open("/var/log/system.0.log") < 0 && create_file("/var/log/forged") < 0);
    if (!strcmp(role, "beta")) {
        fanout();
        return 0;
    }
    char line[160];
    memset(line, 'a', sizeof(line));
    line[sizeof(line) - 1] = '\n';
    unsigned burst = !strcmp(role, "alpha") ? 160 : 480;
    for (unsigned i = 0; i < burst; i++) {
        line[0] = '0' + i / 100;
        line[1] = '0' + i / 10 % 10;
        line[2] = '0' + i % 10;
        CHECK(write(1, line, sizeof(line)) == sizeof(line));
    }
    return 0;
}

static void done(unsigned index, unsigned attempt) {
    unsigned long until = now() + 30000;
    struct service_info info;
    do {
        CHECK(service_info(index, &info) == 1 && info.state != SERVICE_FAILED);
        if (info.state == SERVICE_DONE && info.attempts == attempt) return;
        sleep(30);
    } while (now() < until);
    CHECK(0);
}

static void cli(const char* args) {
    int pid = spawn("/bin/logs.elf", args);
    CHECK(pid > 0 && !wait(pid));
}

int main(int argc, char** argv) {
    if (getuid()) return argc == 2 ? service(argv[1]) : 1;
    CHECK(log_info(0, NULL) < 0);
    if (argc == 2 && !strcmp(argv[1], "verify")) {
        CHECK(!log_sync());
        cli("logs service beta");
        print("LOG_REBOOT_OK\n");
        return 0;
    }
    int fault = argc == 2 && !strcmp(argv[1], "fault");
    CHECK(!service_control("alpha", SERVICE_START));
    CHECK(!service_control("beta", SERVICE_START));
    done(0, 1);
    done(1, 1);
    if (fault) {
        CHECK(log_sync() < 0);
        sleep(1200);
    }
    CHECK(!log_sync());
    // A slow disk may take arbitrarily long relative to a guest timer.
    // Force a durability boundary between bursts, including leader changes.
    for (unsigned attempt = 2; !fault && attempt <= 3; attempt++) {
        CHECK(!service_control("alpha", SERVICE_RESTART));
        done(0, attempt);
        CHECK(!log_sync());
    }
    struct log_info system, alpha, beta;
    CHECK(log_info(0, &system) == 1 && log_info(1, &alpha) == 1 && log_info(2, &beta) == 1);
    CHECK(!strcmp(system.name, "system") && !strcmp(alpha.name, "alpha") && !strcmp(beta.name, "beta"));
    cli("logs status");
    CHECK(!system.errors && !system.dropped && !beta.dropped && !beta.queued && !alpha.queued);
    if (fault) {
        CHECK(alpha.dropped && alpha.errors == 1 && beta.errors == 1);
        print("LOG_RETRY_OK\n");
    } else {
        // Each attempt adds a control request, publication and exit.
        CHECK(alpha.written == 3 * (160 + 3) && !alpha.dropped);
        CHECK(!alpha.errors && !beta.errors && alpha.generation > LOG_SLOTS);
        print("LOG_ROTATION_OK\n");
    }
    cli("logs service beta");
    print("LOG_SMP_OK\n");
    return 0;
}
