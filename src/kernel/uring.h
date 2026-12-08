#ifndef URING_H
#define URING_H

#define URING_MAX_RINGS 8
#define URING_MAX_SQES   32

#define URING_OP_READ  0
#define URING_OP_WRITE 1

struct uring_cqe {
    unsigned int op;
    unsigned int fd;
    int res;
    unsigned int uarg;
} __attribute__((packed));

struct uring_sqe {
    int op;
    int fd;
    void* buf;
    unsigned int len;
    unsigned int uarg;
} __attribute__((packed));

int uring_create(unsigned int entries);
int uring_submit(int ring_id, int op, int fd, void* user_buf, unsigned int len, unsigned int uarg);
int uring_wait(int ring_id, struct uring_cqe* cqes, int max, unsigned int timeout_ms);
int uring_free(int ring_id);

#endif