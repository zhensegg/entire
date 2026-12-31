#include "policy.h"
#include "net.h"
#if __STDC_HOSTED__
#include <string.h>
#else
#include "lib/lib.h"
#endif

static char* word(char** rest) {
    char* s = *rest;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s || *s == '#') return NULL;
    *rest = s;
    while (**rest && **rest != ' ' && **rest != '\t') (*rest)++;
    if (**rest) *(*rest)++ = 0;
    return s;
}

static int decimal(char** next, unsigned limit, unsigned* out) {
    char* p = *next;
    unsigned n = 0;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = *p++ - '0';
        if (n > (limit - digit) / 10) return 0;
        n = n * 10 + digit;
    }
    if (p == *next || (p > *next + 1 && **next == '0')) return 0;
    *out = n;
    *next = p;
    return 1;
}

static int network(char* p, struct fw_network* net) {
    unsigned bits = 32, octet;
    for (unsigned i = 0; i < 4; i++) {
        if (i && *p++ != '.') return 0;
        if (!decimal(&p, 255, &octet)) return 0;
        net->address = (net->address << 8) | octet;
    }
    if (*p == '/') {
        p++;
        if (!decimal(&p, 32, &bits)) return 0;
    }
    net->mask = bits ? ~0u << (32 - bits) : 0;
    return !*p && !(net->address & ~net->mask);
}

static int ports(char* p, struct fw_ports* range) {
    if (!decimal(&p, 65535, &range->low) || !range->low) return 0;
    range->high = range->low;
    if (*p == '-') {
        p++;
        if (!decimal(&p, 65535, &range->high)) return 0;
    }
    return !*p && range->low <= range->high;
}

static int options(struct fw_rule* r, char* rest) {
    unsigned seen = 0;
    for (char* key; (key = word(&rest)); ) {
        char* value = strchr(key, '=');
        if (value) *value++ = 0;
        unsigned bit;
        if (!strcmp(key, "log") && !value) {
            bit = 1;
            r->log = 1;
        } else if (!value) return 0;
        else if (!strcmp(key, "src") || !strcmp(key, "dst")) {
            bit = *key == 's' ? 2 : 4;
            if (!network(value, bit == 2 ? &r->src : &r->dst)) return 0;
        } else if (!strcmp(key, "sport") || !strcmp(key, "dport")) {
            bit = *key == 's' ? 8 : 16;
            if (r->proto != IP_PROTO_TCP && r->proto != IP_PROTO_UDP) return 0;
            if (!ports(value, bit == 8 ? &r->sport : &r->dport)) return 0;
        } else if (!strcmp(key, "state")) {
            bit = 32;
            if (!strcmp(value, "new")) r->state = FW_NEW;
            else if (!strcmp(value, "established")) r->state = FW_ESTABLISHED;
            else return 0;
        } else if (!strcmp(key, "type")) {
            unsigned type;
            bit = 64;
            if (r->proto != IP_PROTO_ICMP || !decimal(&value, 255, &type) || *value) return 0;
            r->type = type;
        } else if (!strcmp(key, "rate") || !strcmp(key, "burst")) {
            bit = *key == 'r' ? 128 : 256;
            unsigned n;
            if (!decimal(&value, 1000000, &n) || *value || !n) return 0;
            if (bit == 128) r->rate = n;
            else r->burst = n;
        } else return 0;
        if (seen & bit) return 0;
        seen |= bit;
    }
    if (r->rate && (!r->allow || r->direction != FW_IN)) return 0;
    if (r->burst && !r->rate) return 0;
    if (!r->burst) r->burst = r->rate;
    return 1;
}

