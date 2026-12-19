#include "../../lib/lib.h"
#include "../../lib/process.h"
#include "../../memory/paging.h"
#include "../../abi/system.h"

static int passed = 0;
static int failed = 0;

enum {
    WAIT_SIGILL = 128 + 4,
    WAIT_SIGFPE = 128 + 8
};

static void ok(const char* name) {
    passed++;
    print("[PASS] ");
    print(name);
    print("\n");
}

static void fail(const char* name, const char* reason) {
    failed++;
    print("[FAIL] ");
    print(name);
    print(" - ");
    print(reason);
    print("\n");
}

static void check(int cond, const char* name, const char* reason) {
    if (cond) ok(name);
    else fail(name, reason);
}

// ---- T1: identity ----------------------------------------------------
static void test_identity(void) {
    int uid = getuid();
    check(uid == 0, "identity/root-uid", "expected uid 0 in test mode");
}

// ---- T2: file IO lifecycle -------------------------------------------
static void test_file_io(void) {
    const char* p = "/t_file.txt";
    check(create_file(p) == 0, "file/create", "create_file failed");

    int fd = open(p);
    check(fd >= 0, "file/open", "open after create failed");
    if (fd < 0) return;

    const char* msg = "hello entire";
    int len = strlen(msg);
    check(write(fd, msg, len) == len, "file/write", "short write");
    check(close(fd) == 0, "file/close", "close failed");

    fd = open(p);
    check(fd >= 0, "file/reopen", "reopen failed");
    if (fd < 0) return;

    char buf[64];
    memset(buf, 0, sizeof(buf));
    int n = read(fd, buf, sizeof(buf) - 1);
    check(n == len && memcmp(buf, msg, len) == 0, "file/read-back", "content mismatch");

    struct fs_stat st;
    check(stat(p, &st) == 0 && st.size == (unsigned int)len, "file/stat-size", "wrong size");
    close(fd);

    check(unlink(p) == 0, "file/unlink", "unlink failed");
    check(open(p) < 0, "file/gone", "file still openable after unlink");
}

static void test_access_modes(void) {
    // All changes are confined to newly created fixtures on the guest image.
    const char* dir = "/t_access";
    const char* path = "/t_access/item";
    struct fs_stat st;
    if (mkdir(dir) || create_file(path) || chown(dir, 1001, 2001) ||
        chown(path, 1001, 2001) || chmod(dir, 0730) || chmod(path, 06766)) {
        fail("access/fixture", "could not prepare permission fixtures");
        return;
    }
    check(chown(path, 65536, -1) < 0 && chown(path, -1, 65536) < 0 &&
          stat(path, &st) == 0 && st.uid == 1001 && st.gid == 2001,
          "access/uid-width", "ownership did not fit the disk format");
    int pid = fork();
    if (pid == 0) {
        char listing[128];
        if (setgid(2001) || setuid(1002)) exit(1);
        // Group has write and search, but cannot enumerate the directory.
        if (listdir(dir, listing, sizeof(listing), 0) >= 0 || chdir(dir) < 0) exit(2);
        umask(077);
        if (create_file("mine") || stat("mine", &st) || (st.mode & 0777) != 0600 ||
            st.uid != 1002 || st.gid != 2001 || unlink("mine")) exit(3);
        int fd = open("item");
        if (fd < 0 || write(fd, "g", 1) != 1 || close(fd)) exit(4);
        exit(0);
    }
    check(pid > 0 && wait(pid) == 0, "access/group-search", "group search, umask or mutation failed");
    check(stat(path, &st) == 0 && !(st.mode & 06000) && st.size == 1,
          "access/write-setid", "unprivileged data write retained elevated mode bits");

    // Read and write without search only allow a plain listing.
    if (chmod(dir, 0760)) { fail("access/mode", "chmod failed"); return; }
    pid = fork();
    if (pid == 0) {
        char buf[128];
        if (setgid(2001) || setuid(1002)) exit(1);
        if (listdir(dir, buf, sizeof(buf), 0) < 0 || listdir(dir, buf, sizeof(buf), 1) >= 0) exit(2);
        if (chdir(dir) >= 0 || open(path) >= 0 || create_file("/t_access/new") >= 0 ||
            mkdir("/t_access/sub") >= 0 || unlink(path) >= 0) exit(3);
        if (chdir("/root") >= 0 || listdir("/root", buf, sizeof(buf), 0) >= 0 ||
            getcwd(buf, sizeof(buf)) || strcmp(buf, "/")) exit(4);
        exit(0);
    }
    check(pid > 0 && wait(pid) == 0 && stat(path, &st) == 0, "access/no-search",
          "directory lookup, enumeration or modification ignored permissions");
    if (chmod(dir, 0700) || chmod(path, 0604)) { fail("access/mode", "chmod failed"); return; }
    pid = fork();
    if (pid == 0) {
        if (setgid(2002) || setuid(1001)) exit(1);
        if (chmod(path, 02600) || stat(path, &st) || (st.mode & 02000)) exit(2);
        exit(chown(path, 0, 0) < 0 ? 0 : 3);
    }
    check(pid > 0 && wait(pid) == 0, "access/owner", "ownership or group mode mismatch");
    check(unlink(path) == 0 && unlink(dir) == 0, "access/cleanup", "could not remove test fixtures");
}

static void test_system_open_files(void) {
    int files[10];
    int count = 0;
    for (; count < 10; count++) {
        files[count] = open("/message.txt");
        if (files[count] < 0) break;
    }
    int child = count == 10 ? fork() : -1;
    if (child == 0) {
        for (int i = 0; i < count; i++) close(files[i]);
        for (int i = 0; i < count; i++) {
            char byte;
            int fd = open("/message.txt");
            if (fd < 0 || read(fd, &byte, 1) != 1 || byte != 'H') exit(1);
        }
        exit(0);
    }
    int status = child > 0 ? wait(child) : -1;
    for (int i = 0; i < count; i++) close(files[i]);
    check(status == 0, "file/system-open-files", "two processes could not hold 20 independent files");
}

static void test_fd_growth(void) {
    // With stdio open, the last file is fd 94 and the pipe straddles 95/96.
    enum { FILES = 92, HOLE = 60 };
    int files[FILES];
    int count = 0;
    for (; count < FILES; count++) {
        files[count] = open("/message.txt");
        if (files[count] < 0) break;
    }
    char byte;
    int grown = count == FILES && read(files[FILES - 1], &byte, 1) == 1 && byte == 'H';
    check(grown, "fd/grow-open", "could not use 92 independent file descriptors");

    int ends[2];
    int piped = grown && pipe(ends) == 0;
    if (piped) {
        piped = ends[0] == files[FILES - 1] + 1 && ends[1] == ends[0] + 1 &&
                write(ends[1], "p", 1) == 1 && read(ends[0], &byte, 1) == 1 && byte == 'p';
        close(ends[0]);
        close(ends[1]);
    }
    check(piped, "fd/grow-pipe", "pipe could not allocate or use both slots across a boundary");

    int reused = 0;
    if (grown) {
        int hole = files[HOLE];
        if (close(hole) == 0) {
            files[HOLE] = open("/dev/null");
            reused = files[HOLE] == hole;
        }
    }
    for (int i = 0; i < count; i++) {
        if (files[i] >= 0) close(files[i]);
    }
    check(reused, "fd/reuse-lowest", "open skipped a free slot in an existing block");
}

