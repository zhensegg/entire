#include "net.h"
#include "../kernel.h"
#include "../task.h"
#include "../../drivers/pit/pit.h"
#include "../../lib/lib.h"

// Simplified TCP (RFC 793 flavour) built around stop-and-wait transmission:
// at most one segment is in flight per connection, retransmitted on a fixed
// 500ms timeout. It is fully capable of passing SLIRP-mediated HTTP/echo
// traffic, which is what the /net filesystem exercises.

#define TCP_MSS 1460
#define TCP_RTO_TICKS 50          // 500ms at 100Hz

struct tcp_conn {
    int in_use;
    int released;
    unsigned int release_tick;
    int state;
    unsigned int local_port;
    unsigned int peer_ip;
    unsigned int peer_port;
    unsigned int iss;
    unsigned int irs;
    unsigned int snd_una;
    unsigned int rcv_nxt;

    // send queue: unsent + unacked bytes; byte seq S lives at queue offset S - snd_una
    unsigned char sq[TCP_TX_SIZE];
    unsigned int sq_front;
    unsigned int sq_len;

    // in-flight segment (SYN or data; FIN is tracked separately)
    int tx_active;
    unsigned int tx_seq;
    unsigned int tx_len;
    unsigned int tx_sent_tick;
    int tx_retries;

    // receive queue (byte stream)
    unsigned char rq[TCP_RX_SIZE];
    unsigned int rq_front;
    unsigned int rq_len;

    int fin_sent;        // 0 none, 1 queued, 2 in flight, 3 acked
    int remote_fin;      // peer has sent FIN -> EOF
    int errored;
};

static struct tcp_conn conns[MAX_TCP_CONN];
static unsigned int tcp_rand = 0x2545F491u;

static struct tcp_conn* tcp_find(int id) {
    if (id < 0 || id >= MAX_TCP_CONN) return NULL;
    struct tcp_conn* c = &conns[id];
    return c->in_use ? c : NULL;
}

// ---- ring queue helpers over a byte buffer ----
static int q_push(unsigned char* q, unsigned int* front, unsigned int* len,
                  unsigned int size, const unsigned char* data, unsigned int n) {
    if (*len + n > size) return -1;
    unsigned int tail = (*front + *len) % size;
    for (unsigned int i = 0; i < n; i++) {
        q[(tail + i) % size] = data[i];
    }
    *len += n;
    return 0;
}

static void q_drop(unsigned char* q, unsigned int* front, unsigned int* len,
                   unsigned int size, unsigned int n) {
    (void)q;
    *front = (*front + n) % size;
    *len -= n;
}

static void q_read(const unsigned char* q, unsigned int front, unsigned int size,
                   unsigned int off, unsigned int n, unsigned char* out) {
    front = (front + off) % size;
    for (unsigned int i = 0; i < n; i++) {
        out[i] = q[(front + i) % size];
    }
}

// ---- segment transmission ----
// Builds a TCP segment from this connection and sends it (or queues nothing
// if can_sleep==0 and ARP resolution would be required).
static int tcp_send_seg(struct tcp_conn* c, unsigned int flags, unsigned int seq,
                        unsigned int ack, const unsigned char* payload, unsigned int plen,
                        int can_sleep) {
    if (plen > TCP_MSS + 1) return -1;
    unsigned char seg[1508];
    net_put16(seg + 0, (unsigned short)c->local_port);
    net_put16(seg + 2, (unsigned short)c->peer_port);
    net_put32(seg + 4, seq);
    net_put32(seg + 8, ack);
    seg[12] = 0x50;                    // data offset 5, reserved
    seg[13] = (unsigned char)flags;
    net_put16(seg + 14, TCP_RX_SIZE - c->rq_len);
    net_put16(seg + 16, 0);            // checksum placeholder
    net_put16(seg + 18, 0);            // urgent
    if (plen) memcpy(seg + 20, payload, plen);

    unsigned int seglen = 20 + plen;
    unsigned char pseudo[12];
    net_put32(pseudo + 0, net_ip);
    net_put32(pseudo + 4, c->peer_ip);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_TCP;
    net_put16(pseudo + 10, (unsigned short)seglen);
    unsigned int s = (unsigned int)net_wsum(pseudo, 12) + net_wsum(seg, seglen);
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    net_put16(seg + 16, (unsigned short)(~s & 0xFFFF));

    int rc = can_sleep ? net_ip_send(c->peer_ip, IP_PROTO_TCP, seg, seglen)
                       : net_ip_send_nosleep(c->peer_ip, IP_PROTO_TCP, seg, seglen);
    if (rc < 0) return rc;
    return (int)plen;
}

