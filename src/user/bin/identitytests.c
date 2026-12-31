#include "../../lib/lib.h"
#include "../../lib/pwd.h"
#include "../../lib/grp.h"
#include "../../lib/auth.h"
#include "../../lib/syscalls.h"

#define FIRST_PASSWORD "initial test passphrase"
#define NEW_PASSWORD "replacement test passphrase"

static int run_as(int uid, int gid, const char* program, const char* args, const char* script) {
    int input[2];
    if (pipe(input) < 0) return -1;
    int pid = fork();
    if (pid == 0) {
        close(input[1]);
        if (dup2(input[0], 0) < 0) exit(98);
        close(input[0]);
        if (setgid(gid) < 0 || setuid(uid) < 0) exit(98);
        exec(program, args);
        exit(99);
    }
    close(input[0]);
    int len = strlen(script);
    int sent = pid > 0 && (!len || write(input[1], script, len) == len);
    close(input[1]);
    int status = pid > 0 ? wait(pid) : -1;
    return sent ? status : -1;
}

static int read_identity(const char* path) {
    struct fs_stat st;
    char result[16];
    int fd = open(path);
    if (fd < 0) return 0;
    int n = read(fd, result, sizeof(result));
    close(fd);
    return n == 9 && !memcmp(result, "testuser\n", 9) &&
           stat(path, &st) == 0 && st.uid == 1001 && st.gid == 1002;
}

static int clean_buffer(const char* line, unsigned int size) {
    for (unsigned int i = 0; i < size; i++)
        if (line[i]) return 0;
    return 1;
}

// Use a pipe in a child so the console and the test runner's input stay intact.
static int check_input(void) {
    if (!valid_account_name("test.user-1") || valid_account_name("") ||
        valid_account_name("-name") || valid_account_name("a:b") ||
        valid_account_name("a/b") || valid_account_name("a\nb")) return 0;
    int ends[2];
    if (pipe(ends)) return 0;
    static const char input[] = "1234567\n12345678\nab\bc\nab\001c\npartial";
    int n = write(ends[1], input, sizeof(input) - 1);
    close(ends[1]);
    int pid = fork();
    if (!pid) {
        char line[8];
        if (dup2(ends[0], 0) || close(ends[0])) exit(1);
        if (auth_read_line(line, sizeof(line), 0) != 1 || strcmp(line, "1234567")) exit(2);
        if (auth_read_line(line, sizeof(line), 0) != -1 || !clean_buffer(line, sizeof(line))) exit(3);
        if (auth_read_line(line, sizeof(line), 0) != 1 || strcmp(line, "ac")) exit(4);
        if (auth_read_line(line, sizeof(line), 0) != -1 || !clean_buffer(line, sizeof(line))) exit(5);
        if (auth_read_line(line, sizeof(line), 0) || !clean_buffer(line, sizeof(line))) exit(6);
        exit(0);
    }
    close(ends[0]);
    return pid > 0 && wait(pid) == 0 && n == (int)sizeof(input) - 1;
}

static int check_worker_identity(void) {
    // A disk worker must use the submitter's access to this synthetic file.
    const char* path = "/identity.tmp";
    if (create_file(path) || chmod(path, 0600)) return 0;
    int fd = open(path);
    if (fd < 0 || write(fd, "test", 4) != 4 || close(fd)) return 0;
    fd = open(path);
    if (fd < 0) return 0;
    int pid = fork();
    if (!pid) {
        if (setgid(1002) || setuid(1001)) exit(1);
        char buf[4] = {'k', 'e', 'e', 'p'};
        int ring = uring_create(1);
        struct uring_cqe result;
        struct uring_sqe sqe = {.op = URING_OP_READ, .fd = fd, .buf = buf, .len = sizeof(buf)};
        if (read(fd, buf, sizeof(buf)) >= 0 || ring < 0 || uring_submit(ring, &sqe) ||
            uring_wait(ring, &result, 1, 2000) != 1 || result.res >= 0 || memcmp(buf, "keep", 4))
            exit(2);
        sqe.op = URING_OP_WRITE;
        if (uring_submit(ring, &sqe) || uring_wait(ring, &result, 1, 2000) != 1 || result.res >= 0)
            exit(3);
        exit(0);
    }
    char result[4];
    int ok = pid > 0 && !wait(pid) && read(fd, result, sizeof(result)) == 4 && !memcmp(result, "test", 4);
    close(fd);
    return !unlink(path) && ok;
}