static int exercise_many_fds(void) {
    enum { COUNT = 4096, FIRST_HOLE = 1024, END_HOLE = 2048 };
    int first = open("/dev/null");
    if (first < 0 || first >= FIRST_HOLE) return 1;
    for (int i = 1; i < COUNT; i++) {
        if (open("/dev/null") != first + i) return 2;
    }

    // Visit every open description in a permutation, including those near
    // the end of the dense range. The sparse alias must survive pruning.
    int high = __INT_MAX__;
    if (dup2(first, high) != high) return 3;
    for (int i = 0; i < COUNT; i++) {
        int fd = first + ((i * 2053) & (COUNT - 1));
        if (write(fd, "x", 1) != 1) return 4;
    }

    for (int fd = END_HOLE - 1; fd >= FIRST_HOLE; fd--) {
        if (close(fd) < 0) return 5;
    }
    int child = fork();
    if (child == 0) {
        if (close(first) < 0 || open("/dev/null") != first) exit(1);
        for (int fd = FIRST_HOLE; fd < END_HOLE; fd++) {
            if (open("/dev/null") != fd) exit(2);
        }
        exit(open("/dev/null") == first + COUNT && write(high, "x", 1) == 1 ? 0 : 3);
    }
    if (child < 0 || wait(child) != 0) return 6;
    if (close(FIRST_HOLE) != -1 || write(first, "x", 1) != 1) return 7;
    int ends[2];
    if (pipe(ends) < 0 || ends[0] != FIRST_HOLE || ends[1] != FIRST_HOLE + 1) return 8;
    return close(high) == 0 && close(high) == -1 ? 0 : 9;
}

static void test_many_fds(void) {
    int worker = fork();
    if (worker == 0) exit(exercise_many_fds());
    check(worker > 0 && wait(worker) == 0, "fd/4096-open",
          "lookup, lowest free slot or inheritance failed with 4096 independent opens");
}

static void test_sparse_fd(void) {
    int fd = open("/message.txt");
    int null_fd = open("/dev/null");
    int high = __INT_MAX__;
    int duplicated = fd >= 0 && null_fd >= 0 && dup2(null_fd, high) == high && dup2(fd, high) == high;
    int valid = duplicated && dup2(high, high) == high &&
                dup2(-1, high) == -1 && dup2(high, -1) == -1;
    check(valid, "fd/sparse-dup2", "dup2 failed at a sparse index or changed a slot on invalid input");

    int child = valid ? fork() : -1;
    if (child == 0) {
        if (close(fd) < 0) exit(1);
        exec("/bin/alltests.elf", "alltests fd-after-exec");
        exit(2);
    }
    char byte;
    check(child > 0 && wait(child) == 0 && read(fd, &byte, 1) == 1 && byte == 'e',
          "fd/inherit-exec", "fork or exec lost the sparse descriptor or its shared offset");
    close(high);
    if (null_fd >= 0) close(null_fd);
    if (fd >= 0) close(fd);
}

// ---- T3: directories and cwd -----------------------------------------
static void test_dirs(void) {
    check(mkdir("/t_dir") == 0, "dir/mkdir", "mkdir failed");

    char cwd[256];
    check(getcwd(cwd, sizeof(cwd)) == 0, "dir/getcwd-root", "getcwd failed at /");

    check(chdir("/t_dir") == 0, "dir/chdir", "chdir failed");
    check(getcwd(cwd, sizeof(cwd)) == 0 && strcmp(cwd, "/t_dir") == 0,
          "dir/cwd-value", cwd);

    check(create_file("inner.txt") == 0, "dir/relative-create", "relative create failed");
    struct fs_stat st;
    check(stat("/t_dir/inner.txt", &st) == 0, "dir/absolute-view", "stat via abs path failed");
    unlink("/t_dir/inner.txt");

    int child = fork();
    if (child == 0) {
        if (getcwd(cwd, sizeof(cwd)) < 0 || strcmp(cwd, "/t_dir") != 0) exit(1);
        if (chdir("/") < 0) exit(2);
        exit(0);
    }
    check(child > 0 && wait(child) == 0, "dir/child-cwd", "child failed to inherit or change cwd");
    check(getcwd(cwd, sizeof(cwd)) == 0 && strcmp(cwd, "/t_dir") == 0,
          "dir/parent-cwd", "child chdir changed parent's cwd");

    check(chdir("..") == 0, "dir/chdir-up", "chdir .. failed");
    check(getcwd(cwd, sizeof(cwd)) == 0 && strcmp(cwd, "/") == 0,
          "dir/cwd-back-to-root", cwd);
}

static void large_dir_path(char path[256], unsigned int index) {
    const char prefix[] = "/t_large_dir/";
    memcpy(path, prefix, sizeof(prefix) - 1);
    char* name = path + sizeof(prefix) - 1;
    name[0] = '0' + index / 100;
    name[1] = '0' + index / 10 % 10;
    name[2] = '0' + index % 10;
    memset(name + 3, 'x', 60);
    name[63] = '\0';
}

