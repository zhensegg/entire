#include "net.h"
#include "../kernel.h"
#include "../task.h"
#include "../../drivers/pit/pit.h"
#include "../../lib/lib.h"

#define TCP_MSS 1460u
#define TCP_DEFAULT_PEER_MSS 536u
#define TCP_RTO_INITIAL PIT_TICKS_PER_SECOND
#define TCP_RTO_MIN (PIT_TICKS_PER_SECOND / 5)
#define TCP_RTO_MAX (4 * PIT_TICKS_PER_SECOND)
#define TCP_RELEASE_TIMEOUT (30 * PIT_TICKS_PER_SECOND)

struct tcp_conn {
    int in_use;
    int released;
    unsigned int release_tick;
    int state;
    unsigned int local_port;
    unsigned int peer_ip;
    unsigned int peer_port;
    unsigned int iss;
    unsigned int snd_una;     // first unacknowledged byte
    unsigned int snd_nxt;     // one past the highest sequence number sent
    unsigned int tx_cursor;   // may rewind on retransmission
    unsigned int snd_wnd;
    unsigned int wnd_seq;
    unsigned int wnd_ack;
    unsigned int mss;
    unsigned int cwnd;
    unsigned int ssthresh;
    unsigned int cwnd_acked;
    unsigned int rcv_nxt;

    // send queue: unsent + unacked bytes; byte seq S lives at queue offset S - snd_una
    unsigned char sq[TCP_TX_SIZE];
    unsigned int sq_front;
    unsigned int sq_len;

    unsigned int tx_sent_tick;
    unsigned int tx_retries;
    unsigned int rto;
    unsigned int srtt;        // 8 times the smoothed RTT, in ticks
    unsigned int rttvar;      // 4 times the smoothed RTT variation
    unsigned int rtt_end;
    unsigned int rtt_start;
    int rtt_pending;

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
    if (plen > TCP_MSS) return -1;
    unsigned char seg[20 + TCP_MSS];
    unsigned int header_len = (flags & 0x02) ? 24 : 20;
    net_put16(seg + 0, (unsigned short)c->local_port);
    net_put16(seg + 2, (unsigned short)c->peer_port);
    net_put32(seg + 4, seq);
    net_put32(seg + 8, ack);
    seg[12] = (unsigned char)((header_len / 4) << 4);
    seg[13] = (unsigned char)flags;
    net_put16(seg + 14, TCP_RX_SIZE - c->rq_len);
    net_put16(seg + 16, 0);            // checksum placeholder
    net_put16(seg + 18, 0);            // urgent
    if (header_len == 24) {
        seg[20] = 2;  // Maximum Segment Size option
        seg[21] = 4;
        net_put16(seg + 22, TCP_MSS);
    }
    if (plen) memcpy(seg + header_len, payload, plen);

