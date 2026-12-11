#include "../../lib/lib.h"
#include "../../lib/auth.h"
#include "../../lib/pwd.h"
#include "../banner.h"

// Perform the same password derivation for unknown and locked accounts.
static const char dummy_verifier[] =
    "p1$00000000000000000000000000000000$"
    "0000000000000000000000000000000000000000000000000000000000000000";

int main(void) {
    if (getuid() != 0 || geteuid() != 0) return 1;

    print_entire_banner();
    print("\033[93mWelcome to Entire OS\033[0m\n\n");
    struct passwd pwd;
    for (;;) {
        char username[sizeof(pwd.pw_name)];
        char password[PASSWORD_MAX + 1], verifier[PASSWORD_HASH_SIZE];
        print("login: ");
        int name_status = auth_read_line(username, sizeof(username), 1);
        if (!name_status) return 1;
        print("Password: ");
        int password_status = auth_read_line(password, sizeof(password), 0);
        if (!password_status) return 1;
        int found = name_status == 1 && getpwnam(username, &pwd) == 0 &&
                    password_verifier(pwd.pw_name, verifier) == 0 && verifier[0];
        int verified = verify_password(password, found ? verifier : dummy_verifier);
        secure_clear(password, sizeof(password));
        secure_clear(verifier, sizeof(verifier));
        if (password_status == 1 && found && verified) break;
        print("Login incorrect\n\n");
        sleep(2000);
    }

    umask(022);
    if (setgid(pwd.pw_gid) < 0 || setuid(pwd.pw_uid) < 0 || chdir(pwd.pw_dir) < 0) {
        print("login: failed to start session\n");
        return 1;
    }
    exec(pwd.pw_shell, "");
    print("login: failed to execute shell\n");
    return 1;
}
