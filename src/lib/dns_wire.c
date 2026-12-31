#include "dns_wire.h"
#include "kernel/net/net.h"
#include "lib/lib.h"

char* format_unsigned(unsigned n, char* out) {
    if (n >= 10) out = format_unsigned(n / 10, out);
    *out++ = '0' + n % 10;
    *out = 0;
    return out;
}

void format_ipv4(unsigned ip, char address[16]) {
    char* p = address;
    for (int i = 24; i >= 0; i -= 8) {
        p = format_unsigned((ip >> i) & 255, p);
        if (i) *p++ = '.';
    }
}

int parse_ipv4(const char* s, unsigned* address) {
    unsigned ip = 0;
    for (int i = 0; i < 4; i++) {
        const char* start = s;
        unsigned n = 0;
        while (*s >= '0' && *s <= '9') {
            n = n * 10 + *s++ - '0';
            if (n > 255) return -1;
        }
        if (start == s || (s - start > 1 && *start == '0')) return -1;
        if (i < 3 && *s++ != '.') return -1;
        ip = (ip << 8) | n;
    }
    if (*s) return -1;
    *address = ip;
    return 0;
}

static unsigned lower(unsigned c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int valid(unsigned c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
}

int dns_query(unsigned char* p, const char* name, unsigned type, unsigned id) {
    if (!name || !*name || strnlen(name, 255) == 255 ||
        (type != DNS_A && type != DNS_AAAA && type != DNS_PTR && type != DNS_CNAME)) return -1;
    memset(p, 0, 12);
    net_put16(p, id);
    p[2] = 1; // recursion desired
    p[5] = 1;
    unsigned off = 12;
    while (*name) {
        unsigned label = off++;
        while (*name && *name != '.') {
            unsigned c = lower((unsigned char)*name++);
            if (!valid(c) || (off == label + 1 && c == '-') || off - label > 63) return -1;
            p[off++] = c;
        }
        if (off == label + 1 || p[off-1] == '-' || off > 266) return -1;
        p[label] = off - label - 1;
        if (*name) name++;
    }
    p[off++] = 0;
    net_put16(p + off, type);
    net_put16(p + off + 2, 1);
    return off + 4;
}

// Limit pointer work even on cyclic names. Each jump shrinks the range
// that may be decoded. The caller advances only over the original encoding.
static int name_at(const unsigned char* p, unsigned n, unsigned* cursor, char* name) {
    unsigned pos = *cursor, used = 0, jumps = 0;
    while (pos < n) {
        unsigned len = p[pos++];
        if (!len) {
            if (!jumps) *cursor = pos;
            name[used] = 0;
            return 1;
        }
        if ((len & 192) == 192) {
            if (pos == n || jumps == 32) return 0;
            unsigned to = ((len & 63) << 8) | p[pos];
            if (to < 12 || to >= pos - 1) return 0;
            if (!jumps++) *cursor = pos + 1;
            n = pos - 1;
            pos = to;
            continue;
        }
        if (len > 63 || len > n - pos || used + !!used + len > 253) return 0;
        if (used) name[used++] = '.';
        if (p[pos] == '-' || p[pos + len - 1] == '-') return 0;
        while (len--) {
            unsigned c = lower(p[pos++]);
            if (!valid(c)) return 0;
            name[used++] = c;
        }
    }
    return 0;
}

struct record {
    unsigned owner, type, ttl, data, size;
};

static unsigned minimum(unsigned a, unsigned b) { return a < b ? a : b; }

int dns_reply(const unsigned char* p, unsigned n, const unsigned char* q, unsigned qlen,
              struct dns_answer* out) {
    if (n < 12 || n > DNS_PACKET || qlen < 17 || qlen > DNS_QUERY ||
        net_get16(p) != net_get16(q) || (p[2] & 248) != 128 || (p[3] & 64) ||
        net_get16(p + 4) != 1) return DNS_INVALID;
    unsigned at = 12, qi = 12;
    unsigned type = net_get16(q + qlen - 4);
    char owner[254], target[254];
    if (!name_at(p, n, &at, owner) || !name_at(q, qlen, &qi, target) ||
        strcmp(owner, target) || at + 4 > n || memcmp(p + at, q + qlen - 4, 4)) return DNS_INVALID;
    if (p[2] & 2) return DNS_TRUNCATED;
    unsigned code = p[3] & 15;
    if (code && code != 3) return DNS_TEMPORARY;
    at += 4;
    unsigned count = net_get16(p + 6), authority = net_get16(p + 8);
    unsigned total = count + authority + net_get16(p + 10);
    struct record rr[64];
    if (count > 64 || total > 128) return DNS_INVALID;
    *out = (struct dns_answer){.ttl = 0x7fffffffu};
    strcpy(out->name, owner);
    unsigned negative = 0;
    for (unsigned i = 0; i < total; i++) {
        unsigned start = at;
        if (!name_at(p, n, &at, owner) || n - at < 10) return DNS_INVALID;
        unsigned kind = net_get16(p + at), cls = net_get16(p + at + 2);
        unsigned ttl = net_get32(p + at + 4), size = net_get16(p + at + 8);
        at += 10;
        if (size > n - at || (i < count && cls != 1)) return DNS_INVALID;
        if (ttl >> 31) ttl = 0;
        if (i < count) rr[i] = (struct record){start, kind, ttl, at, size};
        if (cls == 1 && ((kind == DNS_A && size != 4) || (kind == DNS_AAAA && size != 16)))
            return DNS_INVALID;
        if (i >= count && i < count + authority && cls == 1 && kind == 6) {
            unsigned offset = at;
            if (!name_at(p, n, &offset, target) || !name_at(p, n, &offset, target) ||
                offset + 20 != at + size) return DNS_INVALID;
            unsigned a = strlen(out->name), b = strlen(owner);
            if (!b || (a >= b && (a == b || out->name[a-b-1] == '.') &&
                !strcmp(out->name + a-b, owner)))
                negative = minimum(300, minimum(ttl, net_get32(p + offset + 16)));
        }
        at += size;
    }
    if (at != n) return DNS_INVALID;
    if (code == 3) { out->ttl = negative; return DNS_NXDOMAIN; }
    for (int depth = 0; depth <= DNS_HOPS; depth++) {
        char alias[254] = {0};
        for (unsigned i = 0; i < count; i++) {
            struct record r = rr[i];
            if (r.type != type && r.type != DNS_CNAME) continue;
            if (!name_at(p, n, &r.owner, owner) || strcmp(owner, out->name)) continue;
            out->ttl = minimum(out->ttl, r.ttl);
            if (r.type == DNS_CNAME || r.type == DNS_PTR) {
                unsigned pos = r.data;
                if (!name_at(p, n, &pos, target) || !*target || pos != r.data + r.size)
                    return DNS_INVALID;
                if (r.type == DNS_CNAME && *alias && strcmp(alias, target)) return DNS_INVALID;
                if (r.type == DNS_PTR) {
                    if (*alias) return DNS_INVALID;
                    strcpy(out->name, target);
                    out->count = 1;
                    return DNS_OK;
                }
                strcpy(alias, target);
            } else if (out->count < DNS_MAX_RESULTS) {
                memcpy(out->addresses[out->count++], p + r.data, r.size);
            }
        }
        if (*alias) {
            if (out->count || !strcmp(alias, out->name)) return DNS_INVALID;
            strcpy(out->name, alias);
            if (type == DNS_CNAME) { out->count = 1; return DNS_OK; }
        } else {
            if (out->count) return DNS_OK;
            if (depth) return DNS_ALIAS;
            out->ttl = negative;
            return DNS_NODATA;
        }
    }
    return DNS_INVALID;
}