    unsigned int seglen = header_len + plen;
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

static unsigned int minimum(unsigned int a, unsigned int b) {
    return a < b ? a : b;
}

static int seq_before(unsigned int a, unsigned int b) {
    return (int)(a - b) < 0;
}

static void tcp_record_tx(struct tcp_conn* c, unsigned int end) {
    if (c->snd_nxt == c->snd_una) {
        c->tx_sent_tick = get_ticks();
        c->rtt_start = c->tx_sent_tick;
        c->rtt_end = end;
        c->rtt_pending = 1;
    }
    c->tx_cursor = end;
    if (seq_before(c->snd_nxt, end)) c->snd_nxt = end;
}

static void tcp_sample_rtt(struct tcp_conn* c, unsigned int now) {
    unsigned int sample = now - c->rtt_start;
    if (!sample) sample = 1;
    if (!c->srtt) {
        c->srtt = sample * 8;
        c->rttvar = sample * 2;
    } else {
        int error = (int)sample - (int)(c->srtt / 8);
        c->srtt += error;
        if (error < 0) error = -error;
        c->rttvar = c->rttvar - c->rttvar / 4 + error;
    }
    unsigned int rto = c->srtt / 8 + c->rttvar;
    c->rto = minimum(TCP_RTO_MAX, rto < TCP_RTO_MIN ? TCP_RTO_MIN : rto);
    c->rtt_pending = 0;
}

static void tcp_init_window(struct tcp_conn* c, const unsigned char* seg, unsigned int hdr) {
    c->mss = TCP_DEFAULT_PEER_MSS;
    for (unsigned int offset = 20; offset < hdr;) {
        unsigned int option = seg[offset++];
        if (!option) break;
        if (option == 1) continue;
        if (offset >= hdr || seg[offset] < 2 || seg[offset] - 1u > hdr - offset) break;
        if (option == 2 && seg[offset] == 4) {
            unsigned int offered = net_get16(seg + offset + 1);
            if (offered) c->mss = minimum(TCP_MSS, offered);
            break;
        }
        offset += seg[offset] - 1;
    }
    c->snd_wnd = net_get16(seg + 14);
    c->wnd_seq = net_get32(seg + 4);
    c->wnd_ack = c->snd_una;
    c->cwnd = minimum(TCP_TX_SIZE, 4 * c->mss);
    c->ssthresh = TCP_TX_SIZE;
    c->cwnd_acked = 0;
}

static int tcp_can_send_data(const struct tcp_conn* c) {
    return c->state == TCP_ESTAB || c->state == TCP_CLOSE_WAIT;
}

static int tcp_send_data(struct tcp_conn* c, unsigned int offset, unsigned int n) {
    unsigned char tmp[TCP_MSS];
    q_read(c->sq, c->sq_front, TCP_TX_SIZE, offset, n, tmp);
    return tcp_send_seg(c, 0x18, c->snd_una + offset, c->rcv_nxt, tmp, n, 0);
}

// Fill the smaller of the advertised window and the congestion window.
static void tcp_push(struct tcp_conn* c) {
    if (!c->in_use || !tcp_can_send_data(c)) return;
    unsigned int limit = minimum(c->sq_len, minimum(c->snd_wnd, c->cwnd));
    unsigned int offset = c->tx_cursor - c->snd_una;
    while (offset < limit) {
        unsigned int n = minimum(c->mss, limit - offset);
        if (tcp_send_data(c, offset, n) < 0) return;
        offset += n;
        tcp_record_tx(c, c->snd_una + offset);
    }
    if (!c->sq_len && c->fin_sent == 1) {
        if (tcp_send_seg(c, 0x11, c->snd_nxt, c->rcv_nxt, NULL, 0, 0) < 0) return;
        tcp_record_tx(c, c->snd_nxt + 1);
        c->fin_sent = 2;
        c->state = c->state == TCP_ESTAB ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
    }
}

static void tcp_send_ack(struct tcp_conn* c) {
    tcp_send_seg(c, 0x10, c->snd_nxt, c->rcv_nxt, NULL, 0, 0);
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
            c->tx_retries = 0;
            c->tx_sent_tick = get_ticks();
            c->rto = TCP_RTO_INITIAL;
            c->srtt = c->rttvar = 0;
            c->rtt_pending = 0;
            c->fin_sent = 0;
            c->remote_fin = 0;
            c->errored = 0;
            tcp_rand = tcp_rand * 1103515245u + 12345u;
            c->iss = (tcp_rand ^ (unsigned int)(i + 1) * 0x9E3779B9u) & 0x7FFFFFFF;
            c->snd_una = c->snd_nxt = c->tx_cursor = c->iss;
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
    c->snd_una = c->snd_nxt = c->tx_cursor = c->iss;
    c->rcv_nxt = 0;
    int result = tcp_send_seg(c, 0x02, c->iss, 0, NULL, 0, blocking);
    if (result < 0) return result;
    c->state = TCP_SYN_SENT;
    tcp_record_tx(c, c->iss + 1);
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
    if (!c || !tcp_can_send_data(c) || c->fin_sent || len < 0) return -1;
    if (q_push(c->sq, &c->sq_front, &c->sq_len, TCP_TX_SIZE,
               (const unsigned char*)data, (unsigned int)len) < 0) return -1;
    tcp_push(c);
    return len;
}

int tcp_try_send(int id, const void* data, int len) {
    struct tcp_conn* c = tcp_find(id);
    if (!c || c->errored || c->fin_sent || len < 0) return -1;
    if (c->state == TCP_SYN_SENT || c->state == TCP_SYN_RCVD) return FS_IO_WOULD_BLOCK;
    if (c->state != TCP_ESTAB && c->state != TCP_CLOSE_WAIT) return -1;
    unsigned int room = TCP_TX_SIZE - c->sq_len;
    if (!room) return FS_IO_WOULD_BLOCK;
    if ((unsigned int)len > room) len = room;
    return tcp_send(id, data, len);
}

int tcp_recv(int id, void* data, int len) {
    struct tcp_conn* c = tcp_find(id);
    if (!c || len < 0) return -1;
    if (c->rq_len > 0) {
        unsigned int n = c->rq_len;
        if ((unsigned int)len < n) n = (unsigned int)len;
        q_read(c->rq, c->rq_front, TCP_RX_SIZE, 0, n, (unsigned char*)data);
        unsigned int previous_room = TCP_RX_SIZE - c->rq_len;
        q_drop(c->rq, &c->rq_front, &c->rq_len, TCP_RX_SIZE, n);
        if (previous_room < TCP_MSS && n > 0) tcp_send_ack(c);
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
            tcp_push(c);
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
    c->errored = 1;
    if (c->released) c->in_use = 0;
    wakeup_tasks_waiting_for_io(c);
}

static int tcp_acknowledge(struct tcp_conn* c, unsigned int seq, unsigned int ack,
                           unsigned int window) {
    unsigned int advanced = ack - c->snd_una;
    if (advanced > c->snd_nxt - c->snd_una) return 0;
    if (seq_before(c->wnd_seq, seq) ||
        (c->wnd_seq == seq && !seq_before(ack, c->wnd_ack))) {
        if (!c->snd_wnd && window && !advanced && c->snd_una != c->snd_nxt) {
            // The peer may have rejected our probe while its window was closed.
            c->tx_cursor = c->snd_una;
            c->tx_sent_tick = get_ticks();
            c->tx_retries = 0;
            c->rtt_pending = 0;
        }
        c->snd_wnd = window;
        c->wnd_seq = seq;
        c->wnd_ack = ack;
    }
    if (!advanced) return 0;

    unsigned int now = get_ticks();
    if (c->rtt_pending && !seq_before(ack, c->rtt_end)) tcp_sample_rtt(c, now);
    c->tx_sent_tick = now;
    c->tx_retries = 0;
    if (seq_before(c->tx_cursor, ack)) c->tx_cursor = ack;
    c->snd_una = ack;

    unsigned int bytes = minimum(advanced, c->sq_len);
    q_drop(c->sq, &c->sq_front, &c->sq_len, TCP_TX_SIZE, bytes);
    if (c->cwnd < c->ssthresh) {
        c->cwnd = minimum(TCP_TX_SIZE, c->cwnd + minimum(bytes, c->mss));
    } else if (c->cwnd < TCP_TX_SIZE) {
        c->cwnd_acked += bytes;
        if (c->cwnd_acked >= c->cwnd) {
            c->cwnd_acked -= c->cwnd;
            c->cwnd = minimum(TCP_TX_SIZE, c->cwnd + c->mss);
        }
    }

    return c->fin_sent == 2 && ack == c->snd_nxt;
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
                c->rcv_nxt = seg_seq + 1;
                c->state = TCP_SYN_RCVD;
                tcp_rand = tcp_rand * 69069u + 1u;
                c->iss = (tcp_rand ^ ((unsigned int)i << 20)) & 0x7FFFFFFF;
                c->snd_una = c->snd_nxt = c->tx_cursor = c->iss;
                tcp_init_window(c, seg, hdr);
                tcp_send_seg(c, 0x12, c->iss, c->rcv_nxt, NULL, 0, 0);
                tcp_record_tx(c, c->iss + 1);
                return;
            }
            continue;
        }

