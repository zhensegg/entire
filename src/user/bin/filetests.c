#include "../../lib/lib.h"

static char payload[128 * 1024 + 19];
static char received[sizeof(payload)];

static int transfer(int ring, int op, int fd, char* buffer, int length) {
    struct uring_sqe sqe = { .op = op, .fd = fd, .buf = buffer, .len = length, .uarg = 42 };
    return uring_submit(ring, &sqe);
}

static int complete(int ring, int length) {
    struct uring_cqe result;
    return uring_wait(ring, &result, 1, 2000) == 1 &&
           result.res == length && result.uarg == 42;
}

static int wait_on_empty_pipe(void) {
    int ends[2];
    int ring = uring_create(1);
    if (ring < 0 || pipe(ends) < 0) return -1;
    char byte;
    struct uring_cqe result;
    if (transfer(ring, URING_OP_READ, ends[0], &byte, 1) < 0 ||
        uring_wait(ring, &result, 1, 200) != 0 ||
        write(ends[1], "X", 1) != 1 || !complete(ring, 1) || byte != 'X') return -1;
    close(ends[0]);
    close(ends[1]);
    return uring_free(ring);
}

static int background_file(int ring, const char* path) {
    if (create_file(path) != 0) return 1;
    int fd = open(path);
    if (fd < 0 || transfer(ring, URING_OP_WRITE, fd, payload, sizeof(payload)) < 0) return 2;
    close(fd);
    if (wait_on_empty_pipe() < 0) return 10;
    int observed = 0;
    for (int i = 0; i < 100; i++) {
        fd = open(path);
        if (fd < 0) return 3;
        observed = read(fd, received, sizeof(received));
        close(fd);
        if (observed == sizeof(received)) break;
        sleep(10);
    }
    if (observed != sizeof(received) || memcmp(received, payload, sizeof(payload))) return 4;
    if (!complete(ring, sizeof(payload))) return 5;

    memset(received, 0, sizeof(received));
    fd = open(path);
    if (fd < 0 || transfer(ring, URING_OP_READ, fd, received, sizeof(received)) < 0) return 6;
    close(fd);
    volatile char* last = received + sizeof(received) - 1;
    for (int i = 0; i < 100 && !*last; i++) sleep(10);
    if (memcmp(received, payload, sizeof(payload))) return 7;
    if (!complete(ring, sizeof(received))) return 8;
    return unlink(path) == 0 ? 0 : 9;
}

int main(void) {
    for (unsigned int i = 0; i < sizeof(payload); i++) payload[i] = 1 + (i % 251);
    int ring = uring_create(2);
    if (ring < 0) return 1;
    int status = background_file(ring, "/ringfile.bin");
    if (status) return 10 + status;
    print("EXT2_BACKGROUND_IO_OK\n");
    status = background_file(ring, "/fat32/ringfile.bin");
    if (status) return 20 + status;
    print("FAT32_BACKGROUND_IO_OK\n");
    return uring_free(ring);
}
