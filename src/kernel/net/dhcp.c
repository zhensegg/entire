#include "net.h"
#include "dhcp.h"
#include "firewall.h"
#include "abi/random.h"
#include "drivers/pit/pit.h"
#include "drivers/net/e1000.h"
#include "drivers/serial/serial.h"
#include "lib/lib.h"

#define SECOND PIT_TICKS_PER_SECOND
#define BROADCAST 0xffffffffu

// One interface, one transaction. RX, timer and control are serialized
// by the same scheduler lock. Never sleep while holding it.
static unsigned state, xid, attempts, generation = 1;
static unsigned automatic[DNS_SERVERS] = {0x0a000203}, pinned[DNS_SERVERS];
static struct dhcp_offer lease;
static uint64_t started, requested, retry, renew, rebind, expires;
static int awaiting;

static void publish(unsigned ip, unsigned mask, unsigned gateway, const unsigned* servers) {
    unsigned empty[DNS_SERVERS] = {0};
    if (!servers) servers = empty;
    if (ip != net_ip || mask != net_mask || gateway != net_gw ||
        memcmp(servers, automatic, sizeof(automatic))) generation++;
    if (ip != net_ip || mask != net_mask || gateway != net_gw)
        net_reconfigure(ip, mask, gateway);
    memcpy(automatic, servers, sizeof(automatic));
}

static void restart(unsigned delay) {
    publish(0, 0, 0, NULL);
    state = IP_SELECTING;
    lease = (struct dhcp_offer){0};
    awaiting = attempts = xid = 0;
    retry = get_ticks64() + delay;
}

static unsigned char* option(unsigned char* p, unsigned tag, unsigned value) {
    *p++ = tag;
    *p++ = 4;
    net_put32(p, value);
    return p + 4;
}

static int transmit(unsigned type) {
    unsigned char udp[308] = {0};
    unsigned char* b = udp + 8;
    unsigned dst = state == IP_RENEWING || type == RELEASE ? lease.server : BROADCAST;
    net_put16(udp, 68);
    net_put16(udp + 2, 67);
    net_put16(udp + 4, sizeof(udp));
    b[0] = 1; b[1] = 1; b[2] = 6;
    net_put32(b + 4, xid);
    uint64_t elapsed = (get_ticks64() - started) / SECOND;
    if (type == REQUEST || type == DISCOVER)
        net_put16(b + 8, elapsed > 65535 ? 65535 : elapsed);
    if (!net_ip && type != DECLINE) b[10] = 128;
    net_put32(b + 12, net_ip);
    memcpy(b + 28, net_mac, 6);
    net_put32(b + 236, 0x63825363);
    unsigned char* p = b + 240;
    *p++ = 53; *p++ = 1; *p++ = type;
    *p++ = 61; *p++ = 7; *p++ = 1;
    memcpy(p, net_mac, 6);
    p += 6;
    if (type == DECLINE || state == IP_REQUESTING) p = option(p, 50, lease.address);
    if (type == RELEASE || type == DECLINE || state == IP_REQUESTING)
        p = option(p, 54, lease.server);
    if (type == REQUEST || type == DISCOVER) {
        const unsigned char params[] = {55, 6, 1, 3, 6, 51, 58, 59, 57, 2, 5, 220};
        memcpy(p, params, sizeof(params));
        p += sizeof(params);
    }
    *p = 255;
    unsigned sum = (net_ip >> 16) + (net_ip & 65535) + (dst >> 16) + (dst & 65535) +
                   IP_PROTO_UDP + sizeof(udp) + net_wsum(udp, sizeof(udp));
    while (sum >> 16) sum = (sum & 65535) + (sum >> 16);
    net_put16(udp + 6, sum == 65535 ? 65535 : ~sum);
    return net_dhcp_send(dst, udp, sizeof(udp));
}

void dhcp_tick(void) {
    if (state < IP_SELECTING) return;
    uint64_t now = get_ticks64();
    if (state >= IP_PROBING && now >= expires) {
        serial_write("dhcp: expired\n");
        restart(0);
    }
    if (state == IP_PROBING) {
        if (now < retry) return;
        if (attempts++ < 3) {
            net_arp_request(lease.address);
            retry = now + (attempts == 3 ? 2 * SECOND : SECOND + (xid >> (4 * attempts)) % SECOND);
            return;
        }
        publish(lease.address, lease.mask, lease.gateway, lease.dns);
        net_arp_request(net_ip);
        unsigned hop = ((net_ip ^ lease.server) & net_mask) ? net_gw : lease.server;
        if (hop) net_arp_request(hop);
        state = IP_BOUND;
        serial_write("dhcp: bound\n");
    }
    if (state == IP_BOUND) {
        if (now < renew) return;
        state = IP_RENEWING;
        attempts = xid = awaiting = 0;
        retry = now;
    }
    if (state == IP_RENEWING && now >= rebind) {
        state = IP_REBINDING;
        retry = now;
        serial_write("dhcp: rebinding\n");
    }
    if (now < retry) return;
    if (state == IP_REQUESTING && attempts >= 4) {
        restart(SECOND);
        return;
    }
    if (!xid) {
        if (random_word(&xid) || !xid) { retry = now + SECOND; return; }
        started = now;
    }
    int result = transmit(state == IP_SELECTING ? DISCOVER : REQUEST);
    if (result == -2) { retry = now + SECOND / 4; return; } // ARP pending
    if (result >= 0) {
        if (!awaiting) requested = now;
        awaiting = 1;
    }
    if (state >= IP_RENEWING) {
        uint64_t remaining = (state == IP_RENEWING ? rebind : expires) - now;
        retry = now + (remaining > SECOND * 120 ? remaining / 2 : SECOND * 60);
    } else {
        retry = now + ((4u << attempts) - 1) * SECOND + (xid >> attempts) % (2 * SECOND);
        if (attempts < 4) attempts++;
    }
}

