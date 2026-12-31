#include "../fs.h"
#include "kernel/net/dhcp.h"
#include "../../memory/memory.h"
#include "../../kernel/net/net.h"
#include "../../kernel/kernel.h"
#include "../../kernel/task.h"
#include "../../lib/lib.h"

// The /net filesystem: Plan-9-style network configuration and sockets.
// Paths:
//   eth0/status   read:  interface configuration
//   arp           read:  ARP cache table
//   tcp/ctl       open:  allocate a new TCP connection id (read it back)
//   tcp/N/ctl     write: announce PORT | listen PORT BACKLOG | connect A.B.C.D PORT | close
//                 read:  connection status line
//   tcp/N/data    read/write: stream I/O (reads block until data/EOF)
//   udp/ctl, udp/N/ctl, udp/N/data   (analogous, datagram I/O)
//   icmp/ctl      write: ping A.B.C.D   read: last ping result

static int netfs_enabled = 0;

static const char* tcp_state_name(int s) {
    switch (s) {
        case TCP_FREE: return "FREE";
        case TCP_LISTEN: return "LISTEN";
        case TCP_SYN_SENT: return "SYN-SENT";
        case TCP_SYN_RCVD: return "SYN-RCVD";
        case TCP_ESTAB: return "ESTAB";
        case TCP_FIN_WAIT_1: return "FIN-WAIT-1";
        case TCP_FIN_WAIT_2: return "FIN-WAIT-2";
        case TCP_CLOSE_WAIT: return "CLOSE-WAIT";
        case TCP_LAST_ACK: return "LAST-ACK";
        case TCP_CLOSING: return "CLOSING";
        default: return "?";
    }
}

// Splits "tcp/3/data" into proto="tcp", id=3, file="data". Returns 0 or -1.
static int split3(const char* path, char* proto, int* id, char* file) {
    const char* s1 = strchr(path, '/');
    if (!s1) return -1;
    int la = (int)(s1 - path);
    if (la <= 0 || la >= 16) return -1;
    for (int i = 0; i < la; i++) proto[i] = path[i];
    proto[la] = 0;

    const char* s2 = strchr(s1 + 1, '/');
    if (!s2) return -1;
    int v = 0;
    for (const char* p = s1 + 1; p < s2; p++) {
        if (*p < '0' || *p > '9') return -1;
        int digit = *p - '0';
        if (v > (__INT_MAX__ - digit) / 10) return -1;
        v = v * 10 + digit;
    }
    *id = v;
    if (s2 == s1 + 1 || strlen(s2 + 1) >= 16) return -1;
    strcpy(file, s2 + 1);
    return 0;
}

static unsigned int parse_ip(const char* s) {
    unsigned int ip = 0;
    int part = 0;
    while (part < 4) {
        unsigned int v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned int)(*s - '0'); s++; }
        ip |= (v & 0xFF) << (24 - part * 8);
        part++;
        if (*s != '.' || part == 4) break;
        s++;
    }
    return ip;
}

static void skip_spaces(const char** p) {
    while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r') (*p)++;
}
static int decimal(const char** p, unsigned* value) {
    if (**p < '0' || **p > '9') return -1;
    unsigned n = 0;
    do {
        n = n * 10 + (*(*p)++ - '0');
        if (n > 65535) return -1;
    } while (**p >= '0' && **p <= '9');
    *value = n;
    return 0;
}

static unsigned int parse_num(const char** p) {
    unsigned int v = 0;
    while (**p >= '0' && **p <= '9') { v = v * 10 + (unsigned int)(**p - '0'); (*p)++; }
    return v;
}

// ---- open ----

static unsigned int binding_index(const struct socket_binding* socket) {
    return 2u * socket->id + socket->tcp;
}

static struct socket_binding* lookup_binding(const char* proto, int id) {
    if (!strcmp(proto, "tcp")) return tcp_binding(id);
    if (!strcmp(proto, "udp")) return udp_binding(id);
    return NULL;
}

// Each open owns its reply. dup2 and fork share that open description.
// A second writer cannot replace an outstanding command on the same file.
struct ping_control {
    struct icmp_probe probe;
    int native_busy;
    char result[64];
};