static void tcp_start_tx(struct tcp_conn* c, unsigned int seq, unsigned int len) {
    c->tx_active = 1;
    c->tx_seq = seq;
    c->tx_len = len;
    c->tx_sent_tick = get_ticks();
    c->tx_retries = 0;
}

// Send queued data / FIN. When called from interrupt context can_sleep must
// be 0; segments that would require ARP resolution are simply left queued.
static void tcp_push(struct tcp_conn* c, int can_sleep) {
    while (c->in_use && (c->state == TCP_ESTAB || c->state == TCP_CLOSE_WAIT) && !c->tx_active && c->sq_len > 0) {
        unsigned int n = c->sq_len > TCP_MSS ? TCP_MSS : c->sq_len;
        unsigned char tmp[TCP_MSS];
        q_read(c->sq, c->sq_front, TCP_TX_SIZE, 0, n, tmp);
        if (tcp_send_seg(c, 0x18, c->snd_una, c->rcv_nxt, tmp, n, can_sleep) < 0) return;
        tcp_start_tx(c, c->snd_una, n);
    }
    if (c->in_use && !c->tx_active && c->sq_len == 0 && c->fin_sent == 1) {
        if (tcp_send_seg(c, 0x11, c->snd_una, c->rcv_nxt, NULL, 0, can_sleep) < 0) return;
        tcp_start_tx(c, c->snd_una, 1);
        c->fin_sent = 2;
        if (c->state == TCP_ESTAB) c->state = TCP_FIN_WAIT_1;
        else if (c->state == TCP_CLOSE_WAIT) c->state = TCP_LAST_ACK;
        else if (c->state == TCP_FIN_WAIT_2) c->state = TCP_CLOSING;
    }
}

static void tcp_send_ack(struct tcp_conn* c, int can_sleep) {
    tcp_send_seg(c, 0x10, c->snd_una, c->rcv_nxt, NULL, 0, can_sleep);
}

// ---- public socket API ----

int tcp_open(int* id) {
    for (int i = 0; i < MAX_TCP_CONN; i++) {
        if (!conns[i].in_use) {
            struct tcp_conn* c = &conns[i];
            c->in_use = 1;
            c->released = 0;
            c->state = TCP_FREE;
            c->local_port = 49152u + (unsigned int)i;
            c->peer_ip = 0;
            c->peer_port = 0;
            c->sq_front = 0;
            c->sq_len = 0;
            c->rq_front = 0;
            c->rq_len = 0;
            c->tx_active = 0;
            c->fin_sent = 0;
            c->remote_fin = 0;
            c->errored = 0;
            tcp_rand = tcp_rand * 1103515245u + 12345u;
            c->iss = (tcp_rand ^ (unsigned int)(i + 1) * 0x9E3779B9u) & 0x7FFFFFFF;
            c->snd_una = c->iss;
            c->rcv_nxt = 0;
            *id = i;
            return 0;
        }
    }
    return -1;
}

int tcp_valid(int id) { return tcp_find(id) != NULL; }

int tcp_listen(int id, unsigned int port) {
    struct tcp_conn* c = tcp_find(id);
    if (!c) return -1;
    c->state = TCP_LISTEN;
    c->local_port = port;
    return 0;
}

