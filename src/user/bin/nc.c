#include "entire/dns.h"
#include "../../lib/lib.h"

static int atoi(const char* str) {
    int r = 0;
    while (*str >= '0' && *str <= '9') {
        r = r * 10 + (*str - '0');
        str++;
    }
    return r;
}

// Decimal int to string (positive values).
static void uitoa(unsigned int val, char* out) {
    char tmp[12];
    int i = 0;
    if (val == 0) { out[0] = '0'; out[1] = 0; return; }
    while (val > 0) { tmp[i++] = '0' + (val % 10); val /= 10; }
    for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
    out[i] = 0;
}

static int contains(const char* hay, const char* needle) {
    int hl = strlen(hay), nl = strlen(needle);
    if (!nl) return 1;
    if (nl > hl) return 0;
    for (int i = 0; i <= hl - nl; i++) {
        int j;
        for (j = 0; j < nl; j++) if (hay[i + j] != needle[j]) break;
        if (j == nl) return 1;
    }
    return 0;
}

// Build "tcp/N/ctl" or "tcp/N/data" or "connect IP PORT" style strings.
static void path_of(char* out, const char* head, int id, const char* tail) {
    char num[12];
    uitoa((unsigned int)id, num);
    int i = 0;
    for (int j = 0; head[j]; j++, i++) out[i] = head[j];
    for (int j = 0; num[j]; j++, i++) out[i] = num[j];
    for (int j = 0; tail[j]; j++, i++) out[i] = tail[j];
    out[i] = 0;
}

static void connect_cmd(char* out, const char* ip, int port) {
    char num[12];
    uitoa((unsigned int)port, num);
    const char* pre = "connect ";
    const char* sp = " ";
    int i = 0;
    for (int j = 0; pre[j]; j++, i++) out[i] = pre[j];
    for (int j = 0; ip[j]; j++, i++) out[i] = ip[j];
    for (int j = 0; sp[j]; j++, i++) out[i] = sp[j];
    for (int j = 0; num[j]; j++, i++) out[i] = num[j];
    out[i] = 0;
}

static void announce_cmd(char* out, int port) {
    char num[12];
    uitoa((unsigned int)port, num);
    const char* pre = "announce ";
    int i = 0;
    for (int j = 0; pre[j]; j++, i++) out[i] = pre[j];
    for (int j = 0; num[j]; j++, i++) out[i] = num[j];
    out[i] = 0;
}

// Poll tcp/N/ctl until the state name shows up (or timeout_ms elapses).
static int wait_tcp_state(int id, const char* state, int timeout_ms) {
    char path[24];
    path_of(path, "/net/tcp/", id, "/ctl");
    unsigned int waited = 0;
    while (waited < (unsigned int)timeout_ms) {
        int fd = open(path);
        if (fd < 0) return -1;
        char buf[160];
        int n = read(fd, buf, 159);
        close(fd);
        if (n > 0) {
            buf[n] = 0;
            if (contains(buf, state)) return 0;
        }
        sleep(50);
        waited += 50;
    }
    return -1;
}

static int client(const char* ip, int port, const char* data) {
    if (strlen(ip) > 15 || port < 1 || port > 65535) return 1;
    int control = open("/net/tcp/ctl");
    if (control < 0) { print("nc: no tcp\n"); return 1; }
    char buf[64];
    int n = read(control, buf, 63);
    if (n <= 0) return 1;
    buf[n] = 0;
    int id = atoi(buf + 3);

    char path[24];
    print("nc: connecting to ");
    print(ip);
    print(" port\n");
    char cmd[48];
    connect_cmd(cmd, ip, port);
    if (write(control, cmd, strlen(cmd)) <= 0) { print("nc: connect failed\n"); close(control); return 1; }

    if (wait_tcp_state(id, "ESTAB", 3000) < 0) { print("nc: connection failed/timeout\n"); return 1; }

    path_of(path, "/net/tcp/", id, "/data");
    int fd = open(path);
    close(control);
    if (fd < 0) { print("nc: no data fd\n"); return 1; }

    if (data) write(fd, data, strlen(data));

    char rb[1024];
    for (;;) {
        n = read(fd, rb, 1024);
        if (n <= 0) break;
        write(1, rb, n);
    }
    close(fd);
    return 0;
}

static int server(int port) {
    int control = open("/net/tcp/ctl");
    if (control < 0) { print("nc: no tcp\n"); return 1; }
    char buf[64];
    int n = read(control, buf, 63);
    if (n <= 0) return 1;
    buf[n] = 0;
    int id = atoi(buf + 3);

    char path[24];
    char cmd[48];
    announce_cmd(cmd, port);
    print("nc: listening\n");
    if (write(control, cmd, strlen(cmd)) <= 0) { print("nc: announce failed\n"); close(control); return 1; }

    if (wait_tcp_state(id, "ESTAB", 10000) < 0) { print("nc: no connection\n"); return 1; }

    path_of(path, "/net/tcp/", id, "/data");
    int fd = open(path);
    close(control);
    if (fd < 0) return 1;

    char rb[1024];
    for (;;) {
        n = read(fd, rb, 1024);
        if (n <= 0) break;
        write(1, rb, n);      // log to console
        write(fd, rb, n);     // echo back to peer
    }
    close(fd);
    print("nc: closed\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "-l") == 0) {
        return server(atoi(argv[2]));
    }
    if (argc >= 3) {
        char addr[16];
        if (resolve_ipv4(argv[1], addr)) { print("nc: resolution failed\n"); return 1; }
        return client(addr, atoi(argv[2]), argc >= 4 ? argv[3] : 0);
    }
    print("usage: nc HOST PORT [DATA]   or   nc -l PORT\n");
    return 1;
}