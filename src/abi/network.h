#ifndef ENTIRE_ABI_NETWORK_H
#define ENTIRE_ABI_NETWORK_H

enum { SYS_NETWORK = 63 };
enum { NET_STATUS, NET_START, NET_RENEW, NET_RELEASE, NET_STATIC, NET_RESOLVERS };
enum { IP_STATIC, IP_DOWN, IP_SELECTING, IP_REQUESTING, IP_PROBING,
       IP_BOUND, IP_RENEWING, IP_REBINDING };
#define DNS_SERVERS 3

// Addresses are in host order. Durations are remaining seconds.
struct network_info {
    unsigned state, generation, address, mask, gateway, dns[DNS_SERVERS];
    unsigned server, lease, renew, rebind, pinned;
};

#endif
