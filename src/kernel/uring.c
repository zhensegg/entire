#include "uring.h"
#include "kernel.h"
#include "syscall.h"
#include "task.h"
#include "arch/x86_64/process.h"
#include "../lib/lib.h"
#include "../fs/fs.h"
#include "../fs/ext4/ext4.h"
#include "../drivers/pit/pit.h"

// The poll task handles nonblocking devices. A dedicated worker runs disk
// operations using a bounce buffer and the owner's credentials. Both retain
// the open file independently of the original descriptor.
struct uring_req {
    struct uring_sqe sqe;
    struct fs_file* file; // NULL once the request completes.
    struct fs_file* accepted; // owned until CQE collection or ring teardown
    int result;
    int running;
    unsigned progress;
    int stream;
    uint64_t deadline, spring;
};

struct uring {
    struct task* owner;
    struct uring_req queue[URING_MAX_SQES];
    unsigned int capacity;
    unsigned int count;
};

_Static_assert(URING_MAX_RINGS == 64, "One watch bit per ring");
static struct uring rings[URING_MAX_RINGS];
static struct uring* disk_ring;
static char disk_buffer[32 * 1024];


static struct uring* owned_ring(int id) {
    if (id < 0 || id >= URING_MAX_RINGS) return NULL;
    uintptr_t flags = irq_save();
    struct uring* ring = rings[id].owner == current_task ? &rings[id] : NULL;
    irq_restore(flags);
    return ring;
}

// Only requests retaining a file can still touch user memory. A wait
// timeout does not release that reference.
int uring_uses_range(uintptr_t start, uintptr_t end) {
    uintptr_t flags = irq_save();
    for (unsigned i = 0; i < URING_MAX_RINGS; i++) {
        const struct uring* ring = &rings[i];
        if (!ring->owner || ring->owner->process != current_task->process) continue;
        for (unsigned j = 0; j < ring->count; j++) {
            const struct uring_req* req = &ring->queue[j];
            uintptr_t buf = (uintptr_t)req->sqe.buf;
            if (req->file && req->sqe.len && buf < end && buf + req->sqe.len > start) {
                irq_restore(flags);
                return 1;
            }
        }
    }
    irq_restore(flags);
    return 0;
}

// Drop driver state before releasing the file. The queue can move during
// CQE collection, so drivers identify pending work by token, never by SQE.
static void release_request(struct uring_req* req) {
    if (req->sqe.op == URING_OP_WRITE && req->progress)
        fs_cancel_write(req->file, req->progress);
    fs_release_file(req->file);
    req->file = NULL;
}