static int connect_peer(int id, unsigned int ip, unsigned int port, int blocking) {
    struct tcp_conn* c = tcp_find(id);
    if (!c || c->state != TCP_FREE || c->errored) return -1;
    c->peer_ip = ip;
    c->peer_port = port;
    c->snd_una = c->iss;
    c->rcv_nxt = 0;
    int result = tcp_send_seg(c, 0x02, c->iss, 0, NULL, 0, blocking);
    if (result < 0) return result;
    c->state = TCP_SYN_SENT;
    tcp_start_tx(c, c->iss, 1);
    return 0;
}

int tcp_connect(int id, unsigned int ip, unsigned int port) {
    return connect_peer(id, ip, port, 1);
}

int tcp_try_connect(int id, unsigned int ip, unsigned int port) {
    return connect_peer(id, ip, port, 0);
}

int tcp_state(int id) {
    struct tcp_conn* c = tcp_find(id);
    return c ? c->state : TCP_FREE;
}

int tcp_send(int id, const void* data, int len) {
    struct tcp_conn* c = tcp_find(id);
    if (!c) return -1;
    if (c->state != TCP_ESTAB && c->state != TCP_CLOSE_WAIT) return -1;
    if (len < 0) return -1;
    if (q_push(c->sq, &c->sq_front, &c->sq_len, TCP_TX_SIZE,
               (const unsigned char*)data, (unsigned int)len) < 0) return -1;
    tcp_push(c, 0);
    return len;
}

int tcp_try_send(int id, const void* data, int len) {
    struct tcp_conn* c = tcp_find(id);
    if (!c || c->errored || c->fin_sent) return -1;
    if (c->state == TCP_SYN_SENT || c->state == TCP_SYN_RCVD) return FS_IO_WOULD_BLOCK;
    if (c->state != TCP_ESTAB && c->state != TCP_CLOSE_WAIT) return -1;
    unsigned int room = TCP_TX_SIZE - c->sq_len;
    if (!room) return FS_IO_WOULD_BLOCK;
    if ((unsigned int)len > room) len = room;
    return tcp_send(id, data, len);
}

int tcp_recv(int id, void* data, int len) {
    struct tcp_conn* c = tcp_find(id);
    if (!c) return -1;
    if (c->rq_len > 0) {
        unsigned int n = c->rq_len;
        if ((unsigned int)len < n) n = (unsigned int)len;
        q_read(c->rq, c->rq_front, TCP_RX_SIZE, 0, n, (unsigned char*)data);
        unsigned int previous_room = TCP_RX_SIZE - c->rq_len;
        q_drop(c->rq, &c->rq_front, &c->rq_len, TCP_RX_SIZE, n);
        if (previous_room < TCP_MSS && n > 0) tcp_send_ack(c, 0);
        return (int)n;
    }
    if (c->remote_fin || c->errored) return 0;   // EOF
    return -1;                                   // would block
}

int tcp_rd_ready(int id) {
    struct tcp_conn* c = tcp_find(id);
    if (!c) return 1;
    return c->rq_len > 0 || c->remote_fin || c->errored;
}

int tcp_close(int id) {
    struct tcp_conn* c = tcp_find(id);
    if (!c) return -1;
    switch (c->state) {
        case TCP_ESTAB:
        case TCP_CLOSE_WAIT:
            c->fin_sent = 1;
            tcp_push(c, 0);
            break;
        case TCP_FIN_WAIT_1:
        case TCP_FIN_WAIT_2:
            break;   // FIN already emitted; wait for ack / remote fin
        default:
            // LISTEN/SYN states: just drop it.
            c->state = TCP_FREE;
            c->errored = 1;
            if (c->released) c->in_use = 0;
            break;
    }
    wakeup_tasks_waiting_for_io(c);
    return 0;
}

void tcp_release(int id) {
    struct tcp_conn* c = tcp_find(id);
    if (!c) return;
    c->released = 1;
    c->release_tick = get_ticks();
    if (!c->fin_sent) tcp_close(id);
    if (c->state == TCP_FREE) c->in_use = 0;
}