static int parse_ping(const char* data, size_t size, unsigned* ip) {
    char cmd[64];
    if (size >= sizeof(cmd)) return -1;
    memcpy(cmd, data, size);
    cmd[size] = 0;
    const char* p = cmd;
    skip_spaces(&p);
    if (strncmp(p, "ping ", 5)) return -1;
    p += 5;
    skip_spaces(&p);
    unsigned addr = 0;
    for (unsigned i = 0; i < 4; i++) {
        if (i && *p++ != '.') return -1;
        if (*p < '0' || *p > '9') return -1;
        unsigned octet = 0;
        while (*p >= '0' && *p <= '9') {
            octet = octet * 10 + (*p++ - '0');
            if (octet > 255) return -1;
        }
        addr = (addr << 8) | octet;
    }
    skip_spaces(&p);
    if (p != cmd + size) return -1;
    *ip = addr;
    return 0;
}

static int ping_read(void* state, char* buf, size_t size, int blocking) {
    (void)blocking;
    struct ping_control* ctl = state;
    uintptr_t flags = irq_save();
    size_t n = strlen(ctl->result);
    if (n > size) n = size;
    memcpy(buf, ctl->result, n);
    irq_restore(flags);
    return n;
}

static int ping_write(void* state, const char* data, size_t size, int blocking,
                      unsigned* token) {
    struct ping_control* ctl = state;
    struct icmp_probe* probe = &ctl->probe;
    unsigned ip;
    int ttl;
    if (!size) return 0;
    uintptr_t flags = irq_save();
    if (!blocking && token && *token) {
        if (*token != probe->token) goto fail;
        ip = probe->ip;
    } else {
        if (ctl->native_busy || probe->token || parse_ping(data, size, &ip)) goto fail;
        if (!blocking) {
            if (!token) goto fail;
            icmp_start(probe, ip, 1500);
            *token = probe->token;
        }
    }

    if (blocking) {
        ctl->native_busy = 1;
        irq_restore(flags);
        ttl = icmp_ping(ip, 1500);
        flags = irq_save();
        ctl->native_busy = 0;
    } else {
        ttl = icmp_poll(probe);
        if (!ttl) {
            irq_restore(flags);
            return FS_IO_WOULD_BLOCK;
        }
        *token = 0;
    }
    if (ttl > 0) {
        sprintf(ctl->result, "reply from %u.%u.%u.%u ttl=%d\n",
                ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, ttl);
    } else {
        strcpy(ctl->result, "no reply\n");
    }
    irq_restore(flags);
    return size;
fail:
    irq_restore(flags);
    return -1;
}

static void ping_cancel(void* state, unsigned token) {
    struct ping_control* ctl = state;
    if (ctl->probe.token == token) icmp_cancel(&ctl->probe);
}

static int ping_close(unsigned offset, void* state, int mode) {
    (void)offset;
    (void)mode;
    struct ping_control* ctl = state;
    icmp_cancel(&ctl->probe);
    kfree(ctl);
    return 0;
}

static struct fs_driver ping_ops = {
    .read_state = ping_read, .write_state = ping_write,
    .cancel_write = ping_cancel, .close = ping_close
};

static int netfs_bind(char* path, void** state, struct fs_driver** operations) {
    if (!netfs_enabled) return -1;
    if (!strcmp(path, "eth0/status") || !strcmp(path, "arp")) return 0;
    if (!strcmp(path, "icmp/ctl")) {
        struct ping_control* ctl = kmalloc_owned(sizeof(*ctl), current_task->quota);
        if (!ctl) return -1;
        *ctl = (struct ping_control){0};
        *state = ctl;
        *operations = &ping_ops;
        return 0;
    }

    int id;
    int tcp = !strcmp(path, "tcp/ctl");
    struct socket_binding* socket;
    if (tcp || !strcmp(path, "udp/ctl")) {
        if ((tcp ? tcp_open(&id) : udp_open(&id, 0)) < 0) return -1;
        socket = tcp ? tcp_binding(id) : udp_binding(id);
        sprintf(path, "%s/%d/clone", tcp ? "tcp" : "udp", id);
    } else {
        char proto[16], file[16];
        if (split3(path, proto, &id, file) < 0 || (strcmp(file, "ctl") && strcmp(file, "data"))) return -1;
        socket = lookup_binding(proto, id);
        if (!socket || !socket->refs || socket->closed) return -1;
        unsigned int index = binding_index(socket);
        if (index >= current_task->files->socket_capacity || !current_task->files->socket_fds[index]) return -1;
    }
    socket->refs++;
    *state = socket;
    return 1 + binding_index(socket);
}

