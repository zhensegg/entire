#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/format.h"
#include "lib/syscall_raw.h"

#define CHECK(expr) do { if (!(expr)) { \
    static const char message[] = "server test failed: " #expr "\n"; \
    raw_syscall3(7, 1, (uintptr_t)message, sizeof(message) - 1); exit(1); \
} } while (0)

static int listener;
static _Atomic int connected = -1;

static void wait_accept(void* arg) {
    (void)arg;
    CHECK(st_accept(listener, 0) == ST_CANCELLED);
}

static void busy_client(void* arg) {
    (void)arg;
    int fd = st_accept(listener, 10000);
    CHECK(fd >= 0);
    connected = fd;
    for (;;) asm volatile("pause");
}

static void restart_test(void* arg) {
    (void)arg;
    CHECK(st_accept(0, 10) == -1 && st_accept(listener, 50) == ST_TIMEOUT);
    CHECK(st_scope_timeout(wait_accept, NULL, 100) == ST_TIMEOUT);

    // A completed accept can run out of descriptor slots at collection.
    // The failed install must drop the pending socket and leave the
    // persistent listener available for the next client.
    struct service_usage u;
    CHECK(!get_service_usage(&u) && u.fds == 4);
    if (u.fd_limit == 64) {
        for (int i = 4; i < 64; i++) CHECK(dup2(1, i) == i);
        print("SERVER_FD_LIMIT\n");
        CHECK(st_accept(listener, 10000) == -1);
        CHECK(!get_service_usage(&u) && u.fds == 64 && u.fd_denials);
        for (int i = 4; i < 64; i++) CHECK(!close(i));
    }

    // Releasing an undrained accept CQE closes the client and leaves
    // the lowest free descriptor untouched.
    int ring = uring_create(2);
    struct uring_sqe sqe = {.op = URING_OP_ACCEPT, .fd = listener};
    CHECK(ring >= 0 && !uring_submit(ring, &sqe));
    print("SERVER_DROP_CQE\n");
    uint64_t mask = 1ull << ring;
    while (raw_syscall4(SYS_URING_PARK, mask, 0, 0, 0) != mask) CHECK(!st_sleep(20));
    int probe = open("/dev/null");
    CHECK(probe == listener + 1 && !close(probe) && !uring_free(ring));

    print("SERVER_FORCE_CLOSE\n");
    st_id id = st_spawn(busy_client, NULL);
    CHECK(id);
    while (connected < 0) CHECK(!st_sleep(20));
    CHECK(!st_cancel(id) && !st_join(id));
    struct st_stats stats;
    CHECK(close(connected) == -1 && !st_stats(&stats) && stats.reaped_fds == 1);

    CHECK(!get_service_usage(&u) && u.fds == 4);
    // Deliberately exit with all these accepts outstanding. The supervisor
    // must reclaim the listener and bind the next service to the same port.
    for (unsigned i = 0; i < 16; i++) CHECK(st_spawn(wait_accept, NULL));
    do {
        CHECK(!st_sleep(20) && !st_stats(&stats));
    } while (stats.io_waiting != 16);
    exit(42);
}

int main(void) {
    CHECK(getuid() == ENTIRE_SERVICE_ID && geteuid() == ENTIRE_SERVICE_ID && getgid() == ENTIRE_SERVICE_ID);
    CHECK(setuid(0) < 0 && setgid(0) < 0);
    int utc[6];
    CHECK(raw_syscall1(SYS_TIME_UTC, 0) == (uintptr_t)-1);
    CHECK(!raw_syscall1(SYS_TIME_UTC, (uintptr_t)utc));
    CHECK(utc[0] >= 2020 && utc[1] >= 1 && utc[1] <= 12 && utc[2] >= 1 && utc[2] <= 31);
    CHECK((unsigned)utc[3] < 24 && (unsigned)utc[4] < 60 && (unsigned)utc[5] < 60);
    listener = open("/net/tcp/ctl");
    CHECK(listener == 3);
    CHECK(write(listener, "listen 8080 0", 13) < 0);
    CHECK(write(listener, "listen 8080 129", 15) < 0);
    CHECK(write(listener, "listen 8080 1x", 14) < 0);
    CHECK(write(listener, "listen 8080 64", 14) == 14);
    CHECK(tcp_try_accept(-1) == -1 && tcp_try_accept(0) == -1);
    CHECK(tcp_try_accept(listener) == TCP_PENDING);
    char socket_byte;
    CHECK(tcp_try_read(listener, &socket_byte, 1) == -1);
    CHECK(tcp_try_write(listener, "close", 5) == -1);
    CHECK(tcp_try_read(listener, (void*)1, 1) == -1);
    CHECK(tcp_try_write(listener, (void*)1, 1) == -1);
    char formatted[12];
    CHECK(snprintf(formatted, sizeof(formatted), "%d", -__INT_MAX__-1) == 11);
    CHECK(!strcmp(formatted, "-2147483648"));
    CHECK(snprintf(formatted, 4, "%s-%x", "abc", 255u) == 6 && !strcmp(formatted, "abc"));
    CHECK(snprintf(NULL, 0, "%%%c", 'x') == 2);
    CHECK(snprintf(formatted, 1, "x") == 1 && !*formatted);
    CHECK(strcasecmp("Content-Length", "content-length") == 0);
    int duplicate = open("/net/tcp/ctl");
    CHECK(duplicate >= 0 && write(duplicate, "listen 8080 1", 13) < 0 && !close(duplicate));
    CHECK(!st_init(ST_AUTO) && st_spawn(restart_test, NULL) && !st_run());
    return 1;
}