static void test_large_ext2_dir(void) {
    // A 63-byte name takes a 72-byte record, so this needs 15 blocks.
    enum { ENTRY_COUNT = 205 };
    const char* dir = "/t_large_dir";
    char path[256];
    struct fs_stat st;
    static char listing[16384];

    check(mkdir(dir) == 0, "ext2/large-dir-mkdir", "mkdir failed");
    int created = 0;
    for (; created < ENTRY_COUNT; created++) {
        large_dir_path(path, created);
        if (create_file(path) < 0) break;
    }
    check(created == ENTRY_COUNT && stat(dir, &st) == 0 && st.size >= 15 * 1024,
          "ext2/large-dir-growth", "directory failed to grow into indirect blocks");
    if (created != ENTRY_COUNT) return;

    int listed = listdir(dir, listing, sizeof(listing), 0) == 0;
    int found = 0;
    for (; found < ENTRY_COUNT; found++) {
        large_dir_path(path, found);
        if (stat(path, &st) < 0) break;
    }
    check(found == ENTRY_COUNT, "ext2/large-dir-lookup", "an entry was lost after directory growth");
    const char* name = path + sizeof("/t_large_dir/") - 1;
    const char dots[] = "/. /.. ";
    const char* line = listing + sizeof(dots) - 1;
    listed = listed && strncmp(listing, dots, sizeof(dots) - 1) == 0;
    for (int i = 0; listed && i < ENTRY_COUNT; i++) {
        large_dir_path(path, i);
        size_t len = strlen(name);
        listed = strncmp(line, name, len) == 0 && line[len] == ' ';
        if (listed) line += len + 1;
    }
    check(listed && *line == '\0', "ext2/large-dir-list", "listing missed directory entries");

    large_dir_path(path, ENTRY_COUNT - 2);
    int fd = open(path);
    int wrote = fd >= 0 && write(fd, "ok", 2) == 2;
    if (fd >= 0) close(fd);
    fd = open(path);
    char content[2];
    check(wrote && fd >= 0 && read(fd, content, sizeof(content)) == sizeof(content) &&
          memcmp(content, "ok", sizeof(content)) == 0,
          "ext2/large-dir-open", "could not read back a file in an indirect directory block");
    if (fd >= 0) close(fd);
    check(unlink(path) == 0 && stat(path, &st) < 0,
          "ext2/large-dir-unlink", "could not remove an indirect directory entry");
    path[strlen(path) - 1] = 'y';
    struct fs_stat parent;
    check(stat(dir, &parent) == 0 && create_file(path) == 0 && stat(path, &st) == 0 &&
          stat(dir, &st) == 0 && st.size == parent.size,
          "ext2/large-dir-reuse", "did not reuse the free slot in an indirect block");
    large_dir_path(path, ENTRY_COUNT - 1);
    check(stat(path, &st) == 0, "ext2/large-dir-neighbor", "neighbor disappeared after slot reuse");
}

// ---- T4: fork/exec/wait with exit status ------------------------------
static volatile int child_status_result = -1000;

static void test_exec_status(void) {
    int pid = fork();
    if (pid == 0) {
        if (exec("/bin/no_such_bin.elf", "") < 0) {
            exit(42);
        }
        exit(43); // Should not happen.
    }
    int st = wait(pid);
    check(st == 42, "exec/fail-exit-status", "wait did not return child status 42");

    pid = fork();
    if (pid == 0) {
        exec("/bin/echo_args.elf", "a b c");
        exit(1);
    }
    st = wait(pid);
    check(st == 0, "exec/echo-args-status", "echo_args exited nonzero");

    pid = fork();
    if (pid == 0) {
        char path[] = "/bin/echo_args.elf";
        exec(path, "");
        exit(1);
    }
    check(pid > 0 && wait(pid) == 0, "exec/default-argv", "exec could not use a user-stack path");
}

