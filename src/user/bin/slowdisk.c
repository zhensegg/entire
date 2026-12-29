#include "../../lib/lib.h"
#include "lib/process.h"
#include "entire/springtrap.h"
#include "lib/syscall_raw.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        print("slowdisk failed: " #expr "\n"); \
        exit(1); \
    } \
} while (0)

static char data[2048 + 19], copy[sizeof(data) + 1];
static const char* paths[] = { "/slow.bin", "/fat32/slow.bin" };

static void submit(int ring, int op, int fd, char* buf, unsigned int len, unsigned int tag) {
    struct uring_sqe sqe = { .op = op, .fd = fd, .buf = buf, .len = len, .uarg = tag };
    CHECK(fd >= 0 && uring_submit(ring, &sqe) == 0);
    CHECK(close(fd) == 0);
}

static void expect(int ring, unsigned int tag, int bytes, unsigned int timeout) {
    struct uring_cqe result;
    CHECK(uring_wait(ring, &result, 1, timeout) == 1);
    CHECK(result.uarg == tag && result.res == bytes);
}

static void check_pipe(int ring) {
    int ends[2];
    char byte = 0;
    CHECK(pipe(ends) == 0);
    submit(ring, URING_OP_READ, ends[0], &byte, 1, 2);
    CHECK(write(ends[1], "P", 1) == 1);
    expect(ring, 2, 1, 1000);
    CHECK(byte == 'P' && close(ends[1]) == 0);
}

static void slow_write(const char* path) {
    int ring = uring_create(2);
    struct uring_cqe result;
    CHECK(ring >= 0);
    submit(ring, URING_OP_WRITE, open(path), data, sizeof(data), 1);
    CHECK(uring_wait(ring, &result, 1, 30) == 0);
    check_pipe(ring);
    expect(ring, 1, sizeof(data), 15000);
    CHECK(uring_wait(ring, &result, 1, 0) == 0);
    CHECK(uring_free(ring) == 0);

    int fd = open(path);
    CHECK(fd >= 0 && read(fd, copy, sizeof(copy)) == (int)sizeof(data));
    CHECK(!memcmp(data, copy, sizeof(data)));
    CHECK(close(fd) == 0);
}

// A seek on the shared descriptor takes the disk lock without issuing a
// device command. Queue in a known order, interrupt the middle waiter,
// then require both neighbours and the next disk operation to complete.
static void queue_waiters(int fd, int* children) {
    for (int i = 0; i < 3; i++) {
        children[i] = fork();
        CHECK(children[i] >= 0);
        if (!children[i]) exit(raw_syscall2(9, fd, 0) == 0 ? 27 : 1);
        int parked = 0;
        for (int retry = 0; retry < 50 && !parked; retry++) {
            struct process_info tasks[8];
            int n = get_processes(tasks, 8);
            for (int j = 0; j < n; j++)
                if (tasks[j].id == (unsigned)children[i] && tasks[j].state == TASK_SLEEPING)
                    parked = 1;
            if (!parked) sleep(10);
        }
        CHECK(parked);
    }
    CHECK(kill(children[1], 9) == 0);
}

