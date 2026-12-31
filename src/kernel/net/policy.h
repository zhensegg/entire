#ifndef ENTIRE_KERNEL_POLICY_H
#define ENTIRE_KERNEL_POLICY_H

#include "firewall.h"

struct fw_network { unsigned address, mask; };
struct fw_ports { unsigned low, high; };

struct fw_rule {
    struct fw_network src, dst;
    struct fw_ports sport, dport;
    unsigned direction, proto, state, allow, log, rate, burst;
    int type, initialized;
    unsigned long tokens, last;
};

struct fw_policy {
    struct fw_snapshot stats;
    struct fw_rule defaults[2], rules[FW_MAX_RULES];
};

// Zero on success, positive line number on syntax error. Parsing destroys
// scratch. The caller retains the original text in the snapshot.
int fw_compile(struct fw_policy* policy, char* scratch, unsigned size);
int fw_match(struct fw_policy* policy, const struct fw_packet* packet,
             unsigned long now, unsigned hz, int preflight, unsigned* log_line);

#endif
