#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CHECK(expr) do { if (!(expr)) { print("Spring I/O failed: " #expr "\n"); exit(1); } } while (0)

static struct st_stats stats(void) {
    struct st_stats s;
    CHECK(!st_stats(&s));
    return s;
}

static void number(uint64_t n) {
    char text[21] = {0};
    unsigned i = sizeof(text) - 1;
    do {
        text[--i] = '0' + n % 10;
        n /= 10;
    } while (n);
    print(text + i);
}

static int ends[2], stage;

static void read_first(void* arg) {
    (void)arg;
    char byte = 0;
    CHECK(!stage && !st_worker_id());
    stage = 1;
    CHECK(read(ends[0], &byte, 1) == 1);
    CHECK(byte == 'a' && stage == 2 && !st_worker_id());
    stage = 3;
}

static void produce(void* arg) {
    (void)arg;
    CHECK(stage == 1 && stats().io_waiting == 1);
    CHECK(!st_sleep(20));
    stage = 2;
    CHECK(write(ends[1], "a", 1) == 1);
}

static void busy(void* arg) {
    (void)arg;
    // Keep the worker runnable so completions must be checked on budget.
    while (stage != 3) CHECK(!st_yield());
}

static void one(void) {
    CHECK(st_read(-1, NULL, 0) < 0 && !st_init(1) && !pipe(ends));
    CHECK(st_spawn(read_first, NULL) && st_spawn(produce, NULL) && st_spawn(busy, NULL));
    CHECK(!st_run() && stage == 3 && stats().yields && stats().io_completed == 2);
    // Pause at an external join with a live read, then resume the same pool.
    stage = 0;
    CHECK(st_spawn(read_first, NULL));
    st_id writer = st_spawn(produce, NULL);
    CHECK(writer && !st_join(writer) && !st_run() && stage == 3);
    CHECK(stats().io_parks && !stats().io_waiting);
    print("IO_ONE_OK\n");
}

static int ring, raw_stage;
static void wait_raw(void* arg) {
    (void)arg;
    char buf[2] = {0};
    struct uring_sqe sqe = {.op = URING_OP_READ, .fd = ends[0], .buf = buf, .len = 1, .uarg = 91};
    struct uring_cqe result;
    ring = uring_create(2);
    CHECK(ring >= 0 && !uring_wait(ring, &result, 1, 1000));
    CHECK(!uring_submit(ring, &sqe));
    CHECK(uring_wait(ring, NULL, 1, 1000) < 0 && !uring_wait(ring, &result, 1, 0));
    raw_stage = 1;
    CHECK(uring_wait(ring, &result, 1, 40) == 0 && raw_stage == 2);
    // A wait timeout leaves the original request outstanding.
    raw_stage = 3;
    CHECK(uring_wait(ring, &result, 1, 2000) == 1);
    CHECK(result.uarg == 91 && result.res == 1 && buf[0] == 'b');
    CHECK(!uring_free(ring));
}

static void supply_raw(void* arg) {
    (void)arg;
    struct uring_cqe cqe;
    CHECK(raw_stage == 1 && uring_wait(ring, &cqe, 1, 0) < 0 && uring_free(ring) < 0);
    raw_stage = 2;
    while (raw_stage != 3) CHECK(!st_yield());
    CHECK(st_write(ends[1], "b", 1) == 1);
}

static void deadlines(void* arg) {
    (void)arg;
    char byte = 'q';
    CHECK(st_read(-1, &byte, 1) == -1 && st_write(-1, &byte, 1) == -1);
    CHECK(st_read(ends[0], NULL, 1) == -1);
    CHECK(st_read(ends[0], NULL, 0) == 0);
    for (unsigned i = 0; i < 4; i++) {
        CHECK(st_read_timeout(ends[0], &byte, 1, 20) == ST_TIMEOUT);
        CHECK(st_write_timeout(ends[1], "c", 1, 2000) == 1);
        CHECK(byte == 'q');
        char other;
        CHECK(st_read_timeout(ends[0], &other, 1, 2000) == 1 && other == 'c');
    }
    // Exercise bit 63 and allocation failure without losing the live ring.
    int ids[URING_MAX_RINGS];
    for (int i = 0; i < URING_MAX_RINGS; i++) CHECK((ids[i] = uring_create(1)) == i);
    CHECK(st_write(ends[1], "x", 1) == -1);
    CHECK(write(ends[1], "x", 1) == -1 && read(ends[0], &byte, 1) == -1);
    CHECK(!uring_free(ids[URING_MAX_RINGS - 1]));
    CHECK(st_write(ends[1], "d", 1) == 1 && st_read(ends[0], &byte, 1) == 1 && byte == 'd');
    for (int i = 0; i < URING_MAX_RINGS - 1; i++) CHECK(!uring_free(ids[i]));
    CHECK(!close(ends[1]) && st_read(ends[0], &byte, 1) == 0 && !close(ends[0]));
}

