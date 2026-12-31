#include "lib/lib.h"

static struct fw_snapshot policy;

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

static void counter(const struct fw_counter* c) {
    field("line=", c->line);
    field(" packets=", c->packets);
    field(" bytes=", c->bytes);
    field(" limited=", c->limited);
    print("\n");
}

static int show(int list) {
    if (fw_control(FW_STATUS, &policy, sizeof(policy))) return -1;
    if (list) {
        if (!policy.generation) {
            print("default in drop\ndefault out drop\n");
            return 0;
        }
        for (unsigned off = 0; off < policy.size;) {
            int n = write(1, policy.config + off, policy.size - off);
            if (n <= 0) return -1;
            off += n;
        }
        return 0;
    }
    print(policy.generation ? "active" : "lockdown");
    field(" generation=", policy.generation);
    field(" rules=", policy.rules);
    field(" suppressed=", policy.suppressed);
    for (unsigned d = 0; d < 2; d++) {
        field(d ? "\nout allow=" : "\nin allow=", policy.allowed[d]);
        field(" drop=", policy.dropped[d]);
    }
    print("\ndefault in  ");
    counter(&policy.defaults[FW_IN]);
    print("default out ");
    counter(&policy.defaults[FW_OUT]);
    for (unsigned i = 0; i < policy.rules; i++) counter(&policy.rule[i]);
    return 0;
}

static int from_file(unsigned op, const char* path) {
    struct fs_stat st;
    if (stat(path, &st) || (st.mode & 0170000u) != 0100000u || !st.size ||
        st.size > FW_MAX_CONFIG) return -1;
    int fd = open(path);
    if (fd < 0) return -1;
    int n = read(fd, policy.config, sizeof(policy.config));
    close(fd);
    if (n != (int)st.size) return -1;
    return fw_control(op, policy.config, n);
}

int main(int argc, char** argv) {
    if (geteuid()) {
        print("fw: root required\n");
        return 1;
    }
    int result;
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "status"))) result = show(0);
    else if (argc == 2 && !strcmp(argv[1], "list")) result = show(1);
    else if (argc == 2 && !strcmp(argv[1], "reload")) result = fw_control(FW_RELOAD, NULL, 0);
    else if (argc == 2 && !strcmp(argv[1], "reset")) result = fw_control(FW_RESET, NULL, 0);
    else if (argc == 3 && !strcmp(argv[1], "check")) result = from_file(FW_CHECK, argv[2]);
    else if (argc == 3 && !strcmp(argv[1], "apply")) result = from_file(FW_APPLY, argv[2]);
    else if (argc == 3 && !strcmp(argv[1], "save")) result = from_file(FW_SAVE, argv[2]);
    else {
        print("usage: fw [status|list|reload|reset] or fw check|apply|save FILE\n");
        return 1;
    }
    if (result > 0) {
        field("fw: invalid policy at line ", result);
        print("\n");
    } else if (result < 0) print("fw: operation failed\n");
    return result != 0;
}
