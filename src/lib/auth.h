#ifndef AUTH_H
#define AUTH_H

#define PASSWORD_MAX 127
#define PASSWORD_MIN 15

// 1 for a complete line, 0 for EOF, -1 for a read error or invalid line.
int auth_read_line(char* output, unsigned int size, int echo);
int auth_new_password(char password[PASSWORD_MAX + 1]);

#endif
