#include "../../lib/lib.h"
#include "entire/springtrap.h"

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

struct delayed_reply {
    int reader, fd, tick, sent;
};

static void tick(void* arg) {
    struct delayed_reply* test = arg;
    if (!st_sleep(20)) test->tick = 1;
}

// The same native worker must run the timer while the socket read is
// outstanding. The host checks the time between start and reply.
static void reply(void* arg) {
    struct delayed_reply* test = arg;
    struct uring_cqe result;
    if (!uring_wait(test->reader, &result, 1, 200) && test->tick &&
        write(test->fd, "reply", 5) == 5) test->sent = 1;
}

static void probe(void* arg) {
    struct delayed_reply* test = arg;
    char c;
    test->sent = write(test->fd, "probe", 5) == 5 && read(test->fd, &c, 1) == 1 && c == '!';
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
    struct delayed_reply test = {.reader = reader, .fd = fd};
    if (st_init(1) || !st_spawn(probe, &test) || st_run() || !test.sent) return 11;
    test.sent = 0;
    if (!send_marker(writer, fd, "start")) return 4;
    if (submit(reader, URING_OP_READ, fd, buf, sizeof(buf)) < 0 ||
        uring_wait(reader, &result, 1, 0) != 0) return 5;
    if (!st_spawn(reply, &test) || !st_spawn(tick, &test) ||
        st_run() || !test.sent || st_shutdown()) return 6;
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
static char listing[16384];

static int socket_table_test(const char* proto, int* held) {
    char dir[16] = "/net/", ctl_path[24];
    strcat(dir, proto);
    strcpy(ctl_path, dir);
    strcat(ctl_path, "/ctl");
    for (int i = 0; i < HELD_SOCKETS; i++) {
        held[i] = open(ctl_path);
        if (held[i] < 0) return 1;
    }
    char id[24] = {0};
    int last = held[HELD_SOCKETS - 1];
    if (read(last, id, sizeof(id) - 1) != 7 || strcmp(id, "id=299\n")) return 2;
    char tiny[2] = {'x', 'y'};
    if (listdir(dir, tiny, 1, 0) >= 0 || tiny[0] || tiny[1] != 'y') return 3;
    if (listdir(dir, listing, sizeof(listing), 1) < 0) return 4;
    char suffix[32];
    strcpy(suffix, dir);
    strcat(suffix, "/299/data\n");
    int n = strlen(listing);
    if (n <= 2048 || strcmp(listing + n - strlen(suffix), suffix)) return 5;

    char announce[] = "announce 5555";
    if (write(held[17], announce, sizeof(announce) - 1) < 0 ||
        write(last, announce, sizeof(announce) - 1) >= 0) return 6;
    if (!strcmp(proto, "udp")) {
        // An explicit close unbinds the port. The old ID still belongs to
        // the control file until its last reference is dropped.
        if (write(held[17], "close", 5) != 5 || write(last, announce, sizeof(announce) - 1) < 0)
            return 7;
        int other = open(ctl_path);
        if (other < 0 || read(other, id, sizeof(id) - 1) != 7 || strcmp(id, "id=300\n"))
            return 8;
        close(other);
        if (close(held[17]) < 0) return 9;
    } else {
        if (close(held[17]) < 0 || write(last, announce, sizeof(announce) - 1) < 0) return 7;
    }
    held[17] = open(ctl_path);
    if (read(held[17], id, sizeof(id) - 1) != 6 || memcmp(id, "id=17\n", 6)) return 9;
    return 0;
}

int main(void) {
    static int udp[HELD_SOCKETS], tcp[HELD_SOCKETS];
    int status = socket_table_test("udp", udp);
    if (status) return 40 + status;
    status = socket_table_test("tcp", tcp);
    if (status) return 30 + status;
    int child = fork();
    if (child == 0) {
        if (close(udp[8]) < 0 || open("/net/udp/8/data") >= 0) exit(1);
        exit(open("/net/tcp/0/data") >= 0 ? 0 : 2);
    }
    if (child < 0 || wait(child) != 0) return 50;
    // Replacing an inherited alias must revoke only the child's last
    // reference, without changing its parent's socket ownership.
    child = fork();
    if (child == 0) {
        int sink = open("/dev/null");
        if (sink < 0 || dup2(tcp[8], 4097) != 4097 || close(tcp[8])) exit(1);
        int fd = open("/net/tcp/8/data");
        if (fd < 0 || close(fd) || dup2(sink, 4097) != 4097) exit(2);
        if (open("/net/tcp/8/data") >= 0 || open("/net/udp/8/data") < 0) exit(3);
        exit(0);
    }
    if (child < 0 || wait(child)) return 51;
    int data = open("/net/tcp/8/data");
    if (data < 0 || close(data)) return 52;
    print("SOCKET_ALIAS_OK\n");
    status = exchange("udp");
    if (status) return status;
    for (int i = 0; i < HELD_SOCKETS; i++) close(udp[i]);
    print("UDP_TABLE_OK\n");
    print("UDP_ROUNDTRIP_OK\n");
    status = exchange("tcp");
    if (status) return 10 + status;
    for (int i = 0; i < HELD_SOCKETS; i++) close(tcp[i]);
    print("TCP_TABLE_OK\n");
    print("TCP_ROUNDTRIP_OK\nSPRING_NET_OK\n");
    return 0;
}
