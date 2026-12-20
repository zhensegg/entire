#include "../../lib/lib.h"
#include "../../lib/pwd.h"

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

static int check_metadata_errors(const char* path) {
    struct fs_stat before, after;
    if (stat(path, &before) < 0) return 1;

    // The disk fixture rejects writes to this inode's sector.
    int chmod_result = chmod(path, (before.mode ^ 0200) & 07777);
    int chown_result = chown(path, before.uid ^ 1, before.gid ^ 1);
    if (chmod_result != -1) print("chmod did not return the inode write error\n");
    if (chown_result != -1) print("chown did not return the inode write error\n");
    if (chmod_result != -1 || chown_result != -1) return 2;

    if (stat(path, &after) < 0 || after.mode != before.mode ||
        after.uid != before.uid || after.gid != before.gid) return 3;
    return 0;
}

int main(void) {
    int result = check_failure("/fault.bin");
    if (result) return 10 + result;
    if (check_size_error("/size.bin") < 0) return 18;
    print("EXT2_WRITE_FAULT_OK\n");
    result = check_metadata_errors("/size.bin");
    if (result) return 30 + result;
    print("EXT2_METADATA_WRITE_FAULT_OK\n");
    char verifier[PASSWORD_HASH_SIZE], after[PASSWORD_HASH_SIZE];
    const char* replacement = "p1$00000000000000000000000000000000$"
                              "0000000000000000000000000000000000000000000000000000000000000000";
    // A locked release template has no rows. Exercise first insertion there
    // and replacement on a provisioned disk. Both must fail at inode commit.
    struct fs_stat before, current;
    if (stat("/etc/shadow", &before) < 0 || password_verifier("root", verifier) < 0 ||
        (!verifier[0] && before.size)) return 34;
    if (update_password("root", verifier, replacement) != -1) return 35;
    if (stat("/etc/shadow", &current) < 0 || current.size != before.size ||
        password_verifier("root", after) < 0 || strcmp(verifier, after)) return 36;
    print("SHADOW_INODE_WRITE_FAULT_OK\n");

    result = check_failure("/fat32/fault.bin");
    if (result) return 20 + result;
    if (check_size_error("/fat32/size.bin") < 0) return 28;
    if (create_file("/fat32/probe.bin") != -1 || open("/fat32/probe.bin") >= 0) return 29;
    print("FAT32_WRITE_FAULT_OK\n");
    return 0;
}
