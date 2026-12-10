#include "uring.h"
#include "kernel.h"
#include "syscall.h"
#include "task.h"
#include "../lib/lib.h"
#include "../fs/fs.h"
#include "../drivers/pit/pit.h"

// The idle task handles nonblocking devices. A dedicated worker runs disk
// operations using a bounce buffer and the owner's credentials. Both retain
// the open file independently of the original descriptor.
struct uring_req {
    struct uring_sqe sqe;
    struct fs_file* file; // NULL once the request completes.
    int result;
    int running;
};

struct uring {
    const struct task* owner;
    struct uring_req queue[URING_MAX_SQES];
    unsigned int capacity;
    unsigned int count;
};

static struct uring rings[URING_MAX_RINGS];
static struct uring* disk_ring;
static char disk_buffer[PAGE_SIZE];


static struct uring* owned_ring(int id) {
    if (id < 0 || id >= URING_MAX_RINGS || rings[id].owner != current_task) return NULL;
    return &rings[id];
}

static void reset_ring(struct uring* ring) {
    unsigned int flags = irq_save();
    if (disk_ring == ring) disk_ring = NULL;
    for (unsigned int i = 0; i < ring->count; i++) {
        if (ring->queue[i].file && !ring->queue[i].running) fs_release_file(ring->queue[i].file);
    }

    ring->count = 0;
    ring->owner = NULL;
    irq_restore(flags);
}

void uring_release_task(const struct task* task) {
    for (int i = 0; i < URING_MAX_RINGS; i++) {
        if (rings[i].owner == task) reset_ring(&rings[i]);
    }
}

int sys_uring_create(unsigned int entries) {
    if (entries == 0) return -1;
    if (entries > URING_MAX_SQES) entries = URING_MAX_SQES;

    unsigned int flags = irq_save();
    for (int i = 0; i < URING_MAX_RINGS; i++) {
        if (!rings[i].owner) {
            rings[i].capacity = entries;
            rings[i].count = 0;
            rings[i].owner = current_task;
            irq_restore(flags);
            return i;
        }
    }
    irq_restore(flags);
    return -1;
}

int sys_uring_submit(int ring_id, int op, int fd, void* user_buf, unsigned int len, unsigned int uarg) {
    struct uring* ring = owned_ring(ring_id);
    if (!ring || ring->count >= ring->capacity) return -1;
    if (op != URING_OP_READ && op != URING_OP_WRITE) return -1;
    if (len > 0x7fffffff || (len && !validate_user_buffer(user_buf, len, op == URING_OP_READ))) return -1;

    unsigned int flags = irq_save();
    struct fs_file* file = fs_retain_file(fd);
    if (!file) {
        irq_restore(flags);
        return -1;
    }

    struct uring_req* req = &ring->queue[ring->count++];
    req->sqe = (struct uring_sqe){ .op = op, .fd = fd, .buf = user_buf, .len = len, .uarg = uarg };
    req->file = file;
    req->running = 0;
    irq_restore(flags);
    return 0;
}

static void run_request(struct uring_req* req) {
    if (!req->file) return;

    const struct uring_sqe* sqe = &req->sqe;
    int result = 0;
    if (sqe->len) {
        if (!validate_user_buffer(sqe->buf, sqe->len, sqe->op == URING_OP_READ)) {
            result = -1;
        } else if (sqe->op == URING_OP_READ) {
            result = fs_try_read_file(req->file, sqe->buf, sqe->len);
        } else {
            result = fs_try_write_file(req->file, sqe->buf, sqe->len);
        }
    }
    if (result == FS_IO_WOULD_BLOCK) return;
    req->result = result;

    fs_release_file(req->file);
    req->file = NULL;
}

void uring_poll(void) {
    for (int i = 0; i < URING_MAX_RINGS; i++) {
        struct uring* ring = &rings[i];
        for (unsigned int j = 0; j < URING_MAX_SQES; j++) {
            // Keep the owner, queue entry and mappings stable during this
            // nonblocking attempt on the uniprocessor.
            unsigned int flags = irq_save();
            if (!ring->owner || j >= ring->count) {
                irq_restore(flags);
                break;
            }
            if (ring->queue[j].file && !fs_file_is_disk(ring->queue[j].file)) {
                unsigned int saved_cr3;
                asm volatile("mov %%cr3, %0" : "=r"(saved_cr3));
                asm volatile("mov %0, %%cr3" :: "r"(ring->owner->page_dir) : "memory");
                run_request(&ring->queue[j]);
                asm volatile("mov %0, %%cr3" :: "r"(saved_cr3) : "memory");
            }
            irq_restore(flags);
        }
    }
}

