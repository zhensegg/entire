#ifndef PWD_H
#define PWD_H

#include "crypto.h"

struct passwd {
    char pw_name[32];
    int pw_uid;
    int pw_gid;
    char pw_dir[64];
    char pw_shell[64];
};

int getpwuid(int uid, struct passwd* pwd);
int getpwnam(const char* name, struct passwd* pwd);

int valid_account_name(const char* name);
int next_account_uid(void);
int add_user(const struct passwd* pwd);

// Reading and updating shadow requires effective UID 0. An absent
// verifier represents a locked account.
int password_verifier(const char* name, char verifier[PASSWORD_HASH_SIZE]);
int update_password(const char* name, const char* expected, const char* new_hash);

#endif
