#include "net.h"
#include "dhcp.h"
#include "firewall.h"
#include "../kernel.h"
#include "../../drivers/net/e1000.h"
#include "../../drivers/serial/serial.h"
#include "../task.h"
#include "../../drivers/pit/pit.h"
#include "../../lib/lib.h"

// RX dispatch hooks into the transport modules.
extern void udp_rx(unsigned int src_ip, const unsigned char* seg, unsigned int len);
extern void tcp_rx(unsigned int src_ip, const unsigned char* seg, unsigned int len, unsigned bytes);

unsigned char net_mac[6];
unsigned int net_ip = NET_IP_SELF;
unsigned int net_gw = NET_IP_GW;
unsigned int net_mask = NET_MASK;

static struct arp_entry arp_table[ARP_TABLE_SIZE];
static unsigned int ip_id = 0;
static int net_enabled = 0;
static unsigned route_generation;

// Serial debug helpers (all output goes to COM1 as well as the screen-less
// boot, so we can inspect the stack from the host in headless mode).
static void dputc(char c) { outb(0x3F8, c); }
static void dputs(const char* s) { while (*s) dputc(*s++); }
static void dhex(unsigned int v) {
    char buf[9]; buf[8] = 0;
    for (int i = 7; i >= 0; i--) { buf[i] = "0123456789abcdef"[v & 0xF]; v >>= 4; }
    dputs(buf);
}
static void ddec(unsigned int v) {
    char b[12]; int m = 0;
    if (v == 0) b[m++] = '0';
    while (v) { b[m++] = '0' + (char)(v % 10); v /= 10; }
    while (m) dputc(b[--m]);
}

unsigned short net_checksum(const void* data, unsigned int len) {
    return (unsigned short)(~(net_wsum(data, len)));
}

unsigned short net_wsum(const void* data, unsigned int len) {
    const unsigned char* d = (const unsigned char*)data;
    unsigned int sum = 0;
    unsigned int i = 0;
    for (; i + 1 < len; i += 2) sum += (unsigned int)((d[i] << 8) | d[i + 1]);
    if (i < len) sum += (unsigned int)(d[i] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (unsigned short)(sum & 0xFFFF);
}

// -------- ARP --------------------------------------------------------------

static struct arp_entry* arp_lookup(unsigned int ip) {
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip) return &arp_table[i];
    }
    return NULL;
}

static void arp_insert(unsigned int ip, const unsigned char* mac) {
    struct arp_entry* e = NULL;
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip) { e = &arp_table[i]; break; }
    }
    if (!e) {
        // Overflow: replace the least recently seen entry.
        unsigned int oldest = (unsigned int)-1;
        for (int i = 0; i < ARP_TABLE_SIZE; i++) {
            if (!arp_table[i].valid) { e = &arp_table[i]; break; }
            if (arp_table[i].last_seen < oldest) { oldest = arp_table[i].last_seen; e = &arp_table[i]; }
        }
    }
    for (int i = 0; i < 6; i++) e->mac[i] = mac[i];
    e->ip = ip;
    e->valid = 1;
    e->last_seen = get_ticks();
}

int net_arp_cached(unsigned int ip) {
    struct arp_entry* e = arp_lookup(ip);
    if (!e) return 0;
    if ((get_ticks() - e->last_seen) / 100 > ARP_CACHE_TTL) return 0;
    return 1;
}

static void arp_get_mac(unsigned int ip, unsigned char* mac) {
    struct arp_entry* e = arp_lookup(ip);
    if (e) {
        for (int i = 0; i < 6; i++) mac[i] = e->mac[i];
    }
}

void net_arp_request(unsigned int ip) {
    unsigned char frame[14 + 28];
    unsigned char bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    unsigned char zero[6] = {0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 6; i++) { frame[i] = bcast[i]; frame[6 + i] = net_mac[i]; }
    net_put16(frame + 12, ETH_P_ARP);
    unsigned char* a = frame + 14;
    net_put16(a + 0, 1);          // ethernet
    net_put16(a + 2, ETH_P_IP);   // ipv4
    a[4] = 6; a[5] = 4;
    net_put16(a + 6, 1);          // request
    for (int i = 0; i < 6; i++) a[8 + i] = net_mac[i];
    net_put32(a + 14, net_ip);
    for (int i = 0; i < 6; i++) a[18 + i] = zero[i];
    net_put32(a + 24, ip);
    e1000_send(frame, sizeof(frame));
}

