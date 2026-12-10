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

int main(void) {
    int status = exchange("udp");
    if (status) return status;
    print("UDP_ROUNDTRIP_OK\n");
    status = exchange("tcp");
    if (status) return 10 + status;
    print("TCP_ROUNDTRIP_OK\n");
    return 0;
}