static char payload[65549];
static int big[2], partial;

static void large_writer(void* arg) {
    (void)arg;
    int n = write(big[1], payload, sizeof(payload));
    CHECK(partial ? (n == 4096 || n == 4097) : n == (int)sizeof(payload));
}

static void drain(void* arg) {
    (void)arg;
    CHECK(stats().io_waiting == 1);
    // Replacing the descriptor must not redirect the rest of the write.
    int sink = open("/dev/null");
    CHECK(sink >= 0 && dup2(sink, big[1]) == big[1] && !close(sink));
    char chunk[703];
    if (!partial) {
        unsigned pos = 0;
        int n;
        while ((n = read(big[0], chunk, sizeof(chunk))) > 0) {
            CHECK(pos + n <= sizeof(payload) && !memcmp(chunk, payload + pos, n));
            pos += n;
        }
        CHECK(!n && pos == sizeof(payload));
    } else {
        // One byte of space can be refilled before close races the poller.
        CHECK(read(big[0], chunk, 1) == 1 && chunk[0] == payload[0]);
    }
    CHECK(!close(big[0]) && !close(big[1]));
}

static void libc_errors(void* arg) {
    (void)arg;
    int pair[2];
    char c = 0;
    CHECK(!pipe(pair));
    CHECK(read(-1, &c, 1) == -1 && write(-1, &c, 1) == -1);
    CHECK(read(pair[0], &c, -1) == -1 && write(pair[1], &c, -1) == -1);
    CHECK(read(pair[0], NULL, 1) == -1 && write(pair[1], NULL, 1) == -1);
    CHECK(!read(pair[0], &c, 0) && !write(pair[1], &c, 0));
    CHECK(read(pair[0], NULL, 0) == -1 && write(pair[1], NULL, 0) == -1);
    // Explicit transfers retain the single-attempt short write contract.
    CHECK(st_write(pair[1], payload, sizeof(payload)) == 4096);
    CHECK(read(pair[1], &c, 0) == -1 && write(pair[0], &c, 0) == -1);
    CHECK(!close(pair[0]) && write(pair[1], &c, 1) == -1 && !close(pair[1]));
    int sink = open("/dev/null");
    CHECK(sink >= 0 && !read(sink, &c, 1) && write(sink, &c, 1) == 1 && !close(sink));
    print("IO_LIBC_OK\n");
}

static int native(void* arg) {
    (void)arg;
    char c;
    int fd = open("/dev/null");
    return fd >= 0 && !read(fd, &c, 1) && write(fd, "x", 1) == 1 && !close(fd);
}

static void libc_tests(void) {
    uint64_t before = stats().io_completed;
    int tid = thread_create(native, NULL), status;
    CHECK(tid > 0 && native(NULL) && !thread_join(tid, &status) && status == 1);
    CHECK(stats().io_completed == before);
    CHECK(st_spawn(libc_errors, NULL) && !st_run());
    for (partial = 0; partial <= 1; partial++) {
        CHECK(!pipe(big));
        CHECK(st_spawn(large_writer, NULL) && st_spawn(drain, NULL));
        CHECK(!st_run() && !stats().io_waiting);
    }
}

static void files(void* arg) {
    const char* path = arg;
    char data[sizeof(payload)];
    CHECK(!create_file(path));
    int fd = open(path);
    CHECK(fd >= 0 && write(fd, payload, sizeof(payload)) == (int)sizeof(payload));
    CHECK(!close(fd));
    fd = open(path);
    CHECK(fd >= 0 && read(fd, data, sizeof(data)) == (int)sizeof(data));
    CHECK(!memcmp(data, payload, sizeof(data)) && !close(fd) && !unlink(path));
}

