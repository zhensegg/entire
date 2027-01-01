#include "service_config.h"
#include "lib/lib.h"
#include "drivers/serial/serial.h"

#define CONFIG "/etc/services.conf"
#define CONFIG_LIMIT 16384

int service_index(const struct service_graph* g, const char* name) {
    for (unsigned i = 0; i < g->count; i++)
        if (!strcmp(g->units[i].name, name)) return i;
    return -1;
}

static int valid_name(const char* name) {
    if (!name || !*name || strlen(name) >= SERVICE_NAME_SIZE) return 0;
    for (; *name; name++)
        if (!(*name >= 'a' && *name <= 'z') && !(*name >= '0' && *name <= '9') &&
            *name != '-' && *name != '_') return 0;
    return 1;
}

static char* word(char** cursor) {
    char* s = *cursor;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s || *s == '#') return NULL;
    *cursor = s;
    while (**cursor && **cursor != ' ' && **cursor != '\t') (*cursor)++;
    if (**cursor) *(*cursor)++ = 0;
    return s;
}

static int number(const char* value, unsigned min, unsigned max, unsigned* out) {
    unsigned n = 0;
    if (!*value) return 0;
    for (; *value; value++) {
        unsigned digit = *value - '0';
        if (digit > 9 || n > (max - digit) / 10) return 0;
        n = n * 10 + digit;
    }
    *out = n;
    return n >= min;
}

static int unit(struct service_graph* g, char* line, char** refs) {
    char* name = word(&line);
    if (!name) return 1;
    char* program = word(&line);
    if (g->count == SERVICE_MAX || !valid_name(name) || !valid_name(program) ||
        service_index(g, name) >= 0) return 0;
    struct service* s = &g->units[g->count];
    struct service_quota* q = &s->quota;
    strcpy(s->name, name);
    sprintf(s->path, "/bin/%s.elf", program);
    strcpy(s->args, program);
    s->wanted = 1;
    s->timeout_ms = 10000;
    s->stop_timeout_ms = 7000;
    s->retries = __UINT32_MAX__;
    q->service = s;
    q->cpu_base = g->count % cpu_count();

    enum { ID, CPU, MEMORY, FDS, TYPE, RESTART, TIMEOUT, RETRIES, REQUIRES, START, STOP_TIMEOUT, MANAGE, OPTIONS };
    static const char* keys[OPTIONS] = { "id", "cpu", "memory", "fds", "type", "restart",
                                        "timeout", "retries", "requires", "start", "stop_timeout", "manage" };
    unsigned seen = 0;
    for (char* key; (key = word(&line)); ) {
        if (!strcmp(key, "--")) {
            unsigned argc = 1;
            for (char* arg; (arg = word(&line)); ) {
                if (++argc > 31 || strlen(s->args) + strlen(arg) + 2 > sizeof(s->args)) return 0;
                strcat(s->args, " ");
                strcat(s->args, arg);
            }
            break;
        }
        char* value = strchr(key, '=');
        if (!value || !value[1]) return 0;
        *value++ = 0;
        unsigned option = 0, n;
        while (option < OPTIONS && strcmp(keys[option], key)) option++;
        if (option == OPTIONS || (seen & (1u << option))) return 0;
        seen |= 1u << option;
        switch (option) {
            case ID:
                if (!number(value, SERVICE_ID_MIN, ENTIRE_SERVICE_ID, &q->uid)) return 0;
                break;
            case CPU:
                if (!number(value, 1, cpu_count() * 100, &q->usage.cpu_percent)) return 0;
                break;
            case MEMORY:
                if (!number(value, 1, __UINT32_MAX__, &n)) return 0;
                q->usage.page_limit = n * (1024ul * 1024 / PAGE_SIZE);
                break;
            case FDS:
                if (!number(value, 3, __INT_MAX__, &n)) return 0;
                q->usage.fd_limit = n;
                break;
            case TYPE:
                if (!strcmp(value, "notify")) s->type = NOTIFY;
                else if (!strcmp(value, "oneshot")) s->type = ONESHOT;
                else if (strcmp(value, "simple")) return 0;
                break;
            case RESTART:
                if (!strcmp(value, "on-failure")) s->restart = ON_FAILURE;
                else if (!strcmp(value, "never")) s->restart = NEVER;
                else if (strcmp(value, "always")) return 0;
                break;
            case TIMEOUT:
                if (!number(value, 1, 3600000, &s->timeout_ms)) return 0;
                break;
            case MANAGE:
                if (strcmp(value, "services")) return 0;
                s->may_manage = 1;
                break;
            case STOP_TIMEOUT:
                if (!number(value, 1, 3600000, &s->stop_timeout_ms)) return 0;
                break;
            case RETRIES:
                if (!number(value, 0, 1000000, &s->retries)) return 0;
                break;
            case REQUIRES: refs[g->count] = value; break;
            case START:
                if (!strcmp(value, "manual")) s->wanted = 0;
                else if (strcmp(value, "auto")) return 0;
                break;
        }
    }
    if (!q->uid || (s->type == SIMPLE && (seen & (1u << TIMEOUT)))) return 0;
    if (s->type == ONESHOT) {
        if (!(seen & (1u << RESTART))) s->restart = ON_FAILURE;
        if (s->restart == ALWAYS) return 0;
    }
    for (unsigned i = 0; i < g->count; i++)
        if (g->units[i].quota.uid == q->uid) return 0;
    g->count++;
    return 1;
}

