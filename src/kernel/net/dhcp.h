#ifndef ENTIRE_DHCP_H
#define ENTIRE_DHCP_H
#include "abi/network.h"

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE };
struct dhcp_offer {
    unsigned address, server, mask, gateway, dns[DNS_SERVERS], lease, t1, t2;
};

int dhcp_address(unsigned ip);
int dhcp_parse(const unsigned char* data, unsigned length, unsigned xid,
               const unsigned char* mac, struct dhcp_offer* offer);
void dhcp_tick(void);
void dhcp_conflict(unsigned sender, unsigned target, const unsigned char* mac);
void dhcp_receive(unsigned src, unsigned dst, const unsigned char* data, unsigned len, unsigned bytes);
int network_control(unsigned op, struct network_info* info);
#endif
