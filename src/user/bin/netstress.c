#include "../../lib/lib.h"

#define STREAM_BYTES (128 * 1024)
static char stream[STREAM_BYTES];

static int io(int ring, int op, int fd, char* buf, int size) {
    struct uring_sqe sqe = { .op = op, .fd = fd, .buf = buf, .len = size };
    struct uring_cqe result;
    if (uring_submit(ring, &sqe) < 0 || uring_wait(ring, &result, 1, 6000) != 1) return -1;
    return result.res;
}

static int connect_socket(const char* proto) {
    char path[32] = "/net/";
    strcat(path, proto);
    strcat(path, "/ctl");
    int ctl = open(path);
    if (ctl < 0) return -1;
    char id[24] = {0};
    char command[] = "connect 10.0.2.2 15555";
    int length = read(ctl, id, sizeof(id) - 1);
    int fd = -1;
    if (length >= 5 && write(ctl, command, sizeof(command) - 1) > 0) {
        id[length - 1] = 0;
        strcpy(path + strlen(path) - 3, id + 3);
        strcat(path, "/data");
        fd = open(path);
    }
    close(ctl);
    return fd;
}

static int udp_test(int ring) {
    int fd = connect_socket("udp");
    if (fd < 0 || io(ring, URING_OP_WRITE, fd, "go", 2) != 2) return 1;
    char packet[480];
    for (int group = 0; group < 16; group++) {
        unsigned int seen = 0;
        for (int i = 0; i < (group == 0 ? 15 : 16); i++) {
            if (io(ring, URING_OP_READ, fd, packet, sizeof(packet)) != sizeof(packet)) return 2;
            unsigned int index = (unsigned char)packet[2];
            if (packet[0] != 'S' || packet[1] != 'T' || index / 16 != (unsigned int)group) return 3;
            if (group == 0 && i < 3 && index != (i == 0 ? 0u : (i == 1 ? 3u : 2u))) return 4;
            if (seen & (1u << (index % 16))) return 5;
            seen |= 1u << (index % 16);
            for (unsigned int j = 3; j < sizeof(packet); j++) {
                if ((unsigned char)packet[j] != (index ^ 255)) return 6;
            }
        }
        if (seen != (group == 0 ? 0xfffdu : 0xffffu)) return 7;
        char ack = group;
        if (io(ring, URING_OP_WRITE, fd, &ack, 1) != 1) return 8;
    }
    close(fd);
    return 0;
}

static int tcp_test(int ring) {
    int fd = connect_socket("tcp");
    if (fd < 0 || io(ring, URING_OP_WRITE, fd, "go", 2) != 2) return 1;
    sleep(1200); // Keep the receiver idle long enough to fill its TCP receive queue.
    for (int offset = 0; offset < STREAM_BYTES;) {
        int n = io(ring, URING_OP_READ, fd, stream + offset, STREAM_BYTES - offset);
        if (n <= 0) return 2;
        for (int i = offset; i < offset + n; i++) {
            if ((unsigned char)stream[i] != ((i ^ (i >> 8)) & 255)) return 3;
        }
        offset += n;
    }
    for (int offset = 0; offset < STREAM_BYTES;) {
        int n = io(ring, URING_OP_WRITE, fd, stream + offset, STREAM_BYTES - offset);
        if (n <= 0) return 4;
        offset += n;
    }
    char byte;
    if (io(ring, URING_OP_READ, fd, &byte, 1) != 0) return 5;
    close(fd);
    return 0;
}

int main(void) {
    int ring = uring_create(1);
    if (ring < 0) return 1;
    int status = udp_test(ring);
    if (status) return 10 + status;
    print("UDP_STRESS_OK\n");
    status = tcp_test(ring);
    if (status) return 20 + status;
    print("TCP_STRESS_OK\n");
    uring_free(ring);
    return 0;
}