static int child_pid;
static void inherited(void* arg) {
    (void)arg;
    char byte;
    int n = st_read(ends[0], &byte, 1);
    if (!child_pid) CHECK(n == -1);
    else CHECK(n == 1 && byte == 'f');
}

static void duplicate(void* arg) {
    (void)arg;
    CHECK(stats().io_waiting == 1);
    child_pid = fork();
    CHECK(child_pid >= 0);
    if (!child_pid) {
        CHECK(!stats().io_waiting);
        int fresh = uring_create(1);
        CHECK(fresh >= 0 && !uring_free(fresh));
    } else CHECK(st_write(ends[1], "f", 1) == 1);
}

static void fork_parked(void) {
    CHECK(!pipe(ends) && !st_init(1));
    CHECK(st_spawn(inherited, NULL) && st_spawn(duplicate, NULL));
    CHECK(!st_run() && !st_shutdown());
    if (!child_pid) exit(27);
    CHECK(wait(child_pid) == 27 && !close(ends[0]) && !close(ends[1]));
    print("IO_FORK_OK\n");
}

static uint64_t now(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

static int woke;
static void sleeper(void* arg) {
    (void)arg;
    uint64_t start = now();
    sleep(31);
    CHECK(now() >= start + 31 && woke == 1);
    uint64_t yields = stats().yields;
    sleep(0);
    CHECK(stats().yields == yields + 1);
    woke = 2;
}

static void witness(void* arg) {
    (void)arg;
    CHECK(!woke && stats().sleeping == 1);
    woke = 1;
}

#define PING_CTL "/net/icmp/ctl"
static const char gateway[] = "ping 10.0.2.2\n";
// An unused on-link address in QEMU's private subnet never answers ARP.
static const char silent[] = "ping 10.0.2.254";
static int quiet_fd, reply_fd, sibling_done;

static void ping_gateway(int fd) {
    CHECK(write(fd, gateway, sizeof(gateway) - 1) == sizeof(gateway) - 1);
}

static void check_reply(int fd) {
    char buf[64];
    const char prefix[] = "reply from 10.0.2.2 ttl=";
    int n = read(fd, buf, sizeof(buf));
    CHECK(n > (int)sizeof(prefix) && !memcmp(buf, prefix, sizeof(prefix) - 1));
    CHECK(buf[n-1] == '\n');
}

static void missing_peer(void* arg) {
    (void)arg;
    uint64_t start = now();
    CHECK(write(quiet_fd, silent, sizeof(silent) - 1) == sizeof(silent) - 1);
    CHECK(sibling_done && now() >= start + 1500);
    char buf[16];
    CHECK(read(quiet_fd, buf, sizeof(buf)) == 9 && !memcmp(buf, "no reply\n", 9));
    // The later timeout on another open must not overwrite this result.
    check_reply(reply_fd);
}

static void live_peer(void* arg) {
    (void)arg;
    CHECK(stats().io_waiting == 1);
    sleep(30);
    CHECK(stats().io_waiting == 1);
    CHECK(write(quiet_fd, gateway, sizeof(gateway) - 1) == -1);
    ping_gateway(reply_fd);
    check_reply(reply_fd);
    sibling_done = 1;
}

static void ping_cancel(void* arg) {
    (void)arg;
    int fd = open(PING_CTL);
    char buf[64];
    CHECK(fd >= 0 && !read(fd, buf, sizeof(buf)));
    CHECK(write(fd, "ping 300.1.1.1", 14) == -1);
    CHECK(write(fd, "ping 1.2", 8) == -1);
    CHECK(st_write_timeout(fd, silent, sizeof(silent) - 1, 50) == ST_TIMEOUT);
    CHECK(!read(fd, buf, sizeof(buf)));
    ping_gateway(fd);
    // Compact the SQ before cancelling a live command. No queue address
    // can be kept as a back-pointer by the network receive path.
    CHECK(!st_pin());
    int ring = uring_create(2);
    struct uring_sqe get = {.op = URING_OP_READ, .fd = fd, .buf = buf, .len = sizeof(buf)};
    struct uring_sqe put = {.op = URING_OP_WRITE, .fd = fd, .buf = (void*)silent,
                            .len = sizeof(silent) - 1};
    struct uring_cqe cqe;
    CHECK(ring >= 0 && !uring_submit(ring, &get) && !uring_submit(ring, &put));
    CHECK(uring_wait(ring, &cqe, 1, 1000) == 1 && cqe.op == URING_OP_READ && cqe.res > 0);
    CHECK(!uring_wait(ring, &cqe, 1, 40));
    CHECK(!uring_free(ring) && !st_unpin());
    check_reply(fd);
    ping_gateway(fd);
    check_reply(fd);
    CHECK(!close(fd));
}

static void sleep_and_ping(void) {
    uint64_t start = now();
    sleep(10);
    CHECK(now() >= start + 10);
    CHECK(st_spawn(sleeper, NULL) && st_spawn(witness, NULL) && !st_run());
    CHECK(woke == 2 && !stats().sleeping);
    print("IO_SLEEP_OK\n");

    quiet_fd = open(PING_CTL);
    reply_fd = open(PING_CTL);
    CHECK(quiet_fd >= 0 && reply_fd >= 0);
    CHECK(st_spawn(missing_peer, NULL) && st_spawn(live_peer, NULL) && !st_run());
    CHECK(!close(quiet_fd) && !close(reply_fd));
    CHECK(st_spawn(ping_cancel, NULL) && !st_run() && !stats().io_waiting);
    print("IO_PING_OK\n");
}

static void serial_tests(void) {
    one();
    CHECK(st_spawn(wait_raw, NULL) && st_spawn(supply_raw, NULL) && !st_run());
    print("IO_RAW_OK\n");
    CHECK(st_spawn(deadlines, NULL) && !st_run() && stats().io_timeouts == 5);
    print("IO_TIMEOUT_OK\n");
    sleep_and_ping();
    for (unsigned i = 0; i < sizeof(payload); i++) payload[i] = i * 139 + 73;
    libc_tests();
    CHECK(st_spawn(files, "/stio.bin") && st_spawn(files, "/fat32/stio.bin"));
    CHECK(!st_run() && !st_shutdown());
    print("IO_FILES_OK\n");
}

// Mix eight ordinary rounds with eight deadline rounds on the same rings.
enum { CHANNELS = 128, ROUNDS = 16 };
static int channels[CHANNELS][2];
static unsigned cpus;
static _Atomic unsigned arrived;

static void worker(void* arg) {
    (void)arg;
    unsigned id = st_worker_id();
    CHECK(id < cpus && !st_pin());
    unsigned n = ++arrived;
    if (n == cpus) CHECK(futex_wake(&arrived, ~0u) >= 0);
    while ((n = arrived) < cpus) {
        int result = futex_wait(&arrived, n, 10000);
        CHECK(!result || result == FUTEX_CHANGED);
    }
    // Every native owner needs a ring. The barrier also checks that no
    // worker blocks in a wait while other owners are becoming runnable.
    unsigned data = 0;
    CHECK(write(channels[id][1], (const char*)&id, sizeof(id)) == sizeof(id));
    CHECK(read(channels[id][0], (char*)&data, sizeof(data)) == sizeof(data));
    CHECK(id == data && (unsigned)st_worker_id() == id && !st_unpin());
}

static void consumer(void* arg) {
    unsigned i = (uintptr_t)arg;
    st_id id = st_current();
    for (unsigned n = 0; n < ROUNDS; n++) {
        unsigned data = 0;
        int nread = n % 2 ? st_read_timeout(channels[i][0], &data, sizeof(data), 10000)
                          : read(channels[i][0], (char*)&data, sizeof(data));
        CHECK(nread == sizeof(data));
        CHECK(data == ((n + 1) << 16 | i) && st_current() == id);
    }
}

static void producer(void* arg) {
    unsigned i = (uintptr_t)arg;
    for (unsigned n = 0; n < ROUNDS; n++) {
        unsigned data = (n + 1) << 16 | i;
        int sent = n % 2 ? st_write_timeout(channels[i][1], &data, sizeof(data), 10000)
                         : write(channels[i][1], (const char*)&data, sizeof(data));
        CHECK(sent == sizeof(data));
        if (!(n % 3)) CHECK(!st_yield());
    }
}

enum { PING_CLIENTS = 16, PING_ROUNDS = 8 };

static void probe_load(void* arg) {
    int fd = open(PING_CTL);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < PING_ROUNDS; i++) {
        unsigned delay = (i + (uintptr_t)arg) % 4;
        uint64_t start = now();
        sleep(delay);
        CHECK(now() >= start + delay);
        ping_gateway(fd);
        check_reply(fd);
    }
    CHECK(!close(fd));
}

