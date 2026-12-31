#include "grp.h"
#include "pwd.h"
#include "lib.h"
#include "syscalls.h"
#define PATH_GROUP "/etc/groups"

// Member strings remain valid until the next group lookup on this thread.
static _Thread_local char grp_mem_buf[1024];

static void int_to_str(int val, char* buf) {
    if (val == 0) {
        buf[0] = '0';
        buf[1] = '\0';
        return;
    }
    int i = 0;
    char temp[16];
    while(val > 0) {
        temp[i++] = '0' + (val % 10);
        val /= 10;
    }
    for (int j = 0; j < i; j++) {
        buf[j] = temp[i - 1 - j];
    }
    buf[i] = '\0';
}

static int parse_group_line(const char* line, struct group* grp) {
    char buf[1024];
    strncpy(buf, line, sizeof(buf));
    buf[1023] = '\0';
    
    char* tokens[4];
    int t = 0;
    tokens[t++] = buf;
    
    for (int i = 0; buf[i]; i++) {
        if (buf[i] == ':') {
            buf[i] = '\0';
            if (t < 4) tokens[t++] = &buf[i+1];
        }
    }
    
    if (t < 3) return -1;
    
    if (!valid_account_name(tokens[0]) || strlen(tokens[1]) >= sizeof(grp->gr_passwd) ||
        !tokens[2][0]) return -1;
    strcpy(grp->gr_name, tokens[0]);
    strcpy(grp->gr_passwd, tokens[1]);

    int gid = 0;
    for (int i = 0; tokens[2][i]; i++) {
        if (tokens[2][i] < '0' || tokens[2][i] > '9') return -1;
        gid = gid * 10 + (tokens[2][i] - '0');
        if (gid > 65535) return -1;
    }
    grp->gr_gid = gid;
    
    // Parse members
    int m = 0;
    if (t == 4 && tokens[3][0] != '\0') {
        char* mems = tokens[3];
        strncpy(grp_mem_buf, mems, sizeof(grp_mem_buf)-1);
        grp_mem_buf[sizeof(grp_mem_buf)-1] = '\0';
        
        char* p = grp_mem_buf;
        grp->gr_mem[m++] = p;
        for (int i = 0; grp_mem_buf[i]; i++) {
            if (grp_mem_buf[i] == ',') {
                grp_mem_buf[i] = '\0';
                if (m < 31) grp->gr_mem[m++] = &grp_mem_buf[i+1];
            }
        }
    }
    grp->gr_mem[m] = NULL;
    
    return 0;
}

int getgrgid(int gid, struct group* grp) {
    int fd = open(PATH_GROUP);
    if (fd < 0) return -1;
    
    char buf[2048];
    int bytes = read(fd, buf, sizeof(buf)-1);
    close(fd);
    
    if (bytes <= 0) return -1;
    buf[bytes] = '\0';
    
    char* line = buf;
    for (int i = 0; i < bytes; i++) {
        if (buf[i] == '\n') {
            buf[i] = '\0';
            struct group tmp;
            if (parse_group_line(line, &tmp) == 0) {
                if (tmp.gr_gid == gid) {
                    *grp = tmp;
                    return 0;
                }
            }
            line = &buf[i+1];
        }
    }
    if (*line) {
        struct group tmp;
        if (parse_group_line(line, &tmp) == 0) {
            if (tmp.gr_gid == gid) {
                *grp = tmp;
                return 0;
            }
        }
    }
    return -1;
}

int getgrnam(const char* name, struct group* grp) {
    int fd = open(PATH_GROUP);
    if (fd < 0) return -1;
    
    char buf[2048];
    int bytes = read(fd, buf, sizeof(buf)-1);
    close(fd);
    
    if (bytes <= 0) return -1;
    buf[bytes] = '\0';
    
    char* line = buf;
    for (int i = 0; i < bytes; i++) {
        if (buf[i] == '\n') {
            buf[i] = '\0';
            struct group tmp;
            if (parse_group_line(line, &tmp) == 0) {
                if (strcmp(tmp.gr_name, name) == 0) {
                    *grp = tmp;
                    return 0;
                }
            }
            line = &buf[i+1];
        }
    }
    if (*line) {
        struct group tmp;
        if (parse_group_line(line, &tmp) == 0) {
            if (strcmp(tmp.gr_name, name) == 0) {
                *grp = tmp;
                return 0;
            }
        }
    }
    return -1;
}

int getgrouplist(const char* user, int group, int* groups, int* ngroups) {
    int count = 0;
    if (count < *ngroups) {
        groups[count++] = group;
    }
    
    int fd = open(PATH_GROUP);
    if (fd < 0) {
        *ngroups = count;
        return -1;
    }
    
    char buf[4096];
    int bytes = read(fd, buf, sizeof(buf)-1);
    close(fd);
    
    if (bytes > 0) {
        buf[bytes] = '\0';
        char* line = buf;
        for (int i = 0; i <= bytes; i++) {
            if (buf[i] == '\n' || buf[i] == '\0') {
                char old_c = buf[i];
                buf[i] = '\0';
                
                if (*line) {
                    struct group tmp;
                    if (parse_group_line(line, &tmp) == 0) {
                        // Check if user is a member
                        for (int j = 0; tmp.gr_mem[j] != NULL; j++) {
                            if (strcmp(tmp.gr_mem[j], user) == 0) {
                                // Add to list if not already there and there's space
                                int found = 0;
                                for (int k = 0; k < count; k++) {
                                    if (groups[k] == tmp.gr_gid) found = 1;
                                }
                                if (!found && count < *ngroups) {
                                    groups[count++] = tmp.gr_gid;
                                }
                                break;
                            }
                        }
                    }
                }
                
                if (old_c == '\0') break;
                line = &buf[i+1];
            }
        }
    }
    
    *ngroups = count;
    return 0;
}

int add_group(const char* name, int gid) {
    if (geteuid() != 0 || !valid_account_name(name) || gid == ENTIRE_SERVICE_ID ||
        gid < 0 || gid > 65535) return -1;
    struct fs_stat st;
    // Group readers currently consume at most 2047 bytes.
    if (stat(PATH_GROUP, &st) < 0 || st.size >= 2047) return -1;
    char line[64], gid_text[16];
    int_to_str(gid, gid_text);
    strcpy(line, name);
    strcat(line, ":x:");
    strcat(line, gid_text);
    strcat(line, ":\n");
    unsigned int length = strlen(line);
    if (st.size + length > 2047) return -1;
    int fd = open(PATH_GROUP);
    if (fd < 0) return -1;
    char data[2048], replacement[2048];
    int n = read(fd, data, sizeof(data));
    close(fd);
    if (n != (int)st.size || (n && data[n - 1] != '\n')) return -1;
    memcpy(replacement, data, st.size);
    for (char* entry = replacement; entry < replacement + st.size;) {
        char* newline = entry;
        while (*newline != '\n') {
            if (!*newline || ++newline == replacement + st.size) return -1;
        }
        *newline = 0;
        struct group existing;
        if (parse_group_line(entry, &existing) < 0 || !strcmp(existing.gr_name, name) ||
            existing.gr_gid == gid) return -1;
        *newline = '\n';
        entry = newline + 1;
    }
    memcpy(replacement + st.size, line, length);
    return replace_file(PATH_GROUP, data, st.size, replacement, st.size + length);
}
