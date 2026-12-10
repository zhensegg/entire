#include "net.h"
#include "../kernel.h"
#include "../task.h"
#include "../../lib/lib.h"

struct udp_conn {
    int in_use;
    int connected;
    unsigned int local_port;
    unsigned int peer_ip;
    unsigned int peer_port;
    unsigned char rx[UDP_RX_SIZE];
    unsigned int rx_head;     // ring index of the first queued datagram
    unsigned int rx_count;    // bytes queued (2-byte len prefix + payload)
};

static struct udp_conn conns[MAX_UDP_CONN];
static unsigned int eph = 32768;

static struct udp_conn* udp_find(int id) {
    if (id < 0 || id >= MAX_UDP_CONN) return NULL;
    struct udp_conn* c = &conns[id];
    return c->in_use ? c : NULL;
}

static unsigned int alloc_port(void) {
    for (int round = 0; round < 8; round++) {
        unsigned int p = eph++;
        if (eph > 60000) eph = 32768;
        int taken = 0;
        for (int i = 0; i < MAX_UDP_CONN; i++) {
            if (conns[i].in_use && conns[i].local_port == p) { taken = 1; break; }
        }
        if (!taken) return p;
    }
    return 0;
}

// Byte FIFO over the conn's ring buffer.
static int fifo_write(struct udp_conn* c, const unsigned char* d, unsigned int n) {
    if (c->rx_count + n > UDP_RX_SIZE) return -1;
    for (unsigned int i = 0; i < n; i++) {
        c->rx[(c->rx_head + c->rx_count) % UDP_RX_SIZE] = d[i];
        c->rx_count++;
    }
    return 0;
}

static int fifo_peek16(struct udp_conn* c, unsigned short* v) {
    if (c->rx_count < 2) return -1;
    unsigned char b[2];
    for (int i = 0; i < 2; i++) b[i] = c->rx[(c->rx_head + i) % UDP_RX_SIZE];
    *v = net_get16(b);
    return 0;
}

static int fifo_pop(struct udp_conn* c, unsigned char* out, unsigned int max) {
    unsigned short dlen = 0;
    if (fifo_peek16(c, &dlen) < 0) return -1;
    if (c->rx_count < (unsigned int)2 + dlen) return -1;
    unsigned int n = dlen;
    if (n > max) n = max;
    for (unsigned int i = 0; i < n; i++) {
        out[i] = c->rx[(c->rx_head + 2 + i) % UDP_RX_SIZE];
    }
    c->rx_head = (c->rx_head + 2 + dlen) % UDP_RX_SIZE;
    c->rx_count -= 2 + dlen;
    return (int)n;
}

int udp_open(int* id, unsigned int local_port) {
    for (int i = 0; i < MAX_UDP_CONN; i++) {
        if (!conns[i].in_use) {
            struct udp_conn* c = &conns[i];
            c->in_use = 1;
            c->connected = 0;
            c->rx_head = 0;
            c->rx_count = 0;
            c->peer_ip = 0;
            c->peer_port = 0;
            if (local_port == 0) {
                local_port = alloc_port();
                if (local_port == 0) { c->in_use = 0; return -1; }
            }
            c->local_port = local_port;
            *id = i;
            return 0;
        }
    }
    return -1;
}

int udp_valid(int id) { return udp_find(id) != NULL; }
unsigned int udp_local_port(int id) {
    struct udp_conn* c = udp_find(id);
    return c ? c->local_port : 0;
}

int udp_connect(int id, unsigned int ip, unsigned int port) {
    struct udp_conn* c = udp_find(id);
    if (!c) return -1;
    c->peer_ip = ip;
    c->peer_port = port;
    c->connected = 1;
    return 0;
}

int udp_close(int id) {
    struct udp_conn* c = udp_find(id);
    if (!c) return -1;
    c->in_use = 0;
    return 0;
}

int udp_announce(int id, unsigned int port) {
    struct udp_conn* c = udp_find(id);
    if (!c) return -1;
    if (port == 0 || port > 65535) return -1;
    for (int i = 0; i < MAX_UDP_CONN; i++) {
        if (conns[i].in_use && conns[i].local_port == port && i != id) return -1;
    }
    c->local_port = port;
    return 0;
}

static int send_datagram(int id, const void* data, int len, int blocking) {
    struct udp_conn* c = udp_find(id);
    if (!c) return -1;
    if (!c->connected) return -1;
    if (len < 0 || len > 1472) return -1;

    unsigned char seg[1500];
    net_put16(seg + 0, (unsigned short)c->local_port);
    net_put16(seg + 2, (unsigned short)c->peer_port);
    net_put16(seg + 4, (unsigned short)(8 + len));
    net_put16(seg + 6, 0);
    if (len) memcpy(seg + 8, data, (unsigned int)len);

    unsigned char pseudo[12];
    net_put32(pseudo + 0, net_ip);
    net_put32(pseudo + 4, c->peer_ip);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_UDP;
    net_put16(pseudo + 10, (unsigned short)(8 + len));

    unsigned int s = (unsigned int)net_wsum(pseudo, 12) + net_wsum(seg, (unsigned int)(8 + len));
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    net_put16(seg + 6, (unsigned short)(~s & 0xFFFF));

    int result = blocking ? net_ip_send(c->peer_ip, IP_PROTO_UDP, seg, 8 + len)
                          : net_ip_send_nosleep(c->peer_ip, IP_PROTO_UDP, seg, 8 + len);
    return result < 0 ? result : len;
}

int udp_try_send(int id, const void* data, int len) {
    return send_datagram(id, data, len, 0);
}

int udp_send(int id, const void* data, int len) {
    return send_datagram(id, data, len, 1);
}

int udp_recv(int id, void* data, int len) {
    struct udp_conn* c = udp_find(id);
    if (!c) return -1;
    int n = fifo_pop(c, (unsigned char*)data, len > 0 ? (unsigned int)len : 0);
    if (n >= 0) return n;
    return -1;
}

int udp_pending(int id, int* next_len, int* complete) {
    struct udp_conn* c = udp_find(id);
    if (!c) return 0;
    unsigned short dlen = 0;
    if (fifo_peek16(c, &dlen) < 0) return 0;
    if (next_len) *next_len = dlen;
    if (complete) *complete = (c->rx_count >= (unsigned int)2 + dlen);
    return 1;
}

void udp_rx(unsigned int src_ip, const unsigned char* seg, unsigned int len) {
    if (len < 8) return;
    unsigned int srcport = net_get16(seg);
    unsigned int dstport = net_get16(seg + 2);
    unsigned int udplen = net_get16(seg + 4);
    if (udplen < 8 || udplen > len) return;
    unsigned int payload_len = udplen > 8 ? udplen - 8 : 0;

    for (int i = 0; i < MAX_UDP_CONN; i++) {
        if (!conns[i].in_use) continue;
        if (conns[i].local_port != dstport) continue;
        if (conns[i].connected && (conns[i].peer_ip != src_ip || conns[i].peer_port != srcport)) continue;
        if (payload_len + 2 > UDP_RX_SIZE - conns[i].rx_count) return;
        unsigned char prefix[2];
        net_put16(prefix, (unsigned short)payload_len);
        fifo_write(&conns[i], prefix, 2);
        fifo_write(&conns[i], seg + 8, payload_len);
        wakeup_tasks_waiting_for_io(&conns[i]);
        return;
    }
}