// -------- Ethernet / IP send ----------------------------------------------

// Re-evaluate the packet after any sleep resolving ARP.
static int filter_output(unsigned ip, unsigned proto, const unsigned char* seg,
                         unsigned len, int preflight) {
    struct fw_packet p = {
        .direction = FW_OUT, .proto = proto, .src = net_ip, .dst = ip,
        .bytes = 20 + len, .state = FW_NEW
    };
    if (len < 8 || len > 1480) return 0;
    if (proto == IP_PROTO_ICMP) {
        p.type = seg[0];
        if (!p.type) p.state = FW_ESTABLISHED;
    } else {
        p.sport = net_get16(seg);
        p.dport = net_get16(seg + 2);
        if (proto == IP_PROTO_TCP) {
            if (len < 20) return 0;
            if ((seg[13] & 0x12) != 0x02) p.state = FW_ESTABLISHED;
        } else if (proto == IP_PROTO_UDP) {
            if (udp_flow(p.sport, ip, p.dport)) p.state = FW_ESTABLISHED;
        } else return 0;
    }
    return firewall_permit(&p, preflight);
}

// Builds and transmits an Ethernet frame carrying SYN/Ping style "short"
// packets. Returns number of bytes sent (the IP length) or -1.
static int net_eth_send_ip(const unsigned char* dst_mac, unsigned int dst_ip,
                           unsigned char proto, const unsigned char* payload, unsigned int len) {
    unsigned char frame[1518];
    if (!filter_output(dst_ip, proto, payload, len, 0)) return FW_DENIED;
    for (int i = 0; i < 6; i++) { frame[i] = dst_mac[i]; frame[6 + i] = net_mac[i]; }
    net_put16(frame + 12, ETH_P_IP);

    unsigned char* ip = frame + 14;
    ip[0] = 0x45;                 // version 4, IHL 5
    ip[1] = 0;
    net_put16(ip + 2, (unsigned short)(20 + len));
    net_put16(ip + 4, (unsigned short)ip_id++);
    net_put16(ip + 6, 0x4000);    // DF
    ip[8] = 64;
    ip[9] = proto;
    net_put16(ip + 10, 0);        // checksum placeholder
    net_put32(ip + 12, net_ip);
    net_put32(ip + 16, dst_ip);
    net_put16(ip + 10, net_checksum(ip, 20));
    if (len) memcpy(ip + 20, payload, len);

    unsigned int total = 14 + 20 + len;
    if (total < 60) { memset(frame + total, 0, 60 - total); total = 60; }
    if (e1000_send(frame, total) < 0) return -1;
    return (int)len;
}

int net_dhcp_send(unsigned dst, const void* udp, unsigned len) {
    if (dst != 0xffffffffu) return net_ip_send_nosleep(dst, IP_PROTO_UDP, udp, len);
    const unsigned char broadcast[6] = {255,255,255,255,255,255};
    return net_eth_send_ip(broadcast, dst, IP_PROTO_UDP, udp, len);
}

int net_ip_send_nosleep(unsigned int dst_ip, unsigned char proto,
                        const void* payload, unsigned int len) {
    if (!net_ip || !dst_ip) return -1;
    unsigned int target;
    if ((dst_ip & net_mask) == (net_ip & net_mask)) target = dst_ip;
    else target = net_gw;
    if (!target) return -1;
    if (!net_arp_cached(target)) {
        if (!filter_output(dst_ip, proto, payload, len, 1)) return FW_DENIED;
        net_arp_request(target);
        return -2;
    }
    unsigned char dmac[6];
    arp_get_mac(target, dmac);
    return net_eth_send_ip(dmac, dst_ip, proto, payload, len);
}