int tcp_peer(int id, unsigned int* ip, unsigned int* port) {
    struct tcp_conn* c = tcp_find(id);
    if (!c) return -1;
    *ip = c->peer_ip;
    *port = c->peer_port;
    return 0;
}

void* tcp_sleep_obj(int id) {
    struct tcp_conn* c = tcp_find(id);
    return c ? (void*)c : NULL;
}

// ---- receive path (interrupt context; never sleeps) ----

static void tcp_free(struct tcp_conn* c) {
    if (!c->in_use) return;
    c->state = TCP_FREE;
    c->tx_active = 0;
    c->errored = 1;
    if (c->released) c->in_use = 0;
    wakeup_tasks_waiting_for_io(c);
}

void tcp_rx(unsigned int src_ip, const unsigned char* seg, unsigned int len) {
    if (len < 20) return;
    unsigned int dport = net_get16(seg + 2);
    unsigned int flags = seg[13] & 0x1F;
    unsigned int seg_seq = net_get32(seg + 4);
    unsigned int seg_ack = net_get32(seg + 8);
    unsigned int hdr = (seg[12] >> 4) * 4;
    if (hdr < 20 || hdr > len) return;
    unsigned int plen = len - hdr;
    const unsigned char* payload = seg + hdr;

    for (int i = 0; i < MAX_TCP_CONN; i++) {
        struct tcp_conn* c = &conns[i];
        if (!c->in_use || c->local_port != dport) continue;

        if (c->state == TCP_FREE) continue;
        if (c->state != TCP_LISTEN && (src_ip != c->peer_ip || net_get16(seg) != c->peer_port)) continue;
        if (flags & 0x04) {          // RST
            tcp_free(c);
            return;
        }

        if (c->state == TCP_LISTEN) {
            if (flags & 0x02) {      // SYN -> accept onto this conn
                c->peer_ip = src_ip;
                c->peer_port = net_get16(seg);
                c->irs = seg_seq;
                c->rcv_nxt = seg_seq + 1;
                c->state = TCP_SYN_RCVD;
                tcp_rand = tcp_rand * 69069u + 1u;
                c->iss = (tcp_rand ^ ((unsigned int)i << 20)) & 0x7FFFFFFF;
                c->snd_una = c->iss;
                if (tcp_send_seg(c, 0x12, c->iss, c->rcv_nxt, NULL, 0, 0) < 0) return;
                tcp_start_tx(c, c->iss, 1);
                return;
            }
            continue;
        }

        if (c->state == TCP_SYN_RCVD) {
            if ((flags & 0x10) && (seg_ack == c->iss + 1)) {
                c->snd_una = seg_ack;
                c->tx_active = 0;
                c->state = TCP_ESTAB;
                tcp_send_ack(c, 0);
            }
            continue;
        }

        if (c->state == TCP_SYN_SENT) {
            if ((flags & 0x02) && (seg_ack == c->iss + 1)) {
                c->irs = seg_seq;
                c->rcv_nxt = seg_seq + 1;
                c->snd_una = seg_ack;
                c->tx_active = 0;
                c->state = TCP_ESTAB;
                if (plen && seg_seq == c->rcv_nxt - 1) {
                    if (q_push(c->rq, &c->rq_front, &c->rq_len, TCP_RX_SIZE, payload, plen) == 0) {
                        c->rcv_nxt += plen;
                        wakeup_tasks_waiting_for_io(c);
                    }
                }
                tcp_send_ack(c, 0);
            }
            return;
        }

        // ESTAB / FIN_WAIT_1 / FIN_WAIT_2 / CLOSE_WAIT / LAST_ACK / CLOSING
        if (flags & 0x10) {          // ACK
            unsigned int advanced = seg_ack - c->snd_una;
            unsigned int outstanding = c->tx_active ? c->tx_len : 0;
            if (advanced > 0 && advanced <= outstanding) {
                unsigned int n = advanced;
                if (n > c->sq_len) n = c->sq_len;
                q_drop(c->sq, &c->sq_front, &c->sq_len, TCP_TX_SIZE, n);
                c->snd_una = seg_ack;
                c->tx_seq = seg_ack;
                c->tx_len -= advanced;
                if (!c->tx_len) c->tx_active = 0;
                c->tx_retries = 0;
            }
            if (c->fin_sent == 2 && c->tx_active == 0) {
                c->fin_sent = 3;
                if (c->state == TCP_FIN_WAIT_1) c->state = TCP_FIN_WAIT_2;
                else if (c->state == TCP_LAST_ACK) { tcp_free(c); return; }
                else if (c->state == TCP_CLOSING) { tcp_free(c); return; }
            }
        }

        if (plen > 0) {
            unsigned int overlap = c->rcv_nxt - seg_seq;
            if (overlap < plen) {
                unsigned int count = plen - overlap;
                unsigned int room = TCP_RX_SIZE - c->rq_len;
                if (count > room) count = room;
                q_push(c->rq, &c->rq_front, &c->rq_len, TCP_RX_SIZE, payload + overlap, count);
                c->rcv_nxt += count;
                if (count) wakeup_tasks_waiting_for_io(c);
            }
            tcp_send_ack(c, 0);
        }

        if ((flags & 0x01) && seg_seq + plen == c->rcv_nxt) {   // FIN
            c->rcv_nxt += 1;
            c->remote_fin = 1;
            tcp_send_ack(c, 0);
            if (c->state == TCP_ESTAB) c->state = TCP_CLOSE_WAIT;
            else if (c->state == TCP_FIN_WAIT_1 || c->state == TCP_FIN_WAIT_2) {
                tcp_free(c);
                return;
            }
            wakeup_tasks_waiting_for_io(c);
        }

        if (!c->tx_active && c->sq_len > 0) {
            tcp_push(c, 0);   // interrupt context: never sleep
        }
        return;
    }
}

