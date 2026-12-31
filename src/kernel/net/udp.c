#include "net.h"
#include "firewall.h"
#include "../../drivers/pit/pit.h"
#include "../kernel.h"
#include "../task.h"
#include "../../lib/lib.h"

#define UDP_MAX_PORT 65535u
#define UDP_EPHEMERAL_FIRST 32768u
#define UDP_EPHEMERAL_LAST 60000u
#define UDP_RX_SOCKET_PAGES 64u
#define UDP_RX_TOTAL_PAGES 1024u

struct udp_rx_page {
    struct udp_rx_page* next;
    unsigned int used;
    unsigned char data[PAGE_SIZE - sizeof(void*) - sizeof(unsigned int)];
};

struct udp_conn {
    struct socket_binding binding;
    int connected;
    uint64_t reply_until;
    unsigned int local_port;
    unsigned int peer_ip;
    unsigned int peer_port;
    struct udp_rx_page* rx_first;
    struct udp_rx_page* rx_last;
    unsigned int rx_offset;
    unsigned int rx_pages;
};

// Netfs calls and NIC polling serialize access with interrupts disabled.
// Slots can move on growth. The connection and its netfs binding stay put.
static struct udp_conn** conns;
static int capacity;
static int first_free;
static int end_id;
static unsigned int rx_pages_total;

struct udp_port_group {
    struct udp_conn* slots[256];
    unsigned int used;
};
static struct udp_port_group* ports[256];
static unsigned int next_port = UDP_EPHEMERAL_FIRST;

static struct udp_conn* udp_find(int id) {
    return id >= 0 && id < end_id ? conns[id] : NULL;
}

struct socket_binding* udp_binding(int id) {
    struct udp_conn* c = udp_find(id);
    return c ? &c->binding : NULL;
}

int udp_next_id(int start) {
    for (int i = start; i >= 0 && i < end_id; i++)
        if (conns[i] && !conns[i]->binding.closed) return i;
    return -1;
}

static struct udp_conn* port_owner(unsigned int port) {
    struct udp_port_group* group = ports[port >> 8];
    return group ? group->slots[port & 255] : NULL;
}

static unsigned int alloc_port(void) {
    unsigned int start = next_port;
    do {
        unsigned int port = next_port++;
        if (next_port > UDP_EPHEMERAL_LAST) next_port = UDP_EPHEMERAL_FIRST;
        if (!port_owner(port)) return port;
    } while (next_port != start);
    return 0;
}

static void unbind_port(struct udp_conn* c) {
    unsigned int port = c->local_port;
    if (!port) return;
    struct udp_port_group* group = ports[port >> 8];
    group->slots[port & 255] = NULL;
    if (!--group->used) {
        ports[port >> 8] = NULL;
        kfree(group);
    }
    c->local_port = 0;
}

static int bind_port(struct udp_conn* c, unsigned int port) {
    if (!port || port == 68 || port > UDP_MAX_PORT) return -1;
    if (port == c->local_port) return 0;
    if (port_owner(port)) return -1;

    struct udp_port_group* group = ports[port >> 8];
    if (!group) {
        group = kmalloc(sizeof(*group));
        if (!group) return -1;
        memset(group, 0, sizeof(*group));
        ports[port >> 8] = group;
    }
    // Reserve the new port before releasing the old one.
    group->slots[port & 255] = c;
    group->used++;
    unbind_port(c);
    c->local_port = port;
    c->reply_until = 0;
    return 0;
}

static void release_rx_page(struct udp_conn* c) {
    struct udp_rx_page* page = c->rx_first;
    c->rx_first = page->next;
    if (!c->rx_first) c->rx_last = NULL;
    c->rx_offset = 0;
    c->rx_pages--;
    rx_pages_total--;
    pmm_free_page(page);
}

// Pack whole datagrams into each page. Allocate only when a record will
// not fit in the tail. Drop the new datagram if growth is unavailable.
static void enqueue(struct udp_conn* c, const unsigned char* data, unsigned int len) {
    struct udp_rx_page* page = c->rx_last;
    unsigned int record_size = len + 2;
    if (record_size > sizeof(page->data)) return;
    if (!page || record_size > sizeof(page->data) - page->used) {
        // Limit unread network data to 4 MiB or 1/16 of RAM, whichever is smaller.
        if (c->rx_pages >= UDP_RX_SOCKET_PAGES || rx_pages_total >= UDP_RX_TOTAL_PAGES ||
            rx_pages_total >= memory_get_total() / (16 * PAGE_SIZE)) return;
        page = pmm_alloc_owned(1, c->binding.quota);
        if (!page) return;
        if (c->rx_last) c->rx_last->next = page;
        else c->rx_first = page;
        c->rx_last = page;
        c->rx_pages++;
        rx_pages_total++;
    }
    unsigned char* record = page->data + page->used;
    net_put16(record, (unsigned short)len);
    memcpy(record + 2, data, len);
    page->used += record_size;
}

