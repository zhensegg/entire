#include "uring.h"
#include "kernel.h"
#include "task.h"
#include "../fs/fs.h"
#include "../memory/paging.h"
#include "../drivers/pit/pit.h"

// A simplified io_uring-like async I/O interface. There are no kernel-bound
// rings or mmap'd SQ/CQ. Instead:
//   - uring_create  reserves a submission ring (max URING_MAX_SQES entries)
//   - uring_submit  enqueues {op, fd, buf, len, uarg}; returns 0
//   - uring_wait    blocks until at least one submitted op is ready (using the
//                   fs P oll hook) plus optionally a timeout, executes it, and
//                   reports completions as an array of uring_cqe
//   - uring_free    releases the ring
// This mirrors the read-side contract of real io_uring (submit now, reap
// completions later) in a form that works on this no-MMU-for-DMABUF kernel.

struct uring_req {
    int op;
    int fd;
    void* user_buf;
    unsigned int len;
    unsigned int uarg;
    int state;     // 0 pending, 1 done
    int res;
};

struct uring {
    int used;
    struct uring_req q[URING_MAX_SQES];
    int cnt;
};

static struct uring rings[URING_MAX_RINGS];

static int validate_user_ptr(const void* ptr, unsigned int size) {
    unsigned int addr = (unsigned int)ptr;
    if (addr < 0x01000000) return 0;
    if (addr + size < addr) return 0;
    unsigned int start_page = addr / 4096;
    unsigned int end_page = size == 0 ? start_page : (addr + size - 1) / 4096;
    unsigned int current_pd;
    asm volatile("mov %%cr3, %0" : "=r"(current_pd));
    unsigned int* pd = (unsigned int*)current_pd;
    for (unsigned int p = start_page; p <= end_page; p++) {
        unsigned int pd_idx = p / 1024;
        unsigned int pt_idx = p % 1024;
        if (!(pd[pd_idx] & PAGE_PRESENT) || !(pd[pd_idx] & PAGE_USER)) return 0;
        unsigned int* pt = (unsigned int*)(pd[pd_idx] & ~0xFFF);
        if (!(pt[pt_idx] & PAGE_PRESENT) || !(pt[pt_idx] & PAGE_USER)) return 0;
    }
    return 1;
}

int uring_create(unsigned int entries) {
    if (entries > URING_MAX_SQES) entries = URING_MAX_SQES;
    if (entries == 0) return -1;
    unsigned int flags = irq_save();
    for (int i = 0; i < URING_MAX_RINGS; i++) {
        if (!rings[i].used) {
            rings[i].used = 1;
            rings[i].cnt = 0;
            irq_restore(flags);
            return i;
        }
    }
    irq_restore(flags);
    return -1;
}

int uring_submit(int ring_id, int op, int fd, void* user_buf, unsigned int len, unsigned int uarg) {
    extern struct task* current_task;
    if (ring_id < 0 || ring_id >= URING_MAX_RINGS || !rings[ring_id].used) return -1;
    if (op != URING_OP_READ && op != URING_OP_WRITE) return -1;
    if (fd < 0 || fd >= 16 || !current_task->fd_table[fd]) return -1;
    if (len && !validate_user_ptr(user_buf, len)) return -1;
    struct uring* r = &rings[ring_id];
    if (r->cnt >= URING_MAX_SQES) return -1;
    struct uring_req* req = &r->q[r->cnt++];
    req->op = op;
    req->fd = fd;
    req->user_buf = user_buf;
    req->len = len;
    req->uarg = uarg;
    req->state = 0;
    req->res = 0;
    return 0;
}

int uring_wait(int ring_id, struct uring_cqe* cqes, int max, unsigned int timeout_ms) {
    extern struct task* current_task;
    if (ring_id < 0 || ring_id >= URING_MAX_RINGS || !rings[ring_id].used) return -1;
    if (max <= 0) return 0;
    if (max > URING_MAX_SQES) max = URING_MAX_SQES;
    if (!cqes) return -1;
    if (!validate_user_ptr(cqes, (unsigned int)max * sizeof(struct uring_cqe))) return -1;

    struct uring* r = &rings[ring_id];
    unsigned int deadline = get_ticks() + (timeout_ms / 10) + 1;

    for (;;) {
        int done = 0;
        for (int i = 0; i < r->cnt; i++) {
            if (r->q[i].state == 1) done++;   // leftover completions
        }
        for (int i = 0; i < r->cnt; i++) {
            struct uring_req* req = &r->q[i];
            if (req->state == 1) continue;
            int cr = 0, cw = 0;
            if (fs_poll(req->fd, &cr, &cw) < 0) {
                // Descriptor went away; complete with an error.
                req->res = -1;
                req->state = 1;
                done++;
                continue;
            }
            int ready = (req->op == URING_OP_READ) ? cr : cw;
            if (!ready) continue;
            if (req->op == URING_OP_READ) req->res = fs_read(req->fd, (char*)req->user_buf, req->len);
            else req->res = fs_write(req->fd, (const char*)req->user_buf, req->len);
            req->state = 1;
            done++;
        }
        if (done > 0) break;
        if (timeout_ms == 0 || get_ticks() >= deadline) break;
        sleep(10);
    }

    // Copy completions out (FIFO order) and compact the queue. Done requests
    // that did not fit in this batch stay queued (state 1) for the next call.
    int n = 0;
    struct uring_req temp[URING_MAX_SQES];
    int tcnt = 0;
    unsigned int flags = irq_save();
    for (int i = 0; i < r->cnt; i++) {
        struct uring_req* req = &r->q[i];
        if (req->state == 1) {
            if (n < max) {
                cqes[n].op = (unsigned int)req->op;
                cqes[n].fd = (unsigned int)req->fd;
                cqes[n].res = req->res;
                cqes[n].uarg = req->uarg;
                n++;
            } else {
                temp[tcnt++] = *req;
            }
        } else {
            temp[tcnt++] = *req;
        }
    }
    for (int i = 0; i < tcnt; i++) r->q[i] = temp[i];
    r->cnt = tcnt;
    irq_restore(flags);
    return n;
}

int uring_free(int ring_id) {
    if (ring_id < 0 || ring_id >= URING_MAX_RINGS || !rings[ring_id].used) return -1;
    rings[ring_id].used = 0;
    rings[ring_id].cnt = 0;
    return 0;
}