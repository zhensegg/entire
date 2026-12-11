#include "auth.h"
#include "crypto.h"
#include "lib.h"

int auth_read_line(char* output, unsigned int size, int echo) {
    unsigned int length = 0;
    int invalid = 0;
    for (;;) {
        char c;
        int n = read(0, &c, 1);
        if (n != 1) {
            secure_clear(output, size);
            return n == 0 ? 0 : -1;
        }
        if (c == '\n' || c == '\r') {
            print("\n");
            if (invalid) {
                secure_clear(output, size);
                return -1;
            }
            output[length] = 0;
            return 1;
        }
        if (invalid) continue;
        if (c == '\b' || c == 127) {
            if (length) {
                output[--length] = 0;
                if (echo) print("\b \b");
            }
        } else if ((unsigned char)c < 32 || length == size - 1) {
            invalid = 1;
        } else {
            output[length++] = c;
            if (echo) {
                char text[] = {c, 0};
                print(text);
            }
        }
    }
}

int auth_new_password(char password[PASSWORD_MAX + 1]) {
    char confirmation[PASSWORD_MAX + 1];
    print("New password: ");
    if (auth_read_line(password, PASSWORD_MAX + 1, 0) != 1) return -1;
    if (strlen(password) < PASSWORD_MIN) {
        print("Use at least 15 characters.\n");
        secure_clear(password, PASSWORD_MAX + 1);
        return -1;
    }

    print("Retype new password: ");
    int matches = auth_read_line(confirmation, sizeof(confirmation), 0) == 1 &&
                  strcmp(password, confirmation) == 0;
    secure_clear(confirmation, sizeof(confirmation));
    if (matches) return 0;
    secure_clear(password, PASSWORD_MAX + 1);
    print("Passwords do not match or input was incomplete.\n");
    return -1;
}
