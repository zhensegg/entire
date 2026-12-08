#include "../../lib/lib.h"

static void uitoa(unsigned int val, char* out) {
    char tmp[12];
    int i = 0;
    if (val == 0) { out[0] = '0'; out[1] = 0; return; }
    while (val > 0) { tmp[i++] = '0' + (val % 10); val /= 10; }
    for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
    out[i] = 0;
}

static void utox(unsigned int val, char* out) {
    char tmp[12];
    int i = 0;
    do { int d = val % 16; tmp[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); val /= 16; } while (val);
    for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
    out[i] = 0;
}

void print_num_line(const char* label, int val) {
    char num[16];
    uitoa((unsigned int)val, num);
    print(label);
    print(num);
    print("\n");
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    int p[2];
    if (pipe(p) < 0) { print("pipe failed\n"); return 1; }

    int pid = fork();
    if (pid == 0) {
        sleep(300);
        write(p[1], "hello-uring!", 12);
        close(p[1]);
        exit(0);
    }

    int ring = uring_create(8);
    if (ring < 0) { print("uring_create failed\n"); return 1; }
    print("ring=");
    {
        char num[16];
        uitoa((unsigned int)ring, num);
        print(num);
    }
    print("\n");

    char buf[64];
    memset(buf, 0, sizeof(buf));
    struct uring_sqe sqe;
    sqe.op = URING_OP_READ;
    sqe.fd = p[0];
    sqe.buf = buf;
    sqe.len = 16;
    sqe.uarg = 0xCAFE;

    if (uring_submit(ring, &sqe) < 0) { print("uring_submit failed\n"); return 1; }
    print("submitted async read, waiting for data...\n");

    struct uring_cqe cq[4];
    int n = uring_wait(ring, cq, 4, 3000);
    print_num_line("completions=", n);
    if (n > 0) {
        char u[20];
        print(" op=");
        uitoa(cq[0].op, u); print(u);
        print(" fd=");
        uitoa(cq[0].fd, u); print(u);
        print(" res=");
        uitoa((unsigned int)cq[0].res, u); print(u);
        print(" uarg=0x");
        utox(cq[0].uarg, u); print(u);
        print(" data='");
        print(buf);
        print("'\n");
    }

    wait(pid);
    uring_free(ring);
    return 0;
}