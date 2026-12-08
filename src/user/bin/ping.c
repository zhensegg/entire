#include "../../lib/lib.h"

int main(int argc, char** argv) {
    if (argc < 2) {
        print("usage: ping A.B.C.D\n");
        return 1;
    }

    int fd = open("/net/icmp/ctl");
    if (fd < 0) {
        print("ping: no /net/icmp/ctl\n");
        return 1;
    }

    char cmd[64];
    int i;
    for (i = 0; i < 5 && "ping "[i]; i++) cmd[i] = "ping "[i]; // "ping "
    for (int j = 0; argv[1][j] && i < 62; j++, i++) cmd[i] = argv[1][j];
    cmd[i++] = '\n';
    cmd[i] = 0;

    if (write(fd, cmd, i) <= 0) {
        print("ping: invalid ip\n");
        close(fd);
        return 1;
    }

    char buf[128];
    int n = read(fd, buf, 127);
    if (n > 0) {
        buf[n] = 0;
        print(buf);
    }
    close(fd);
    return 0;
}