int udp_open(int* id, unsigned int local_port) {
    // Every live socket initially needs a distinct nonzero local port.
    if (first_free == capacity) {
        if (capacity > (int)UDP_MAX_PORT) return -1;
        int count = capacity ? capacity * 2 : 16;
        struct udp_conn** slots = kmalloc(count * sizeof(*slots));
        if (!slots) return -1;
        if (capacity) memcpy(slots, conns, capacity * sizeof(*slots));
        memset(slots + capacity, 0, (count - capacity) * sizeof(*slots));
        kfree(conns);
        conns = slots;
        capacity = count;
    }
    struct udp_conn* c = kmalloc_owned(sizeof(*c), current_task->quota);
    if (!c) return -1;
    *c = (struct udp_conn){ .binding.id = first_free, .binding.quota = current_task->quota };
    if (bind_port(c, local_port ? local_port : alloc_port()) < 0) {
        kfree(c);
        return -1;
    }

    *id = first_free;
    conns[first_free] = c;
    if (first_free == end_id) end_id++;
    while (first_free < end_id && conns[first_free]) first_free++;
    return 0;
}

unsigned int udp_local_port(int id) {
    struct udp_conn* c = udp_find(id);
    return c ? c->local_port : 0;
}

int udp_connect(int id, unsigned int ip, unsigned int port) {
    struct udp_conn* c = udp_find(id);
    if (!c || c->binding.closed || !port || port > UDP_MAX_PORT) return -1;
    while (c->rx_first) release_rx_page(c);
    c->reply_until = 0;
    c->peer_ip = ip;
    c->peer_port = port;
    c->connected = 1;
    return 0;
}

int udp_close(int id) {
    struct udp_conn* c = udp_find(id);
    if (!c) return -1;
    c->binding.closed = 1;
    unbind_port(c);
    while (c->rx_first) release_rx_page(c);
    return 0;
}

void udp_reconfigure(void) {
    for (int i = 0; i < end_id; i++) {
        struct udp_conn* c = conns[i];
        if (!c) continue;
        c->reply_until = 0;
        while (c->rx_first) release_rx_page(c);
    }
}

void udp_release(int id) {
    struct udp_conn* c = udp_find(id);
    if (!c) return;
    udp_close(id);
    conns[id] = NULL;
    if (id < first_free) first_free = id;
    while (end_id && !conns[end_id - 1]) end_id--;
    kfree(c);
}

int udp_announce(int id, unsigned int port) {
    struct udp_conn* c = udp_find(id);
    return c && !c->binding.closed ? bind_port(c, port) : -1;
}

static int send_datagram(int id, const void* data, int len, int blocking) {
    struct udp_conn* c = udp_find(id);
    if (!c) return -1;
    if (c->binding.closed || !c->connected) return -1;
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
    net_put16(seg + 6, s == 65535 ? 65535 : (unsigned short)~s);

    int result = blocking ? net_ip_send(c->peer_ip, IP_PROTO_UDP, seg, 8 + len)
                          : net_ip_send_nosleep(c->peer_ip, IP_PROTO_UDP, seg, 8 + len);
    if (result >= 0 && c->local_port == net_get16(seg) && c->peer_port == net_get16(seg + 2) &&
        c->peer_ip == net_get32(pseudo + 4))
        c->reply_until = get_ticks64() + 30u * PIT_TICKS_PER_SECOND;
    return result == FW_DENIED ? -1 : result < 0 ? result : len;
}

int udp_try_send(int id, const void* data, int len) {
    return send_datagram(id, data, len, 0);
}

int udp_send(int id, const void* data, int len) {
    return send_datagram(id, data, len, 1);
}

int udp_recv(int id, void* data, int len) {
    struct udp_conn* c = udp_find(id);
    if (!c || !c->rx_first) return -1;
    struct udp_rx_page* page = c->rx_first;
    const unsigned char* record = page->data + c->rx_offset;
    int payload_len = net_get16(record);
    int n = len < payload_len ? len : payload_len;
    if (n > 0) memcpy(data, record + 2, n);

    // A short read consumes the entire datagram, including its unread tail.
    c->rx_offset += 2 + payload_len;
    if (c->rx_offset == page->used) release_rx_page(c);
    return n > 0 ? n : 0;
}

// Only successful sends open a short reply window, bound to this socket.
int udp_flow(unsigned local, unsigned ip, unsigned remote) {
    struct udp_conn* c = port_owner(local);
    return c && c->connected && c->peer_ip == ip && c->peer_port == remote &&
           get_ticks64() < c->reply_until;
}

void udp_rx(unsigned int src_ip, const unsigned char* seg, unsigned int len) {
    if (len < 8) return;
    unsigned int srcport = net_get16(seg);
    unsigned int dstport = net_get16(seg + 2);
    unsigned int udplen = net_get16(seg + 4);
    if (udplen < 8 || udplen > len) return;

    struct udp_conn* c = port_owner(dstport);
    if (!c || (c->connected && (c->peer_ip != src_ip || c->peer_port != srcport))) return;
    enqueue(c, seg + 8, udplen - 8);
}
