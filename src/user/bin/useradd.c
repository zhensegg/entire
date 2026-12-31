#include "../../lib/lib.h"
#include "../../lib/auth.h"
#include "../../lib/pwd.h"
#include "../../lib/grp.h"

int main(int argc, char** argv) {
    if (getuid() != 0 || geteuid() != 0) {
        print("useradd: permission denied\n");
        return 1;
    }
    if (argc != 2 || !valid_account_name(argv[1])) {
        print("Usage: useradd <username>\n");
        return 1;
    }

    struct passwd user;
    struct group group;
    if (getpwnam(argv[1], &user) == 0 || getgrnam(argv[1], &group) == 0) {
        print("useradd: name already exists\n");
        return 1;
    }

    user.pw_uid = next_account_uid();
    while (user.pw_uid > 0 && user.pw_uid < 65535 &&
           (user.pw_uid == ENTIRE_SERVICE_ID || getgrgid(user.pw_uid, &group) == 0))
        user.pw_uid++;
    if (user.pw_uid < 0 || getgrgid(user.pw_uid, &group) == 0) return 1;
    user.pw_gid = user.pw_uid;
    strcpy(user.pw_name, argv[1]);
    strcpy(user.pw_dir, "/home/");
    strcat(user.pw_dir, user.pw_name);
    strcpy(user.pw_shell, "/bin/shell.elf");

    char password[PASSWORD_MAX + 1], seed[PASSWORD_HASH_SIZE], hash[PASSWORD_HASH_SIZE];
    if (password_verifier("root", seed) < 0 || !seed[0]) return 1;
    if (auth_new_password(password) < 0) {
        secure_clear(seed, sizeof(seed));
        return 1;
    }
    hash_password(password, seed, user.pw_name, hash);
    secure_clear(seed, sizeof(seed));
    secure_clear(password, sizeof(password));

    // The account stays locked until its home, group and verifier are ready.
    int old_mask = umask(077);
    int directory = mkdir(user.pw_dir);
    umask(old_mask);
    int result = directory < 0 || add_group(user.pw_name, user.pw_gid) < 0 ||
                 add_user(&user) < 0 || chown(user.pw_dir, user.pw_uid, user.pw_gid) < 0 ||
                 update_password(user.pw_name, "", hash) < 0;
    secure_clear(hash, sizeof(hash));
    if (result) print("useradd: could not finish creating the account\n");
    return result;
}
