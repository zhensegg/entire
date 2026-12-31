#include "entire/dns.h"
#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"

#define CHECK(x) do { if (!(x)) { print("NETWORK_FAIL " #x "\n"); exit(1); } } while (0)
static _Atomic unsigned completed;

static void parallel(void* arg) {
    char host[] = "worker00.test";
    unsigned id = (uintptr_t)arg;
    host[6] += id / 10;
    host[7] += id % 10;
    char address[16];
    CHECK(!resolve_ipv4(host, address) && !strcmp(address, "192.0.2.77"));
    completed++;
}

static void wait_dns(unsigned server) {
    struct network_info info;
    for (int i = 0; i < 400; i++) {
        CHECK(!network_control(NET_STATUS, &info));
        if (info.dns[0] == server && !!server == !!info.address) return;
        sleep(100);
    }
    CHECK(0);
}

int main(void) {
    struct network_info ni;
    CHECK(geteuid() && network_control(NET_RELEASE, NULL) < 0);
    CHECK(network_control(NET_RESOLVERS, &ni) < 0 && network_control(NET_STATUS, NULL) < 0);
    CHECK(!network_control(NET_STATUS, &ni) && ni.address == 0x0a170037 &&
          ni.gateway == 0x0a170001 && ni.mask == 0xffffff00 && ni.dns[0] == 0x0a170002);
    int ctl = open("/net/udp/ctl");
    CHECK(ctl >= 0 && write(ctl, "announce 68", 11) < 0);
    close(ctl);
    print("NETWORK_BOUND_OK\n");
    struct dns_answer r;
    CHECK(!dns_lookup("alias.test", DNS_A, &r, 5000));
    CHECK(!strcmp(r.name, "real.test") && r.count == 2 && r.ttl == 30);
    CHECK(!dns_lookup("alias.test", DNS_A, &r, 5000) && r.ttl <= 30);
    CHECK(!dns_lookup("chain.test", DNS_A, &r, 5000) && !strcmp(r.name, "target.test"));
    CHECK(!dns_lookup("fallback.test", DNS_A, &r, 4000) && r.addresses[0][3] == 101);
    CHECK(dns_lookup("missing.test", DNS_A, &r, 4000) == DNS_NXDOMAIN && r.ttl == 20);
    CHECK(dns_lookup("missing.test", DNS_A, &r, 4000) == DNS_NXDOMAIN);
    CHECK(!dns_lookup("v6.test", DNS_AAAA, &r, 4000) && r.addresses[0][15] == 1);
    CHECK(!dns_lookup("77.2.0.192.in-addr.arpa", DNS_PTR, &r, 4000) && !strcmp(r.name, "real.test"));
    CHECK(!dns_lookup("stream.test", DNS_A, &r, 5000) && r.addresses[0][3] == 88);
    CHECK(dns_lookup("silent.test", DNS_A, &r, 400) == DNS_TIMEOUT);
    print("NETWORK_DNS_OK\n");
    CHECK(!st_init(4));
    for (unsigned i = 0; i < 24; i++) CHECK(st_spawn(parallel, (void*)(uintptr_t)i));
    CHECK(!st_run() && !st_shutdown() && completed == 24);
    print("NETWORK_SPRINGS_OK\n");
    wait_dns(0x0a170003);
    CHECK(!dns_lookup("alias.test", DNS_A, &r, 5000) && r.addresses[0][3] == 99);
    print("NETWORK_RENEW_OK\n");
    wait_dns(0);
    CHECK(dns_lookup("alias.test", DNS_A, &r, 500) == DNS_UNAVAILABLE);
    print("NETWORK_EXPIRED_OK\n");
    wait_dns(0x0a170002);
    CHECK(!network_control(NET_STATUS, &ni) && ni.address == 0x0a170038);
    print("NETWORK_RECOVERED_OK\n");
    return 0;
}