void dhcp_conflict(unsigned sender, unsigned target, const unsigned char* mac) {
    if (state != IP_PROBING || !memcmp(mac, net_mac, 6)) return;
    if (sender != lease.address && (sender || target != lease.address)) return;
    transmit(DECLINE);
    serial_write("dhcp: address conflict\n");
    restart(10 * SECOND);
}

void dhcp_receive(unsigned src, unsigned dst, const unsigned char* data, unsigned len, unsigned bytes) {
    struct dhcp_offer o;
    if (!awaiting || !dhcp_address(src)) return;
    int type = dhcp_parse(data, len, xid, net_mac, &o);
    if (!type || (state >= IP_RENEWING && get_ticks64() >= expires) ||
        (net_get32(data + 24) ? net_get32(data + 24) : o.server) != src) return;
    if (dst != BROADCAST && dst != (net_ip ? net_ip : o.address)) return;
    if (state == IP_SELECTING) {
        if (type != OFFER) return;
    } else {
        if (type != ACK && type != NAK) return;
        if (state != IP_REBINDING && lease.server != o.server) return;
        if (type == ACK && o.address != lease.address) return;
    }
    struct fw_packet reply = {.direction = FW_IN, .proto = IP_PROTO_UDP, .src = src,
        .dst = dst, .sport = 67, .dport = 68, .state = FW_ESTABLISHED, .bytes = bytes};
    if (!firewall_permit(&reply, 0)) return;
    awaiting = attempts = 0;
    uint64_t now = get_ticks64();
    if (type == NAK) {
        serial_write("dhcp: nak\n");
        restart(SECOND);
        return;
    }
    lease = o;
    if (type == OFFER) {
        state = IP_REQUESTING;
        retry = now;
        return;
    }
    // Count from the request, never from receipt of a delayed ACK.
    expires = requested + (uint64_t)o.lease * SECOND;
    renew = requested + (uint64_t)o.t1 * SECOND;
    rebind = requested + (uint64_t)o.t2 * SECOND;
    if (o.lease == BROADCAST) renew = rebind = expires = ~(uint64_t)0;
    if (expires <= now) { restart(SECOND); return; }
    if (state == IP_REQUESTING) {
        state = IP_PROBING;
        retry = now + xid % SECOND;
    } else {
        publish(o.address, o.mask, o.gateway, o.dns);
        state = IP_BOUND;
        serial_write("dhcp: renewed\n");
    }
}

static unsigned seconds_left(uint64_t deadline, uint64_t now) {
    if (deadline == ~(uint64_t)0) return 0xffffffffu;
    return deadline <= now ? 0 : (deadline - now + SECOND - 1) / SECOND;
}

int network_control(unsigned op, struct network_info* info) {
    uintptr_t flags = irq_save();
    int rc = 0;
    if (!e1000_active()) { irq_restore(flags); return -1; }
    switch (op) {
    case NET_STATUS: {
        *info = (struct network_info){.state = state, .generation = generation, .address = net_ip,
            .mask = net_mask, .gateway = net_gw, .server = lease.server, .pinned = !!pinned[0]};
        memcpy(info->dns, pinned[0] ? pinned : automatic, sizeof(pinned));
        if (state >= IP_BOUND) {
            uint64_t now = get_ticks64();
            info->lease = seconds_left(expires, now);
            info->renew = seconds_left(renew, now);
            info->rebind = seconds_left(rebind, now);
        }
        break;
    }
    case NET_RESOLVERS:
        for (int i = 0; i < DNS_SERVERS; i++)
            if (info->dns[i] && (!dhcp_address(info->dns[i]) || (i && !info->dns[i-1]))) rc = -1;
        if (!rc) { memcpy(pinned, info->dns, sizeof(pinned)); generation++; }
        break;
    case NET_START: {
        unsigned word;
        if (state >= IP_SELECTING || random_word(&word)) { rc = -1; break; }
        restart(0);
        break;
    }
    case NET_RENEW:
        if (state != IP_BOUND) rc = -1;
        else renew = 0;
        break;
    case NET_RELEASE: case NET_STATIC:
        if (state >= IP_BOUND && !random_word(&xid)) transmit(RELEASE);
        state = op == NET_STATIC ? IP_STATIC : IP_DOWN;
        awaiting = 0;
        lease = (struct dhcp_offer){0};
        if (state == IP_STATIC) {
            unsigned dns[DNS_SERVERS] = {0x0a000203};
            publish(NET_IP_SELF, NET_MASK, NET_IP_GW, dns);
        } else publish(0, 0, 0, NULL);
        break;
    default: rc = -1;
    }
    irq_restore(flags);
    return rc;
}
