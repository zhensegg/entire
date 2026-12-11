#include "../../lib/lib.h"

static int submit(int ring, int op, int fd, char* buf, int size) {
    struct uring_sqe sqe = { .op = op, .fd = fd, .buf = buf, .len = size };
    return uring_submit(ring, &sqe);
}

static int send_marker(int ring, int fd, char* text) {
    struct uring_cqe result;
    int len = strlen(text);
    return submit(ring, URING_OP_WRITE, fd, text, len) == 0 &&
           uring_wait(ring, &result, 1, 1500) == 1 && result.res == len;
}

static int exchange(const char* proto) {
    char path[32] = "/net/";
    strcat(path, proto);
    strcat(path, "/ctl");
    int ctl = open(path);
    int other = open(path);
    char id[24] = {0}, second[24] = {0};
    if (ctl < 0 || other < 0 || read(ctl, id, 23) < 5 || read(other, second, 23) < 5 ||
        !strcmp(id, second)) return 1;
    close(other);

    const int high_ctl = 1 << 20;
    if (dup2(ctl, high_ctl) != high_ctl || close(ctl) < 0) return 10;
    ctl = high_ctl;

    char connect[] = "connect 10.0.2.2 15555";
    int reader = uring_create(1), writer = uring_create(1);
    if (!send_marker(writer, ctl, connect)) return 2;
    id[strlen(id) - 1] = 0;
    strcpy(path, "/net/");
    strcat(path, proto);
    strcat(path, "/");
    strcat(path, id + 3);
    strcat(path, "/data");
    int child = fork();
    if (child == 0) {
        int inherited = open(path);
        if (inherited < 0) exit(1);
        close(inherited);
        close(ctl);
        exit(open(path) < 0 ? 0 : 1);
    }
    if (child < 0 || wait(child) != 0) return 9;
    int fd = open(path);
    close(ctl);
    if (fd < 0) return 3;

    struct uring_cqe result;
    char buf[32];
    if (!send_marker(writer, fd, "start")) return 4;
    if (submit(reader, URING_OP_READ, fd, buf, sizeof(buf)) < 0 ||
        uring_wait(reader, &result, 1, 0) != 0 ||
        uring_wait(reader, &result, 1, 200) != 0) return 5;
    if (!send_marker(writer, fd, "reply")) return 6;
    close(fd); // The pending SQE now owns the last reference.
    if (uring_wait(reader, &result, 1, 2000) != 1 || result.res != 4 ||
        memcmp(buf, "pong", 4)) return 7;
    uring_free(reader);
    uring_free(writer);
    if (open(path) >= 0) return 8;
    return 0;
}

// Keep low IDs occupied while exchange exercises fork, dup2 and pending I/O.
#define HELD_SOCKETS 300
static int sockets[HELD_SOCKETS];
static char listing[16384];

static int socket_table_test(void) {
    for (int i = 0; i < HELD_SOCKETS; i++) {
        sockets[i] = open("/net/tcp/ctl");
        if (sockets[i] < 0) return 1;
    }
    char id[24] = {0};
    int last = sockets[HELD_SOCKETS - 1];
    if (read(last, id, sizeof(id) - 1) != 7 || strcmp(id, "id=299\n")) return 2;
    char tiny[2] = {'x', 'y'};
    if (listdir("/net/tcp", tiny, 1, 0) >= 0 || tiny[0] || tiny[1] != 'y') return 3;
    if (listdir("/net/tcp", listing, sizeof(listing), 1) < 0) return 4;
    const char* suffix = "/net/tcp/299/data\n";
    int n = strlen(listing);
    if (n <= 2048 || strcmp(listing + n - strlen(suffix), suffix)) return 5;

    char announce[] = "announce 5555";
    if (write(sockets[17], announce, sizeof(announce) - 1) < 0 ||
        write(last, announce, sizeof(announce) - 1) >= 0) return 6;
    if (close(sockets[17]) < 0 || write(last, announce, sizeof(announce) - 1) < 0) return 7;
    sockets[17] = open("/net/tcp/ctl");
    if (read(sockets[17], id, sizeof(id) - 1) != 6 || memcmp(id, "id=17\n", 6)) return 8;
    return 0;
}

int main(void) {
    int status = exchange("udp");
    if (status) return status;
    print("UDP_ROUNDTRIP_OK\n");
    status = socket_table_test();
    if (status) return 30 + status;
    status = exchange("tcp");
    if (status) return 10 + status;
    for (int i = 0; i < HELD_SOCKETS; i++) close(sockets[i]);
    print("TCP_TABLE_OK\n");
    print("TCP_ROUNDTRIP_OK\n");
    return 0;
}
