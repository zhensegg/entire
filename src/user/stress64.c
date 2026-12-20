#include "../lib/lib.h"
#include "../lib/process.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        print("stress64 failed: " #expr "\n"); \
        exit(1); \
    } \
} while (0)

enum { ROUNDS = 32, WORKERS = 4, SIZE = 96 * 1024 + 19, GUARD = 0x5a };
static char sent[SIZE], received[SIZE + 1];
static const char* paths[WORKERS] = {
    "/mix0.bin", "/fat32/mix1.bin", "/mix2.bin", "/fat32/mix3.bin"
};

static void submit(int ring, int op, int fd, char* buf, int size, unsigned int tag) {
    struct uring_sqe sqe = { .op = op, .fd = fd, .buf = buf, .len = size, .uarg = tag };
    CHECK(uring_submit(ring, &sqe) == 0);
}

static void worker(const char* path, int seed) {
    // Dirty private COW pages in user mode. Let the disk worker break COW
    // on the receive buffer, including the last partial page.
    for (int i = 0; i < SIZE; i++) sent[i] = 1 + (i ^ (i >> 10) ^ seed) % 251;
    CHECK(create_file(path) == 0);
    int out = open(path), in = open(path);
    CHECK(out >= 0 && in >= 0);
    int fds[2];
    CHECK(pipe(fds) == 0);
    int ring = uring_create(3);
    CHECK(ring >= 0);
    char byte = 0;
    struct uring_cqe cqe;
    submit(ring, URING_OP_READ, fds[0], &byte, 1, 0);
    CHECK(uring_wait(ring, &cqe, 1, 20) == 0);

    // Independent offsets on the same file. The disk queue preserves order
    // while the pipe may complete before, between or after these requests.
    submit(ring, URING_OP_WRITE, out, sent, SIZE, 1);
    submit(ring, URING_OP_READ, in, received, SIZE + 1, 2);
    CHECK(close(out) == 0 && close(in) == 0);
    CHECK(write(fds[1], "P", 1) == 1);
    unsigned int seen = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(uring_wait(ring, &cqe, 1, 10000) == 1);
        CHECK(cqe.uarg < 3 && !(seen & (1u << cqe.uarg)));
        seen |= 1u << cqe.uarg;
        CHECK(cqe.op == (cqe.uarg == 1 ? URING_OP_WRITE : URING_OP_READ));
        if (cqe.res != (cqe.uarg ? SIZE : 1)) {
            char value[9];
            hex_to_str(cqe.res, value);
            print(path);
            print(cqe.uarg == 0 ? " pipe" : cqe.uarg == 1 ? " write" : " read");
            print(" unexpected result 0x");
            print(value);
            print("\n");
            exit(1);
        }
        CHECK(cqe.fd == (unsigned int)(cqe.uarg == 0 ? fds[0] : cqe.uarg == 1 ? out : in));
    }
    CHECK(uring_wait(ring, &cqe, 1, 0) == 0 && byte == 'P');
    CHECK(!memcmp(sent, received, SIZE) && received[SIZE] == GUARD);
    CHECK(unlink(path) == 0);

    // Alternate explicit cancellation with implicit cleanup on process exit.
    submit(ring, URING_OP_READ, fds[0], &byte, 1, 3);
    if ((seed ^ (seed / WORKERS)) & 1) CHECK(uring_free(ring) == 0);
    exit(0);
}

int main(void) {
    struct system_info warm = {0}, now;
    struct process_info tasks[2];
    memset(received, GUARD, sizeof(received));
    int network = spawn("/bin/nettests.elf", "nettests.elf");
    CHECK(network > 0);
    for (int round = 0; round < ROUNDS; round++) {
        int children[WORKERS];
        for (int i = 0; i < WORKERS; i++) {
            children[i] = fork();
            CHECK(children[i] >= 0);
            if (!children[i]) worker(paths[i], round * WORKERS + i);
        }
        for (int i = WORKERS - 1; i >= 0; i--) CHECK(wait(children[i]) == 0);
        if (!round) CHECK(wait(network) == 0);
        CHECK(get_processes(tasks, 2) == 1 && tasks[0].state == TASK_RUNNING);
        for (int i = 0; i < SIZE; i++) CHECK(sent[i] == 0 && received[i] == GUARD);
        CHECK(get_system_info(&now) == 0);
        // kmalloc keeps pages for reuse. Allow some variation after warm-up,
        // but catch even one lost page per worker across the remaining rounds.
        if (round == 3) warm = now;
        if (round > 3) CHECK(now.memory_used_kib <= warm.memory_used_kib + 64);
    }
    print("MIXED_COW_IO_OK\n");
    print("MIXED_REAP_OK\n");
    return 0;
}
