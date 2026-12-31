#ifndef ENTIRE_KERNEL_FIREWALL_H
#define ENTIRE_KERNEL_FIREWALL_H

#include "abi/firewall.h"

#define FW_DENIED (-3)
enum { FW_ANY, FW_NEW, FW_ESTABLISHED };

struct fw_packet {
    unsigned src, dst, sport, dport;
    unsigned direction, proto, state, type, bytes;
};

// The caller holds the network/scheduler lock. A preflight before ARP
// accounts denials only. Re-evaluate the packet when the link is ready.
int firewall_permit(const struct fw_packet* packet, int preflight);
int firewall_control(unsigned op, void* buffer, unsigned size);

#endif
