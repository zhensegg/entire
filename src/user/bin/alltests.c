#include "../../lib/lib.h"
#include "../../lib/process.h"

static int passed = 0;
static int failed = 0;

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
    int len = 11;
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

// ---- T6: signals via kill ----------------------------------------------
static void test_signals(void) {
    int pid = fork();
    if (pid == 0) {
        for (;;) sleep(10);
    }
    sleep(200); // Let the child settle into its sleep loop.
    check(kill(pid, 2) == 0, "signal/kill-delivered", "kill syscall failed");
    int st = wait(pid);
    check(st == 130, "signal/sigint-status", "expected 130 (128+SIGINT)");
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

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    print("=== Entire userland test suite ===\n");

    test_identity();
        test_file_io();
    test_dirs();
    test_exec_status();
    test_pipes();
    test_signals();
    run_utility("/bin/ps.elf", "ps", "util/ps");
    run_utility("/bin/ls.elf", "ls /", "util/ls");
    run_utility("/bin/cat.elf", "cat /etc/passwd", "util/cat");
    test_zombies_reaped();
    test_privileges_negative();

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
