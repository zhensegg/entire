#include "../../lib/lib.h"
#include "../../lib/auth.h"
#include "../../lib/pwd.h"

int main(int argc, char** argv) {
    if (argc > 2) {
        print("Usage: passwd [user]\n");
        return 1;
    }
    int uid = getuid();
    if (geteuid() != 0) {
        print("passwd: requires a root-owned setuid executable\n");
        return 1;
    }
    struct passwd user;
    if ((argc == 2 ? getpwnam(argv[1], &user) : getpwuid(uid, &user)) < 0 ||
        (uid != 0 && uid != user.pw_uid)) {
        print("passwd: account unavailable or permission denied\n");
        return 1;
    }

    char old[PASSWORD_HASH_SIZE];
    if (password_verifier(user.pw_name, old) < 0) {
        print("passwd: could not read the password database\n");
        return 1;
    }
    int result = 1;
    char password[PASSWORD_MAX + 1], seed[PASSWORD_HASH_SIZE], hash[PASSWORD_HASH_SIZE];
    if (uid != 0) {
        print("Current password: ");
        int authenticated = auth_read_line(password, sizeof(password), 0) == 1 &&
                            verify_password(password, old);
        secure_clear(password, sizeof(password));
        if (!authenticated) {
            print("passwd: authentication failed\n");
            sleep(2000);
            goto done;
        }
    }

    if (auth_new_password(password) < 0) goto done;
    if (old[0]) {
        strcpy(seed, old);
    } else if (password_verifier("root", seed) < 0 || !seed[0]) {
        print("passwd: could not read the root verifier\n");
        goto done;
    }
    hash_password(password, seed, user.pw_name, hash);
    if (update_password(user.pw_name, old, hash) < 0) {
        print("passwd: could not save the password. Recheck the account and try again.\n");
        goto done;
    }
    print("Password updated\n");
    result = 0;
done:
    secure_clear(password, sizeof(password));
    secure_clear(old, sizeof(old));
    secure_clear(seed, sizeof(seed));
    secure_clear(hash, sizeof(hash));
    return result;
}
