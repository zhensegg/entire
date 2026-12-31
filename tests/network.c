// Exercise the exact freestanding wire codecs without networking or clocks.
#include "kernel/net/net.h"
#include "kernel/net/dhcp.h"
#include "lib/dns_wire.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void dns_tests(void) {
    unsigned char q[DNS_QUERY], p[512];
    const char* invalid[] = {"", ".", "-a.test", "a-.test", "a..test", "a b", "a\nb",
                             "1234567890123456789012345678901234567890123456789012345678901234.test"};
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(*invalid); i++)
        assert(dns_query(q, invalid[i], DNS_A, 1) < 0);
    char maximum[256];
    memset(maximum, 'a', 254);
    maximum[63] = maximum[127] = maximum[191] = '.';
    maximum[254] = 0;
    assert(dns_query(q, maximum, DNS_A, 1) < 0);
    maximum[253] = 0;
    assert(dns_query(q, maximum, DNS_A, 1) == 271);
    unsigned ip;
    assert(!parse_ipv4("10.2.3.4", &ip) && ip == 0x0a020304);
    assert(parse_ipv4("01.2.3.4", &ip) && parse_ipv4("999.0.0.1", &ip));
    assert(parse_ipv4("0.0.0", &ip) && parse_ipv4("1.2.3.4 ", &ip));
    struct dns_answer answer;
    unsigned len = dns_query(q, "ExAmple.TEST.", DNS_A, 1234);
    memcpy(p, q, len);
    p[2] = 129;
    p[3] = 128;
    p[7] = 1;
    unsigned char a[] = {192,12, 0,1, 0,1, 0,0,0,10, 0,4, 192,0,2,1};
    memcpy(p + len, a, sizeof(a));
    unsigned n = len + sizeof(a);
    for (unsigned i = 0; i < n; i++)
        assert(dns_reply(p, i, q, len, &answer) == DNS_INVALID);
    assert(dns_reply(p, n, q, len, &answer) == DNS_OK && answer.count == 1 && answer.ttl == 10);
    assert(!strcmp(answer.name, "example.test") && net_get32(answer.addresses[0]) == 0xc0000201);
    const unsigned offsets[] = {0, 5, 13, len-1, len-3, len+5, len+11};
    for (unsigned i = 0; i < sizeof(offsets)/sizeof(*offsets); i++) {
        p[offsets[i]] ^= 1;
        assert(dns_reply(p, n, q, len, &answer) == DNS_INVALID);
        p[offsets[i]] ^= 1;
    }
    p[len+1] = len;
    assert(dns_reply(p, n, q, len, &answer) == DNS_INVALID);
    p[len+1] = 20; // unrelated owner "test"
    assert(dns_reply(p, n, q, len, &answer) == DNS_NODATA);
    p[len+1] = 12;
    p[len+3] = DNS_CNAME;
    p[len+11] = 2;
    p[len+12] = 192;
    p[len+13] = 12;
    assert(dns_reply(p, n-2, q, len, &answer) == DNS_INVALID);
    p[2] |= 2;
    assert(dns_reply(p, len, q, len, &answer) == DNS_TRUNCATED);
    p[0]++;
    assert(dns_reply(p, len, q, len, &answer) == DNS_INVALID);
}

static void dhcp_tests(void) {
    unsigned char p[512] = {2,1,6};
    const unsigned char mac[] = {2,0,0,0,0,1};
    memcpy(p + 28, mac, 6);
    net_put32(p + 4, 0x12345678);
    net_put32(p + 16, 0x0a01020a);
    net_put32(p + 236, 0x63825363);
    const unsigned char options[] = {
        53,1,5, 54,4,10,1,2,1, 1,4,255,255,255,0, 3,4,10,1,2,1,
        6,8,10,1,2,2,10,1,2,3, 51,4,0,0,0,80, 255
    };
    memcpy(p + 240, options, sizeof(options));
    unsigned n = 240 + sizeof(options);
    struct dhcp_offer offer;
    for (unsigned i = 0; i < n; i++)
        assert(!dhcp_parse(p, i, 0x12345678, mac, &offer));
    assert(dhcp_parse(p, n, 0x12345678, mac, &offer) == ACK);
    assert(offer.t1 == 40 && offer.t2 == 70 && offer.dns[1] == 0x0a010203);
    const unsigned offsets[] = {0, 1, 2, 4, 28, 236, 241, 252, 259, 262, 272};
    for (unsigned i = 0; i < sizeof(offsets)/sizeof(*offsets); i++) {
        p[offsets[i]] ^= 1;
        assert(!dhcp_parse(p, n, 0x12345678, mac, &offer));
        p[offsets[i]] ^= 1;
    }
    unsigned char extra[] = {58,4,0,0,0,73, 255};
    memcpy(p + n-1, extra, sizeof(extra));
    assert(!dhcp_parse(p, n+6, 0x12345678, mac, &offer));
    p[n-1] = 51;
    assert(!dhcp_parse(p, n+6, 0x12345678, mac, &offer));
    p[n-1] = 52;
    assert(!dhcp_parse(p, n+6, 0x12345678, mac, &offer));
    p[242] = NAK;
    p[249] = 255;
    assert(dhcp_parse(p, 250, 0x12345678, mac, &offer) == NAK);
}

int main(void) {
    dns_tests();
    dhcp_tests();
    puts("NETWORK_CODECS_OK");
    return 0;
}
