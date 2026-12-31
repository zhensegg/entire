#include "pwd.h"
#include "lib.h"
#include "syscalls.h"

#define PATH_PASSWD "/etc/passwd"
#define PATH_SHADOW "/etc/shadow"
#define ACCOUNT_FILE_MAX 65536
#define ACCOUNT_ID_MAX 65535

static char* read_database(const char* path, int private, unsigned int* size) {
    struct fs_stat st;
    if (stat(path, &st) < 0 || (st.mode & 0170000u) != 0100000u || st.uid != 0 ||
        (st.mode & (private ? 0077 : 0022)) || st.size > ACCOUNT_FILE_MAX) return NULL;
    int fd = open(path);
    if (fd < 0) return NULL;
    char* data = malloc(st.size + 1);
    int n = data ? read(fd, data, st.size + 1) : -1;
    close(fd);
    if (n != (int)st.size || (n && data[n - 1] != '\n')) {
        if (private && data) secure_clear(data, st.size + 1);
        free(data);
        return NULL;
    }
    // Reject malformed binary data before treating the file as text.
    for (int i = 0; i < n; i++) {
        if (!data[i]) {
            if (private) secure_clear(data, st.size);
            free(data);
            return NULL;
        }
    }
    data[n] = 0;
    *size = st.size;
    return data;
}

int valid_account_name(const char* name) {
    size_t n = strlen(name);
    if (!n || n >= sizeof(((struct passwd*)0)->pw_name) || name[0] == '.' || name[0] == '-')
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') continue;
        return 0;
    }
    return 1;
}

static int parse_id(const char* text) {
    int id = 0;
    if (!*text) return -1;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return -1;
        id = id * 10 + (*text - '0');
        if (id > ACCOUNT_ID_MAX) return -1;
    }
    return id;
}

static int valid_path(const char* path, size_t capacity) {
    if (path[0] != '/' || strlen(path) >= capacity) return 0;
    for (; *path; path++) if ((unsigned char)*path < 32 || *path == ':') return 0;
    return 1;
}

static int parse_account(char* line, struct passwd* pwd) {
    char* field[6] = {line};
    for (int i = 1; i < 6; i++) {
        char* sep = strchr(field[i - 1], ':');
        if (!sep) return -1;
        *sep = 0;
        field[i] = sep + 1;
    }
    int uid = parse_id(field[2]);
    int gid = parse_id(field[3]);
    if (!valid_account_name(field[0]) || strcmp(field[1], "x") || uid < 0 || gid < 0 ||
        !valid_path(field[4], sizeof(pwd->pw_dir)) || !valid_path(field[5], sizeof(pwd->pw_shell)))
        return -1;
    strcpy(pwd->pw_name, field[0]);
    pwd->pw_uid = uid;
    pwd->pw_gid = gid;
    strcpy(pwd->pw_dir, field[4]);
    strcpy(pwd->pw_shell, field[5]);
    return 0;
}

static int read_account(const char** cursor, struct passwd* pwd) {
    const char* newline = strchr(*cursor, '\n');
    if (!newline) return **cursor ? -1 : 0;
    char line[256];
    size_t length = newline - *cursor;
    if (length >= sizeof(line)) return -1;
    memcpy(line, *cursor, length);
    line[length] = 0;
    *cursor = newline + 1;
    return parse_account(line, pwd) < 0 ? -1 : 1;
}

static int lookup(const char* name, int uid, struct passwd* pwd) {
    unsigned int size;
    char* data = read_database(PATH_PASSWD, 0, &size);
    if (!data) return -1;
    const char* cursor = data;
    int found = 0, result;
    struct passwd entry;
    while ((result = read_account(&cursor, &entry)) == 1) {
        if (name ? strcmp(entry.pw_name, name) != 0 : entry.pw_uid != uid) continue;
        if (found) {
            result = -1;
            break;
        }
        *pwd = entry;
        found = 1;
    }
    free(data);
    return result == 0 && found ? 0 : -1;
}

int getpwuid(int uid, struct passwd* pwd) {
    return lookup(NULL, uid, pwd);
}

int getpwnam(const char* name, struct passwd* pwd) {
    return lookup(name, 0, pwd);
}

int next_account_uid(void) {
    unsigned int size;
    char* data = read_database(PATH_PASSWD, 0, &size);
    if (!data) return -1;
    const char* cursor = data;
    struct passwd entry;
    int id = 1000, result;
    while ((result = read_account(&cursor, &entry)) == 1) {
        if (entry.pw_uid >= id) id = entry.pw_uid + 1;
    }
    free(data);
    if (service_identity(id)) id = ENTIRE_SERVICE_ID + 1;
    return result == 0 && id <= ACCOUNT_ID_MAX ? id : -1;
}

