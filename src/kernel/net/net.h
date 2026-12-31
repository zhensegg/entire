#ifndef NET_H
#define NET_H

#include "../stddef.h"

// Network stack for Entire (IPv4 over Ethernet on the Intel e1000).
// IP addresses are stored in host byte order (e.g. 10.0.2.15 = 0x0A00020F);
// port numbers likewise. Wire conversions happen in the framing code.

#define NET_IP_GW    0x0A000202u   // 10.0.2.2
#define NET_IP_SELF  0x0A00020Fu   // 10.0.2.15
#define NET_MASK     0xFFFFFF00u   // 255.255.255.0

#define ARP_TABLE_SIZE 16
#define ARP_CACHE_TTL 30           // seconds

#define TCP_RX_SIZE 8192

#define ETH_P_ARP 0x0806
#define ETH_P_IP  0x0800

#define IP_PROTO_ICMP 1
#define IP_PROTO_TCP  6
#define IP_PROTO_UDP  17

struct arp_entry {
    unsigned int ip;               // host byte order
    unsigned char mac[6];
    unsigned int last_seen;        // ticks
    int valid;
};

extern unsigned char net_mac[6];
extern unsigned int net_ip;
extern unsigned int net_gw;
extern unsigned int net_mask;

// ---- core ----
int  net_init(int dynamic);
void net_reconfigure(unsigned ip, unsigned mask, unsigned gateway);
void tcp_reconfigure(void);
void udp_reconfigure(void);
int net_dhcp_send(unsigned dst, const void* udp, unsigned len);
void net_arp_request(unsigned ip);
void net_update(void);             // idle-loop poll: NIC + periodic ticks
int  net_queue_rx(const unsigned char* data, unsigned int len); // from e1000
unsigned short net_checksum(const void* data, unsigned int len);
unsigned short net_wsum(const void* data, unsigned int len);

// Blocking IP send (may sleep resolving ARP). Returns bytes sent or -1.
int net_ip_send(unsigned int dst_ip, unsigned char proto, const void* payload, unsigned int len);
// Non-blocking IP send (used from interrupt context): only sends if the MAC
// is already cached; returns -2 if ARP resolution would be required.
int net_ip_send_nosleep(unsigned int dst_ip, unsigned char proto, const void* payload, unsigned int len);

// Reading helpers for drivers: host-order 16/32 bit from big-endian wire data.
static inline unsigned short net_get16(const unsigned char* p) {
    return (unsigned short)((p[0] << 8) | p[1]);
}
static inline unsigned int net_get32(const unsigned char* p) {
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}
static inline void net_put16(unsigned char* p, unsigned short v) {
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)(v & 0xFF);
}
static inline void net_put32(unsigned char* p, unsigned int v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)((v >> 16) & 0xFF);
    p[2] = (unsigned char)((v >> 8) & 0xFF);
    p[3] = (unsigned char)(v & 0xFF);
}

void net_ip_str(unsigned int ip, char* out);
void net_dump_arp(char* out, int n);

// -------- UDP sockets -----------------------------------------------------
int udp_flow(unsigned local, unsigned ip, unsigned remote);
int  udp_open(int* id, unsigned int local_port);       // 0 -> ephemeral
int  udp_announce(int id, unsigned int port);
int  udp_connect(int id, unsigned int ip, unsigned int port);
int udp_try_send(int id, const void* data, int len);
int  udp_send(int id, const void* data, int len);
int  udp_recv(int id, void* data, int len);            // -1 if nothing queued
int  udp_close(int id);
unsigned int udp_local_port(int id);
void udp_release(int id);
int  udp_next_id(int start);

// -------- TCP sockets -----------------------------------------------------
enum {
    TCP_FREE = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTAB,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_LAST_ACK,
    TCP_CLOSING
};

// Shared by the clone, control and data files of a /net socket.
struct socket_binding {
    struct service_quota* quota;
    int refs;
    int closed;
    int tcp;
    int id;
};

struct socket_binding* udp_binding(int id);
struct socket_binding* tcp_binding(int id);
int tcp_next_id(int start);
int  tcp_open(int* id);
int  tcp_listen(int id, unsigned int port);
int tcp_listen_queue(int id, unsigned port, unsigned backlog);
int tcp_accept(int id);
int tcp_try_connect(int id, unsigned int ip, unsigned int port);
int  tcp_connect(int id, unsigned int ip, unsigned int port);
int  tcp_state(int id);
int tcp_try_send(int id, const void* data, int len);
int  tcp_send(int id, const void* data, int len);
int  tcp_recv(int id, void* data, int len);            // n>0 data, 0 EOF, -1 empty
int  tcp_close(int id);
void tcp_release(int id);
int  tcp_peer(int id, unsigned int* ip, unsigned int* port);
int  tcp_rd_ready(int id);          // 1 if a read would not block / EOF reached
void* tcp_sleep_obj(int id);        // stable address used for sleep_on_io/wake

// -------- ICMP ------------------------------------------------------------
// Keep a probe at a stable address until completion or cancellation.
// The caller holds the scheduler lock for start, poll and cancel.
struct icmp_probe {
    struct icmp_probe* next;
    uint64_t deadline, retry;
    unsigned ip, token, ttl;
    int sent;
};

void icmp_start(struct icmp_probe* probe, unsigned ip, unsigned timeout_ms);
int icmp_poll(struct icmp_probe* probe); // positive TTL, zero pending, -1 no reply
void icmp_cancel(struct icmp_probe* probe);
int icmp_ping(unsigned int ip, unsigned int timeout_ms); // native blocking call

#endif