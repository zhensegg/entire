#include "entire/dns.h"
#include "lib/lib.h"

static void hex_address(const unsigned char* data) {
    char text[40], *p = text;
    for (int i = 0; i < 16; i++) {
        if (i && !(i % 2)) *p++ = ':';
        *p++ = "0123456789abcdef"[data[i] >> 4];
        *p++ = "0123456789abcdef"[data[i] & 15];
    }
    *p = 0;
    print(text);
}

int main(int argc, char** argv) {
    struct network_info ni = {0};
    if (argc >= 2 && !strcmp(argv[1], "server")) {
        if (argc > 2 + DNS_SERVERS) goto usage;
        if (argc > 2) {
            if (argc != 3 || strcmp(argv[2], "auto")) {
                for (int i = 2; i < argc; i++)
                    if (parse_ipv4(argv[i], &ni.dns[i-2]) || !ni.dns[i-2]) goto usage;
            }
            if (network_control(NET_RESOLVERS, &ni)) {
                print("dns: cannot set resolvers, check permissions and addresses\n");
                return 1;
            }
        }
        if (network_control(NET_STATUS, &ni)) return 1;
        print(ni.pinned ? "pinned" : "auto");
        for (int i = 0; i < DNS_SERVERS && ni.dns[i]; i++) {
            char text[16];
            format_ipv4(ni.dns[i], text);
            print(" "); print(text);
        }
        print("\n");
        return 0;
    }
    if (argc < 2 || argc > 3) goto usage;
    unsigned type = DNS_A;
    if (argc == 3) {
        if (!strcmp(argv[2], "AAAA")) type = DNS_AAAA;
        else if (!strcmp(argv[2], "CNAME")) type = DNS_CNAME;
        else if (!strcmp(argv[2], "PTR")) type = DNS_PTR;
        else if (strcmp(argv[2], "A")) goto usage;
    }
    char reverse[32];
    const char* name = argv[1];
    unsigned ip;
    if (type == DNS_PTR && !parse_ipv4(name, &ip)) {
        char* p = reverse;
        for (int i = 0; i < 4; i++, ip >>= 8) {
            p = format_unsigned(ip & 255, p);
            *p++ = '.';
        }
        strcpy(p, "in-addr.arpa");
        name = reverse;
    }
    struct dns_answer answer;
    int rc = dns_lookup(name, type, &answer, 6000);
    if (rc) {
        const char* errors[] = {"", "invalid response or name", "NXDOMAIN", "no data",
            "temporary failure", "timeout", "truncated", "alias limit", "resolver unavailable"};
        print("dns: "); print(errors[rc]); print("\n");
        return 1;
    }
    char ttl[12];
    format_unsigned(answer.ttl, ttl);
    print(answer.name); print(" ttl="); print(ttl); print("\n");
    if (type == DNS_A || type == DNS_AAAA) {
        for (unsigned i = 0; i < answer.count; i++) {
            const unsigned char* p = answer.addresses[i];
            if (type == DNS_A) {
                char address[16];
                format_ipv4(((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3], address);
                print(address);
            } else hex_address(p);
            print("\n");
        }
    }
    return 0;
usage:
    print("usage: dns NAME [A|AAAA|CNAME|PTR] or dns server [auto|IP ...]\n");
    return 1;
}