static void load(void) {
    CHECK(!st_init(ST_AUTO));
    for (unsigned i = 0; i < CHANNELS; i++) CHECK(!pipe(channels[i]));
    for (unsigned i = 0; i < cpus; i++) CHECK(st_spawn(worker, NULL));
    CHECK(!st_run() && stats().active_workers == cpus && arrived == cpus);
    print("IO_WORKERS_"); number(cpus); print("_OK\n");

    // More pending reads than one ring holds. Reverse completion order
    // and force multiple batches while consumers keep resubmitting.
    for (uintptr_t i = 0; i < CHANNELS; i++) CHECK(st_spawn(consumer, (void*)i));
    for (uintptr_t i = 0; i < PING_CLIENTS; i++) CHECK(st_spawn(probe_load, (void*)i));
    for (uintptr_t i = CHANNELS; i; i--) CHECK(st_spawn(producer, (void*)(i - 1)));
    CHECK(!st_run());
    struct st_stats s = stats();
    CHECK(!s.live && !s.sleeping && !s.io_waiting && !s.retired && !s.io_timeouts);
    CHECK(s.io_completed == 2 * (cpus + CHANNELS * ROUNDS + PING_CLIENTS * PING_ROUNDS));
    if (cpus == 1) CHECK(s.io_peak >= CHANNELS);
    for (unsigned i = 0; i < CHANNELS; i++)
        CHECK(!close(channels[i][0]) && !close(channels[i][1]));
    CHECK(!st_shutdown());
    print("completions="); number(s.io_completed);
    print(" peak="); number(s.io_peak);
    print(" parks="); number(s.io_parks);
    print("\nIO_LOAD_OK\n");
}

