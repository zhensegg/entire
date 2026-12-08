#ifndef ABI_URING_H
#define ABI_URING_H

#define URING_OP_READ  0
#define URING_OP_WRITE 1

struct uring_sqe {
    int op;
    int fd;
    void* buf;
    unsigned int len;
    unsigned int uarg;
} __attribute__((packed));

struct uring_cqe {
    unsigned int op;
    unsigned int fd;
    int res;
    unsigned int uarg;
} __attribute__((packed));

#endif