// ---- periodic retransmission (interrupt context; nosleep) ----
void tcp_tick(unsigned int now) {
    for (int i = 0; i < MAX_TCP_CONN; i++) {
        struct tcp_conn* c = &conns[i];
        if (c->in_use && c->released && now - c->release_tick >= 10 * TCP_RTO_TICKS) tcp_free(c);
        if (c->in_use && !c->tx_active && (c->sq_len || c->fin_sent == 1)) tcp_push(c, 0);
        if (!c->in_use || !c->tx_active) continue;
        if (now - c->tx_sent_tick < TCP_RTO_TICKS) continue;
        if (c->tx_retries >= 4) {
            c->errored = 1;
            tcp_free(c);
            continue;
        }
        unsigned int flags = 0x10;
        if (c->state == TCP_SYN_SENT) flags = 0x02;
        else if (c->state == TCP_SYN_RCVD) flags = 0x12;
        else if (c->fin_sent == 2) flags = 0x11;
        else flags = 0x18;
        unsigned char tmp[TCP_MSS];
        unsigned char* payload = NULL;
        unsigned int plen = 0;
        if (c->state == TCP_ESTAB || c->state == TCP_FIN_WAIT_1 ||
            c->state == TCP_FIN_WAIT_2 || c->state == TCP_LAST_ACK ||
            c->state == TCP_CLOSING) {
            unsigned long off = (unsigned long)c->tx_seq - (unsigned long)c->snd_una;
            if (flags == 0x18 && off < (unsigned long)c->sq_len) {
                q_read(c->sq, c->sq_front, TCP_TX_SIZE, (unsigned int)off, c->tx_len, tmp);
                payload = tmp;
                plen = c->tx_len;
            } else if (c->fin_sent == 2) {
                plen = 0;
            } else {
                continue;   // data disappeared; skip (will be resent on demand)
            }
        }
        if (tcp_send_seg(c, flags, c->tx_seq, c->rcv_nxt, payload, plen, 0) < 0) continue;
        c->tx_sent_tick = now;
        c->tx_retries++;
    }
}