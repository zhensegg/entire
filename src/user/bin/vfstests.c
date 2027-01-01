#include "abi/vfs.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CHECK(expr) do { if (!(expr)) { print("VFS_FAIL " #expr "\n"); exit(1); } } while (0)

static int positional_worker(void* arg) {
    int fd = (uintptr_t)arg;
    char data[8];
    for (unsigned i = 0; i < 32; i++) {
        if (pread(fd, data, 3, 0) != 3 || memcmp(data, "aBc", 3)) return 1;
    }
    return 0;
}

static void denied_rename(void) {
    CHECK(!mkdir("/vfs/sticky") && !chmod("/vfs/sticky", 01777));
    CHECK(!create_file("/vfs/sticky/protected") && !chmod("/vfs", 0777));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!setuid(1234));
        CHECK(rename("/vfs/sticky/protected", "/vfs/sticky/other") < 0);
        CHECK(!create_file("/vfs/sticky/own"));
        CHECK(rename("/vfs/sticky/own", "/vfs/sticky/protected") < 0);
        CHECK(!rename("/vfs/sticky/own", "/vfs/sticky/other"));
        exit(0);
    }
    CHECK(!wait(pid));
}

int main(void) {
    CHECK(!mkdir("/vfs") && !mkdir("/vfs/sub"));
    CHECK(!create_file("/vfs/a") && !create_file("/vfs/b"));
    int a = open("/vfs/a"), b = open("/vfs/b");
    CHECK(a >= 0 && b >= 0 && !fsync(a) && fsync(-1) < 0);
    CHECK(write(a, "abcdef", 6) == 6 && write(b, "victim", 6) == 6);
    CHECK(!seek(a, 2) && pwrite(a, "B", 1, 1) == 1 && !fsync(a));
    CHECK(pwrite(a, "Z", 1, 8195) == 1);
    char data[12] = {0};
    CHECK(pread(a, data, 3, 0) == 3 && !memcmp(data, "aBc", 3));
    CHECK(pread(a, data, 4, 8192) == 4 && !memcmp(data, "\0\0\0Z", 4));
    CHECK(pread(a, data, 1, 8196) == 0 && pwrite(a, data, 2, 0x7fffffffu) < 0);
    CHECK(pread(a, data, 1, 1ull << 32) < 0 && pread(a, (void*)1, 1, 0) < 0);
    CHECK(raw_syscall2(SYS_RENAME, (uintptr_t)"/vfs/a", 1) == (uintptr_t)-1);
    int threads[4];
    for (unsigned i = 0; i < 4; i++) CHECK((threads[i] = thread_create(positional_worker, (void*)(uintptr_t)a)) >= 0);
    for (unsigned i = 0; i < 4; i++) {
        int result;
        CHECK(!thread_join(threads[i], &result) && !result);
    }
    CHECK(read(a, data, 2) == 2 && !memcmp(data, "cd", 2));
    int pipefd[2];
    CHECK(!pipe(pipefd) && pread(pipefd[0], data, 1, 0) < 0 &&
          pwrite(pipefd[1], data, 1, 0) < 0 && fsync(pipefd[1]) < 0);
    close(pipefd[0]); close(pipefd[1]);

    CHECK(!rename("/vfs/a", "/vfs/a") && !rename("/vfs/a", "/vfs/b"));
    CHECK(open("/vfs/a") < 0);
    int newb = open("/vfs/b");
    CHECK(newb >= 0 && read(newb, data, 3) == 3 && !memcmp(data, "aBc", 3));
    CHECK(pread(b, data, 6, 0) == 6 && !memcmp(data, "victim", 6));
    CHECK(pwrite(b, "V", 1, 0) == 1 && !fsync(b));
    CHECK(pread(newb, data, 3, 0) == 3 && !memcmp(data, "aBc", 3));

    CHECK(!unlink("/vfs/b") && open("/vfs/b") < 0 && !create_file("/vfs/b"));
    int replacement = open("/vfs/b");
    CHECK(replacement >= 0 && pread(replacement, data, sizeof(data), 0) == 0);
    CHECK(!close(replacement) && !close(newb) && !close(b));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(pread(a, data, 3, 0) == 3 && !memcmp(data, "aBc", 3));
        CHECK(pwrite(a, "XY", 2, 3) == 2 && !fsync(a));
        exit(0);
    }
    CHECK(!wait(pid));
    CHECK(dup2(a, 63) == 63 && !close(a));
    int ring = uring_create(2);
    CHECK(ring >= 0);
    struct uring_sqe sqe = {.op = URING_OP_READ, .fd = 63, .buf = data, .len = 2};
    CHECK(!uring_submit(ring, &sqe) && !close(63));
    struct uring_cqe cqe;
    CHECK(uring_wait(ring, &cqe, 1, 2500) == 1 && cqe.res == 2 && !memcmp(data, "Yf", 2));
    CHECK(!uring_free(ring));

    CHECK(!mkdir("/vfs/other") && !mkdir("/vfs/sub/nested"));
    CHECK(rename("/vfs/sub", "/vfs/sub/nested/cycle") < 0);
    CHECK(rename("/vfs/other", "/vfs/sub") < 0);
    CHECK(rename("/vfs/b", "/dev/b") < 0 && rename("/vfs/b", "/vfs/other") < 0);
    CHECK(rename("/vfs/b/", "/vfs/file") < 0 && rename("/vfs/sub/.", "/vfs/file") < 0);
    CHECK(!chdir("/vfs/sub/nested") && rename("/vfs/sub", "/vfs/moved") < 0);
    CHECK(!chdir("/") && !rename("/vfs/sub", "/vfs/other/moved"));
    CHECK(!rename("/vfs/other/moved/nested", "/vfs/empty") && !unlink("/vfs/other/moved"));
    CHECK(!unlink("/vfs/other"));
    CHECK(!mkdir("/vfs/first") && !mkdir("/vfs/second"));
    CHECK(!mkdir("/vfs/first/source") && !mkdir("/vfs/second/empty"));
    CHECK(!rename("/vfs/first/source", "/vfs/second/empty"));
    CHECK(!unlink("/vfs/first") && !unlink("/vfs/second/empty") && !unlink("/vfs/second"));
    CHECK(!chdir("/vfs") && !rename("b", "renamed") && !chdir("/"));
    CHECK(open("/vfs/b") < 0 && !unlink("/vfs/renamed"));
    denied_rename();
    print("VFS_OK\n");
    return 0;
}
