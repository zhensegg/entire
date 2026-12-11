#include "../../lib/lib.h"
#include "../../lib/auth.h"
#include "../../lib/pwd.h"

int main(int argc, char** argv) {
    if (argc > 2) {
        print("Usage: su [user]\n");
        return 1;
    }
    if (geteuid() != 0) {
        print("su: requires a root-owned setuid executable\n");
        return 1;
    }

    struct passwd pwd;
    if (getpwnam(argc == 2 ? argv[1] : "root", &pwd) != 0) {
        print("su: authentication failed\n");
        sleep(2000);
        return 1;
    }
    if (getuid() != 0) {
        char password[PASSWORD_MAX + 1], verifier[PASSWORD_HASH_SIZE];
        print("Password: ");
        int verified = auth_read_line(password, sizeof(password), 0) == 1 &&
                       password_verifier(pwd.pw_name, verifier) == 0 &&
                       verify_password(password, verifier);
        secure_clear(password, sizeof(password));
        secure_clear(verifier, sizeof(verifier));
        if (!verified) {
            print("su: authentication failed\n");
            sleep(2000);
            return 1;
        }
    }

    if (setgid(pwd.pw_gid) < 0 || setuid(pwd.pw_uid) < 0 || chdir(pwd.pw_dir) < 0) {
        print("su: failed to start session\n");
        return 1;
    }
    exec(pwd.pw_shell, "");
    print("su: failed to execute shell\n");
    return 1;
}
