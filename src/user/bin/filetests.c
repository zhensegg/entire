#include "../../lib/lib.h"

static char payload[3 * 1024 * 1024 + 19];
static char received[sizeof(payload) + 17];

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

static int background_file(int ring, const char* path, unsigned int length) {
    if (create_file(path) != 0) return 1;
    int fd = open(path);
    if (fd < 0 || transfer(ring, URING_OP_WRITE, fd, payload, length) < 0) return 2;
    close(fd);
    if (wait_on_empty_pipe() < 0) return 10;
    unsigned int observed = 0;
    for (int i = 0; i < 500; i++) {
        fd = open(path);
        if (fd < 0) return 3;
        observed = read(fd, received, length);
        close(fd);
        if (observed == length) break;
        sleep(10);
    }
    if (observed != length || memcmp(received, payload, length)) return 4;
    if (!complete(ring, length)) return 5;

    // A short overwrite must leave the rest of the file intact.
    fd = open(path);
    payload[0] ^= 0x7f;
    if (fd < 0 || transfer(ring, URING_OP_WRITE, fd, payload, 1) < 0 ||
        !complete(ring, 1)) return 12;
    close(fd);

    memset(received, 0, length);
    fd = open(path);
    if (fd < 0 || transfer(ring, URING_OP_READ, fd, received, length + 17) < 0) return 6;
    close(fd);
    volatile char* last = received + length - 1;
    for (int i = 0; i < 500 && !*last; i++) sleep(10);
    if (memcmp(received, payload, length)) return 7;
    if (!complete(ring, length)) return 8;
    struct uring_cqe extra;
    if (uring_wait(ring, &extra, 1, 0) != 0) return 11;
    return unlink(path) == 0 ? 0 : 9;
}

// Exercise offsets on both sides of sector, page, worker buffer and Ext2
// block-map boundaries. A duplicated file shares its offset across fork.
static int seek_to(int fd, unsigned int offset) {
    int result;
    asm volatile("int $0x80" : "=a"(result) : "a"(9), "b"(fd), "c"((uintptr_t)offset) : "memory");
    return result;
}

static int boundary_io(const char* path) {
    static const unsigned int boundaries[] = {512, 1024, 4096, 12 * 1024, 32768, 268 * 1024};
    const unsigned int end = 268 * 1024 + 8;
    if (create_file(path)) return 1;
    int fd = open(path);
    if (fd < 0 || write(fd, payload, end) != (int)end) return 2;
    for (unsigned int i = 0; i < sizeof(boundaries) / sizeof(*boundaries); i++) {
        unsigned int offset = boundaries[i] - 1;
        payload[offset] ^= 0x55;
        payload[offset + 1] ^= 0x33;
        if (seek_to(fd, offset) || write(fd, payload + offset, 2) != 2) return 3;
    }
    if (seek_to(fd, 0) || dup2(fd, 97) != 97) return 4;
    int pid = fork();
    if (!pid) exit(read(97, received, 513) == 513 && !memcmp(received, payload, 513) ? 0 : 1);
    if (pid < 0 || wait(pid) || close(97)) return 5;
    if (read(fd, received, end) != (int)end - 513 ||
        memcmp(received, payload + 513, end - 513) || read(fd, received, 1) != 0) return 6;
    if (close(fd) || unlink(path)) return 7;
    return 0;
}

int main(void) {
    for (unsigned int i = 0; i < sizeof(payload); i++) payload[i] = 1 + ((i ^ (i >> 10) ^ (i >> 18)) % 251);
    int ring = uring_create(2);
    if (ring < 0) return 1;
    int status = background_file(ring, "/ringfile.bin", sizeof(payload));
    if (status) return 10 + status;
    print("EXT2_BACKGROUND_IO_OK\n");
    status = background_file(ring, "/fat32/ringfile.bin", sizeof(payload));
    if (status) return 20 + status;
    print("FAT32_BACKGROUND_IO_OK\n");
    status = boundary_io("/edges.bin");
    if (status) return 30 + status;
    print("EXT2_OFFSETS_OK\n");
    status = boundary_io("/fat32/edges.bin");
    if (status) return 40 + status;
    print("FAT32_OFFSETS_OK\n");
    return uring_free(ring);
}
