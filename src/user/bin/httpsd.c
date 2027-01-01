#include "entire/springtrap.h"
#include "entire/tls.h"
#include "lib/lib.h"
#include "lib/thread.h"
#include "lib/syscall_raw.h"

#define CLIENTS 4
#define TIMEOUT 5000
static int listener;
static const char* const protocols[] = { "http/1.1", NULL };

// Only one request per connection. No persistence, upgrades or request body.
static void respond(struct tls* t) {
    char request[2048];
    unsigned used = 0;
    unsigned long until = raw_syscall0(SYS_MONOTONIC_MS) + TIMEOUT;
    while (used < sizeof(request)) {
        unsigned long now = raw_syscall0(SYS_MONOTONIC_MS);
        if (now >= until) return;
        int n = tls_read(t, request + used, sizeof(request) - used, until - now);
        if (n <= 0) return;
        unsigned i = used > 3 ? used - 3 : 0;
        used += n;
        while (i + 4 <= used && memcmp(request+i, "\r\n\r\n", 4)) i++;
        if (i + 4 > used) continue;
        static const char route[] = "GET /health HTTP/1.1\r\n";
        const char* reply = used >= sizeof(route)-1 && !memcmp(request, route, sizeof(route)-1)
            ? "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 3\r\n\r\nok\n"
            : "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        tls_write(t, reply, strlen(reply), TIMEOUT);
        return;
    }
}

static void serve(void* arg) {
    struct tls* t = arg;
    while (!st_cancelled() && !service_stopping()) {
        int fd = st_accept(listener, 0);
        if (fd < 0) {
            if (service_stopping()) break;
            if (fd == ST_CANCELLED || st_sleep(50)) break;
            continue;
        }
        if (!tls_handshake(t, fd, TIMEOUT)) respond(t);
        tls_disconnect(t, 1000);
        close(fd);
    }
    tls_destroy(t);
}

int main(int argc, char** argv) {
    if (!service_identity(getuid()) || getuid() != geteuid()) return 1;
    struct tls_options options = {
        .server = 1, .certificate = "/etc/tls.crt", .key = "/etc/tls.key", .alpn = protocols
    };
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "mtls")) options.ca = "/etc/tls-ca.crt";
        else if (!strcmp(argv[i], "tls12")) options.allow_tls12 = 1;
        else return 1;
    }
    unsigned cpus = thread_cpu_count();
    if (st_init(cpus < CLIENTS ? cpus : CLIENTS)) return 2;
    for (unsigned i = 0; i < CLIENTS; i++) {
        struct tls* t = tls_create(&options);
        if (!t || !st_spawn(serve, t)) {
            print("httpsd: TLS initialization failed\n");
            return 3;
        }
    }
    listener = open("/net/tcp/ctl");
    static const char command[] = "listen 8443 32";
    if (listener < 0 || write(listener, command, sizeof(command)-1) != sizeof(command)-1 ||
        service_ready()) return 4;
    print("httpsd: ready port=8443\n");
    return st_run() || st_shutdown() || close(listener);
}
