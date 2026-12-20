#include "../../lib/lib.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        print("slowdisk failed: " #expr "\n"); \
        exit(1); \
    } \
} while (0)

static char data[2048 + 19], copy[sizeof(data) + 1];

static void slow_write(const char* path, int expect_timeout) {
    int fd = open(path);
    int ring = uring_create(2);
    int ends[2];
    CHECK(fd >= 0 && ring >= 0 && pipe(ends) == 0);

    struct uring_sqe write_file = {
        .op = URING_OP_WRITE, .fd = fd, .buf = data, .len = sizeof(data), .uarg = 1
    };
    struct uring_cqe result;
    CHECK(uring_submit(ring, &write_file) == 0);
    CHECK(close(fd) == 0);
    // A short wait must not cancel the write.
    CHECK(uring_wait(ring, &result, 1, 30) == 0);

    // Nonblocking requests must still make progress while ATA is busy.
    char byte = 0;
    struct uring_sqe read_pipe = {
        .op = URING_OP_READ, .fd = ends[0], .buf = &byte, .len = 1, .uarg = 2
    };
    CHECK(uring_submit(ring, &read_pipe) == 0);
    CHECK(write(ends[1], "P", 1) == 1);
    CHECK(uring_wait(ring, &result, 1, 1000) == 1);
    CHECK(result.uarg == 2 && result.res == 1 && byte == 'P');
    if (expect_timeout) {
        // The second sector takes eight seconds. ATA should give up after five.
        CHECK(uring_wait(ring, &result, 1, 3000) == 0);
        CHECK(uring_wait(ring, &result, 1, 4000) == 1);
        CHECK(result.uarg == 1 && result.res == -1);
    } else {
        CHECK(uring_wait(ring, &result, 1, 15000) == 1);
        CHECK(result.uarg == 1 && result.res == (int)sizeof(data));
    }
    CHECK(uring_wait(ring, &result, 1, 0) == 0);
    CHECK(uring_free(ring) == 0);
    CHECK(close(ends[0]) == 0 && close(ends[1]) == 0);
    if (expect_timeout) return;

    fd = open(path);
    CHECK(fd >= 0 && read(fd, copy, sizeof(copy)) == (int)sizeof(data));
    CHECK(!memcmp(data, copy, sizeof(data)));
    CHECK(close(fd) == 0);
}

int main(void) {
    for (unsigned int i = 0; i < sizeof(data); i++) data[i] = 1 + i % 251;
    // The second boot reuses the verified image. Overwrite with identical
    // bytes because the device may finish a sector after the ATA deadline.
    int fd = open("/slow.bin");
    CHECK(fd >= 0);
    int len = read(fd, copy, sizeof(copy));
    CHECK(close(fd) == 0);
    if (len == (int)sizeof(data)) {
        CHECK(!memcmp(data, copy, sizeof(data)));
        slow_write("/slow.bin", 1);
        print("ATA_TIMEOUT_URING_OK\n");
        return 0;
    }
    CHECK(len == 1 && copy[0] == 'A');
    slow_write("/slow.bin", 0);
    print("EXT2_SLOW_URING_OK\n");
    slow_write("/fat32/slow.bin", 0);
    print("FAT32_SLOW_URING_OK\n");
    return 0;
}