int net_ip_send(unsigned int dst_ip, unsigned char proto, const void* payload, unsigned int len) {
    if (!net_ip || !dst_ip) return -1;
    unsigned int target;
    if ((dst_ip & net_mask) == (net_ip & net_mask)) target = dst_ip;
    else target = net_gw;
    if (!target) return -1;

    if (!net_arp_cached(target)) {
        unsigned generation = route_generation;
        // Resolve synchronously: fire ARP requests and poll the cache for
        // up to four seconds during link startup. Safe to block here - only process context calls
        // this function (the interrupt path uses net_ip_send_nosleep).
        for (int k = 0; k < 40; k++) {
            if (!filter_output(dst_ip, proto, payload, len, 1)) return FW_DENIED;
            net_arp_request(target);
            for (int j = 0; j < 10; j++) {
                if (task_interrupted()) return -1;
                sleep(10);
                if (generation != route_generation) return -1;
                if (net_arp_cached(target)) break;
            }
            if (net_arp_cached(target)) break;
        }
        if (!net_arp_cached(target)) {
            dputs("net: arp timeout for ");
            dhex(target);
            dputs("\n");
            return -1;
        }
    }
    unsigned char dmac[6];
    arp_get_mac(target, dmac);
    return net_eth_send_ip(dmac, dst_ip, proto, payload, len);
}

// -------- RX ---------------------------------------------------------------

static void handle_arp(const unsigned char* p, unsigned int len) {
    if (len < 28) return;
    // Only ethernet/ipv4.
    if (net_get16(p) != 1 || net_get16(p + 2) != ETH_P_IP) return;
    if (p[4] != 6 || p[5] != 4) return;
    int op = net_get16(p + 6);
    unsigned char sendermac[6];
    for (int i = 0; i < 6; i++) sendermac[i] = p[8 + i];
    unsigned int senderip = net_get32(p + 14);
    unsigned int targetip = net_get32(p + 24);

    if ((op != 1 && op != 2) || (sendermac[0] & 1)) return;
    dhcp_conflict(senderip, targetip, sendermac);
    if (!net_ip) return;
    if (senderip && senderip != net_ip && targetip == net_ip) arp_insert(senderip, sendermac);

    if (op == 1 && targetip == net_ip) {
        // ARP reply
        unsigned char frame[14 + 28];
        for (int i = 0; i < 6; i++) { frame[i] = sendermac[i]; frame[6 + i] = net_mac[i]; }
        net_put16(frame + 12, ETH_P_ARP);
        unsigned char* a = frame + 14;
        net_put16(a + 0, 1);
        net_put16(a + 2, ETH_P_IP);
        a[4] = 6; a[5] = 4;
        net_put16(a + 6, 2);
        for (int i = 0; i < 6; i++) a[8 + i] = net_mac[i];
        net_put32(a + 14, net_ip);
        for (int i = 0; i < 6; i++) a[18 + i] = sendermac[i];
        net_put32(a + 24, senderip);
        e1000_send(frame, sizeof(frame));
    }
}

// -------- ICMP -------------------------------------------------------------

// The echo identifier and sequence form one 32-bit key. Buckets contain
// only live probes, embedded in open files or native callers' stacks.
// RX, uring polling and cancellation all run under the scheduler lock.
#define ICMP_BUCKETS 64
static struct icmp_probe* probes[ICMP_BUCKETS];
static unsigned next_token;

static struct icmp_probe** probe_link(unsigned token) {
    struct icmp_probe** link = &probes[token % ICMP_BUCKETS];
    while (*link && (*link)->token != token) link = &(*link)->next;
    return link;
}

void icmp_start(struct icmp_probe* probe, unsigned ip, unsigned timeout_ms) {
    do { next_token++; } while (!next_token || *probe_link(next_token));
    struct icmp_probe** head = &probes[next_token % ICMP_BUCKETS];
    *probe = (struct icmp_probe){
        .ip = ip, .token = next_token, .next = *head,
        .deadline = get_ticks64() + ((uint64_t)timeout_ms * PIT_TICKS_PER_SECOND + 999) / 1000
    };
    *head = probe;
}

void icmp_cancel(struct icmp_probe* probe) {
    if (!probe->token) return;
    struct icmp_probe** link = probe_link(probe->token);
    if (*link == probe) *link = probe->next;
    probe->token = 0;
    probe->next = NULL;
}

int icmp_poll(struct icmp_probe* probe) {
    uint64_t now = get_ticks64();
    if (!probe->token) return -1;
    if (!probe->ttl && now < probe->deadline && net_enabled) {
        if (probe->sent || now < probe->retry) return 0;
        unsigned char req[8] = {8};
        net_put32(req + 4, probe->token);
        net_put16(req + 2, net_checksum(req, sizeof(req)));
        int n = net_ip_send_nosleep(probe->ip, IP_PROTO_ICMP, req, sizeof(req));
        if (n == -2) {
            // ARP is still pending. Limit retries to one every 100 ms.
            probe->retry = now + PIT_TICKS_PER_SECOND / 10;
            return 0;
        }
        if (n >= 0) {
            probe->sent = 1;
            return 0;
        }
    }
    icmp_cancel(probe);
    return probe->ttl ? (int)probe->ttl : -1;
}

