#include "dns_wire.h"
#include "abi/random.h"
#include "entire/springtrap.h"
#include "kernel/net/net.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

struct cache_entry {
    uint64_t until;
    unsigned generation, type;
    int result;
    char name[255];
    struct dns_answer answer;
};
static struct cache_entry cache[8];
static thread_mutex cache_lock = THREAD_MUTEX_INIT;
static unsigned replace;

static uint64_t now(void) { return raw_syscall0(SYS_MONOTONIC_MS); }

// No I/O while holding the cache lock. An interface or resolver change
// invalidates both positive and negative entries.
static int cached(const char* name, unsigned type, unsigned gen, struct dns_answer* out) {
    int result = -1;
    thread_mutex_lock(&cache_lock);
    uint64_t t = now();
    for (unsigned i = 0; i < 8; i++) {
        struct cache_entry* e = &cache[i];
        if (e->until > t && e->generation == gen && e->type == type && !strcmp(name, e->name)) {
            *out = e->answer;
            out->ttl = (e->until - t) / 1000;
            result = e->result;
            break;
        }
    }
    thread_mutex_unlock(&cache_lock);
    return result;
}

static void remember(const char* name, unsigned type, unsigned gen, int rc,
                     const struct dns_answer* out, uint64_t started) {
    if (!out->ttl) return;
    unsigned ttl = out->ttl < 3600 ? out->ttl : 3600;
    thread_mutex_lock(&cache_lock);
    struct cache_entry* e = &cache[replace++ % 8];
    e->generation = gen;
    e->type = type;
    e->result = rc;
    e->until = started + ttl * 1000;
    e->answer = *out;
    strcpy(e->name, name);
    thread_mutex_unlock(&cache_lock);
}

struct channel {
    int ring, ctl, fd;
    uint64_t deadline;
};

static int transfer(struct channel* c, int fd, int send, void* data, unsigned size) {
    uint64_t t = now();
    if (t >= c->deadline) return URING_TIMED_OUT;
    unsigned ms = c->deadline - t;
    if (st_current()) return send ? st_write_timeout(fd, data, size, ms)
                                  : st_read_timeout(fd, data, size, ms);
    struct uring_sqe sqe = {.op = send ? URING_OP_WRITE : URING_OP_READ,
                            .fd = fd, .buf = data, .len = size};
    struct uring_cqe cqe;
    if (raw_syscall3(SYS_URING_SUBMIT_TIMED, c->ring, (uintptr_t)&sqe, ms)) return -1;
    if (uring_wait(c->ring, &cqe, 1, ms) != 1) {
        uring_free(c->ring);
        c->ring = -1;
        return URING_TIMED_OUT;
    }
    return cqe.res;
}

static int connect_server(struct channel* c, unsigned server, int tcp) {
    char path[40], reply[24], cmd[40];
    if (!st_current() && (c->ring = uring_create(1)) < 0) return -1;
    c->ctl = open(tcp ? "/net/tcp/ctl" : "/net/udp/ctl");
    if (c->ctl < 0) return -1;
    int n = read(c->ctl, reply, sizeof(reply)-1);
    if (n < 5 || reply[n-1] != '\n') return -1;
    reply[n-1] = 0;
    strcpy(path, tcp ? "/net/tcp/" : "/net/udp/");
    strcat(path, reply + 3);
    strcat(path, "/data");
    if (!tcp) {
        strcpy(cmd, "announce ");
        for (int attempt = 0; ; attempt++) {
            unsigned word;
            if (attempt == 16 || random_word(&word)) return -1;
            format_unsigned(49152 + word % 16384, cmd + 9);
            if (write(c->ctl, cmd, strlen(cmd)) == (int)strlen(cmd)) break;
        }
    }
    strcpy(cmd, "connect ");
    format_ipv4(server, cmd + 8);
    strcat(cmd, " 53");
    if (transfer(c, c->ctl, 1, cmd, strlen(cmd)) != (int)strlen(cmd)) return -1;
    c->fd = open(path);
    return c->fd < 0 ? -1 : 0;
}

static int exact(struct channel* c, int send, unsigned char* p, unsigned n) {
    while (n) {
        int got = transfer(c, c->fd, send, p, n);
        if (got <= 0) return got ? got : -1;
        p += got;
        n -= got;
    }
    return 0;
}

