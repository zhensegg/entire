#include "entire/springtrap.h"
#include "lib/lib.h"

// Fixed concurrency plus a bounded listen queue. Each worker owns the
// accepted file until its entire request scope has stopped using it.
#define CLIENTS 16
#define REQUEST_MS 2000

static int listener;

static void respond(void* context) {
    int fd = *(int*)context;
    char request[2048];
    unsigned used = 0;
    const char* response = "HTTP/1.1 431 Request Header Fields Too Large\r\n"
                           "Connection: close\r\nContent-Length: 0\r\n\r\n";
    while (used < sizeof(request)) {
        int n = read(fd, request + used, sizeof(request) - used);
        if (n <= 0) return;
        unsigned start = used > 3 ? used - 3 : 0;
        used += n;
        unsigned i = start;
        while (i + 4 <= used && memcmp(request + i, "\r\n\r\n", 4)) i++;
        if (i + 4 > used) continue;
        static const char route[] = "GET /health HTTP/1.1\r\n";
        if (used >= sizeof(route) - 1 && !memcmp(request, route, sizeof(route) - 1))
            response = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: text/plain\r\n"
                       "Content-Length: 3\r\n\r\nok\n";
        else
            response = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        break;
    }
    unsigned remaining = strlen(response);
    while (remaining) {
        int n = write(fd, response, remaining);
        if (n <= 0) return;
        response += n;
        remaining -= n;
    }
}

static void serve(void* arg) {
    (void)arg;
    while (!st_cancelled() && !service_stopping()) {
        int fd = st_accept(listener, 0);
        if (fd < 0) {
            if (service_stopping()) break;
            if (fd == ST_CANCELLED) return;
            // Do not spin on resource exhaustion.
            if (st_sleep(100)) return;
            continue;
        }
        int result = st_scope_timeout(respond, &fd, REQUEST_MS);
        close(fd);
        if (result == ST_CANCELLED) return;
        if (result == -1) st_sleep(100);
    }
}

int main(void) {
    if (!service_identity(getuid()) || geteuid() != getuid() || getgid() != getuid()) {
        print("healthd requires service=healthd\n");
        return 1;
    }
    listener = open("/net/tcp/ctl");
    static const char command[] = "listen 8080 64";
    if (listener < 0 || write(listener, command, sizeof(command) - 1) != sizeof(command) - 1 ||
        st_init(ST_AUTO)) return 2;
    for (unsigned i = 0; i < CLIENTS; i++) if (!st_spawn(serve, NULL)) return 3;
    if (service_ready()) return 4;
    char line[] = "healthd: ready port=8080 uid=00000\n";
    unsigned id = getuid();
    for (unsigned i = 0; i < 5; i++, id /= 10)
        line[sizeof(line) - 3 - i] = '0' + id % 10;
    print(line);
    return st_run() || st_shutdown() || close(listener);
}