static void icmp_echo_reply(unsigned ip, const unsigned char* payload, unsigned len, unsigned ttl) {
    if (len != 8 || payload[1] || !ttl || net_checksum(payload, len)) return;
    struct icmp_probe* probe = *probe_link(net_get32(payload + 4));
    if (probe && probe->sent && !probe->ttl && probe->ip == ip && get_ticks64() < probe->deadline)
        probe->ttl = ttl;
}

static void handle_icmp(unsigned int src_ip, const unsigned char* p, unsigned int len, unsigned int ttl) {
    if (len < 8) return;
    int type = p[0];
    if (type == 8) {   // echo request -> reply
        unsigned char out[64];
        unsigned int l = len;
        if (l > 60) l = 60;
        out[0] = 0;                    // echo reply
        out[1] = 0;
        net_put16(out + 2, 0);         // checksum
        for (unsigned int i = 4; i < l; i++) out[i] = p[i];
        net_put16(out + 2, net_checksum(out, l));
        net_ip_send_nosleep(src_ip, IP_PROTO_ICMP, out, l);
    } else if (type == 0) {   // echo reply from a ping we sent
        icmp_echo_reply(src_ip, p, len, ttl);
    }
}

static void handle_ip(const unsigned char* p, unsigned int len) {
    if (len < 20) return;
    if ((p[0] >> 4) != 4) return;
    unsigned int ihl = (p[0] & 0xF) * 4;
    if (ihl < 20) return;
    unsigned int total = net_get16(p + 2);
    if (total < ihl || total > len) return;
    // No fragment reassembly. Only complete, validated datagrams can
    // change transport state.
    if (net_checksum(p, ihl) || (net_get16(p + 6) & 0x3fff)) return;
    unsigned int dst = net_get32(p + 16);

    unsigned char proto = p[9];
    unsigned int src = net_get32(p + 12);
    const unsigned char* seg = p + ihl;
    unsigned int seglen = (total > ihl) ? total - ihl : 0;
    struct fw_packet packet = {
        .direction = FW_IN, .proto = proto, .src = src, .dst = dst,
        .state = FW_NEW, .bytes = total
    };
    if (!p[8] || seglen < 8) return;
    // DHCP can arrive as unicast to the offered address before it is ours.
    int dhcp = proto == IP_PROTO_UDP && net_get16(seg + 2) == 68;
    if (!dhcp && (!net_ip || (dst != net_ip && dst != 0xffffffffu))) return;
    if (proto == IP_PROTO_ICMP) {
        if (net_checksum(seg, seglen) || seg[1] || (seg[0] != 8 && seg[0] != 0)) return;
        packet.type = seg[0];
        if (!packet.type) {
            struct icmp_probe* probe = *probe_link(net_get32(seg + 4));
            if (seglen != 8 || !probe || !probe->sent || probe->ip != src ||
                probe->ttl || get_ticks64() >= probe->deadline || dst != net_ip) return;
            packet.state = FW_ESTABLISHED;
        }
        if (firewall_permit(&packet, 0)) handle_icmp(src, seg, seglen, p[8]);
        return;
    }
    if (proto != IP_PROTO_TCP && proto != IP_PROTO_UDP) return;
    // IPv4 permits an omitted UDP checksum. A present checksum covers
    // the pseudo-header and the exact datagram supplied to the socket.
    if (proto == IP_PROTO_TCP || net_get16(seg + 6)) {
        unsigned sum = net_wsum(p + 12, 8) + proto + seglen + net_wsum(seg, seglen);
        while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
        if (sum != 0xffff) return;
    }
    if (proto == IP_PROTO_TCP) {
        if (dst == net_ip) tcp_rx(src, seg, seglen, total);
        return;
    }
    if (net_get16(seg + 4) != seglen) return;
    packet.sport = net_get16(seg);
    packet.dport = net_get16(seg + 2);
    if (dhcp) {
        if (packet.sport == 67) dhcp_receive(src, dst, seg + 8, seglen - 8, total);
        return;
    }
    if (dst == net_ip && udp_flow(packet.dport, src, packet.sport))
        packet.state = FW_ESTABLISHED;
    if (firewall_permit(&packet, 0)) udp_rx(src, seg, seglen);
}

