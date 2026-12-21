#include "../../lib/lib.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        print("diskoutage failed: " #expr "\n"); \
        exit(1); \
    } \
} while (0)

enum { DEPTH = 32, SIZE = 1024 };
static char payload[SIZE], received[SIZE];
static int files[2], rings[2];
static const char* paths[] = { "/outage.bin", "/fat32/outage.bin" };

static void submit(int ring, int fd, int op, unsigned int tag) {
    struct uring_sqe sqe = {
        .op = op, .fd = fd, .buf = op == URING_OP_WRITE ? payload : received,
        .len = SIZE, .uarg = tag
    };
    CHECK(uring_submit(ring, &sqe) == 0);
}

// A separate task and a nondisk ring must run even when the disk worker
// owns the VFS lock and all disk queue slots are occupied.
static void heartbeat(void) {
    int ends[2], ring = uring_create(1);
    CHECK(ring >= 0 && pipe(ends) == 0);
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        sleep(100);
        exit(write(ends[1], "P", 1) == 1 ? 0 : 1);
    }
    char byte = 0;
    struct uring_sqe sqe = { .op = URING_OP_READ, .fd = ends[0], .buf = &byte, .len = 1 };
    struct uring_cqe result;
    CHECK(uring_submit(ring, &sqe) == 0);
    CHECK(uring_wait(ring, &result, 1, 1000) == 1 && result.res == 1 && byte == 'P');
    CHECK(wait(pid) == 0 && uring_free(ring) == 0);
    CHECK(close(ends[0]) == 0 && close(ends[1]) == 0);
}

static void failure_batch(int first_op, int stalled) {
    struct uring_cqe result;
    for (int i = 0; i < DEPTH; i++) {
        for (int j = 0; j < 2; j++) {
            int op = i % 2 ? 1 - first_op : first_op;
            submit(rings[j], files[j], op, j * DEPTH + i);
        }
    }
    heartbeat();
    for (int i = 0; i < DEPTH; i++) {
        for (int j = 0; j < 2; j++) {
            // One command deadline and one recovery deadline for the
            // entire outage, even with multiple rings waiting for the disk.
            if (stalled && !i) {
                CHECK(uring_wait(rings[j], &result, 1, 3000) == 0);
                heartbeat();
                CHECK(uring_wait(rings[j], &result, 1, 4000) == 1);
            } else {
                CHECK(uring_wait(rings[j], &result, 1, 1000) == 1);
            }
            CHECK(result.res == -1 && result.uarg == (unsigned)(j * DEPTH + i));
            CHECK(result.fd == (unsigned)files[j]);
            CHECK(result.op == (unsigned)(i % 2 ? 1 - first_op : first_op));
        }
    }
    for (int j = 0; j < 2; j++) CHECK(uring_wait(rings[j], &result, 1, 0) == 0);
    for (int i = 0; i < SIZE; i++) CHECK(received[i] == 0);
}

static void outage(char mode) {
    memset(received, 0, SIZE);
    failure_batch(mode == 'r' ? URING_OP_READ : URING_OP_WRITE, mode != 'e');
    print("OUTAGE_FIRST_BATCH_OK\n");
    failure_batch(URING_OP_READ, 0);
    print("OUTAGE_SECOND_BATCH_OK\n");
    if (mode == 'e') {
        // Keep refilling both rings under permanent EIO. Allow the same
        // 64 KiB of allocator variation as the mixed workload.
        struct system_info warm, after;
        CHECK(get_system_info(&warm) == 0);
        for (int batch = 2; batch < 128; batch++) {
            failure_batch(batch % 2, 0);
            CHECK(get_system_info(&after) == 0);
            CHECK(after.memory_used_kib <= warm.memory_used_kib + 64);
        }
        print("EIO_8192_MEMORY_OK\n");
    }
    for (int j = 0; j < 2; j++) CHECK(open(paths[j]) == -1);
    char listing[512];
    CHECK(listdir("/", listing, sizeof(listing), 0) == -1);
    CHECK(listdir("/fat32", listing, sizeof(listing), 0) == -1);
    CHECK(create_file("/fat32/offline.bin") == -1);
    heartbeat();
    if (mode == 'e') {
        print("OUTAGE_EIO_OK\n");
        return;
    }

    char key;
    print(mode == 'r' ? "READ_OUTAGE_DRAINED\n" : "WRITE_OUTAGE_DRAINED\n");
    CHECK(read(0, &key, 1) == 1 && key == 'g');
    // Successful reads through the original descriptors also check that
    // failed transfers did not advance either file offset.
    for (int j = 0; j < 2; j++) {
        struct uring_cqe result;
        memset(received, 0, SIZE);
        submit(rings[j], files[j], URING_OP_READ, 100);
        CHECK(uring_wait(rings[j], &result, 1, 2000) == 1);
        CHECK(result.res == SIZE && result.uarg == 100 && !memcmp(received, payload, SIZE));
    }
    print("OUTAGE_RECOVERED\n");
}

int main(void) {
    // A timed-out sector can still reach disk. Overwrite with identical bytes.
    memset(payload, 'A', SIZE);
    for (int j = 0; j < 2; j++) {
        files[j] = open(paths[j]);
        rings[j] = uring_create(DEPTH);
        CHECK(files[j] >= 0 && rings[j] >= 0);
    }
    char mode;
    print("OUTAGE_READY\n");
    CHECK(read(0, &mode, 1) == 1 && (mode == 'r' || mode == 'e'));
    outage(mode);
    if (mode == 'r') {
        // Inject another outage on the same controller and rings.
        for (int j = 0; j < 2; j++) {
            CHECK(close(files[j]) == 0);
            files[j] = open(paths[j]);
            CHECK(files[j] >= 0);
        }
        print("WRITE_OUTAGE_READY\n");
        CHECK(read(0, &mode, 1) == 1 && mode == 'w');
        // Consume QEMU's initial write allowance without changing either
        // test descriptor's offset or the contents of the fixture.
        int prime = open(paths[1]);
        CHECK(prime >= 0 && write(prime, payload, 1) == 1 && close(prime) == 0);
        outage(mode);
    }
    for (int j = 0; j < 2; j++) CHECK(close(files[j]) == 0 && uring_free(rings[j]) == 0);
    return 0;
}
