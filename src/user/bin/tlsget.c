#include "entire/dns.h"
#include "entire/tls.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "abi/stack.h"

static int request(struct tls* t, int fd, const char* name) {
    int result = tls_handshake(t, fd, 10000);
    if (result) {
        print(result == TLS_VERIFY_FAILED ? "tlsget: certificate rejected\n" :
              result == TLS_TIMEOUT ? "tlsget: timed out\n" : "tlsget: handshake failed\n");
        return 1;
    }
    char data[1024] = "GET /health HTTP/1.1\r\nHost: ";
    strcat(data, name);
    strcat(data, "\r\nConnection: close\r\n\r\n");
    if (tls_write(t, data, strlen(data), 5000) < 0) return 1;
    unsigned total = 0;
    unsigned long until = raw_syscall0(SYS_MONOTONIC_MS) + 10000;
    for (;;) {
        unsigned long now = raw_syscall0(SYS_MONOTONIC_MS);
        if (now >= until) return 1;
        int n = tls_read(t, data, sizeof(data), until - now);
        if (!n) return !total;
        // A verified server can still send arbitrary terminal control codes.
        for (int i = 0; i < n; i++) {
            unsigned char c = data[i];
            if ((c < 32 && c != '\n' && c != '\r' && c != '\t') || c >= 127) data[i] = '?';
        }
        if (n < 0 || (total += n) > 1024*1024 || write(1, data, n) != n) {
            print("tlsget: incomplete response\n");
            return 1;
        }
    }
}

static int endpoint(const char* ip, const char* port) {
    for (int octet = 0; octet < 4; octet++) {
        const char* first = ip;
        unsigned n = 0;
        while (*ip >= '0' && *ip <= '9') {
            n = n * 10 + (*ip++ - '0');
            if (n > 255) return 0;
        }
        if (ip == first || (ip - first > 1 && *first == '0')) return 0;
        if (octet < 3 && *ip++ != '.') return 0;
    }
    if (*ip || *port == '0') return 0;
    unsigned n = 0;
    while (*port >= '0' && *port <= '9') {
        n = n * 10 + (*port++ - '0');
        if (n > 65535) return 0;
    }
    return n && !*port;
}

int main(int argc, char** argv) {
    char addr[16];
    if ((argc != 5 && argc != 7) ||
        (strcmp(argv[1], "-") && !endpoint(argv[1], argv[2]))) {
        print("usage: tlsget IP|- PORT DNS-NAME CA-FILE [CERT KEY]\n");
        return 1;
    }
    if (!strcmp(argv[1], "-")) {
        if (resolve_ipv4(argv[3], addr) || !endpoint(addr, argv[2])) {
            print("tlsget: resolution failed\n");
            return 1;
        }
    } else strcpy(addr, argv[1]);
    static const char* const protocols[] = {"http/1.1", NULL};
    struct tls_options options = {
        .hostname = argv[3], .ca = argv[4], .alpn = protocols,
        .certificate = argc == 7 ? argv[5] : NULL, .key = argc == 7 ? argv[6] : NULL
    };
    struct tls* t = tls_create(&options);
    if (!t) {
        print("tlsget: TLS initialization failed\n");
        return 1;
    }
    int result = 1, ctl = open("/net/tcp/ctl");
    char command[40] = "connect ", id[24] = {0}, path[40] = "/net/tcp/";
    strcat(command, addr);
    strcat(command, " ");
    strcat(command, argv[2]);
    int n = ctl >= 0 ? read(ctl, id, sizeof(id)-1) : -1;
    if (n >= 5 && write(ctl, command, strlen(command)) == (int)strlen(command)) {
        id[n-1] = 0;
        strcat(path, id+3);
        strcat(path, "/data");
        int fd = open(path);
        if (fd >= 0) {
            result = request(t, fd, argv[3]);
            tls_disconnect(t, 1000);
            close(fd);
        }
    }
    if (ctl >= 0) close(ctl);
    tls_destroy(t);
    return result;
}