static int netfs_close(unsigned int offset, void* state, int mode) {
    (void)offset;
    (void)mode;
    struct socket_binding* socket = state;
    if (socket && --socket->refs == 0) {
        if (socket->tcp) tcp_release(socket->id);
        else udp_release(socket->id);
    }
    return 0;
}

// ---- read ----

static int netfs_read(const char* path, char* buf, size_t size, unsigned int offset) {
    (void)offset;
    if (!netfs_enabled) return -1;
    if (strcmp(path, "eth0/status") == 0) {
        struct network_info ni;
        if (network_control(NET_STATUS, &ni)) return -1;
        char tmp[256];
        int n = sprintf(tmp, "ip=%u.%u.%u.%u mask=%u.%u.%u.%u gw=%u.%u.%u.%u mac=%x:%x:%x:%x:%x:%x\n",
                        (ni.address >> 24) & 0xFF, (ni.address >> 16) & 0xFF, (ni.address >> 8) & 0xFF, ni.address & 0xFF,
                        (ni.mask >> 24) & 0xFF, (ni.mask >> 16) & 0xFF, (ni.mask >> 8) & 0xFF, ni.mask & 0xFF,
                        (ni.gateway >> 24) & 0xFF, (ni.gateway >> 16) & 0xFF, (ni.gateway >> 8) & 0xFF, ni.gateway & 0xFF,
                        net_mac[0], net_mac[1], net_mac[2], net_mac[3], net_mac[4], net_mac[5]);
        for (int i = 0; i < DNS_SERVERS && ni.dns[i]; i++) {
            char ip[16];
            net_ip_str(ni.dns[i], ip);
            n += sprintf(tmp+n, "dns=%s\n", ip);
        }
        if (n > (int)size) n = (int)size;
        memcpy(buf, tmp, (unsigned int)n);
        return n;
    }
    if (strcmp(path, "arp") == 0) {
        char* tmp = (char*)kmalloc(2048);
        if (!tmp) return -1;
        net_dump_arp(tmp, 2048);
        int n = (int)strlen(tmp);
        if (n > (int)size) n = (int)size;
        memcpy(buf, tmp, (unsigned int)n);
        kfree(tmp);
        return n;
    }
    char proto[16], file[16];
    int id;
    if (split3(path, proto, &id, file) < 0) return -1;

    struct socket_binding* socket = lookup_binding(proto, id);
    if (!socket || socket->closed) return -1;
    if (!strcmp(file, "clone")) {
        char tmp[24];
        int n = sprintf(tmp, "id=%d\n", id);
        if ((size_t)n > size) n = size;
        memcpy(buf, tmp, n);
        return n;
    }
    if (strcmp(proto, "tcp") == 0 && strcmp(file, "ctl") == 0) {
        char tmp[128];
        unsigned int pip = 0, pport = 0;
        tcp_peer(id, &pip, &pport);
        int n = sprintf(tmp, "id=%d state=%s peer=%u.%u.%u.%u:%d\n",
                        id, tcp_state_name(tcp_state(id)),
                        (pip >> 24) & 0xFF, (pip >> 16) & 0xFF, (pip >> 8) & 0xFF, pip & 0xFF, pport);
        if (n > (int)size) n = (int)size;
        memcpy(buf, tmp, (unsigned int)n);
        return n;
    }
    if (strcmp(proto, "udp") == 0 && strcmp(file, "ctl") == 0) {
        char tmp[128];
        int n = sprintf(tmp, "id=%d local=%d\n", id, udp_local_port(id));
        if (n > (int)size) n = (int)size;
        memcpy(buf, tmp, (unsigned int)n);
        return n;
    }
    if (strcmp(proto, "tcp") == 0 && strcmp(file, "data") == 0) {
        void* obj = tcp_sleep_obj(id);
        for (;;) {
            unsigned int flags = irq_save();
            if (!obj || socket->closed || task_interrupted()) {
                irq_restore(flags);
                return -1;
            }
            int n = tcp_recv(id, buf, (int)size);
            if (n < 0) sleep_on_io(obj);
            irq_restore(flags);
            if (n >= 0) return n;
        }
    }
    if (strcmp(proto, "udp") == 0 && strcmp(file, "data") == 0) {
        return udp_recv(id, buf, (int)size);
    }
    return -1;
}