// Copy between the worker's bounce buffer and the owner's address space
// while the caller holds interrupts disabled.
static int copy_disk_buffer(const struct task* owner, void* user, unsigned int size, int to_user) {
    if (!size) return 0;
    unsigned int saved_cr3;
    asm volatile("mov %%cr3, %0" : "=r"(saved_cr3));
    asm volatile("mov %0, %%cr3" :: "r"(owner->page_dir) : "memory");
    int valid = validate_user_buffer(user, size, to_user);
    if (valid) {
        if (to_user) memcpy(user, disk_buffer, size);
        else memcpy(disk_buffer, user, size);
    }
    asm volatile("mov %0, %%cr3" :: "r"(saved_cr3) : "memory");
    return valid ? 0 : -1;
}

static struct uring_req* next_disk_request(void) {
    static unsigned int start;
    for (unsigned int i = 0; i < URING_MAX_RINGS; i++) {
        unsigned int index = (start + i) % URING_MAX_RINGS;
        struct uring* ring = &rings[index];
        for (unsigned int j = 0; j < ring->count; j++) {
            struct uring_req* req = &ring->queue[j];
            if (req->file && fs_file_is_disk(req->file)) {
                start = (index + 1) % URING_MAX_RINGS;
                disk_ring = ring;
                return req;
            }
        }
    }
    return NULL;
}

void uring_disk_worker(void) {
    for (;;) {
        unsigned int flags = irq_save();
        struct uring_req* req = next_disk_request();
        if (!req) {
            irq_restore(flags);
            sleep(10);
            continue;
        }

        req->running = 1;
        struct uring_sqe sqe = req->sqe;
        struct fs_file* file = req->file;
        unsigned int size = sqe.len > sizeof(disk_buffer) ? sizeof(disk_buffer) : sqe.len;
        current_task->euid = disk_ring->owner->euid;
        current_task->egid = disk_ring->owner->egid;
        int result = sqe.op == URING_OP_WRITE
            ? copy_disk_buffer(disk_ring->owner, sqe.buf, size, 0) : 0;
        irq_restore(flags);

        if (result == 0 && size) {
            result = sqe.op == URING_OP_WRITE
                ? fs_disk_write_file(file, disk_buffer, size)
                : fs_disk_read_file(file, disk_buffer, size);
        }

        flags = irq_save();
        if (disk_ring) {
            if (sqe.op == URING_OP_READ && result > 0 &&
                copy_disk_buffer(disk_ring->owner, sqe.buf, result, 1) < 0) result = -1;
            // A wait may have compacted the queue while the disk was busy.
            for (unsigned int j = 0; j < disk_ring->count; j++) {
                req = &disk_ring->queue[j];
                if (!req->running) continue;
                req->result = result;
                req->file = NULL;
                req->running = 0;
                break;
            }
            disk_ring = NULL;
        }
        fs_release_file(file);
        irq_restore(flags);
        yield();
    }
}

int sys_uring_wait(int ring_id, struct uring_cqe* cqes, int max, unsigned int timeout_ms) {
    struct uring* ring = owned_ring(ring_id);
    if (!ring) return -1;
    if (max <= 0) return 0;
    if (max > URING_MAX_SQES) max = URING_MAX_SQES;
    if (!validate_user_buffer(cqes, (unsigned int)max * sizeof(*cqes), 1)) return -1;
    if (!ring->count) return 0;

    unsigned int start = get_ticks();
    unsigned int timeout_ticks = timeout_ms / 10 + (timeout_ms % 10 != 0);

    for (;;) {
        int completed = 0;
        for (unsigned int i = 0; i < ring->count; i++) {
            completed += ring->queue[i].file == NULL;
        }
        if (completed || get_ticks() - start >= timeout_ticks) break;
        sleep(10);
    }

    unsigned int flags = irq_save();
    unsigned int remaining = 0;
    int copied = 0;
    for (unsigned int i = 0; i < ring->count; i++) {
        struct uring_req* req = &ring->queue[i];
        if (!req->file && copied < max) {
            cqes[copied++] = (struct uring_cqe){
                .op = req->sqe.op, .fd = req->sqe.fd, .res = req->result, .uarg = req->sqe.uarg
            };
        } else {
            ring->queue[remaining++] = *req;
        }
    }
    ring->count = remaining;
    irq_restore(flags);
    return copied;
}

int sys_uring_free(int ring_id) {
    struct uring* ring = owned_ring(ring_id);
    if (!ring) return -1;
    reset_ring(ring);
    return 0;
}
