#include "../../lib/lib.h"
#include "../../lib/pwd.h"

// Run on a disposable QEMU snapshot. The test account has no usable password.
static int run_session(const char *program, const char *args, const char *script) {
    int input[2];
    if (pipe(input) < 0) return 0;
    int pid = fork();
    if (pid == 0) {
        close(input[1]);
        if (dup2(input[0], 0) < 0) exit(2);
        close(input[0]);
        exec(program, args);
        exit(3);
    }
    close(input[0]);
    int len = strlen(script);
    int sent = pid > 0 && write(input[1], script, len) == len;
    close(input[1]);
    return pid > 0 && wait(pid) == 0 && sent;
}

int main(void) {
    struct passwd user = {"testuser", "!", 1001, 1002, "/home/testuser", "/bin/shell.elf"};
    struct passwd existing;
    if (getuid() != 0 || getpwnam(user.pw_name, &existing) == 0 ||
        getpwuid(user.pw_uid, &existing) == 0 || mkdir(user.pw_dir) < 0 ||
        chown(user.pw_dir, user.pw_uid, user.pw_gid) < 0 || add_user(&user) < 0)
        return 1;

    if (!run_session("/bin/su.elf", "su testuser", "whoami\nwhoami > identity\nexit\n"))
        return 2;
    const char *path = "/home/testuser/identity";
    struct fs_stat st;
    char result[16];
    int fd = open(path);
    if (fd < 0 || read(fd, result, sizeof(result)) != 9 || memcmp(result, "testuser\n", 9))
        return 3;
    close(fd);
    if (stat(path, &st) < 0 || st.uid != 1001 || st.gid != 1002 || getuid() != 0)
        return 4;
    print("[PASS] su/whoami and file ownership\n");
    return 0;
}
