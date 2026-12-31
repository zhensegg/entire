#ifndef ENTIRE_ABI_FIREWALL_H
#define ENTIRE_ABI_FIREWALL_H

enum { SYS_FIREWALL = 61 };
enum { FW_STATUS, FW_CHECK, FW_APPLY, FW_SAVE, FW_RELOAD, FW_RESET };
enum { FW_IN, FW_OUT };
#define FW_MAX_RULES 128u
#define FW_MAX_CONFIG 16384u
#define FW_CONFIG "/etc/firewall.conf"

struct fw_counter {
    unsigned long packets, bytes, limited;
    unsigned line;
};

struct fw_snapshot {
    unsigned long generation, allowed[2], dropped[2], suppressed;
    unsigned rules, size;
    struct fw_counter defaults[2], rule[FW_MAX_RULES];
    char config[FW_MAX_CONFIG + 1];
};

#endif
