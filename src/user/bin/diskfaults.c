#include "../../lib/lib.h"

#define FILE_BYTES 2048
#define GOOD_BYTES 1024

static char data[FILE_BYTES];

static int check_failure(const char* path) {
    int fd = open(path);
    if (fd < 0) return 1;
    memset(data, 'X', sizeof(data));
    if (write(fd, data, sizeof(data)) != GOOD_BYTES) return 2;
    if (write(fd, data + GOOD_BYTES, FILE_BYTES - GOOD_BYTES) != -1) return 3;
    close(fd);

    fd = open(path);
    int ring = uring_create(1);
    memset(data, 'Y', sizeof(data));
    struct uring_sqe sqe = { .op = URING_OP_WRITE, .fd = fd, .buf = data, .len = sizeof(data) };
    struct uring_cqe result;
    if (fd < 0 || ring < 0 || uring_submit(ring, &sqe) < 0 ||
        uring_wait(ring, &result, 1, 2000) != 1 || result.res != GOOD_BYTES) return 4;
    sqe.buf = data + GOOD_BYTES;
    sqe.len = FILE_BYTES - GOOD_BYTES;
    if (uring_submit(ring, &sqe) < 0 || uring_wait(ring, &result, 1, 2000) != 1 ||
        result.res != -1) return 5;
    uring_free(ring);
    close(fd);

    fd = open(path);
    if (fd < 0 || read(fd, data, sizeof(data)) != sizeof(data)) return 6;
    close(fd);
    for (unsigned int i = 0; i < sizeof(data); i++) {
        if (data[i] != (i < GOOD_BYTES ? 'Y' : 'A')) return 7;
    }
    return 0;
}

static int check_size_error(const char* path) {
    int fd = open(path);
    char bytes[2048];
    memset(bytes, 'Z', sizeof(bytes));
    if (fd < 0 || write(fd, bytes, sizeof(bytes)) != -1) return -1;
    close(fd);
    fd = open(path);
    if (fd < 0 || read(fd, bytes, sizeof(bytes)) != 1) return -1;
    close(fd);
    return 0;
}

int main(void) {
    int result = check_failure("/fault.bin");
    if (result) return 10 + result;
    if (check_size_error("/size.bin") < 0) return 18;
    print("EXT2_WRITE_FAULT_OK\n");
    result = check_failure("/fat32/fault.bin");
    if (result) return 20 + result;
    if (check_size_error("/fat32/size.bin") < 0) return 28;
    print("FAT32_WRITE_FAULT_OK\n");
    return 0;
}
