#ifndef ABI_URING_H
#define ABI_URING_H

#define URING_MAX_RINGS 64
#define URING_MAX_SQES 32
#define URING_CANCELLED (-5)
#define URING_TIMED_OUT (-3)
#define URING_PENDING (-2)

enum {
    SYS_URING_CREATE = 100,
    SYS_URING_SUBMIT,
    SYS_URING_WAIT,
    SYS_URING_FREE,
    SYS_URING_PARK,
    SYS_URING_SUBMIT_TIMED,
    SYS_URING_TRY_WAIT,
    SYS_URING_CANCEL,
    SYS_URING_SUBMIT_SPRING,
    SYS_URING_SUBMIT_MANAGED
};

#define URING_OP_READ  0
#define URING_OP_WRITE 1
#define URING_OP_ACCEPT 2
// Apply native read/write validation and continue large pipe writes.
#define URING_F_STREAM 0x100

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