int main(void) {
    struct passwd reserved = {"service", ENTIRE_SERVICE_ID, 1000, "/home/service", "/bin/shell.elf"};
    if (add_user(&reserved) == 0 || add_group("service", ENTIRE_SERVICE_ID) == 0) return 14;
    reserved.pw_uid = SERVICE_ID_MIN;
    if (add_user(&reserved) == 0 || add_group("service", SERVICE_ID_MIN) == 0) return 14;
    reserved.pw_uid = 1000;
    reserved.pw_gid = ENTIRE_SERVICE_ID;
    if (add_user(&reserved) == 0) return 15;
    print("[PASS] reserved service identity\n");
    if (!check_input()) return 12;
    print("[PASS] auth/input boundaries and buffer clearing\n");
    if (!check_worker_identity()) return 13;
    print("[PASS] auth/worker credentials\n");
    char long_password[128];
    memset(long_password, 'a', 127);
    long_password[127] = 0;
    if (!verify_password(long_password, "p1$000102030405060708090a0b0c0d0e0f$"
                         "681b005378aa7eb88619b2efff7f37bde5138ba0a3018569a4fbd776a64e6ce6"))
        return 1;
    print("[PASS] auth/PBKDF2 external vector for a 127-byte password\n");

    struct passwd user = {"testuser", 1001, 1002, "/home/testuser", "/bin/shell.elf"};
    if (getuid() != 0 || mkdir(user.pw_dir) < 0 ||
        chown(user.pw_dir, user.pw_uid, user.pw_gid) < 0 || add_user(&user) < 0)
        return 2;

    if (run_as(0, 0, "/bin/su.elf", "su testuser", "whoami > identity\nexit\n") != 0 ||
        !read_identity("/home/testuser/identity"))
        return 3;
    int child = fork();
    if (child == 0) {
        if (setgid(1002) < 0 || setuid(1001) < 0) exit(1);
        struct passwd current;
        char verifier[PASSWORD_HASH_SIZE];
        exit(getpwuid(getuid(), &current) == 0 && !strcmp(current.pw_name, "testuser") &&
             open("/etc/shadow") < 0 && password_verifier("root", verifier) < 0 &&
             replace_file("/etc/shadow", "", 0, "", 0) < 0 &&
             open("/bin/passwd.elf") >= 0 && chmod("/bin/passwd.elf", 0777) < 0 &&
             unlink("/etc/shadow") < 0 ? 0 : 1);
    }
    if (child < 0 || wait(child) != 0) return 4;
    print("[PASS] auth/shadow and system executables protected\n");

    if (run_as(0, 0, "/bin/login.elf", "login", "testuser\n" FIRST_PASSWORD "\n") != 1 ||
        run_as(1001, 1002, "/bin/passwd.elf", "passwd root", "") != 1 ||
        run_as(0, 0, "/bin/passwd.elf", "passwd testuser", FIRST_PASSWORD "\n" FIRST_PASSWORD "\n") != 0)
        return 5;
    char before[PASSWORD_HASH_SIZE], after[PASSWORD_HASH_SIZE], root[PASSWORD_HASH_SIZE];
    if (password_verifier("testuser", before) < 0 || !before[0] ||
        password_verifier("root", root) < 0 || !root[0]) return 6;
    if (run_as(1001, 1002, "/bin/passwd.elf", "passwd", "wrong password\n") != 1 ||
        run_as(1001, 1002, "/bin/passwd.elf", "passwd", FIRST_PASSWORD "\npartial") != 1 ||
        password_verifier("testuser", after) < 0 || strcmp(before, after)) return 7;
    // This username exceeds the buffer. Its remaining bytes must stay on the
    // same input line, leaving the following valid login aligned.
    if (run_as(0, 0, "/bin/login.elf", "login",
               "abcdefghijklmnopqrstuvwxyz0123456789\ninvalid\n"
               "testuser\n" FIRST_PASSWORD "\nwhoami > first\nexit\n") != 0 ||
        !read_identity("/home/testuser/first")) return 8;
    if (run_as(1001, 1002, "/bin/passwd.elf", "passwd",
               FIRST_PASSWORD "\n" NEW_PASSWORD "\n" NEW_PASSWORD "\n") != 0 ||
        password_verifier("testuser", after) < 0 || !strcmp(before, after) ||
        update_password("testuser", before, before) >= 0) return 9;

    if (run_as(0, 0, "/bin/login.elf", "login",
               "testuser\n" FIRST_PASSWORD "\n"
               "testuser\n" NEW_PASSWORD "\nwhoami > renewed\nexit\n") != 0 ||
        !read_identity("/home/testuser/renewed") ||
        password_verifier("root", after) < 0 || strcmp(root, after))
        return 10;
    if (run_as(0, 0, "/bin/useradd.elf", "useradd newuser",
               FIRST_PASSWORD "\n" FIRST_PASSWORD "\n") != 0 ||
        getpwnam("newuser", &user) < 0 || user.pw_uid != 1002 ||
        run_as(0, 0, "/bin/login.elf", "login", "newuser\n" FIRST_PASSWORD "\nexit\n") != 0)
        return 11;
    print("[PASS] auth/login, account creation and password changes under real UID/GID\n");
    return 0;
}