static int parse_line(struct fw_policy* policy, char* line, unsigned number) {
    char* action = word(&line);
    if (!action) return 1;
    char* dir = word(&line);
    char* spec = word(&line);
    if (!dir || !spec) return 0;
    unsigned d;
    if (!strcmp(dir, "in")) d = FW_IN;
    else if (!strcmp(dir, "out")) d = FW_OUT;
    else return 0;
    int fallback = !strcmp(action, "default");
    unsigned i = policy->stats.rules;
    if (!fallback && i == FW_MAX_RULES) return 0;
    struct fw_rule* r = fallback ? &policy->defaults[d] : &policy->rules[i];
    r->direction = d;
    r->type = -1;
    if (fallback) action = spec;
    if (!strcmp(action, "allow")) r->allow = 1;
    else if (strcmp(action, "drop")) return 0;
    if (fallback) {
        if (policy->stats.defaults[d].line) return 0;
        policy->stats.defaults[d].line = number;
        char* flag = word(&line);
        if (flag && (strcmp(flag, "log") || word(&line))) return 0;
        r->log = flag != NULL;
        return 1;
    }
    if (!strcmp(spec, "tcp")) r->proto = IP_PROTO_TCP;
    else if (!strcmp(spec, "udp")) r->proto = IP_PROTO_UDP;
    else if (!strcmp(spec, "icmp")) r->proto = IP_PROTO_ICMP;
    else if (strcmp(spec, "any")) return 0;
    policy->stats.rule[i].line = number;
    policy->stats.rules++;
    return options(r, line);
}

int fw_compile(struct fw_policy* policy, char* scratch, unsigned size) {
    if (!size || size > FW_MAX_CONFIG) return 1;
    memset(policy, 0, sizeof(*policy));
    memcpy(policy->stats.config, scratch, size);
    policy->stats.size = size;
    char* start = scratch;
    unsigned line = 1;
    for (unsigned i = 0; i <= size; i++) {
        if (i == size || scratch[i] == '\n') {
            scratch[i] = 0;
            if (!parse_line(policy, start, line)) return line;
            line++;
            start = scratch + i + 1;
        } else if (scratch[i] == '\r' && i + 1 < size && scratch[i+1] == '\n') {
            scratch[i] = ' ';
        } else if (scratch[i] != '\t' && (scratch[i] < ' ' || scratch[i] > '~')) return line;
    }
    return policy->stats.defaults[0].line && policy->stats.defaults[1].line ? 0 : (int)line;
}

static int matches(const struct fw_rule* r, const struct fw_packet* p) {
    if (r->direction != p->direction || (r->proto && r->proto != p->proto) ||
        (r->state && r->state != p->state) || (r->type >= 0 && (unsigned)r->type != p->type))
        return 0;
    if ((p->src & r->src.mask) != r->src.address || (p->dst & r->dst.mask) != r->dst.address)
        return 0;
    if (r->sport.low && (p->sport < r->sport.low || p->sport > r->sport.high)) return 0;
    if (r->dport.low && (p->dport < r->dport.low || p->dport > r->dport.high)) return 0;
    return 1;
}

int fw_match(struct fw_policy* policy, const struct fw_packet* p,
             unsigned long now, unsigned hz, int preflight, unsigned* log_line) {
    struct fw_snapshot* s = &policy->stats;
    struct fw_rule* r = &policy->defaults[p->direction];
    struct fw_counter* c = &s->defaults[p->direction];
    for (unsigned i = 0; i < s->rules; i++) {
        if (!matches(&policy->rules[i], p)) continue;
        r = &policy->rules[i];
        c = &s->rule[i];
        break;
    }
    *log_line = 0;
    if (preflight && r->allow) return 1;
    int pass = r->allow;
    if (r->rate) {
        // One token costs hz units, preserving fractions across PIT ticks.
        unsigned long cap = (unsigned long)r->burst * hz;
        unsigned long elapsed = now - r->last;
        if (!r->initialized) { r->tokens = cap; r->initialized = 1; }
        else if (elapsed >= cap) r->tokens = cap;
        else {
            r->tokens += elapsed * r->rate;
            if (r->tokens > cap) r->tokens = cap;
        }
        r->last = now;
        if (r->tokens >= hz) r->tokens -= hz;
        else { pass = 0; c->limited++; }
    }
    c->packets++;
    c->bytes += p->bytes;
    if (pass) s->allowed[p->direction]++;
    else s->dropped[p->direction]++;
    if (r->log) *log_line = c->line;
    return pass;
}