// Queue reads before the timeout. The disk worker holds the VFS lock while
// stalled, so all descriptors must already be open. Consume one CQE at a time
// to force compaction while the worker still has a request in flight.
static void stall(int ring, int op) {
    int fd = open(paths[0]);
    // The failed transfer must leave its shared file offset unchanged.
    int ext = dup2(fd, 20), fat = open(paths[1]), writer = open(paths[1]);
    char mark = op == URING_OP_WRITE ? 'W' : 'R';
    char queued[2][sizeof(copy)];
    struct uring_cqe result;
    CHECK(fd >= 0 && ext == 20 && fat >= 0 && writer >= 0);
    if (op == URING_OP_READ) {
        char key;
        print("DISK_ARM_READ\n");
        CHECK(read(0, &key, 1) == 1 && key == 'r');
        memset(copy, 0, sizeof(copy));
    }

    // An expired write may still reach the disk. Use identical bytes here.
    submit(ring, op, fd, op == URING_OP_WRITE ? data : copy, sizeof(data), 1);
    submit(ring, URING_OP_READ, ext, queued[0], sizeof(copy), 3);
    submit(ring, URING_OP_READ, fat, queued[1], sizeof(copy), 4);
    CHECK(uring_wait(ring, &result, 1, 30) == 0);
    check_pipe(ring);
    int children[3];
    queue_waiters(writer, children);
    submit(ring, URING_OP_WRITE, writer, &mark, 1, 5);
    CHECK(uring_wait(ring, &result, 1, 3000) == 0);
    expect(ring, 1, -1, 4000);
    print(op == URING_OP_WRITE ? "DISK_TIMEOUT_URING_OK\n" : "DISK_READ_TIMEOUT_OK\n");
    for (int i = 0; i < 2; i++) {
        expect(ring, 3 + i, sizeof(data), 7000);
        char first = i == 1 && op == URING_OP_READ ? 'W' : data[0];
        CHECK(queued[i][0] == first && !memcmp(queued[i] + 1, data + 1, sizeof(data) - 1));
    }
    expect(ring, 5, 1, 2000);
    CHECK(wait(children[2]) == 27 && wait(children[1]) == 137 && wait(children[0]) == 27);
    print("DISK_WAITER_SIGNAL_OK\n");
    char observed;
    submit(ring, URING_OP_READ, open(paths[1]), &observed, 1, 6);
    expect(ring, 6, 1, 2000);
    CHECK(observed == mark);
    if (op == URING_OP_READ) {
        for (unsigned int i = 0; i < sizeof(copy); i++) CHECK(copy[i] == 0);
    }
    CHECK(uring_wait(ring, &result, 1, 0) == 0);
}

static void recovery(void) {
    int ring = uring_create(4);
    CHECK(ring >= 0);
    // QEMU permits one write before throttling. Consume it with a single
    // FAT sector so the first root disk command stalls at either transfer size.
    int prime = open(paths[1]);
    CHECK(prime >= 0 && write(prime, data, 1) == 1 && close(prime) == 0);
    stall(ring, URING_OP_WRITE);
    stall(ring, URING_OP_READ);

    // Refill the same ring with fresh writes and reads. Leave distinct
    // payloads for the host to verify after the VM exits.
    char marks[] = { 'E', 'F' };
    char received[2][sizeof(copy)];
    for (int i = 0; i < 2; i++) {
        submit(ring, URING_OP_WRITE, open(paths[i]), &marks[i], 1, 7 + 2 * i);
        submit(ring, URING_OP_READ, open(paths[i]), received[i], sizeof(copy), 8 + 2 * i);
    }
    for (int i = 0; i < 2; i++) {
        expect(ring, 7 + 2 * i, 1, 2000);
        expect(ring, 8 + 2 * i, sizeof(data), 2000);
        CHECK(received[i][0] == marks[i]);
        CHECK(!memcmp(received[i] + 1, data + 1, sizeof(data) - 1));
    }
    struct uring_cqe result;
    CHECK(uring_wait(ring, &result, 1, 0) == 0);
    CHECK(uring_free(ring) == 0);
    print("DISK_RECOVERY_OK\n");
}

// The host only restores disk speed when this sibling runs. A synchronous
// read on the single worker would time out before it could print the marker.
static void release_disk(void* arg) {
    (void)arg;
    struct st_stats stats;
    CHECK(!st_stats(&stats) && stats.io_waiting == 1);
    print("SPRING_DISK_DETACHED\n");
}

// Detach a running disk read, immediately reuse its ring and buffer,
// then verify the late transfer never touches the old destination.
static void detach(void* arg) {
    int* fds = arg;
    char old[sizeof(data)], fresh[sizeof(data)];
    CHECK(st_read_timeout(fds[0], old, sizeof(old), 100) == ST_TIMEOUT);
    memset(old, 0x55, sizeof(old));
    CHECK(st_spawn(release_disk, NULL));
    CHECK(read(fds[1], fresh, sizeof(fresh)) == sizeof(fresh));
    CHECK(fresh[0] == 'F' && !memcmp(fresh + 1, data + 1, sizeof(fresh) - 1));
    for (unsigned i = 0; i < sizeof(old); i++) CHECK(old[i] == 0x55);
}