int net_queue_rx(const unsigned char* data, unsigned int len) {
    if (!net_enabled) return 0;
    if (len < 14) return -1;
    unsigned int etype = net_get16(data + 12);
    {
        static int dbg = 8;
        if (dbg > 0) {
            dbg--;
            dputs("net[rx] len=");
            ddec(len);
            dputs(" etype=");
            dhex(etype);
            dputs("\n");
        }
    }
    const unsigned char* p = data + 14;
    unsigned int plen = len - 14;
    if (etype == ETH_P_ARP) handle_arp(p, plen);
    else if (etype == ETH_P_IP) handle_ip(p, plen);
    return 0;
}

// -------- setup / maintenance ----------------------------------------------

void net_reconfigure(unsigned ip, unsigned mask, unsigned gateway) {
    if (ip != net_ip) {
        tcp_reconfigure();
        udp_reconfigure();
        for (int i = 0; i < ICMP_BUCKETS; i++)
            while (probes[i]) icmp_cancel(probes[i]);
    }
    route_generation++;
    memset(arp_table, 0, sizeof(arp_table));
    net_ip = ip;
    net_mask = mask;
    net_gw = gateway;
}

int net_init(int dynamic) {
    if (e1000_init() < 0) return -1;
    e1000_get_mac(net_mac);
    if (!e1000_active()) return -1;
    for (int i = 0; i < ARP_TABLE_SIZE; i++) arp_table[i].valid = 0;
    if (dynamic && network_control(NET_START, NULL)) {
        network_control(NET_RELEASE, NULL);
        serial_write("dhcp: random source unavailable\n");
    }
    net_enabled = 1;
    dputs("net: ip=");
    for (int s = 24; s >= 0; s -= 8) { ddec((net_ip >> s) & 0xFF); if (s) dputc('.'); }
    dputs(" gw=");
    for (int s = 24; s >= 0; s -= 8) { ddec((net_gw >> s) & 0xFF); if (s) dputc('.'); }
    dputs("\n");
    return 0;
}

// IP printing used by the /net filesystem and user tools.
void net_ip_str(unsigned int ip, char* out) {
    out += sprintf(out, "%u.%u.%u.%u", (ip >> 24) & 0xFF, (ip >> 16) & 0xFF,
                   (ip >> 8) & 0xFF, ip & 0xFF);
    *out = 0;
}

static void append_mac(char* out, int* off, const unsigned char* mac) {
    for (int i = 0; i < 6; i++) {
        if (mac[i] < 16) out[(*off)++] = '0';
        *off += sprintf(out + *off, "%x", mac[i]);
        if (i < 5) out[(*off)++] = ':';
    }
}

void net_dump_arp(char* out, int n) {
    int off = 0;
    for (int i = 0; i < ARP_TABLE_SIZE && off < n - 40; i++) {
        if (!arp_table[i].valid) continue;
        off += sprintf(out + off, "%u.%u.%u.%u ",
                       (arp_table[i].ip >> 24) & 0xFF, (arp_table[i].ip >> 16) & 0xFF,
                       (arp_table[i].ip >> 8) & 0xFF, arp_table[i].ip & 0xFF);
        append_mac(out, &off, arp_table[i].mac);
        out[off++] = '\n';
    }
    out[off] = 0;
}

int icmp_ping(unsigned int ip, unsigned int timeout_ms) {
    struct icmp_probe probe;
    uintptr_t flags = irq_save();
    icmp_start(&probe, ip, timeout_ms);
    while (!task_interrupted()) {
        int result = icmp_poll(&probe);
        irq_restore(flags);
        if (result) return result;
        sleep(10);
        flags = irq_save();
    }
    icmp_cancel(&probe);
    irq_restore(flags);
    return -1;
}

static unsigned int last_tick = 0;

void net_update(void) {
    if (!net_enabled) return;
    unsigned int now = get_ticks();
    if (now != last_tick) {
        last_tick = now;
        extern void tcp_tick(unsigned int now);
        unsigned int flags = irq_save();
        dhcp_tick();
        tcp_tick(now);
        irq_restore(flags);
    }
    e1000_poll();
}