// Resolve forward references before publishing anything. The topological
// order also gives the transitive stop set without recursive kernel stacks.
static int resolve(struct service_graph* g, char** refs) {
    if (!g->count) return 0;
    for (unsigned i = 0; i < g->count; i++) {
        for (char* ref = refs[i]; ref; ) {
            char* next = strchr(ref, ',');
            if (next) *next++ = 0;
            int index = service_index(g, ref);
            if (index < 0 || (g->units[i].requires & (1u << index))) return 0;
            g->units[i].requires |= 1u << index;
            ref = next;
        }
    }
    unsigned done = 0;
    for (unsigned n = 0; n < g->count; n++) {
        unsigned i = 0;
        while (i < g->count && ((done & (1u << i)) || (g->units[i].requires & ~done))) i++;
        if (i == g->count) return 0;
        g->order[n] = i;
        done |= 1u << i;
        struct service* s = &g->units[i];
        s->ancestors = s->requires;
        for (unsigned j = 0; j < g->count; j++)
            if (s->requires & (1u << j)) s->ancestors |= g->units[j].ancestors;
        for (unsigned j = 0; j < g->count; j++)
            if (s->ancestors & (1u << j)) g->units[j].dependents |= 1u << i;
    }
    return 1;
}

int read_services(struct service_graph* g) {
    struct fs_stat st;
    if (fs_stat(CONFIG, &st) < 0 || st.uid || (st.mode & 0177022u) != 0100000u ||
        !st.size || st.size > CONFIG_LIMIT) return -1;
    char* text = kmalloc(st.size + 1);
    if (!text) return -1;
    int fd = fs_open(CONFIG);
    int ok = fd >= 0 && fs_read(fd, text, st.size) == (int)st.size;
    if (fd >= 0) fs_close(fd);
    char* refs[SERVICE_MAX] = {0};
    text[st.size] = 0;
    for (unsigned i = 0; ok && i < st.size; i++) {
        char c = text[i];
        if (c == '\r') text[i] = ' ';
        else if (c != '\n' && c != '\t' && (c < ' ' || c > '~')) ok = 0;
    }
    for (char* line = text; ok && line; ) {
        char* next = strchr(line, '\n');
        if (next) *next++ = 0;
        ok = unit(g, line, refs);
        if (!ok) {
            char error[80];
            sprintf(error, "services: invalid unit at byte %u\n", (unsigned)(line - text));
            serial_write(error);
        }
        line = next;
    }
    if (ok && !resolve(g, refs)) {
        serial_write("services: invalid dependency graph\n");
        ok = 0;
    }
    kfree(text);
    return ok ? 0 : -1;
}