static void reset_ring(struct uring* ring) {
    unsigned int flags = irq_save();
    if (disk_ring == ring) disk_ring = NULL;
    for (unsigned int i = 0; i < ring->count; i++) {
        if (ring->queue[i].accepted) fs_release_file(ring->queue[i].accepted);
        if (ring->queue[i].file && !ring->queue[i].running) release_request(&ring->queue[i]);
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

int sys_uring_submit(int ring_id, int op, int fd, void* user_buf, unsigned int len, unsigned int uarg, unsigned timeout_ms, uint64_t spring) {
    struct uring* ring = owned_ring(ring_id);
    if (!ring || ring->count >= ring->capacity) return -1;
    int stream = op & URING_F_STREAM;
    op &= ~URING_F_STREAM;
    if (op == URING_OP_ACCEPT) {
        if (stream || len || user_buf) return -1;
    } else if (op != URING_OP_READ && op != URING_OP_WRITE) return -1;
    if (len > 0x7fffffff || ((len || stream) && !validate_user_buffer(user_buf, len, op == URING_OP_READ))) return -1;

    unsigned int flags = irq_save();
    struct fs_file* file = fs_retain_file(fd);
    if (!file || (op == URING_OP_ACCEPT && !fs_tcp_socket(file)) ||
        (stream && !fs_file_allows(file, op == URING_OP_WRITE))) {
        if (file) fs_release_file(file);
        irq_restore(flags);
        return -1;
    }

    struct uring_req* req = &ring->queue[ring->count++];
    req->sqe = (struct uring_sqe){ .op = op, .fd = fd, .buf = user_buf, .len = len, .uarg = uarg };
    req->file = file;
    req->accepted = NULL;
    req->running = 0;
    req->progress = 0;
    req->stream = stream;
    req->spring = spring;
    req->deadline = timeout_ms ? get_ticks64() +
        ((uint64_t)timeout_ms * PIT_TICKS_PER_SECOND + 999) / 1000 : 0;
    irq_restore(flags);
    return 0;
}

// Only the owner can consume a ring. Completion, checking the level,
// linking the futex waiter and switching to sleep share the IRQ lock.
static void completion(struct uring* ring) {
    struct task* owner = ring->owner;
    uint64_t bit = 1ull << (ring - rings);
    if ((owner->waiting_for_io == ring || (owner->uring_watch & bit)) &&
        (owner->state == TIMED_WAIT || owner->state == WAITING))
        owner->state = RUNNABLE;
}

static uint64_t ready_rings(uint64_t mask) {
    uint64_t ready = 0;
    while (mask) {
        unsigned i = __builtin_ctzll(mask);
        mask &= mask - 1;
        struct uring* ring = &rings[i];
        // Empty and stale handles must be rechecked rather than slept on.
        if (ring->owner != current_task || !ring->count) {
            ready |= 1ull << i;
            continue;
        }
        for (unsigned j = 0; j < ring->count; j++) {
            if (!ring->queue[j].file) {
                ready |= 1ull << i;
                break;
            }
        }
    }
    return ready;
}

uint64_t sys_uring_park(uint64_t mask, uintptr_t event, unsigned expected, unsigned ms) {
    uintptr_t flags = irq_save();
    uint64_t ready = ready_rings(mask);
    if (mask && !ready && ms) {
        current_task->uring_watch = mask;
        futex_wait_native(event, expected, ms);
        current_task->uring_watch = 0;
        ready = ready_rings(mask);
    }
    irq_restore(flags);
    return ready;
}

// Under the same lock as disk copies and device polling, detach before
// publishing a result. The disk worker keeps its own file reference and
// can only touch its bounce buffer after detachment.
static void detach_request(struct uring* ring, struct uring_req* req, int result) {
    if (req->running) {
        disk_ring = NULL;
        req->running = 0;
        req->file = NULL;
    } else {
        release_request(req);
    }
    req->result = result;
    completion(ring);
}

// A Spring may have submitted on an application ring and then moved
// to another worker. Keep the ring and unrelated requests intact.
// The original owner drains the CQE, including duplicate user tags.
unsigned uring_reap_spring(uint64_t spring) {
    if (!spring) return 0;
    unsigned cancelled = 0;
    for (unsigned i = 0; i < URING_MAX_RINGS; i++) {
        uintptr_t flags = irq_save();
        struct uring* ring = &rings[i];
        if (ring->owner && ring->owner->process == current_task->process) {
            for (unsigned j = 0; j < ring->count; j++) {
                struct uring_req* req = &ring->queue[j];
                if (req->file && req->spring == spring) {
                    detach_request(ring, req, URING_CANCELLED);
                    cancelled++;
                }
            }
        }
        irq_restore(flags);
    }
    return cancelled;
}

static int expire_request(struct uring* ring, struct uring_req* req) {
    if (!req->deadline || get_ticks64() < req->deadline) return 0;
    detach_request(ring, req, URING_TIMED_OUT);
    return 1;
}

// Owner only. Already posted completions win. Cancel the first pending
// match and leave its CQE for the normal drain, including after compaction.
int sys_uring_cancel(int ring_id, unsigned tag) {
    struct uring* ring = owned_ring(ring_id);
    if (!ring) return -1;
    uintptr_t flags = irq_save();
    int result = 0;
    for (unsigned i = 0; i < ring->count; i++) {
        struct uring_req* req = &ring->queue[i];
        if (req->file && req->sqe.uarg == tag) {
            detach_request(ring, req, URING_CANCELLED);
            result = 1;
            break;
        }
    }
    irq_restore(flags);
    return result;
}

static void run_request(struct uring_req* req, const struct task* owner) {
    if (!req->file) return;

    const struct uring_sqe* sqe = &req->sqe;
    int result = 0;
    if (sqe->op == URING_OP_ACCEPT) {
        result = fs_try_accept(req->file, &req->accepted);
    } else if (sqe->len) {
        if (!validate_user_buffer(sqe->buf, sqe->len, sqe->op == URING_OP_READ) ||
            (sqe->op == URING_OP_READ && !prepare_user_write(sqe->buf, sqe->len))) {
            result = -1;
        } else {
            result = fs_try_io(req->file, owner, sqe->op == URING_OP_WRITE,
                               sqe->buf, sqe->len, &req->progress, req->stream);
        }
    }
    if (result == FS_IO_WOULD_BLOCK) return;
    req->result = result;
    release_request(req);
}

void uring_poll(void) {
    for (int i = 0; i < URING_MAX_RINGS; i++) {
        struct uring* ring = &rings[i];
        for (unsigned int j = 0; j < URING_MAX_SQES; j++) {
            // Keep the owner, queue entry and mappings stable during this
            // nonblocking attempt, including remote COW faults.
            unsigned int flags = irq_save();
            if (!ring->owner || ring->owner->fork_in_progress || j >= ring->count) {
                irq_restore(flags);
                break;
            }
            struct uring_req* req = &ring->queue[j];
            if (req->file && !expire_request(ring, req) && !fs_file_is_disk(req->file)) {
                uintptr_t saved_cr3;
                asm volatile("mov %%cr3, %0" : "=r"(saved_cr3));
                asm volatile("mov %0, %%cr3" :: "r"(pmm_physical(ring->owner->page_dir)) : "memory");
                run_request(req, ring->owner);
                if (!ring->queue[j].file) completion(ring);
                asm volatile("mov %0, %%cr3" :: "r"(saved_cr3) : "memory");
            }
            irq_restore(flags);
        }
    }
}

// Copy in page-sized batches so interrupts can run between address-space
// switches. Closing the queue or replacing the address space cancels the copy.
static int copy_disk_buffer(char* buffer, char* user, unsigned int size, int to_user) {
    for (unsigned int offset = 0; offset < size;) {
        unsigned int chunk = size - offset;
        if (chunk > PAGE_SIZE) chunk = PAGE_SIZE;
        unsigned int flags = irq_save();
        if (!disk_ring) {
            irq_restore(flags);
            return -1;
        }
        // The parent can be rewriting leaf entries for COW on another CPU.
        if (disk_ring->owner->fork_in_progress) {
            irq_restore(flags);
            sleep(10);
            continue;
        }
        uintptr_t saved_cr3;
        asm volatile("mov %%cr3, %0" : "=r"(saved_cr3));
        asm volatile("mov %0, %%cr3" :: "r"(pmm_physical(disk_ring->owner->page_dir)) : "memory");
        int valid = validate_user_buffer(user + offset, chunk, to_user);
        if (valid && to_user) valid = prepare_user_write(user + offset, chunk);
        if (valid) {
            if (to_user) memcpy(user + offset, buffer + offset, chunk);
            else memcpy(buffer + offset, user + offset, chunk);
        }
        asm volatile("mov %0, %%cr3" :: "r"(saved_cr3) : "memory");
        irq_restore(flags);
        if (!valid) return -1;
        offset += chunk;
    }
    return 0;
}

static struct uring_req* next_disk_request(void) {
    static unsigned int start;
    for (unsigned int i = 0; i < URING_MAX_RINGS; i++) {
        unsigned int index = (start + i) % URING_MAX_RINGS;
        struct uring* ring = &rings[index];
        for (unsigned int j = 0; j < ring->count; j++) {
            struct uring_req* req = &ring->queue[j];
            if (req->file && fs_file_is_disk(req->file) && !expire_request(ring, req)) {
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
        ext4_reap_closed();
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
        current_task->euid = disk_ring->owner->euid;
        current_task->egid = disk_ring->owner->egid;
        irq_restore(flags);

        int result = 0;
        // Hold the shared file offset across chunks. The disk lock still
        // allows scheduling, network polling and waits on other rings.
        if (sqe.len) fs_lock_disk();
        while (result >= 0 && (unsigned int)result < sqe.len) {
            flags = irq_save();
            int cancelled = !disk_ring;
            irq_restore(flags);
            if (cancelled) break;
            unsigned int chunk = sqe.len - result;
            if (chunk > sizeof(disk_buffer)) chunk = sizeof(disk_buffer);
            char* user = (char*)sqe.buf + result;
            int transferred;
            if (sqe.op == URING_OP_WRITE) {
                transferred = copy_disk_buffer(disk_buffer, user, chunk, 0);
                if (transferred == 0) transferred = fs_disk_write_file(file, disk_buffer, chunk);
            } else {
                transferred = fs_disk_read_file(file, disk_buffer, chunk);
                if (transferred > 0 && copy_disk_buffer(disk_buffer, user, transferred, 1) < 0)
                    transferred = -1;
            }
            if (transferred < 0) {
                if (!result) result = transferred;
                break;
            }
            result += transferred;
            if ((unsigned int)transferred < chunk) break;
            yield();
        }
        if (sqe.len) fs_unlock_disk();

        flags = irq_save();
        if (disk_ring) {
            // A wait may have compacted the queue while the disk was busy.
            for (unsigned int j = 0; j < disk_ring->count; j++) {
                req = &disk_ring->queue[j];
                if (!req->running) continue;
                if (expire_request(disk_ring, req)) break;
                req->result = result;
                req->file = NULL;
                req->running = 0;
                completion(disk_ring);
                break;
            }
            disk_ring = NULL;
        }
        fs_release_file(file);
        irq_restore(flags);
        yield();
    }
}

int sys_uring_wait(int ring_id, struct uring_cqe* cqes, int max, unsigned int timeout_ms, int probe) {
    struct uring* ring = owned_ring(ring_id);
    if (!ring) return -1;
    if (max <= 0) return 0;
    if (max > URING_MAX_SQES) max = URING_MAX_SQES;
    if (!validate_user_buffer(cqes, (unsigned int)max * sizeof(*cqes), 1)) return -1;
    if (!ring->count) return 0;

    unsigned int start = get_ticks();
    unsigned int timeout_ticks = ((uint64_t)timeout_ms * PIT_TICKS_PER_SECOND + 999) / 1000;

    // Checking for completions and parking must be atomic with respect to
    // both workers. The deadline also wakes a ring that makes no progress.
    uintptr_t flags = irq_save();
    for (;;) {
        if (task_interrupted()) {
            irq_restore(flags);
            return -1;
        }
        unsigned i = 0;
        while (i < ring->count && ring->queue[i].file) i++;
        if (i < ring->count) break;
        if (probe) {
            irq_restore(flags);
            return URING_PENDING;
        }
        if (get_ticks() - start >= timeout_ticks) break;
        sleep_on_io_until(ring, start + timeout_ticks);
    }

    if (!prepare_user_write(cqes, (unsigned int)max * sizeof(*cqes))) {
        irq_restore(flags);
        return -1;
    }
    unsigned int remaining = 0;
    int copied = 0;
    for (unsigned int i = 0; i < ring->count; i++) {
        struct uring_req* req = &ring->queue[i];
        if (!req->file && copied < max) {
            if (req->accepted) {
                req->result = fs_install_accepted(req->accepted, req->spring);
                req->accepted = NULL;
            }
            cqes[copied++] = (struct uring_cqe){
                .op = req->sqe.op | req->stream, .fd = req->sqe.fd, .res = req->result, .uarg = req->sqe.uarg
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
