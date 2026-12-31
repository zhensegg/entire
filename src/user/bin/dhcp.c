#include "entire/dns.h"
#include "lib/lib.h"

static void number(unsigned n) {
    char text[12];
    format_unsigned(n, text);
    print(text);
}

static void ip(unsigned n) {
    char text[16];
    format_ipv4(n, text);
    print(text);
}

int main(int argc, char** argv) {
    unsigned op = NET_STATUS;
    if (argc == 2 && !strcmp(argv[1], "start")) op = NET_START;
    else if (argc == 2 && !strcmp(argv[1], "renew")) op = NET_RENEW;
    else if (argc == 2 && !strcmp(argv[1], "release")) op = NET_RELEASE;
    else if (argc == 2 && !strcmp(argv[1], "static")) op = NET_STATIC;
    else if (argc != 1 && (argc != 2 || strcmp(argv[1], "status"))) {
        print("usage: dhcp [status|start|renew|release|static]\n");
        return 1;
    }
    if (op && network_control(op, NULL)) {
        print("dhcp: check root privileges, current state and CPU random source\n");
        return 1;
    }
    struct network_info ni;
    for (unsigned i = 0; ; i++) {
        if (network_control(NET_STATUS, &ni)) return 1;
        if (op != NET_START || ni.address || i == 150) break;
        sleep(100);
    }
    const char* states[] = {"static","down","selecting","requesting","probing","bound","renewing","rebinding"};
    print("dhcp: "); print(states[ni.state]); print(" ip="); ip(ni.address);
    print(" mask="); ip(ni.mask); print(" gw="); ip(ni.gateway);
    if (ni.server) { print(" server="); ip(ni.server); }
    if (ni.lease) {
        print(" lease="); number(ni.lease);
        print(" t1="); number(ni.renew);
        print(" t2="); number(ni.rebind);
    }
    for (int i = 0; i < DNS_SERVERS && ni.dns[i]; i++) {
        print(ni.pinned ? " pinned-dns=" : " dns="); ip(ni.dns[i]);
    }
    print("\n");
    return op == NET_START && !ni.address;
}