        if (c->state == TCP_SYN_RCVD) {
            if (!(flags & 0x10) || seg_ack != c->iss + 1 || seg_seq != c->rcv_nxt) return;
            tcp_acknowledge(c, seg_seq, seg_ack, net_get16(seg + 14));
            c->state = TCP_ESTAB;
        } else if (c->state == TCP_SYN_SENT) {
            if ((flags & 0x12) == 0x12 && seg_ack == c->iss + 1) {
                c->rcv_nxt = seg_seq + 1;
                tcp_init_window(c, seg, hdr);
                tcp_acknowledge(c, seg_seq, seg_ack, net_get16(seg + 14));
                c->state = TCP_ESTAB;
                if (plen && q_push(c->rq, &c->rq_front, &c->rq_len,
                                   TCP_RX_SIZE, payload, plen) == 0) {
                    c->rcv_nxt += plen;
                    wakeup_tasks_waiting_for_io(c);
                }
                tcp_send_ack(c);
            }
            return;
        } else if (!(flags & 0x10) || (flags & 0x02) ||
                   seq_before(c->snd_nxt, seg_ack)) {
            tcp_send_ack(c);
            return;
        } else if (tcp_acknowledge(c, seg_seq, seg_ack, net_get16(seg + 14))) {
            c->fin_sent = 3;
            if (c->state == TCP_FIN_WAIT_1) c->state = TCP_FIN_WAIT_2;
            else if (c->state == TCP_LAST_ACK || c->state == TCP_CLOSING) {
                tcp_free(c);
                return;
            }
        }