// ---- write ----

static int write_network_file(const char* path, const char* data, size_t size, int try_only) {
    if (!netfs_enabled) return -1;

    char tmp[64];
    size_t clen = size;
    if (clen > 63) clen = 63;
    memcpy(tmp, data, clen);
    tmp[clen] = 0;

    const char* p = tmp;
    skip_spaces(&p);

    char proto[16], file[16];
    int id;
    if (split3(path, proto, &id, file) < 0) return -1;

    struct socket_binding* socket = lookup_binding(proto, id);
    if (!socket || socket->closed) return -1;
    if (!strcmp(file, "ctl") || !strcmp(file, "clone")) {
        // Parse first word.
        char word[16];
        int wi = 0;
        while (*p && *p != ' ' && *p != '\n' && wi < 15) word[wi++] = *p++;
        word[wi] = 0;
        skip_spaces(&p);

        if (strcmp(proto, "tcp") == 0) {
            if (!strcmp(word, "listen")) {
                unsigned port, backlog;
                if (size >= sizeof(tmp) || decimal(&p, &port)) return -1;
                skip_spaces(&p);
                if (decimal(&p, &backlog)) return -1;
                skip_spaces(&p);
                if (p != tmp + size || tcp_listen_queue(id, port, backlog)) return -1;
                return (int)size;
            }
            if (strcmp(word, "announce") == 0) {
                unsigned int port = parse_num(&p);
                if (port == 0 || port > 65535) return -1;
                if (tcp_listen(id, port) < 0) return -1;
                return (int)size;
            }
            if (strcmp(word, "connect") == 0) {
                unsigned int ip = parse_ip(p);
                while (*p && *p != ' ') p++;
                skip_spaces(&p);
                unsigned int port = parse_num(&p);
                if (port == 0 || port > 65535) return -1;
                int result = try_only ? tcp_try_connect(id, ip, port) : tcp_connect(id, ip, port);
                if (result < 0) return result;
                return (int)size;
            }
            if (strcmp(word, "close") == 0) {
                socket->closed = 1;
                tcp_close(id);
                return (int)size;
            }
        } else if (strcmp(proto, "udp") == 0) {
            if (strcmp(word, "announce") == 0) {
                unsigned int port = parse_num(&p);
                if (port == 0 || port > 65535) return -1;
                if (udp_announce(id, port) < 0) return -1;
                return (int)size;
            }
            if (strcmp(word, "connect") == 0) {
                unsigned int ip = parse_ip(p);
                while (*p && *p != ' ') p++;
                skip_spaces(&p);
                unsigned int port = parse_num(&p);
                if (port == 0 || port > 65535) return -1;
                if (udp_connect(id, ip, port) < 0) return -1;
                return (int)size;
            }
            if (strcmp(word, "close") == 0) {
                if (udp_close(id) < 0) return -1;
                return (int)size;
            }
        }
        return -1;
    }

    if (strcmp(file, "data") == 0) {
        if (strcmp(proto, "tcp") == 0) {
            return try_only ? tcp_try_send(id, data, size) : tcp_send(id, data, size);
        }
        if (strcmp(proto, "udp") == 0) {
            return try_only ? udp_try_send(id, data, size) : udp_send(id, data, size);
        }
    }
    return -1;
}