static st_id pending_read;
static char cancelled[sizeof(data)];

static void blocked_read(void* arg) {
    CHECK(read(*(int*)arg, cancelled, sizeof(cancelled)) == ST_CANCELLED);
    memset(cancelled, 0x33, sizeof(cancelled));
}

static void cancel_read(void* arg) {
    (void)arg;
    CHECK(!st_sleep(100) && !st_cancel(pending_read) && !st_join(pending_read));
}

static char* abandoned;
static int application_ring;
static _Atomic unsigned submitted;

static void spin_read(void* arg) {
    abandoned = malloc(sizeof(data));
    struct uring_sqe sqe = {.op = URING_OP_READ, .fd = *(int*)arg,
                            .buf = abandoned, .len = sizeof(data), .uarg = 71};
    CHECK(abandoned && !uring_submit(application_ring, &sqe));
    submitted = 1;
    for (;;) asm volatile("pause");
}

static void force_read(void* unused) {
    (void)unused;
    while (!submitted) CHECK(!st_yield());
    cancel_read(NULL);
}

static void timed_read(void) {
    int fds[] = {open(paths[0]), open(paths[1])};
    CHECK(fds[0] >= 0 && fds[1] >= 0 && !st_init(1));
    char key;
    print("SPRING_DISK_ARM\n");
    CHECK(read(0, &key, 1) == 1 && key == 's');
    // Give the disk worker a running read before forcing a compute loop
    // off the CPU. Its borrowed ring must keep exactly one cancelled CQE.
    application_ring = uring_create(1);
    CHECK(application_ring >= 0);
    pending_read = st_spawn(spin_read, &fds[0]);
    CHECK(pending_read && st_spawn(force_read, NULL) && !st_run());
    struct st_stats stats;
    CHECK(!st_stats(&stats) && stats.forced_exits == 1 && stats.reaped_blocks == 1);
    expect(application_ring, 71, ST_CANCELLED, 0);
    CHECK(!uring_free(application_ring));
    char* reused = malloc(sizeof(data));
    CHECK(reused == abandoned);
    memset(reused, 0x66, sizeof(data));

    pending_read = st_spawn(blocked_read, &fds[0]);
    CHECK(pending_read && st_spawn(cancel_read, NULL) && !st_run());
    // The device is still stalled. Reuse the ring for a timed request,
    // then a successful read, and check both detached buffers.
    CHECK(st_spawn(detach, fds) && !st_run() && !st_shutdown());
    for (unsigned i = 0; i < sizeof(cancelled); i++) CHECK(cancelled[i] == 0x33);
    for (unsigned i = 0; i < sizeof(data); i++) CHECK(reused[i] == 0x66);
    free(reused);
    print("SPRING_DISK_REAP_OK\n");
    print("SPRING_DISK_CANCEL_OK\n");
    CHECK(!close(fds[0]) && !close(fds[1]));
    print("SPRING_DISK_RECOVERED\n");
}

int main(void) {
    for (unsigned int i = 0; i < sizeof(data); i++) data[i] = 1 + i % 251;
    int fd = open(paths[0]);
    CHECK(fd >= 0);
    int len = read(fd, copy, sizeof(copy));
    CHECK(close(fd) == 0);
    if (len == (int)sizeof(data)) {
        CHECK(!memcmp(data, copy, sizeof(data)));
        recovery();
        timed_read();
        return 0;
    }
    CHECK(len == 1 && copy[0] == 'A');
    slow_write(paths[0]);
    print("ROOT_SLOW_URING_OK\n");
    slow_write(paths[1]);
    print("FAT32_SLOW_URING_OK\n");
    return 0;
}
