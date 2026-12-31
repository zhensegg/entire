#include "../../lib/lib.h"

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    char buf[2048];
    int fd, n;

    fd = open("/net/eth0/status");
    if (fd < 0) {
        print("no /net/eth0/status\n");
        return 1;
    }
    n = read(fd, buf, 2047);
    if (n > 0) { buf[n] = 0; print(buf); }
    close(fd);

    fd = open("/net/arp");
    if (fd >= 0) {
        n = read(fd, buf, 2047);
        if (n > 0) { buf[n] = 0; print("arp:\n"); print(buf); }
        close(fd);
    }

    fd = open("/net/tcp");
    if (fd >= 0) {
        n = read(fd, buf, 2047);
        if (n > 0) { buf[n] = 0; print("tcp: "); print(buf); }
        close(fd);
    }

    fd = open("/net/udp");
    if (fd >= 0) {
        n = read(fd, buf, 2047);
        if (n > 0) { buf[n] = 0; print("udp: "); print(buf); }
        close(fd);
    }

    // A oneshot service must not unblock dependents without an address.
    struct network_info ni;
    return network_control(NET_STATUS, &ni) || !ni.address;
}