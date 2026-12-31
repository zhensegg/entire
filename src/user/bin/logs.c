#include "lib/lib.h"

static struct segment {
    char text[LOG_SEGMENT];
    unsigned long generation;
    unsigned length;
} slots[LOG_SLOTS];

static void field(const char* label, unsigned long value) {
    char text[21];
    char* p = text + sizeof(text);
    *--p = 0;
    do {
        *--p = '0' + value % 10;
        value /= 10;
    } while (value);
    print(label);
    print(p);
}

static int status(void) {
    struct log_info info;
    for (unsigned i = 0; ; i++) {
        int n = log_info(i, &info);
        if (n < 0) return 1;
        if (!n) return 0;
        if (i) print("service ");
        print(info.name);
        field(" generation=", info.generation);
        field(" written=", info.written);
        field(" queued=", info.queued);
        field(" dropped=", info.dropped);
        field(" errors=", info.errors);
        field(" damaged=", info.damaged);
        print("\n");
    }
}

static int valid(const char* name) {
    if (!name[0] || strlen(name) >= SERVICE_NAME_SIZE) return 0;
    for (; *name; name++)
        if (!(*name >= 'a' && *name <= 'z') && !(*name >= '0' && *name <= '9') &&
            *name != '-' && *name != '_') return 0;
    return 1;
}

static int show(const char* name) {
    if (name && !valid(name)) return 1;
    char path[80];
    strcpy(path, name ? "/var/log/svc-" : "/var/log/system");
    if (name) strcat(path, name);
    unsigned pos = strlen(path) + 1;
    strcat(path, ".0.log");
    unsigned found = 0, bad = 0;
    for (unsigned i = 0; i < LOG_SLOTS; i++) {
        path[pos] = '0' + i;
        int fd = open(path);
        if (fd < 0) {
            bad++;
            continue;
        }
        struct segment* s = &slots[i];
        int n = read(fd, s->text, LOG_SEGMENT);
        close(fd);
        if (!n) continue;
        if (n < 0 || !(s->generation = log_generation(s->text, n, i))) {
            bad++;
            continue;
        }
        s->length = n;
        found++;
    }
    while (found) {
        struct segment* oldest = NULL;
        for (unsigned i = 0; i < LOG_SLOTS; i++)
            if (slots[i].generation && (!oldest || slots[i].generation < oldest->generation))
                oldest = &slots[i];
        for (unsigned offset = LOG_HEADER; offset < oldest->length; ) {
            int n = write(1, oldest->text + offset, oldest->length - offset);
            if (n <= 0) return 1;
            offset += n;
        }
        oldest->generation = 0;
        found--;
    }
    if (bad) print("logs: unavailable or damaged segments\n");
    return bad != 0;
}

int main(int argc, char** argv) {
    if (geteuid()) {
        print("logs: root required\n");
        return 1;
    }
    if (argc == 2 && !strcmp(argv[1], "status")) return status();
    if (argc == 2 && !strcmp(argv[1], "sync")) {
        if (!log_sync()) return 0;
        print("logs: flush failed\n");
        return 1;
    }
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "system"))) return show(NULL);
    if (argc == 3 && !strcmp(argv[1], "service")) return show(argv[2]);
    print("usage: logs [system | service NAME | status | sync]\n");
    return 1;
}