static void pending(void* arg) {
    (void)arg;
    char byte;
    read(ends[0], &byte, 1);
    exit(1);
}

static int shared_ping;

static void announce(void* arg) {
    int fd = (uintptr_t)arg;
    while (stats().io_waiting != 64) CHECK(!st_yield());
    // Leave the inherited control file busy while the parent kills us.
    CHECK(!st_pin());
    int ring = uring_create(1);
    struct uring_sqe sqe = {.op = URING_OP_WRITE, .fd = shared_ping,
                            .buf = (void*)silent, .len = sizeof(silent) - 1};
    struct uring_cqe cqe;
    CHECK(ring >= 0 && !uring_submit(ring, &sqe));
    CHECK(!uring_wait(ring, &cqe, 1, 50));
    CHECK(write(fd, "!", 1) == 1);
    sleep(60000);
    exit(1);
}

static void cleanup(void) {
    int ready[2];
    shared_ping = open(PING_CTL);
    CHECK(shared_ping >= 0 && !pipe(ready) && !pipe(ends));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!close(ready[0]) && !st_init(ST_AUTO));
        for (unsigned i = 0; i < 64; i++) CHECK(st_spawn(pending, NULL));
        CHECK(st_spawn(announce, (void*)(uintptr_t)ready[1]) && !st_run());
        exit(1);
    }
    char byte;
    CHECK(!close(ends[0]) && !close(ready[1]));
    CHECK(read(ready[0], &byte, 1) == 1 && byte == '!');
    CHECK(write(shared_ping, gateway, sizeof(gateway) - 1) == -1);
    CHECK(!kill(pid, 9) && wait(pid) == 137 && write(ends[1], "?", 1) < 0);
    ping_gateway(shared_ping);
    check_reply(shared_ping);
    CHECK(!close(shared_ping));
    CHECK(!close(ready[0]) && !close(ends[1]));
    int ids[URING_MAX_RINGS];
    for (int i = 0; i < URING_MAX_RINGS; i++) CHECK((ids[i] = uring_create(1)) >= 0);
    for (int i = 0; i < URING_MAX_RINGS; i++) CHECK(!uring_free(ids[i]));
    print("IO_EXIT_OK\n");
}

int main(void) {
    cpus = thread_cpu_count();
    serial_tests();
    fork_parked();
    load();
    cleanup();
    return 0;
}