// ---- T5: pipes ---------------------------------------------------------
static void test_pipes(void) {
    int p[2];
    if (pipe(p) < 0) {
        fail("pipe/create", "pipe syscall failed");
        return;
    }

    int pid = fork();
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], 1);
        close(p[1]);
        print("PING");
        exit(0);
    }

    close(p[1]);
    char buf[16];
    memset(buf, 0, sizeof(buf));
    int total = 0;
    // Child exits right after writing, so EOF terminates the loop.
    while (total < 4) {
        int n = read(p[0], buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    close(p[0]);
    wait(pid);

    check(total == 4 && memcmp(buf, "PING", 4) == 0, "pipe/data", "pipe payload mismatch");
}

// A full-size record must remain intact even when the circular buffer wraps.
enum { PIPE_CAPACITY = 4096 };
static char pipe_record[PIPE_CAPACITY + 2];

static void test_pipe_records(void) {
    int p[2];
    if (pipe(p) < 0) { fail("pipe/records", "pipe creation failed"); return; }
    write(p[1], "x", 1);
    int writers[2];
    for (int i = 0; i < 2; i++) {
        writers[i] = fork();
        if (writers[i] == 0) {
            close(p[0]);
            memset(pipe_record, 'A' + i, PIPE_CAPACITY);
            for (int j = 0; j < 3; j++) {
                if (write(p[1], pipe_record, PIPE_CAPACITY) != PIPE_CAPACITY) exit(1);
            }
            exit(0);
        }
    }
    close(p[1]);
    char buf[317];
    int intact = read(p[0], buf, 1) == 1 && buf[0] == 'x';
    int counts[2] = {0, 0};
    unsigned int offset = 0;
    char tag = 0;
    int n;
    while ((n = read(p[0], buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n; i++) {
            if (offset % PIPE_CAPACITY == 0) {
                tag = buf[i];
                if (tag == 'A' || tag == 'B') counts[tag - 'A']++;
                else intact = 0;
            }
            if (buf[i] != tag) intact = 0;
            offset++;
        }
    }
    close(p[0]);
    for (int i = 0; i < 2; i++) {
        if (writers[i] < 0 || wait(writers[i]) != 0) intact = 0;
    }
    check(intact && n == 0 && offset == 6 * PIPE_CAPACITY && counts[0] == 3 && counts[1] == 3,
          "pipe/atomic-writers", "lost or interleaved records");
}

static void test_pipe_short_io(void) {
    int p[2];
    if (pipe(p) < 0) { fail("pipe/short-io", "pipe creation failed"); return; }
    char buf[16];
    check(write(p[1], "abc", 3) == 3 && read(p[0], buf, sizeof(buf)) == 3 &&
          memcmp(buf, "abc", 3) == 0, "pipe/short-read", "reader waited for the open writer");

    int ring = uring_create(1);
    struct uring_sqe sqe = {
        .op = URING_OP_WRITE, .fd = p[1], .buf = pipe_record, .len = PIPE_CAPACITY
    };
    memset(pipe_record, 'q', PIPE_CAPACITY);
    struct uring_cqe cqe;
    int pending = write(p[1], "x", 1) == 1 && uring_submit(ring, &sqe) == 0 &&
                  uring_wait(ring, &cqe, 1, 50) == 0;
    check(pending && read(p[0], buf, sizeof(buf)) == 1 && buf[0] == 'x' &&
          uring_wait(ring, &cqe, 1, 500) == 1 && cqe.res == PIPE_CAPACITY &&
          read(p[0], pipe_record, PIPE_CAPACITY) == PIPE_CAPACITY,
          "pipe/atomic-uring", "queued short write published a partial record");
    uring_free(ring);
    close(p[0]);
    check(write(p[1], "x", 1) < 0, "pipe/broken", "write succeeded without readers");
    close(p[1]);

    if (pipe(p) < 0) { fail("pipe/partial-write", "pipe creation failed"); return; }
    int pid = fork();
    if (pid == 0) {
        close(p[0]);
        int n = write(p[1], pipe_record, sizeof(pipe_record));
        // The reader can free one more byte before it closes its endpoint.
        exit(n == PIPE_CAPACITY || n == PIPE_CAPACITY + 1 ? 0 : 1);
    }
    close(p[1]);
    int got = read(p[0], buf, 1);
    close(p[0]);
    check(pid > 0 && wait(pid) == 0 && got == 1,
          "pipe/partial-write", "lost progress after last reader closed");
}

static void test_shell_pipeline(void) {
    int input[2];
    if (pipe(input) < 0) { fail("pipe/shell", "pipe creation failed"); return; }
    // The producer emits more than one pipeful and the consumer exits immediately.
    const char script[] = "cat /bin/shell.elf | echo done\necho resumed > /t_pipe_done\nexit\n";
    int pid = fork();
    if (pid == 0) {
        close(input[1]);
        dup2(input[0], 0);
        close(input[0]);
        int out = open("/dev/null");
        if (out < 0 || dup2(out, 1) < 0) exit(2);
        close(out);
        exec("/bin/shell.elf", "shell");
        exit(1);
    }
    close(input[0]);
    int sent = write(input[1], script, sizeof(script) - 1);
    close(input[1]);
    int status = pid > 0 ? wait(pid) : -1;
    int fd = open("/t_pipe_done");
    char result[8];
    check(status == 0 && sent == (int)sizeof(script) - 1 && fd >= 0 &&
          read(fd, result, sizeof(result)) == 8 && memcmp(result, "resumed\n", 8) == 0,
          "pipe/shell-reader-exit", "shell did not resume after the consumer exited");
    if (fd >= 0) { close(fd); unlink("/t_pipe_done"); }
}

// ---- T6: signals via kill ----------------------------------------------
static ptrdiff_t set_test_break(uintptr_t address) {
    ptrdiff_t result;
    asm volatile("int $0x80" : "=a"(result) : "a"(20), "b"(address) : "memory");
    return result;
}

static void test_load_user_path(void) {
    const char expected[] = "/bin/echo_args.elf\n";
    int runner = fork();
    if (runner == 0) {
        int output[2];
        if (pipe(output) < 0 || dup2(output[1], 1) < 0) exit(1);
        close(output[1]);

        uintptr_t base = set_test_break(0);
        if (set_test_break(base + PAGE_SIZE) < 0) exit(2);
        char* path = (char*)base;
        strcpy(path, "/bin/echo_args.elf");
        int pid;
        asm volatile("int $0x80" : "=a"(pid) : "0"(4), "b"(path) : "memory");
        set_test_break(base);
        close(1);
        if (pid < 0 || wait(pid) != 0) exit(3);

        char actual[sizeof(expected)];
        int size = read(output[0], actual, sizeof(actual));
        exit(size == sizeof(expected) - 1 && memcmp(actual, expected, size) == 0 ? 0 : 4);
    }
    check(runner > 0 && wait(runner) == 0, "exec/load-user-path",
          "loading a child lost the filename from the caller's heap");
}

// Invalid syscall pointers are rejected with -1 on x86-64. The i386 ABI
// terminates the caller with SIGSEGV before returning from these syscalls.
#ifdef __x86_64__
#define EXPECT_INVALID(call) exit((call) == -1 ? 0 : 1)
#define INVALID_STATUS 0
#else
#define EXPECT_INVALID(call) do { (call); exit(1); } while (0)
#define INVALID_STATUS 139
#endif

static void test_memory_isolation(void) {
    int pid = fork();
    if (pid == 0) {
        EXPECT_INVALID(getcwd((char*)0x00100000u, 32));
    }
    check(pid > 0 && wait(pid) == INVALID_STATUS, "memory/kernel-pointer",
          "syscall accepted a supervisor address");

    pid = fork();
    if (pid == 0) {
        char* heap = (char*)set_test_break(0);
        if (set_test_break((uintptr_t)heap + PAGE_SIZE) < 0) exit(2);
        heap[PAGE_SIZE - 1] = 'x';
        EXPECT_INVALID(open(heap + PAGE_SIZE - 1));
    }
    check(pid > 0 && wait(pid) == INVALID_STATUS, "memory/cross-page-string",
          "string validation crossed an unmapped page");

    pid = fork();
    if (pid == 0) {
        char* heap = (char*)set_test_break(0);
        if (set_test_break((uintptr_t)heap + PAGE_SIZE) < 0) exit(2);
        EXPECT_INVALID(getcwd(heap + PAGE_SIZE - 1, 2));
    }
    check(pid > 0 && wait(pid) == INVALID_STATUS, "memory/cross-page-buffer",
          "syscall accepted a buffer ending in an unmapped page");

    pid = fork();
    if (pid == 0) {
        EXPECT_INVALID(getcwd((char*)USER_HEAP_LIMIT, 2 * PAGE_SIZE));
    }
    check(pid > 0 && wait(pid) == INVALID_STATUS, "memory/guard-pointer",
          "syscall accepted a buffer starting in the stack guard");

    pid = fork();
    if (pid == 0) {
        *(volatile char*)(USER_STACK_BASE - 1) = 'x';
        exit(1);
    }
    check(pid > 0 && wait(pid) == 139, "memory/user-stack-guard",
          "a write just below the user stack did not fault");

    check(set_test_break(USER_HEAP_LIMIT + 1) == -1, "memory/guard-brk",
          "the heap break can move into the stack guard");
}

static void test_large_fork(void) {
    enum { SIZE = 4 * 1024 * 1024 };
    uintptr_t base = set_test_break(0);
    volatile unsigned char* heap = (volatile unsigned char*)base;
    if (set_test_break(base + SIZE) != (ptrdiff_t)(base + SIZE)) {
        fail("fork/cow-isolation", "could not allocate the test heap");
        return;
    }

    for (unsigned int i = 0; i < SIZE; i += PAGE_SIZE) heap[i] = i / PAGE_SIZE;
    int ends[2];
    if (pipe(ends) < 0) {
        set_test_break(base);
        fail("fork/cow-isolation", "could not create the completion pipe");
        return;
    }
    int pid = fork();
    if (pid == 0) {
        close(ends[1]);
        int fd = open("/message.txt");
        char* dst = (char*)base + PAGE_SIZE - 1;
        if (fd < 0 || read(fd, dst, 2) != 2 || memcmp(dst, "He", 2) != 0) exit(1);
        close(fd);

        int ring = uring_create(1);
        struct uring_sqe sqe = { .op = URING_OP_READ, .fd = ends[0], .buf = dst + PAGE_SIZE, .len = 2 };
        struct uring_cqe result;
        if (ring < 0 || uring_submit(ring, &sqe) < 0 ||
            uring_wait(ring, &result, 1, 2000) != 1 || result.res != 2 ||
            memcmp(dst + PAGE_SIZE, "io", 2) != 0) exit(2);
        uring_free(ring);
        close(ends[0]);
        if (heap[PAGE_SIZE - 1] != 'H' || heap[PAGE_SIZE] != 'e' ||
            heap[2 * PAGE_SIZE - 1] != 'i' || heap[2 * PAGE_SIZE] != 'o') exit(3);
        heap[PAGE_SIZE] = 1;
        heap[2 * PAGE_SIZE] = 2;
        for (unsigned int i = 0; i < SIZE; i += PAGE_SIZE) {
            if (heap[i] != (unsigned char)(i / PAGE_SIZE)) exit(1);
            heap[i] ^= 0xff;
        }
        exit(0);
    }

    close(ends[0]);
    int sent = pid > 0 && write(ends[1], "io", 2) == 2;
    close(ends[1]);
    int isolated = pid > 0 && wait(pid) == 0 && sent &&
                   heap[PAGE_SIZE - 1] == 0 && heap[2 * PAGE_SIZE - 1] == 0;
    for (unsigned int i = 0; i < SIZE; i += PAGE_SIZE) {
        if (heap[i] != (unsigned char)(i / PAGE_SIZE)) isolated = 0;
    }
    set_test_break(base);
    check(isolated, "fork/cow-isolation", "user, read or uring writes modified shared pages");
}

static int fork_with_null_segments(int* context_ok) {
    int pid = 18;
#ifdef __x86_64__
    uintptr_t flags;
    asm volatile("std; int $0x80; pushfq; popq %1; cld"
                 : "+a"(pid), "=r"(flags) :: "cc", "memory");
    *context_ok = (flags & (1u << 10)) != 0;
#else
    unsigned int flags, segments;
    // Keep all addressing in registers or on SS until the data segments are
    // restored. Both fork return paths must preserve the selectors and DF.
    asm volatile(
        "xorl %%edx, %%edx\n\t"
        "movw %%dx, %%ds\n\tmovw %%dx, %%es\n\t"
        "movw %%dx, %%fs\n\tmovw %%dx, %%gs\n\t"
        "std\n\tint $0x80\n\tpushfl\n\tpopl %%ecx\n\tcld\n\t"
        "movw %%ds, %%dx\n\t"
        "movw %%es, %%bx\n\torw %%bx, %%dx\n\t"
        "movw %%fs, %%bx\n\torw %%bx, %%dx\n\t"
        "movw %%gs, %%bx\n\torw %%bx, %%dx\n\t"
        "movw $0x23, %%bx\n\t"
        "movw %%bx, %%ds\n\tmovw %%bx, %%es\n\t"
        "movw %%bx, %%fs\n\tmovw %%bx, %%gs"
        : "+a"(pid), "=c"(flags), "=d"(segments) :: "ebx", "cc", "memory");
    *context_ok = (flags & (1u << 10)) && (unsigned short)segments == 0;
#endif
    return pid;
}

static int x87_initial(void) {
    unsigned short control, status;
    asm volatile("fnstcw %0; fnstsw %1" : "=m"(control), "=am"(status));
    return control == 0x037f && status == 0;
}

static int x87_matches(unsigned short control, int value) {
    unsigned short actual_control;
    int actual_value;
    asm volatile("fnstcw %0; fistl %1" : "=m"(actual_control), "=m"(actual_value));
    return actual_control == control && actual_value == value;
}

static int cpu_has_sse(void) {
    unsigned int eax, ebx, ecx, edx;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(1));
    return (edx & (3u << 24)) == (3u << 24);
}

static void __attribute__((target("sse"))) sse_set(unsigned int control, unsigned int value) {
    asm volatile("ldmxcsr %0; movss %1, %%xmm0" :: "m"(control), "m"(value) : "xmm0");
}

static int sse_matches(unsigned int control, unsigned int value) {
    unsigned int actual_control, actual_value;
    asm volatile("stmxcsr %0; movss %%xmm0, %1" : "=m"(actual_control), "=m"(actual_value));
    return actual_control == control && actual_value == value;
}

static unsigned int __attribute__((target("sse"))) sse_raise_masked_invalid(void) {
    unsigned int status;
    asm volatile("xorps %%xmm0, %%xmm0; divss %%xmm0, %%xmm0; stmxcsr %0"
                 : "=m"(status) :: "xmm0");
    return status;
}

static void test_sse_context(void) {
    if (!cpu_has_sse()) return;

    sse_set(0x3f80, 0x3f800000);
    int pid = fork();
    if (pid == 0) {
        if (!sse_matches(0x3f80, 0x3f800000)) exit(1);
        sse_set(0x5f80, 0x40000000);
        sleep(30);
        if (!sse_matches(0x5f80, 0x40000000)) exit(2);
        exec("/bin/alltests.elf", "alltests fpu-after-exec");
        exit(3);
    }
    int status = pid > 0 ? wait(pid) : -1;
    check(status == 0 && sse_matches(0x3f80, 0x3f800000), "cpu/sse-context",
          "fork, switching tasks or exec did not preserve or reset XMM0 and MXCSR");
    sse_set(0x1f80, 0);

    pid = fork();
    if (pid == 0) {
        if (sse_raise_masked_invalid() != 0x1f81) exit(1);
        sleep(30);
        unsigned int status;
        asm volatile("stmxcsr %0" : "=m"(status));
        exit(status == 0x1f81 ? 0 : 2);
    }
    check(pid > 0 && wait(pid) == 0 && sse_matches(0x1f80, 0), "cpu/sse-status",
          "the SIMD exception status was lost or changed the parent's state");
}

static void test_divide_error(unsigned int high, unsigned int divisor, const char* name) {
    int pid = fork();
    if (pid == 0) {
        unsigned int low = 1;
        // Execute DIV directly so the test does not rely on undefined C arithmetic.
        asm volatile("divl %%ecx" : "+a"(low), "+d"(high) : "c"(divisor) : "cc");
        exit(1);
    }
    check(pid > 0 && wait(pid) == WAIT_SIGFPE, name,
          "the integer divide exception did not terminate the child with SIGFPE");
}

static void test_cpu_context(void) {
    test_divide_error(0, 0, "cpu/divide-by-zero");
    test_divide_error(1, 1, "cpu/divide-overflow");

    int pid = fork();
    if (pid == 0) {
        asm volatile("ud2");
        exit(1);
    }
    check(pid > 0 && wait(pid) == WAIT_SIGILL, "cpu/invalid-opcode",
          "UD2 did not terminate the child with SIGILL");

    int restored;
    pid = fork_with_null_segments(&restored);
    if (pid == 0) exit(restored ? 0 : 1);
    int status = pid > 0 ? wait(pid) : -1;
    check(restored && status == 0, "cpu/segments-df", "fork did not restore both user frames");

    const unsigned short parent_control = 0x077f, child_control = 0x0b7f;
    asm volatile("fninit; fldcw %0; fld1" :: "m"(parent_control) : "st");
    pid = fork();
    if (pid == 0) {
        if (!x87_matches(parent_control, 1)) exit(1);
        asm volatile("fldcw %0; fldz" :: "m"(child_control) : "st");
        sleep(30);
        if (!x87_matches(child_control, 0)) exit(2);
        exit(0);
    }
    status = pid > 0 ? wait(pid) : -1;
    check(status == 0 && x87_matches(parent_control, 1), "cpu/x87-fork-switch",
          "fork or a task switch changed the x87 stack or control word");

    pid = fork();
    if (pid == 0) {
        exec("/bin/alltests.elf", "alltests fpu-after-exec");
        exit(1);
    }
    check(pid > 0 && wait(pid) == 0, "cpu/x87-exec", "exec inherited the previous x87 state");
    asm volatile("fninit" ::: "st");

    pid = fork();
    if (pid == 0) {
        const unsigned short unmask_invalid = 0x037e;
        asm volatile("fldcw %0; fldz; fldz; fdivp" :: "m"(unmask_invalid) : "st", "st(1)");
        sleep(30);
        asm volatile("fwait");
        exit(1);
    }
    check(pid > 0 && wait(pid) == WAIT_SIGFPE && x87_initial(), "cpu/x87-exception",
          "the pending x87 exception was lost, misclassified or changed the parent's state");
    test_sse_context();
}

static void test_zombie_memory(uintptr_t base, uintptr_t peak) {
    int pid = fork();
    if (pid == 0) {
        if (set_test_break(base + (peak - base) / 2) < 0) exit(1);
        exit(47);
    }
    int zombie = 0;
    for (int attempt = 0; pid > 0 && !zombie && attempt < 50; attempt++) {
        struct process_info tasks[32];
        int n = get_processes(tasks, 32);
        for (int i = 0; i < n; i++) {
            if (tasks[i].id == (unsigned int)pid && tasks[i].state == TASK_ZOMBIE)
                zombie = 1;
        }
        if (!zombie) sleep(10);
    }

    int recovered = zombie && set_test_break(peak) == (ptrdiff_t)peak;
    set_test_break(base);
    check(pid > 0 && wait(pid) == 47 && recovered, "zombie/memory-before-wait",
          "exited child retained its address space or lost its exit status");
}

static void test_orphan_memory(uintptr_t base, uintptr_t peak) {
    enum { CHILDREN = 8 };
    // All eight children may allocate before any of them exits.
    unsigned int child_heap = (peak - base) / CHILDREN / 2;
    int gate[2], done[2];
    if (pipe(gate) < 0) { fail("process/orphan-memory", "could not create gate"); return; }
    if (pipe(done) < 0) {
        close(gate[0]);
        close(gate[1]);
        fail("process/orphan-memory", "could not create completion pipe");
        return;
    }

    int parent = fork();
    if (parent == 0) {
        close(gate[1]);
        close(done[0]);
        for (int i = 0; i < CHILDREN; i++) {
            int pid = fork();
            if (pid < 0) exit(1);
            if (pid == 0) {
                char byte;
                if (read(gate[0], &byte, 1) != 0 ||
                    set_test_break(base + child_heap) < 0) exit(2);
                exit(write(done[1], "x", 1) == 1 ? 0 : 3);
            }
        }
        exit(0);
    }

    close(gate[0]);
    close(done[1]);
    int status = parent > 0 ? wait(parent) : -1;
    close(gate[1]); // Release all children together, after they have become orphans.
    char buf[CHILDREN];
    int total = 0;
    int n;
    while ((n = read(done[0], buf, sizeof(buf))) > 0) total += n;
    close(done[0]);
    // EOF means all of the children closed their descriptors during exit.
    // Give the scheduler a turn to release the last execution stack.
    sleep(20);
    int recovered = set_test_break(peak) == (ptrdiff_t)peak;
    set_test_break(base);
    check(status == 0 && n == 0 && total == CHILDREN,
          "process/orphan-exits", "some orphaned children failed to finish");
    check(recovered, "process/orphan-memory", "orphan exits left pages unreclaimed");
}

// Enter fork on a page boundary. Touch both sides of the temporary stack
// pointer before switching back to the regular stack.
static int fork_on_stack_boundary(uintptr_t sp) {
    int pid;
#ifdef __x86_64__
    asm volatile("xchgq %%rsp, %1\n\t"
                 "int $0x80\n\t"
                 "movq %%rax, (%%rsp)\n\t"
                 "pushq %%rax\n\t"
                 "addq $8, %%rsp\n\t"
                 "xchgq %%rsp, %1"
#else
    asm volatile("xchgl %%esp, %1\n\t"
                 "int $0x80\n\t"
                 "movl %%eax, (%%esp)\n\t"
                 "pushl %%eax\n\t"
                 "addl $4, %%esp\n\t"
                 "xchgl %%esp, %1"
#endif
                 : "=a"(pid), "+&r"(sp) : "0"(18) : "cc", "memory");
    return pid;
}

// The parent keeps most RAM mapped. Give the worker a small address space
// so that even a large guest can exercise each allocation boundary in fork.
static void test_fork_at_limit(uintptr_t base, int alternate_stack) {
    int runner = fork();
    if (runner == 0) {
        if (set_test_break(base) != (ptrdiff_t)base) exit(1);
        uintptr_t bottom = base + (alternate_stack ? 2 * PAGE_SIZE : 0);
        if (set_test_break(bottom) != (ptrdiff_t)bottom) exit(1);
        uintptr_t top = bottom;
        while (set_test_break(top + PAGE_SIZE) != -1) top += PAGE_SIZE;

        // Release one frame per attempt. The first successful fork must
        // let both callers store its result on their own stacks.
        for (int i = 0; i < 32 && top > bottom; i++) {
            int result = alternate_stack ? fork_on_stack_boundary(base + PAGE_SIZE) : fork();
            if (result == 0) exit(42);
            if (result > 0) exit(wait(result) == 42 ? 0 : 2);
            top -= PAGE_SIZE;
            if (set_test_break(top) != (ptrdiff_t)top) exit(3);
        }
        exit(4);
    }
    check(runner > 0 && wait(runner) == 0,
          alternate_stack ? "fork/alternate-stack-at-limit" : "fork/return-at-limit",
          "the first successful fork could not return safely to both callers");
}

static void test_fd_at_limit(uintptr_t base) {
    int runner = fork();
    if (runner == 0) {
        int ends[2];
        if (pipe(ends) < 0 || set_test_break(base) != (ptrdiff_t)base) exit(1);
        uintptr_t top = base;
        while (set_test_break(top + PAGE_SIZE) != -1) top += PAGE_SIZE;

        // Exhaust the remaining kernel heap with sparse aliases. A failed
        // expansion must leave both the old slots and the refcounts intact.
        int fd = 1024;
        while (fd < 1024 * 1024 && dup2(ends[0], fd) == fd) fd += 1024;
        if (fd == 1024 * 1024 || close(fd) != -1) exit(2);
        if (set_test_break(base) != (ptrdiff_t)base || dup2(ends[0], fd) != fd) exit(3);
        char byte;
        if (write(ends[1], "x", 1) != 1 || read(fd, &byte, 1) != 1 || byte != 'x') exit(4);
        for (; fd >= 1024; fd -= 1024) {
            if (close(fd) < 0) exit(5);
        }
        close(ends[0]);
        exit(write(ends[1], "x", 1) == -1 ? 0 : 6);
    }
    check(runner > 0 && wait(runner) == 0, "fd/oom-recovery",
          "failed descriptor growth leaked a reader or prevented reuse");
}

static void test_memory_pressure(void) {
    enum { CHUNK = 4 * 1024 * 1024, HEADROOM = 1024 * 1024 };
    struct system_info info;
    if (get_system_info(&info) < 0) {
        fail("memory/info", "could not query RAM");
        return;
    }
    uintptr_t base = set_test_break(0);
    uintptr_t end = base;
    while (end - base < (size_t)info.memory_total_kib * 1024 && set_test_break(end + CHUNK) != -1) {
        end += CHUNK;
        *(volatile char*)(end - 1) = 'x';
    }

    check(end > base && end - base < (size_t)info.memory_total_kib * 1024 && set_test_break(0) == (ptrdiff_t)end &&
          *(volatile char*)(end - 1) == 'x',
          "memory/oom-brk", "out-of-memory growth changed the break or existing memory");
    if (info.memory_total_kib > 128 * 1024 + CHUNK / 1024) {
        check(end - base + 2 * CHUNK >= (size_t)info.memory_total_kib * 1024,
              "memory/above-128m", "could not allocate the reported upper RAM");
    }

    int pid = -1;
    if (end > base && set_test_break(end - HEADROOM) == (ptrdiff_t)(end - HEADROOM)) pid = fork();
    if (pid == 0) {
        *(volatile char*)base = 'c';
        // Remove the identity-address coincidence between the inherited heap
        // and high physical frames before the loader walks its page tables.
        if (set_test_break(base) != (ptrdiff_t)base) exit(2);
        exec("/bin/echo.elf", "echo cow");
        exit(1);
    }
    check(pid > 0 && wait(pid) == 0 && *(volatile char*)base == 0,
          "fork/cow-under-pressure", "fork needed a full second heap or failed to isolate a write");

    test_fd_at_limit(base);
    test_fork_at_limit(base, 0);
    test_fork_at_limit(base, 1);

    pid = fork();
    if (pid == 0) {
        int fd = open("/message.txt");
        uintptr_t filled = set_test_break(0);
        while (set_test_break(filled + PAGE_SIZE) != -1) filled += PAGE_SIZE;
        if (fd < 0 || read(fd, (void*)base, 1) != -1) exit(1);
        *(volatile char*)base = 'c';
        exit(2);
    }
    check(pid > 0 && wait(pid) == 139 && *(volatile char*)base == 0,
          "fork/cow-oom", "a failed copy corrupted the parent or failed to contain the fault");

    uintptr_t filled = set_test_break(0);
    while (set_test_break(filled + PAGE_SIZE) != -1) filled += PAGE_SIZE;
    pid = fork();
    if (pid == 0) exit(0);
    if (pid > 0) wait(pid);
    check(pid == -1, "memory/oom-fork", "fork succeeded without room for task metadata");

    int recovered = set_test_break(base) == (ptrdiff_t)base &&
                    set_test_break(end) == (ptrdiff_t)end &&
                    set_test_break(base) == (ptrdiff_t)base;
    pid = fork();
    if (pid == 0) exit(43);
    check(pid > 0 && wait(pid) == 43 && recovered, "memory/oom-recovery",
          "failed allocations left pages unavailable or prevented later forks");

    if (recovered && end > base) {
        test_zombie_memory(base, end);
        test_orphan_memory(base, end);
    }
}

static void test_kernel_boundaries(void) {
    check(kill(1, 9) < 0 && kill(1, 2) < 0, "signal/idle-protected", "idle accepted a signal");
    ptrdiff_t initial = set_test_break(0);
    check(initial > 0 && set_test_break((uintptr_t)-1) == -1 && set_test_break(0) == initial,
          "memory/invalid-brk", "out-of-range request changed the break");

    char tiny[2] = {0, 'X'};
    listdir("/", tiny, 1, 1);
    check(tiny[1] == 'X', "fs/list-small-buffer", "listing wrote past its output buffer");

    int first = fork();
    if (first == 0) exit(41);
    int second = fork();
    if (second == 0) exit(42);
    sleep(100);
    check(first > 0 && second > 0 && wait(first) == 41 && wait(second) == 42,
          "process/multiple-zombies", "a completed child became uncollectable");
}

static void test_signals(void) {
    int pid = fork();
    if (pid == 0) {
        for (;;) sleep(10);
    }
    sleep(200); // Let the child settle into its sleep loop.
    check(kill(pid, 2) == 0, "signal/kill-delivered", "kill syscall failed");
    int st = wait(pid);
    check(st == 130, "signal/sigint-status", "expected 130 (128+SIGINT)");

    pid = fork();
    if (pid == 0) {
        sleep(60000);
        exit(0);
    }
    sleep(100);
    check(pid > 0 && kill(pid, 9) == 0, "signal/sigkill-delivered", "SIGKILL failed");
    check(pid > 0 && wait(pid) == 137, "signal/sigkill-sleeping", "expected 137 (128+SIGKILL)");
}

// ---- T7/T8: run real utilities ------------------------------------------
static void run_utility(const char* path, const char* args,
                        const char* name) {
    int pid = fork();
    if (pid == 0) {
        exec(path, args);
        print("runner: exec failed for ");
        print(path);
        print("\n");
        exit(70);
    }
    int st = wait(pid);
    check(st == 0, name, "utility exited nonzero or crashed");
}

static void test_zombies_reaped(void) {
    struct process_info procs[32];
    int n = get_processes(procs, 32);
    check(n >= 0, "zombie/get-processes", "syscall failed");
    if (n < 0) return;

    int zombies = 0;
    for (int i = 0; i < n; i++) {
        if (procs[i].state == TASK_ZOMBIE) zombies++;
    }
    check(zombies == 0, "zombie/all-reaped", "zombies left after wait()");
}

// ---- T9: permissions negative tests (must run LAST: drops privileges) ---
static void test_privileges_negative(void) {
    // Root may set arbitrary identity...
    check(setuid(1) == 0, "priv/root-setuid", "root setuid(1) failed");

    // ...but a normal user cannot become root again.
    check(setuid(0) < 0, "priv/user-setuid-denied", "non-root setuid(0) succeeded!");
}

static void test_uring(void) {
    int p[2];
    if (pipe(p) < 0) {
        fail("uring/pipe", "could not create fixture pipe");
        return;
    }
    int ring = uring_create(1);
    if (ring < 0) {
        fail("uring/create", "could not create a ring");
        close(p[0]);
        close(p[1]);
        return;
    }

    char buffer[16] = "X";
    struct uring_sqe sqe = {
        .op = URING_OP_WRITE, .fd = p[1], .buf = buffer, .len = 1, .uarg = 41
    };
    struct uring_cqe cqe;
    int submitted = uring_submit(ring, &sqe) == 0;
    check(submitted && read(p[0], buffer, 1) == 1 && buffer[0] == 'X',
          "uring/write-before-wait", "queued write did not reach the pipe");
    check(submitted && uring_wait(ring, &cqe, 1, 0) == 1 && cqe.res == 1 && cqe.uarg == 41,
          "uring/write-completion", "queued write completion was missing");

    const int high_fd = 1 << 20;
    if (dup2(p[0], high_fd) != high_fd) {
        fail("uring/sparse-fd", "could not move the pipe to a sparse descriptor");
        close(p[0]);
        close(p[1]);
        uring_free(ring);
        return;
    }
    close(p[0]);
    sqe = (struct uring_sqe){
        .op = URING_OP_READ, .fd = high_fd, .buf = buffer, .len = sizeof(buffer), .uarg = 42
    };
    check(uring_submit(ring, &sqe) == 0, "uring/submit", "could not queue read");

    int child = fork();
    if (child == 0) {
        int denied = uring_wait(ring, &cqe, 1, 0) < 0
            && uring_submit(ring, &sqe) < 0 && uring_free(ring) < 0;
        exit(denied ? 0 : 1);
    }
    check(child > 0 && wait(child) == 0, "uring/owner", "child could use parent's ring");
    check(uring_submit(ring, &sqe) < 0, "uring/capacity", "accepted request beyond capacity");
    check(uring_wait(ring, &cqe, 1, 20) == 0, "uring/timeout", "empty pipe completed or blocked");

    close(high_fd);
    int replacement = open("/dev/null");
    check(replacement >= 0 && dup2(replacement, high_fd) == high_fd,
          "uring/reuse-fixture", "could not reuse the sparse descriptor");
    check(write(p[1], "PING", 4) == 4, "uring/retained", "queued read lost its pipe endpoint");
    for (int i = 0; i < 10 && *(volatile char*)buffer != 'P'; i++) sleep(10);
    check(memcmp(buffer, "PING", 4) == 0, "uring/read-before-wait",
          "queued read did not fill the buffer before waiting");
    check(uring_wait(ring, &cqe, 1, 100) == 1 && cqe.res == 4
              && cqe.fd == (unsigned int)high_fd && cqe.uarg == 42 && memcmp(buffer, "PING", 4) == 0,
          "uring/completion", "queued read did not return data from the original pipe");

    close(high_fd);
    if (replacement >= 0) close(replacement);
    close(p[1]);
    check(uring_free(ring) == 0, "uring/free", "could not free ring");
}

static void test_uring_exit_cleanup(void) {
    int p[2];
    if (pipe(p) < 0) {
        fail("uring/exit-fixture", "could not create fixture pipe");
        return;
    }

    int child = fork();
    if (child == 0) {
        const int high_fd = 1 << 20;
        if (dup2(p[0], high_fd) != high_fd || dup2(p[0], __INT_MAX__) != __INT_MAX__ ||
            close(p[0]) < 0) exit(1);
        char buffer;
        struct uring_sqe sqe = {
            .op = URING_OP_READ, .fd = high_fd, .buf = &buffer, .len = sizeof(buffer)
        };
        int ring = uring_create(1);
        exit(ring >= 0 && uring_submit(ring, &sqe) == 0 ? 0 : 1);
    }
    check(child > 0 && wait(child) == 0, "uring/exit", "child could not queue a read");

    close(p[0]);
    check(write(p[1], "X", 1) < 0, "uring/exit-reference", "exited child retained its pipe");
    close(p[1]);

    int rings[8];
    int count = 0;
    for (; count < 8; count++) {
        rings[count] = uring_create(1);
        if (rings[count] < 0) break;
    }
    check(count == 8, "uring/exit-slot", "exited child retained a ring slot");
    for (int i = 0; i < count; i++) uring_free(rings[i]);
}

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "fpu-after-exec") == 0)
        return x87_initial() && (!cpu_has_sse() || sse_matches(0x1f80, 0)) ? 0 : 1;

    if (argc == 2 && strcmp(argv[1], "fd-after-exec") == 0) {
        char byte;
        return read(__INT_MAX__, &byte, 1) == 1 && byte == 'H' ? 0 : 1;
    }

    print("=== Entire userland test suite ===\n");

    test_identity();
    test_file_io();
    test_access_modes();
    test_system_open_files();
    test_fd_growth();
    test_sparse_fd();
    test_dirs();
    test_large_ext2_dir();
    test_exec_status();
    test_load_user_path();
    test_pipes();
    test_pipe_short_io();
    test_pipe_records();
    test_shell_pipeline();
    test_uring();
    test_uring_exit_cleanup();
    test_kernel_boundaries();
    test_memory_isolation();
    test_large_fork();
    test_cpu_context();
    test_memory_pressure();
    test_signals();
    run_utility("/bin/ps.elf", "ps", "util/ps");
    run_utility("/bin/ls.elf", "ls /", "util/ls");
    run_utility("/bin/cat.elf", "cat /etc/passwd", "util/cat");
    test_zombies_reaped();
    test_privileges_negative();
    test_many_fds();

    print("=== done: ");
    int v = passed, n = 0;
    char ds[12];
    if (v == 0) ds[n++] = '0';
    while (v > 0) { ds[n++] = '0' + (v % 10); v /= 10; }
    for (int j = 0; j < n / 2; j++) { char t = ds[j]; ds[j] = ds[n-1-j]; ds[n-1-j] = t; }
    ds[n] = '\0';
    print(ds);
    print(" passed, ");

    v = failed; n = 0;
    if (v == 0) ds[n++] = '0';
    while (v > 0) { ds[n++] = '0' + (v % 10); v /= 10; }
    for (int j = 0; j < n / 2; j++) { char t = ds[j]; ds[j] = ds[n-1-j]; ds[n-1-j] = t; }
    ds[n] = '\0';
    print(ds);
    print(" failed ===\n");

    return failed > 0 ? 1 : 0;
}