        if (plen > 0 && !c->remote_fin) {
            unsigned int overlap = c->rcv_nxt - seg_seq;
            if (overlap < plen) {
                unsigned int count = plen - overlap;
                unsigned int room = TCP_RX_SIZE - c->rq_len;
                if (count > room) count = room;
                q_push(c->rq, &c->rq_front, &c->rq_len, TCP_RX_SIZE, payload + overlap, count);
                c->rcv_nxt += count;
                if (count) wakeup_tasks_waiting_for_io(c);
            }
            tcp_send_ack(c);
        }

        if ((flags & 0x01) && !c->remote_fin && seg_seq + plen == c->rcv_nxt) {   // FIN
            c->rcv_nxt += 1;
            c->remote_fin = 1;
            tcp_send_ack(c);
            if (c->state == TCP_ESTAB) c->state = TCP_CLOSE_WAIT;
            else if (c->state == TCP_FIN_WAIT_1) c->state = TCP_CLOSING;
            else if (c->state == TCP_FIN_WAIT_2) {
                tcp_free(c);
                return;
            }
            wakeup_tasks_waiting_for_io(c);
        } else if (flags & 0x01) {
            tcp_send_ack(c);
        }

        tcp_push(c);
        return;
    }
}

// Runs with interrupts disabled. Retransmit from the oldest unacknowledged
// byte, keeping snd_nxt as the upper bound for cumulative ACKs.
void tcp_tick(unsigned int now) {
    for (int i = 0; i < MAX_TCP_CONN; i++) {
        struct tcp_conn* c = &conns[i];
        if (!c->in_use) continue;
        if (c->released && now - c->release_tick >= TCP_RELEASE_TIMEOUT) {
            tcp_free(c);
            continue;
        }
        if (c->state == TCP_FREE) continue;
        if (c->snd_una == c->snd_nxt) {
            tcp_push(c);
            if (c->snd_una == c->snd_nxt && c->sq_len && !c->snd_wnd &&
                now - c->tx_sent_tick >= c->rto && tcp_send_data(c, 0, 1) >= 0) {
                tcp_record_tx(c, c->snd_una + 1);
                c->rtt_pending = 0;
            }
            continue;
        }
        if (now - c->tx_sent_tick < c->rto) {
            tcp_push(c);
            continue;
        }
        // A live peer may advertise a closed window indefinitely. Keep
        // probing its window while the application still holds the socket.
        int persist = !c->snd_wnd && (c->sq_len || c->fin_sent == 2);
        if (!persist && c->tx_retries >= 4) {
            tcp_free(c);
            continue;
        }

        int result;
        if (c->state == TCP_SYN_SENT)
            result = tcp_send_seg(c, 0x02, c->snd_una, 0, NULL, 0, 0);
        else if (c->state == TCP_SYN_RCVD)
            result = tcp_send_seg(c, 0x12, c->snd_una, c->rcv_nxt, NULL, 0, 0);
        else if (c->fin_sent == 2)
            result = tcp_send_seg(c, 0x11, c->snd_una, c->rcv_nxt, NULL, 0, 0);
        else if (c->sq_len) {
            unsigned int limit = persist ? 1 : minimum(c->mss, c->snd_wnd);
            unsigned int n = minimum(limit, c->snd_nxt - c->snd_una);
            result = tcp_send_data(c, 0, n);
            if (result >= 0) {
                unsigned int half_flight = (c->snd_nxt - c->snd_una) / 2;
                c->ssthresh = half_flight > 2 * c->mss ? half_flight : 2 * c->mss;
                c->cwnd = c->mss;
                c->cwnd_acked = 0;
                c->tx_cursor = c->snd_una + n;
            }
        } else continue;
        if (result < 0) continue;

        c->tx_sent_tick = now;
        c->rtt_pending = 0;  // Karn: do not time retransmitted data.
        c->rto = minimum(TCP_RTO_MAX, c->rto * 2);
        if (!persist) c->tx_retries++;
    }
}