static char* append_id(char* p, unsigned int id) {
    char digits[5];
    int count = 0;
    do {
        digits[count++] = '0' + id % 10;
        id /= 10;
    } while (id);
    while (count) *p++ = digits[--count];
    *p = 0;
    return p;
}

int add_user(const struct passwd* pwd) {
    if (geteuid() != 0 || !valid_account_name(pwd->pw_name) || pwd->pw_uid <= 0 ||
        service_identity(pwd->pw_uid) || service_identity(pwd->pw_gid) ||
        pwd->pw_uid > ACCOUNT_ID_MAX || pwd->pw_gid <= 0 || pwd->pw_gid > ACCOUNT_ID_MAX ||
        !valid_path(pwd->pw_dir, sizeof(pwd->pw_dir)) ||
        !valid_path(pwd->pw_shell, sizeof(pwd->pw_shell))) return -1;

    unsigned int size;
    char* data = read_database(PATH_PASSWD, 0, &size);
    if (!data) return -1;
    const char* cursor = data;
    struct passwd entry;
    int result;
    while ((result = read_account(&cursor, &entry)) == 1) {
        if (!strcmp(entry.pw_name, pwd->pw_name) || entry.pw_uid == pwd->pw_uid) break;
    }
    if (!result) {
        char line[256];
        strcpy(line, pwd->pw_name);
        strcat(line, ":x:");
        char* p = append_id(line + strlen(line), pwd->pw_uid);
        *p++ = ':';
        p = append_id(p, pwd->pw_gid);
        *p++ = ':';
        strcpy(p, pwd->pw_dir);
        strcat(p, ":");
        strcat(p, pwd->pw_shell);
        strcat(p, "\n");
        unsigned int length = strlen(line);
        char* replacement = malloc(size + length);
        result = -1;
        if (replacement) {
            memcpy(replacement, data, size);
            memcpy(replacement + size, line, length);
            result = replace_file(PATH_PASSWD, data, size, replacement, size + length);
            free(replacement);
        }
    } else {
        result = -1;
    }
    free(data);
    return result;
}

static int shadow_entry(const char* data, const char* name, unsigned int* start, unsigned int* end,
                        char verifier[PASSWORD_HASH_SIZE]) {
    verifier[0] = 0;
    *start = *end = strlen(data);
    for (const char* line = data; *line;) {
        const char* newline = strchr(line, '\n');
        const char* sep = strchr(line, ':');
        if (!newline || !sep || sep >= newline || sep == line) return -1;
        unsigned int length = newline - sep - 1;
        if (length != PASSWORD_HASH_SIZE - 1) return -1;
        if (strlen(name) == (size_t)(sep - line) && !memcmp(name, line, sep - line)) {
            if (verifier[0]) return -1;
            memcpy(verifier, sep + 1, length);
            verifier[length] = 0;
            *start = line - data;
            *end = newline + 1 - data;
        }
        line = newline + 1;
    }
    return 0;
}

int password_verifier(const char* name, char verifier[PASSWORD_HASH_SIZE]) {
    verifier[0] = 0;
    if (geteuid() != 0 || !valid_account_name(name)) return -1;
    unsigned int size, start, end;
    char* data = read_database(PATH_SHADOW, 1, &size);
    if (!data) return -1;
    int result = shadow_entry(data, name, &start, &end, verifier);
    secure_clear(data, size);
    free(data);
    if (result < 0) secure_clear(verifier, PASSWORD_HASH_SIZE);
    return result;
}

int update_password(const char* name, const char* expected, const char* new_hash) {
    if (geteuid() != 0 || !valid_account_name(name) ||
        strlen(new_hash) != PASSWORD_HASH_SIZE - 1 || strchr(new_hash, ':') || strchr(new_hash, '\n'))
        return -1;
    unsigned int size, start, end;
    char* data = read_database(PATH_SHADOW, 1, &size);
    if (!data) return -1;
    char current[PASSWORD_HASH_SIZE];
    int result = -1;
    if (shadow_entry(data, name, &start, &end, current) == 0 && !strcmp(current, expected)) {
        unsigned int name_length = strlen(name);
        unsigned int line_length = name_length + PASSWORD_HASH_SIZE + 1;
        unsigned int new_size = size - (end - start) + line_length;
        char* replacement = malloc(new_size);
        if (replacement) {
            memcpy(replacement, data, start);
            memcpy(replacement + start, name, name_length);
            replacement[start + name_length] = ':';
            memcpy(replacement + start + name_length + 1, new_hash, PASSWORD_HASH_SIZE - 1);
            replacement[start + line_length - 1] = '\n';
            memcpy(replacement + start + line_length, data + end, size - end);
            result = replace_file(PATH_SHADOW, data, size, replacement, new_size);
            secure_clear(replacement, new_size);
            free(replacement);
        }
    }
    secure_clear(current, sizeof(current));
    secure_clear(data, size);
    free(data);
    return result;
}
