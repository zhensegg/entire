#ifndef ENTIRE_DNS_H
#define ENTIRE_DNS_H

#define DNS_MAX_RESULTS 8
enum { DNS_A = 1, DNS_CNAME = 5, DNS_PTR = 12, DNS_AAAA = 28 };
enum { DNS_OK, DNS_INVALID, DNS_NXDOMAIN, DNS_NODATA, DNS_TEMPORARY,
       DNS_TIMEOUT, DNS_TRUNCATED, DNS_ALIAS, DNS_UNAVAILABLE };

// Addresses are in wire order. For PTR and CNAME, name is the target.
// A and AAAA return the canonical owner in name. TTL is in seconds.
struct dns_answer {
    char name[254];
    unsigned count, ttl;
    unsigned char addresses[DNS_MAX_RESULTS][16];
};

int dns_lookup(const char* name, unsigned type, struct dns_answer* result, unsigned timeout_ms);
int resolve_ipv4(const char* name, char address[16]);
int parse_ipv4(const char* text, unsigned* address);
void format_ipv4(unsigned ip, char address[16]);
char* format_unsigned(unsigned n, char* out);
#endif
