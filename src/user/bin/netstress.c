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

#define UDP_FLOWS 32
#define UDP_PACKETS 18

static int udp_queue_test(int ring) {
    int sockets[UDP_FLOWS];
    for (int i = 0; i < UDP_FLOWS; i++) {
        sockets[i] = connect_socket("udp");
        char tag = i;
        if (sockets[i] < 0 || io(ring, URING_OP_WRITE, sockets[i], &tag, 1) != 1) return 1;
    }
    int control = connect_socket("udp");
    if (control < 0 || io(ring, URING_OP_WRITE, control, "queue", 5) != 5) return 2;

    char packet[1472];
    // The host queues a burst on every socket while the guest waits here.
    if (io(ring, URING_OP_READ, control, packet, sizeof(packet)) != 1 || packet[0] != 'Q')
        return 3;
    for (int i = 0; i < UDP_FLOWS; i++) {
        for (int seq = 0; seq < UDP_PACKETS; seq++) {
            int size = seq == 0 ? 0 : (seq == 1 ? 2 : 1200 + seq);
            int read_size = seq == 2 ? 11 : sizeof(packet);
            int expected = size < read_size ? size : read_size;
            int n = read(sockets[i], packet, read_size);
            if (n != expected) return 4;
            if (n && (packet[0] != i || packet[1] != seq)) return 5;
            for (int j = 2; j < n; j++) {
                if ((unsigned char)packet[j] != (i ^ seq ^ 255)) return 6;
            }
        }
        if (read(sockets[i], packet, sizeof(packet)) >= 0) return 7;
        if (i) close(sockets[i]);
    }

    if (io(ring, URING_OP_WRITE, control, "full", 4) != 4 ||
        io(ring, URING_OP_READ, control, packet, sizeof(packet)) != 1 || packet[0] != 'F')
        return 8;
    int count = 0, n;
    while ((n = read(sockets[0], packet, sizeof(packet))) >= 0) {
        if (n != sizeof(packet) || (unsigned char)packet[0] != count) return 9;
        count++;
    }
    // 64 pages fit two MTU-sized datagrams each. The rest were dropped.
    if (count != 128) return 10;

    struct system_info queued, released;
    if (io(ring, URING_OP_WRITE, control, "again", 5) != 5 ||
        io(ring, URING_OP_READ, control, packet, sizeof(packet)) != 1 || packet[0] != 'R' ||
        read(sockets[0], packet, sizeof(packet)) != 1 || packet[0] != 'R')
        return 11;
    // The host left a second datagram unread on the same socket.
    if (get_system_info(&queued) < 0 || close(sockets[0]) < 0 ||
        get_system_info(&released) < 0 || queued.memory_used_kib != released.memory_used_kib + 4)
        return 12;
    close(control);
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
    if (io(ring, URING_OP_WRITE, fd, stream, STREAM_BYTES) != STREAM_BYTES) return 4;
    char byte;
    if (io(ring, URING_OP_READ, fd, &byte, 1) != 0) return 5;
    close(fd);
    return 0;
}

#define CONNECTIONS 32
#define FLOW_BYTES (32 * 1024 + 37)

static ptrdiff_t set_break(uintptr_t address) {
    ptrdiff_t result;
    asm volatile("int $0x80" : "=a"(result) : "a"(20), "b"(address) : "memory");
    return result;
}

static int write_under_pressure(int fd) {
    uintptr_t base = set_break(0);
    uintptr_t end = base;
    // Leave only a few frames for a send queue that needs more than thirty.
    while (set_break(end + 1024 * 1024) != -1) end += 1024 * 1024;
    while (set_break(end + 4096) != -1) end += 4096;
    if (end < base + 4 * 4096 || set_break(end - 4 * 4096) < 0) return -1;

    int prefix = write(fd, stream, 4093);
    int partial = prefix == 4093 ? write(fd, stream + prefix, STREAM_BYTES - prefix) : -1;
    if (set_break(base) < 0 || partial <= 0 || partial >= STREAM_BYTES - prefix) return -1;
    int accepted = prefix + partial;
    return write(fd, stream + accepted, STREAM_BYTES - accepted) == STREAM_BYTES - accepted ? 0 : -1;
}

static int concurrent_tcp_test(int ring) {
    int sockets[CONNECTIONS];
    for (int i = 0; i < CONNECTIONS; i++) {
        sockets[i] = connect_socket("tcp");
        char tag = i;
        if (sockets[i] < 0 || io(ring, URING_OP_WRITE, sockets[i], &tag, 1) != 1) return 1;
    }
    for (int i = 0; i < CONNECTIONS; i++) {
        char ready;
        if (io(ring, URING_OP_READ, sockets[i], &ready, 1) != 1 || ready != i) return 2;
        stream[0] = i;
        if (write(sockets[i], stream, FLOW_BYTES) != FLOW_BYTES) return 3;
    }
    for (int i = 0; i < CONNECTIONS; i++) {
        char receipt;
        if (io(ring, URING_OP_READ, sockets[i], &receipt, 1) != 1 || receipt != i + 32) return 4;
        if (i) close(sockets[i]);
    }
    int drain = connect_socket("tcp");
    if (drain < 0 || io(ring, URING_OP_WRITE, drain, "go", 2) != 2) return 5;
    // Append across a partially filled page, then drop the last file reference.
    stream[0] = 0;
    if (write_under_pressure(drain) < 0 || close(drain) < 0) return 6;
    // Keep the guest running until the host sees the full stream and its FIN.
    char receipt;
    if (io(ring, URING_OP_READ, sockets[0], &receipt, 1) != 1 || receipt != 'D') return 7;
    close(sockets[0]);
    return 0;
}

int main(void) {
    int ring = uring_create(1);
    if (ring < 0) return 1;
    int status = udp_test(ring);
    if (status) return 10 + status;
    print("UDP_STRESS_OK\n");
    status = udp_queue_test(ring);
    if (status) return 50 + status;
    print("UDP_QUEUE_OK\n");
    status = tcp_test(ring);
    if (status) return 20 + status;
    print("TCP_STRESS_OK\n");
    status = concurrent_tcp_test(ring);
    if (status) return 30 + status;
    print("TCP_CONCURRENT_OK\n");
    uring_free(ring);
    return 0;
}