static int exchange(unsigned server, uint64_t deadline, int tcp, unsigned char* query,
                    unsigned len, unsigned char* packet, struct dns_answer* out) {
    struct channel c = {.deadline = deadline, .ring = -1, .fd = -1, .ctl = -1};
    int result = DNS_TEMPORARY;
    if (connect_server(&c, server, tcp)) goto done;
    if (tcp) {
        net_put16(packet, len);
        memcpy(packet + 2, query, len);
        if (exact(&c, 1, packet, len + 2) || exact(&c, 0, packet, 2)) goto done;
        unsigned n = net_get16(packet);
        if (n < 12 || n > DNS_PACKET || exact(&c, 0, packet, n)) goto done;
        result = dns_reply(packet, n, query, len, out);
        if (result == DNS_TRUNCATED) result = DNS_INVALID;
    } else {
        if (transfer(&c, c.fd, 1, query, len) != (int)len) goto done;
        for (int tries = 0; tries < 16; tries++) {
            int n = transfer(&c, c.fd, 0, packet, DNS_PACKET);
            if (n < 0) { result = n == URING_TIMED_OUT ? DNS_TIMEOUT : DNS_TEMPORARY; break; }
            result = dns_reply(packet, n, query, len, out);
            if (result != DNS_INVALID) break;
        }
    }
done:
    if (c.ring >= 0) uring_free(c.ring);
    if (c.fd >= 0) close(c.fd);
    if (c.ctl >= 0) close(c.ctl);
    return now() >= deadline ? DNS_TIMEOUT : result;
}

int dns_lookup(const char* name, unsigned type, struct dns_answer* out, unsigned timeout_ms) {
    unsigned char query[DNS_QUERY];
    if (!out || !timeout_ms || dns_query(query, name, type, 0) < 0) return DNS_INVALID;
    struct network_info ni;
    if (network_control(NET_STATUS, &ni) || !ni.address || !ni.dns[0]) return DNS_UNAVAILABLE;
    int rc = cached(name, type, ni.generation, out);
    if (rc >= 0) return rc;
    unsigned char* packet = malloc(DNS_PACKET);
    if (!packet) return DNS_UNAVAILABLE;
    uint64_t start = now(), deadline = start + timeout_ms;
    unsigned servers = 0, ttl = 0xffffffffu;
    while (servers < DNS_SERVERS && ni.dns[servers]) servers++;
    char owner[255];
    strcpy(owner, name);
    for (int depth = 0; depth <= DNS_HOPS; depth++) {
        for (unsigned i = 0; i < servers * 2; i++) {
            uint64_t t = now();
            if (st_cancelled() || t >= deadline) { rc = DNS_TIMEOUT; goto done; }
            struct network_info current;
            if (network_control(NET_STATUS, &current) || current.generation != ni.generation) {
                rc = DNS_TEMPORARY;
                goto done;
            }
            unsigned word;
            if (random_word(&word)) { rc = DNS_UNAVAILABLE; goto done; }
            int len = dns_query(query, owner, type, word);
            if (len < 0) { rc = DNS_INVALID; goto done; }
            unsigned server = ni.dns[i % servers];
            uint64_t until = t + (deadline - t) / (servers * 2 - i);
            rc = exchange(server, until, 0, query, len, packet, out);
            if (rc == DNS_TRUNCATED) rc = exchange(server, until, 1, query, len, packet, out);
            if (rc == DNS_OK || rc == DNS_NXDOMAIN || rc == DNS_NODATA || rc == DNS_ALIAS) break;
        }
        if (rc != DNS_OK && rc != DNS_NXDOMAIN && rc != DNS_NODATA && rc != DNS_ALIAS) break;
        if (out->ttl < ttl) ttl = out->ttl;
        if (rc != DNS_ALIAS) {
            struct network_info after;
            if (network_control(NET_STATUS, &after) || after.generation != ni.generation) {
                rc = DNS_TEMPORARY;
                break;
            }
            out->ttl = ttl;
            remember(name, type, ni.generation, rc, out, start);
            break;
        }
        strcpy(owner, out->name);
    }
done:
    free(packet);
    return rc == DNS_ALIAS ? DNS_INVALID : rc;
}

int resolve_ipv4(const char* name, char address[16]) {
    unsigned ip;
    if (parse_ipv4(name, &ip)) {
        int hostname = 0;
        for (const char* p = name; *p; p++) if (*p != '.' && (*p < '0' || *p > '9')) hostname = 1;
        if (!hostname) return -1;
        struct dns_answer answer;
        if (dns_lookup(name, DNS_A, &answer, 6000)) return -1;
        ip = net_get32(answer.addresses[0]);
    }
    format_ipv4(ip, address);
    return 0;
}
