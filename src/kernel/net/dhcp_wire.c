#include "net.h"
#include "dhcp.h"

int dhcp_address(unsigned ip) {
    return (ip >> 24) && (ip >> 24) != 127 && (ip >> 24) < 224;
}

// This client supports a single Ethernet interface. Do not silently use
// partial or ambiguous settings from duplicated or overloaded options.
int dhcp_parse(const unsigned char* p, unsigned n, unsigned xid, const unsigned char* mac,
               struct dhcp_offer* out) {
    if (n < 244 || n > 1472 || p[0] != 2 || p[1] != 1 || p[2] != 6 ||
        net_get32(p + 4) != xid || net_get32(p + 236) != 0x63825363u) return 0;
    for (int i = 0; i < 6; i++) if (p[28+i] != mac[i]) return 0;
    struct dhcp_offer o = {.address = net_get32(p + 16)};
    unsigned seen[8] = {0}, type = 0, end = 0;
    for (unsigned pos = 240; pos < n;) {
        unsigned tag = p[pos++];
        if (!tag) continue;
        if (tag == 255) { end = 1; break; }
        if (pos == n) return 0;
        unsigned len = p[pos++];
        if (len > n - pos) return 0;
        const unsigned char* v = p + pos;
        pos += len;
        switch (tag) {
        case 52: return 0;
        case 53:
            if (len != 1) return 0;
            type = *v;
            break;
        case 61:
            if (len != 7 || *v != 1) return 0;
            for (int i = 0; i < 6; i++) if (v[i+1] != mac[i]) return 0;
            break;
        case 1: case 51: case 54: case 58: case 59: {
            if (len != 4) return 0;
            unsigned u = net_get32(v);
            if (tag == 1) o.mask = u;
            if (tag == 51) o.lease = u;
            if (tag == 54) o.server = u;
            if (tag == 58) o.t1 = u;
            if (tag == 59) o.t2 = u;
            break;
        }
        case 3: case 6:
            if (!len || len % 4) return 0;
            for (unsigned i = 0; i < len / 4; i++) {
                unsigned ip = net_get32(v + 4*i);
                if (!dhcp_address(ip)) return 0;
                if (tag == 3 && !i) o.gateway = ip;
                if (tag == 6 && i < DNS_SERVERS) o.dns[i] = ip;
            }
            break;
        default: continue;
        }
        unsigned bit = 1u << (tag % 32);
        if (seen[tag / 32] & bit) return 0;
        seen[tag / 32] |= bit;
    }
    if (!end || !dhcp_address(o.server)) return 0;
    if (type == NAK) { *out = o; return NAK; }
    if (type != OFFER && type != ACK) return 0;
    unsigned host = ~o.mask;
    if (!o.mask || (host & (host + 1)) || host < 3 || !dhcp_address(o.address) ||
        !(o.address & host) || (o.address & host) == host || o.address == o.server ||
        o.lease < 8) return 0;
    if (o.gateway && (o.gateway == o.address || ((o.gateway ^ o.address) & o.mask) ||
        !(o.gateway & host) || (o.gateway & host) == host)) return 0;
    for (unsigned i = 0; i < DNS_SERVERS && o.dns[i]; i++) {
        unsigned ip = o.dns[i];
        if (ip == o.address || (!((ip ^ o.address) & o.mask) &&
            (!(ip & host) || (ip & host) == host))) return 0;
    }
    if (!o.t1) o.t1 = o.lease / 2;
    if (!o.t2) o.t2 = o.lease - o.lease / 8;
    if (o.t1 >= o.t2 || o.t2 >= o.lease) return 0;
    *out = o;
    return type;
}
