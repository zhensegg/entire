#include "../../lib/lib.h"
#include "../../lib/pwd.h"
#include "../../lib/crypto.h"
#include "../banner.h"

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    
    char username[32];
    char password[128];
    
    while(1) {
        print_entire_banner();
        print("\033[93mWelcome to Entire OS\033[0m\n\n");
        
        print("login: ");
        int pos = 0;
        while(pos < 31) {
            char c;
            read(0, &c, 1);
            if (c == '\n') {
                username[pos] = '\0';
                print("\n");
                break;
            } else if (c == '\b') {
                if (pos > 0) {
                    pos--;
                    print("\b \b");
                }
            } else {
                username[pos++] = c;
                char s[2] = {c, 0};
                print(s);
            }
        }
        
        print("Password: ");
        pos = 0;
        while(pos < 127) {
            char c;
            read(0, &c, 1);
            if (c == '\n') {
                password[pos] = '\0';
                print("\n");
                break;
            } else if (c == '\b') {
                if (pos > 0) {
                    pos--;
                    // For security, don't erase on screen if we didn't print it.
                    // But if we want backspace support for passwords, we just decrement pos.
                }
            } else {
                password[pos++] = c;
                // No echo
            }
        }
        
        struct passwd pwd;
        if (getpwnam(username, &pwd) == 0) {
            if (verify_password(password, pwd.pw_passwd)) {
                // Successful login
                
                // Ensure home directory exists (auto-create if first login)
                if (chdir(pwd.pw_dir) != 0) {
                    mkdir(pwd.pw_dir);
                }
                chown(pwd.pw_dir, pwd.pw_uid, pwd.pw_gid);
                chdir(pwd.pw_dir);
                
                if (setgid(pwd.pw_gid) < 0 || setuid(pwd.pw_uid) < 0) {
                    print("login: failed to switch credentials\n");
                    return 1;
                }
                
                // Execute shell
                if (exec(pwd.pw_shell, "") < 0) {
                    print("login: failed to execute shell\n");
                    sleep(2000);
                }
                // If exec returns, it failed
            } else {
                print("\n\033[91mLogin incorrect\033[0m\n");
                sleep(2000);
            }
        } else {
            print("\n\033[91mLogin incorrect\033[0m\n");
            sleep(2000);
        }
    }
    return 0;
}