static int netfs_try_read(const char* path, char* buf, size_t size, unsigned int offset) {
    char proto[16], file[16];
    int id;
    if (split3(path, proto, &id, file) < 0 || strcmp(file, "data")) {
        return netfs_read(path, buf, size, offset);
    }
    struct socket_binding* socket = lookup_binding(proto, id);
    if (!socket || socket->closed) return -1;
    if (socket->tcp) {
        if (!tcp_rd_ready(id)) return FS_IO_WOULD_BLOCK;
        return tcp_recv(id, buf, size);
    }
    int n = udp_recv(id, buf, size);
    return n < 0 ? FS_IO_WOULD_BLOCK : n;
}

static int netfs_try_write(const char* path, const char* data, size_t size, unsigned int offset) {
    (void)offset;
    return write_network_file(path, data, size, 1);
}

static int netfs_write(const char* path, const char* data, size_t size, unsigned int offset) {
    (void)offset;
    return write_network_file(path, data, size, 0);
}

// ---- directory listings ----

static int append_entry(char** out, unsigned int* remaining, const char* entry) {
    unsigned int len = strlen(entry);
    if (len >= *remaining) return -1;
    memcpy(*out, entry, len + 1);
    *out += len;
    *remaining -= len;
    return 0;
}

static int netfs_list_dir(const char* path, char* output, unsigned int output_size, int detailed) {
    if (!output_size) return -1;
    *output = 0;
    if (!path || !*path) {
        const char* entries = detailed ?
            "2026-01-01 00:00  0 /net/eth0\n2026-01-01 00:00  0 /net/tcp\n"
            "2026-01-01 00:00  0 /net/udp\n2026-01-01 00:00  0 /net/icmp\n"
            "2026-01-01 00:00  0 /net/arp\n" : "eth0 tcp udp icmp arp ";
        return append_entry(&output, &output_size, entries);
    }
    if (!strcmp(path, "icmp"))
        return append_entry(&output, &output_size, detailed ? "2026-01-01 00:00  0 /net/icmp/ctl\n" : "ctl ");
    if (!strcmp(path, "eth0"))
        return append_entry(&output, &output_size, detailed ? "2026-01-01 00:00  0 /net/eth0/status\n" : "status ");

    int tcp = !strcmp(path, "tcp");
    if (!tcp && strcmp(path, "udp")) return -1;
    if (!detailed && append_entry(&output, &output_size, "ctl ") < 0) return -1;
    int (*next_id)(int) = tcp ? tcp_next_id : udp_next_id;
    for (int id = next_id(0); id >= 0; id = next_id(id + 1)) {
        char entry[64];
        if (detailed) sprintf(entry, "2026-01-01 00:00  0 /net/%s/%d/data\n", path, id);
        else sprintf(entry, "%d ", id);
        if (append_entry(&output, &output_size, entry) < 0) return -1;
    }
    return 0;
}

static int netfs_get_size(const char* path) {
    (void)path;
    return 0;
}

static int netfs_is_dir(const char* path) {
    if (path == NULL || path[0] == 0) return 1;
    if (strcmp(path, "tcp") == 0 || strcmp(path, "udp") == 0 ||
        strcmp(path, "icmp") == 0 || strcmp(path, "eth0") == 0) return 1;
    return 0;
}

static int netfs_stat(const char* path, struct fs_stat* st) {
    (void)path;
    st->mode = netfs_is_dir(path) ? FS_TYPE_DIRECTORY : FS_TYPE_FILE;
    st->uid = 0;
    st->gid = 0;
    st->size = 0;
    return 0;
}

struct fs_driver netfs_fs_driver;

void netfs_init(void) {
    netfs_fs_driver.bind_file = netfs_bind;
    netfs_fs_driver.read = netfs_read;
    netfs_fs_driver.write = netfs_write;
    netfs_fs_driver.try_read = netfs_try_read;
    netfs_fs_driver.try_write = netfs_try_write;
    netfs_fs_driver.list_dir = netfs_list_dir;
    netfs_fs_driver.get_size = netfs_get_size;
    netfs_fs_driver.is_dir = netfs_is_dir;
    netfs_fs_driver.stat = netfs_stat;
    netfs_fs_driver.close = netfs_close;
    netfs_enabled = 1;
    fs_mount("/net", &netfs_fs_driver);
}