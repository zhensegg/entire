#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/heap_owner.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CACHE_LIMIT 16u
#define TIMER_INTERVAL 64u
#define STEAL_LIMIT 32u
#define NO_SLOT (~0u)

enum state { READY, RUNNING, SLEEPING, WAITING, CHANNEL_WAIT, SCOPE_WAIT, IO_WAIT, FINISHED };

struct worker;

// Shared layout with the x86-64 interrupt frame and context.S. Keep a
// full image in each Spring so preemption can never require allocation.
struct tick_context {
    uintptr_t frame[22];
    unsigned char fx[512];
} __attribute__((aligned(16)));

struct tick_slot {
    struct tick_context capture;
    uintptr_t scheduler_sp;
};
_Static_assert(offsetof(struct tick_context, fx) == SPRING_TICK_FX, "timer FXSAVE offset");
_Static_assert(offsetof(struct tick_slot, scheduler_sp) == SPRING_TICK_SP, "timer scheduler offset");
_Static_assert(SPRING_TICK_SP + sizeof(uintptr_t) == SPRING_TICK_SLOT_BYTES, "tick slot size");

// Stable for the lifetime of the Spring, even when the slot array moves.
struct spring {
    struct tick_context saved;
    uintptr_t sp;
    unsigned interrupted, grace, guarded, forced;
    struct heap_owner heap;
    unsigned heap_used;
    uint64_t rings;
    st_id id;
    st_fn fn;
    void *arg, *local;
    struct spring *next, *prev, *waiting_on, *joiners;
    struct worker* last;
    struct channel_wait* channel;
    struct scope *group, *owned;
    struct spring *group_prev, *group_next, *cancel_next;
    _Atomic unsigned cancelled;
    unsigned select_cursor;
    // Only control can read or write parked. The dispatch state below
    // also changes on queue-local fast paths outside that lock.
    enum state parked;
    unsigned timer_pos; // One-based heap position, zero when untimed.
    uint64_t deadline;
    struct uring_cqe* cqes;
    int result, max_cqes;
    unsigned index, cacheable, pins;
    enum state state;
} __attribute__((aligned(16)));

struct slot {
    struct spring *active, *timer;
    unsigned generation, next_free;
};

struct queue {
    struct spring *head, *tail;
    unsigned count;
};

// A select registers one independent link per alternative. A Spring
// can appear on both sides of a channel without matching itself.
struct wait_queue {
    struct arm *head, *tail;
};

struct st_channel {
    struct wait_queue senders, receivers;
    size_t capacity, head, count;
    int closed;
    uintptr_t data[];
};

struct arm {
    struct arm *next, *prev;
    struct wait_queue* queue;
    struct spring* owner;
    uintptr_t value;
};

struct channel_wait {
    struct arm* arms;
    unsigned count, winner;
    uintptr_t value;
};

// Lives on the waiting parent's stack until the last member retires.
struct scope {
    struct spring *parent, *members;
    int result;
};

struct lane {
    struct spring* head;
    unsigned count;
};

struct worker {
    thread_mutex lock;
    struct queue mobile, bound;
    unsigned turn;
    _Atomic unsigned available;
    _Atomic unsigned event;
    unsigned index;
    int tid;
    struct spring* current;
    struct tick_slot tick;
    _Atomic unsigned registered;
    _Atomic uint64_t preemptions, forced_exits;
    _Atomic uint64_t reaped_blocks, reaped_fds, reaped_rings, cancelled_requests;
    struct spring* private_rings[URING_MAX_RINGS];
    _Atomic uint64_t dispatches, yields, migrations;
    uint64_t watch, raw;
    unsigned cancel_io; // under control, serviced only by the ring owner
    struct lane lanes[URING_MAX_RINGS];
} __attribute__((aligned(64)));

// control protects slots, timers, channels, lifecycle, joins and
// parking protocol. Lock order: control -> one queue. Local dispatch and
// yield need only their queue. No callback runs with either lock held.
struct runtime {
    thread_mutex control;
    struct worker pool[ST_MAX_WORKERS];
    struct spring *cache, *target;
    struct queue retired;
    struct slot* slots;
    unsigned capacity, used, first_free, floor, highest;
    unsigned n, cursor;
    int drive_result;
    _Atomic unsigned running, phase, pending, stopping, idle, timers;
    struct st_stats stats;
};

static struct runtime rt;
static unsigned epoch;
static _Thread_local struct worker* self;

extern void st_enter(void);
extern int st_switch(uintptr_t* save, uintptr_t restore);
extern int st_resume(uintptr_t* save, const struct tick_context* restore);
extern void st_tick(void);
extern char __spring_text_begin[], __spring_text_end[];

static int register_tick(struct worker* w) {
    return raw_syscall4(SYS_SPRING_TICK, (uintptr_t)__spring_text_begin,
                        (uintptr_t)__spring_text_end, (uintptr_t)st_tick, (uintptr_t)&w->tick);
}

static struct spring* current(void) {
    return self ? self->current : NULL;
}

// Re-read FS on every suspension. Inlining into start() lets GCC hoist
// the TLS base across a callback that may resume on a different worker.
static __attribute__((noipa)) void suspend(void) {
    st_switch(&self->current->sp, self->tick.scheduler_sp);
}

static void start(void) {
    struct spring* s = current();
    s->fn(s->arg);
    s->state = FINISHED;
    suspend();
    __builtin_unreachable();
}

struct initial_frame {
    uint16_t control;
    uint8_t reserved[22];
    uint32_t mxcsr;
    uint8_t rest[492];
    uintptr_t r15, r14, r13, r12, rbx, rbp;
    void (*pc)(void);
};
_Static_assert(offsetof(struct initial_frame, mxcsr) == 24, "MXCSR offset");
_Static_assert(offsetof(struct initial_frame, r15) == 520, "context.S GPR offset");
_Static_assert(sizeof(struct initial_frame) == 576, "context.S return frame");

static void init_frame(struct spring* s) {
    struct initial_frame* frame = (void*)((uintptr_t)s - sizeof(*frame));
    *frame = (struct initial_frame){.control = 0x037f, .mxcsr = 0x1f80,
                                    .r12 = (uintptr_t)start, .pc = st_enter};
    s->sp = (uintptr_t)frame;
}

// Avoid a futex trip on a short cross-CPU handoff. Fall back to the
// sleeping mutex when the holder has been descheduled.
static void lock(thread_mutex* m) {
    for (unsigned i = 0; i < 128; i++) {
        if (!__atomic_load_n(&m->state, __ATOMIC_RELAXED) && thread_mutex_trylock(m)) return;
        asm volatile("pause");
    }
    thread_mutex_lock(m);
}

static void append(struct queue* q, struct spring* s) {
    s->next = NULL;
    s->prev = q->tail;
    if (q->tail) q->tail->next = s;
    else q->head = s;
    q->tail = s;
    q->count++;
}

static struct spring* take(struct queue* q) {
    struct spring* s = q->head;
    if (s) {
        q->head = s->next;
        if (q->head) q->head->prev = NULL;
        else q->tail = NULL;
        q->count--;
    }
    return s;
}

static struct spring* local_pop(struct worker* w) {
    lock(&w->lock);
    struct spring* s;
    if (w->bound.count && (!w->mobile.count || (w->turn++ & 1)))
        s = take(&w->bound);
    else {
        s = take(&w->mobile);
        if (s) w->available = w->mobile.count;
    }
    thread_mutex_unlock(&w->lock);
    return s;
}

// The count is only a hint. Detach a bounded suffix under the victim
// lock and release it before taking our own. Thieves rotate tie breaks.
static struct spring* steal(struct worker* w) {
    unsigned tried = 1u << w->index;
    struct worker* victim;
    struct queue* q;
    unsigned n;
    for (;;) {
        victim = NULL;
        unsigned largest = 0;
        for (unsigned i = 0; i < rt.n; i++) {
            struct worker* v = &rt.pool[(rt.cursor + i) % rt.n];
            unsigned count = v->available;
            if (!(tried & (1u << v->index)) && count > largest) {
                victim = v;
                largest = count;
            }
        }
        if (!victim) return NULL;
        rt.cursor = (victim->index + 1) % rt.n;
        lock(&victim->lock);
        q = &victim->mobile;
        n = (q->count + 1) / 2;
        if (n) break;
        // The owner won the last item. Try the other queues before
        // parking, even if the owner is about to block in a syscall.
        thread_mutex_unlock(&victim->lock);
        tried |= 1u << victim->index;
    }
    if (n > STEAL_LIMIT) n = STEAL_LIMIT;
    struct spring* first = q->tail;
    for (unsigned i = 1; i < n; i++) first = first->prev;
    struct spring* tail = q->tail;
    q->tail = first->prev;
    if (q->tail) q->tail->next = NULL;
    else q->head = NULL;
    q->count -= n;
    victim->available = q->count;
    thread_mutex_unlock(&victim->lock);
    if (n > 1) {
        lock(&w->lock);
        // Only this worker or a caller holding control can enqueue here.
        w->mobile = (struct queue){first->next, tail, n - 1};
        w->mobile.head->prev = NULL;
        w->available = n - 1;
        thread_mutex_unlock(&w->lock);
    }
    rt.stats.steals++;
    rt.stats.stolen += n;
    return first;
}

// Parking and wake selection are serialized by control. Increment before
// waking so a worker in the unlock-to-wait gap observes FUTEX_CHANGED.
static void notify(struct worker* w) {
    unsigned bit = 1u << w->index;
    if (!(rt.idle & bit)) return;
    rt.idle &= ~bit;
    w->event++;
    futex_wake(&w->event, 1);
}

static void notify_one(void) {
    unsigned mask = rt.idle;
    if (mask) notify(&rt.pool[__builtin_ctz(mask)]);
}

static void enqueue(struct worker* w, struct spring* s) {
    s->parked = READY;
    unsigned pinned = s->pins || s->rings;
    if (pinned) w = s->last;
    s->state = READY;
    lock(&w->lock);
    append(pinned ? &w->bound : &w->mobile, s);
    w->available = w->mobile.count;
    thread_mutex_unlock(&w->lock);
    if (pinned) notify(w);
    else notify_one();
}

static int expand(void) {
    if (rt.capacity >= STACK_MAX_SLOTS) return -1;
    unsigned capacity = rt.capacity ? rt.capacity * 2 : 64;
    struct slot* slots = heap_alloc_shared(capacity * sizeof(*slots));
    if (!slots) return -1;
    if (rt.slots) memcpy(slots, rt.slots, rt.capacity * sizeof(*slots));
    memset(slots + rt.capacity, 0, (capacity - rt.capacity) * sizeof(*slots));
    free(rt.slots);
    rt.slots = slots;
    rt.capacity = capacity;
    return 0;
}

static uintptr_t top_of(struct spring* s) {
    return (uintptr_t)(s + 1);
}

// Always called off the retiring stack. Defer reuse when an outstanding
// uring request still refers to this memory. No allocations on retirement.
static void recycle(struct spring* s, int cache) {
    unsigned index = s->index;
    if (raw_syscall2(SYS_STACK_RELEASE, top_of(s), cache)) {
        append(&rt.retired, s);
    } else if (cache) {
        s->next = rt.cache;
        rt.cache = s;
        rt.stats.cached++;
    } else if (rt.slots[index].generation != ~0u) {
        rt.slots[index].next_free = rt.first_free;
        rt.first_free = index;
    }
}

// A service drive may never finish. Rotate pinned stacks in FIFO order
// so a long-lived I/O buffer cannot delay reuse of younger stacks.
// Retry at most once per stack per pass, even if every stack stays busy.
static void collect(unsigned budget) {
    if (budget > rt.retired.count) budget = rt.retired.count;
    while (budget--) recycle(take(&rt.retired), 0);
}

static int worker_main(void* arg);

static void stop_pool(unsigned created) {
    rt.stopping = 1;
    rt.phase++;
    if (created > 1) futex_wake(&rt.phase, ~0u);
    for (unsigned i = 1; i < created; i++)
        thread_join(rt.pool[i].tid, NULL);
    raw_syscall4(SYS_SPRING_TICK, 0, 0, 0, 0);
    self = NULL;
}

int st_init(unsigned workers) {
    if (self || workers > ST_MAX_WORKERS || thread_id() || epoch == ~0u) return -1;
    if (!workers) workers = thread_cpu_count();
    if (!workers || workers > ST_MAX_WORKERS) return -1;
    rt = (struct runtime){.first_free = NO_SLOT, .floor = epoch,
                          .highest = epoch, .n = workers};
    if (register_tick(&rt.pool[0])) return -1;
    self = &rt.pool[0];
    for (unsigned i = 1; i < workers; i++) {
        struct worker* w = &rt.pool[i];
        w->index = i;
        w->tid = thread_create(worker_main, w);
        if (w->tid < 0) {
            stop_pool(i);
            return -1;
        }
    }
    for (unsigned i = 1; i < workers; i++) {
        struct worker* w = &rt.pool[i];
        while (!w->registered) futex_wait(&w->registered, 0, FUTEX_FOREVER);
        if (w->registered != 1) {
            stop_pool(workers);
            return -1;
        }
    }
    return 0;
}

int st_shutdown(void) {
    if (self != &rt.pool[0] || self->current || rt.running || rt.stats.live) return -1;
    while (rt.cache) {
        struct spring* s = rt.cache;
        rt.cache = s->next;
        rt.stats.cached--;
        recycle(s, 0);
    }
    collect(rt.retired.count);
    if (rt.retired.count) return -1;
    stop_pool(rt.n);
    epoch = rt.highest;
    free(rt.slots);
    return 0;
}

int st_stats(struct st_stats* out) {
    if (!self || !out) return -1;
    lock(&rt.control);
    struct st_stats snapshot = rt.stats;
    snapshot.workers = rt.n;
    snapshot.retired = rt.retired.count;
    for (unsigned i = 0; i < rt.n; i++) {
        struct worker* w = &rt.pool[i];
        lock(&w->lock);
        snapshot.ready += w->mobile.count + w->bound.count;
        thread_mutex_unlock(&w->lock);
        uint64_t runs = w->dispatches;
        snapshot.active_workers += runs != 0;
        snapshot.dispatches += runs;
        snapshot.yields += w->yields;
        snapshot.preemptions += w->preemptions;
        snapshot.forced_exits += w->forced_exits;
        snapshot.reaped_blocks += w->reaped_blocks;
        snapshot.reaped_fds += w->reaped_fds;
        snapshot.reaped_rings += w->reaped_rings;
        snapshot.cancelled_requests += w->cancelled_requests;
        snapshot.migrations += w->migrations;
    }
    thread_mutex_unlock(&rt.control);
    *out = snapshot;
    return 0;
}

static st_id spawn_locked(st_fn fn, void* arg, size_t bytes, struct scope* group) {
    if ((current() && current()->cancelled) || (group && group->result)) return 0;
    if (!fn || !bytes || bytes > STACK_MAX_BYTES) return 0;
    bytes = (bytes + STACK_PAGE_BYTES - 1) & ~(STACK_PAGE_BYTES - 1);
    struct spring* s;
    unsigned index;
    if (rt.retired.count) collect(2);
    if (rt.cache && bytes == ST_DEFAULT_STACK) {
        s = rt.cache;
        index = s->index;
        rt.cache = s->next;
        rt.stats.cache_hits++;
        rt.stats.cached--;
    } else {
        index = rt.first_free == NO_SLOT ? rt.used : rt.first_free;
        if (index == rt.capacity && expand() < 0) return 0;
        uintptr_t top = raw_syscall2(SYS_STACK_CREATE, index, bytes);
        if (!top) return 0;
        s = (struct spring*)top - 1;
        if (index == rt.used) {
            rt.slots[index].generation = rt.floor;
            rt.used++;
        } else {
            rt.first_free = rt.slots[index].next_free;
        }
    }
    struct slot* slot = &rt.slots[index];
    unsigned generation = ++slot->generation;
    if (generation > rt.highest) rt.highest = generation;
    st_id id = ((st_id)generation << 32) | (index + 1);
    *s = (struct spring){.fn = fn, .arg = arg, .index = index, .id = id,
                         .cacheable = bytes == ST_DEFAULT_STACK};
    if (group) {
        s->group = group;
        s->group_next = group->members;
        if (group->members) group->members->group_prev = s;
        group->members = s;
    }
    slot->active = s;
    init_frame(s);
    enqueue(self, s);
    rt.stats.spawned++;
    if (++rt.stats.live > rt.stats.peak) rt.stats.peak = rt.stats.live;
    return id;
}

st_id st_spawn_sized(st_fn fn, void* arg, size_t bytes) {
    if (!self) return 0;
    lock(&rt.control);
    st_id id = spawn_locked(fn, arg, bytes, current() ? current()->group : NULL);
    thread_mutex_unlock(&rt.control);
    return id;
}

st_id st_spawn(st_fn fn, void* arg) {
    return st_spawn_sized(fn, arg, ST_DEFAULT_STACK);
}

st_id st_current(void) {
    return current() ? current()->id : 0;
}

struct heap_owner* st_current_heap(void) {
    struct spring* s = current();
    if (!s) return NULL;
    s->heap_used = 1;
    return &s->heap;
}

int st_share_memory(void* ptr) {
    struct spring* s = current();
    return s ? heap_share(&s->heap, ptr) : -1;
}

int st_share_fd(int fd) {
    struct spring* s = current();
    return s ? (int)raw_syscall2(SYS_SPRING_SHARE_FD, fd, s->id) : -1;
}

int st_worker_id(void) {
    return current() ? (int)self->index : -1;
}

int st_preempt_disable(void) {
    struct spring* s = current();
    if (!s || s->guarded == ~0u) return -1;
    s->guarded++;
    return 0;
}

int st_preempt_enable(void) {
    struct spring* s = current();
    if (!s || !s->guarded) return -1;
    s->guarded--;
    return 0;
}

int st_pin(void) {
    if (!current() || current()->pins == ~0u) return -1;
    current()->pins++;
    return 0;
}

int st_unpin(void) {
    if (!current() || !current()->pins) return -1;
    current()->pins--;
    return 0;
}

void* st_local(void) {
    return current() ? current()->local : NULL;
}

int st_set_local(void* value) {
    if (!current()) return -1;
    current()->local = value;
    return 0;
}

int st_yield(void) {
    if (!current()) return -1;
    struct spring* s = current();
    s->state = READY;
    suspend();
    return s->cancelled ? ST_CANCELLED : 0;
}

static uint64_t now_ms(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

// Ring metadata belongs exclusively to its native worker. A managed ring
// multiplexes one request per suspended Spring. The slot stays live until
// completion, so the kernel needs only an index, never a Spring pointer.
int st_uring_reserved(int ring) {
    if (!self || (unsigned)ring >= URING_MAX_RINGS) return 0;
    struct spring* owner = self->private_rings[ring];
    return (self->watch & (1ull << ring)) || (owner && owner != current());
}

// A private ring pins its creator independently of explicit st_pin calls.
// Only this worker can release or reuse the ring until the association ends.
void st_ring_acquired(int ring) {
    struct spring* s = current();
    if (!s) return;
    self->private_rings[ring] = s;
    s->rings |= 1ull << ring;
}

void st_ring_released(int ring) {
    if (!self || !self->private_rings[ring]) return;
    self->private_rings[ring]->rings &= ~(1ull << ring);
    self->private_rings[ring] = NULL;
}

int st_share_ring(int ring) {
    if (!current() || (unsigned)ring >= URING_MAX_RINGS ||
        self->private_rings[ring] != current()) return -1;
    st_ring_released(ring);
    return 0;
}

static int await_io(struct spring* s, unsigned ring) {
    struct lane* lane = &self->lanes[ring];
    s->state = IO_WAIT;
    s->next = lane->head;
    lane->head = s;
    lane->count++;
    self->watch |= 1ull << ring;
    suspend();
    return s->result;
}

// The libc wait contract includes immediate return for an empty ring,
// validation of the output range, and no cancellation on a wait timeout.
int st_uring_wait(int ring, struct uring_cqe* cqes, int max, unsigned ms) {
    if (st_uring_reserved(ring)) return -1;
    struct spring* s = current();
    if (!s || !ms || max <= 0)
        return raw_syscall4(SYS_URING_WAIT, ring, (uintptr_t)cqes, max, ms);
    if (s->cancelled) return ST_CANCELLED;
    uint64_t deadline = now_ms() + ms;
    int result = raw_syscall3(SYS_URING_TRY_WAIT, ring, (uintptr_t)cqes, max);
    if (result != URING_PENDING) return result;
    if (st_pin()) return -1;
    s->deadline = deadline;
    s->cqes = cqes;
    s->max_cqes = max;
    self->raw |= 1ull << ring;
    result = await_io(s, ring);
    st_unpin();
    return result;
}

static int transfer(int op, int fd, void* buffer, unsigned size, unsigned ms) {
    struct spring* s = current();
    if (!s) return -1;
    if (s->cancelled) return ST_CANCELLED;
    uint64_t available = self->watch & ~self->raw;
    while (available && self->lanes[__builtin_ctzll(available)].count == URING_MAX_SQES)
        available &= available - 1;
    int ring = available ? __builtin_ctzll(available) : (int)raw_syscall1(SYS_URING_CREATE, URING_MAX_SQES);
    if (ring < 0) return -1;
    struct uring_sqe sqe = {.op = op, .fd = fd, .buf = buffer, .len = size, .uarg = s->index};
    if (raw_syscall4(SYS_URING_SUBMIT_MANAGED, ring, (uintptr_t)&sqe, ms, s->id)) {
        if (!available) raw_syscall1(SYS_URING_FREE, ring);
        return -1;
    }
    return await_io(s, ring);
}

int st_libc_io(int op, int fd, void* buffer, int size, int* result) {
    if (!current()) return 0;
    *result = size < 0 ? -1 : transfer(op | URING_F_STREAM, fd, buffer, size, 0);
    return 1;
}

int st_accept(int listener, unsigned ms) {
    return transfer(URING_OP_ACCEPT, listener, NULL, 0, ms);
}

int st_read(int fd, void* buffer, unsigned size) {
    return transfer(URING_OP_READ, fd, buffer, size, 0);
}

int st_write(int fd, const void* buffer, unsigned size) {
    return transfer(URING_OP_WRITE, fd, (void*)buffer, size, 0);
}

int st_read_timeout(int fd, void* buffer, unsigned size, unsigned ms) {
    return ms ? transfer(URING_OP_READ, fd, buffer, size, ms) : -1;
}

int st_write_timeout(int fd, const void* buffer, unsigned size, unsigned ms) {
    return ms ? transfer(URING_OP_WRITE, fd, (void*)buffer, size, ms) : -1;
}

// Only the scheduler calls these helpers, under control, after saving
// the outgoing stack. A completed mobile Spring can be stolen immediately.
static void resume_io(struct lane* lane, struct spring** link, int result, int timeout) {
    struct spring* s = *link;
    *link = s->next;
    lane->count--;
    s->result = result;
    rt.stats.io_waiting--;
    rt.stats.io_completed++;
    if (timeout) rt.stats.io_timeouts++;
    enqueue(self, s);
}

// Single-worker fork copies suspended stacks but no kernel rings. Fail
// inherited waits before the child can reuse any of the parent's IDs.
void st_after_fork(void) {
    if (!self) return;
    for (int i = 0; i < URING_MAX_RINGS; i++) st_ring_released(i);
    lock(&rt.control);
    while (self->watch) {
        struct lane* lane = &self->lanes[__builtin_ctzll(self->watch)];
        self->watch &= self->watch - 1;
        while (lane->head) resume_io(lane, &lane->head, -1, 0);
    }
    self->raw = 0;
    thread_mutex_unlock(&rt.control);
}

static void drain(unsigned ring) {
    struct lane* lane = &self->lanes[ring];
    struct uring_cqe cqes[URING_MAX_SQES];
    int n = raw_syscall4(SYS_URING_WAIT, ring, (uintptr_t)cqes, URING_MAX_SQES, 0);
    int failed = n <= 0;
    for (int i = 0; i < n; i++) {
        struct spring** link = &lane->head;
        while (*link && (*link)->index != cqes[i].uarg) link = &(*link)->next;
        if (!*link) {
            failed = 1;
            break;
        }
        resume_io(lane, link, cqes[i].res, cqes[i].res == ST_TIMEOUT);
    }
    if (failed || !lane->count) {
        // Detach first, including on loss of the queue, before returning
        // any failed buffer to its caller.
        raw_syscall1(SYS_URING_FREE, ring);
        self->watch &= ~(1ull << ring);
        while (lane->head) resume_io(lane, &lane->head, -1, 0);
    }
}

static uint64_t service_io(struct worker* w, uint64_t now) {
    // Only the owner issues cancellation. The kernel serializes the
    // request with completion and posts one CQE on the original ring.
    if (w->cancel_io) {
        w->cancel_io = 0;
        for (uint64_t mask = w->watch & ~w->raw; mask; mask &= mask - 1) {
            unsigned ring = __builtin_ctzll(mask);
            for (struct spring* s = w->lanes[ring].head; s; s = s->next)
                if (s->cancelled) raw_syscall2(SYS_URING_CANCEL, ring, s->index);
        }
    }
    uint64_t ready = raw_syscall4(SYS_URING_PARK, w->watch, 0, 0, 0);
    uint64_t next = 0;
    for (uint64_t todo = ready | w->raw; todo; todo &= todo - 1) {
        unsigned ring = __builtin_ctzll(todo);
        uint64_t bit = 1ull << ring;
        if (!(w->raw & bit)) {
            drain(ring);
            continue;
        }
        struct lane* lane = &w->lanes[ring];
        struct spring* s = lane->head;
        // An application-owned wait never takes ownership of its SQEs.
        if (s->cancelled) {
            w->watch &= ~bit;
            w->raw &= ~bit;
            resume_io(lane, &lane->head, ST_CANCELLED, 0);
            continue;
        }
        if (!(ready & bit) && s->deadline > now) {
            if (!next || next > s->deadline) next = s->deadline;
            continue;
        }
        int n = raw_syscall4(SYS_URING_WAIT, ring, (uintptr_t)s->cqes, s->max_cqes, 0);
        w->watch &= ~bit;
        w->raw &= ~bit;
        resume_io(lane, &lane->head, n, !n);
    }
    return next;
}

int st_sleep(unsigned ms) {
    if (!current()) return -1;
    if (!ms) return st_yield();
    struct spring* s = current();
    if (s->cancelled) return ST_CANCELLED;
    s->state = SLEEPING;
    s->deadline = now_ms() + ms;
    suspend();
    return s->result;
}

// A timed channel wait may complete anywhere in the heap. Track each
// move so a match or close can withdraw its timer in O(log n).
static void place_timer(unsigned pos, struct spring* s) {
    rt.slots[pos].timer = s;
    s->timer_pos = pos + 1;
}

static unsigned sift_up(unsigned pos, struct spring* s) {
    while (pos) {
        unsigned parent = (pos - 1) / 2;
        if (rt.slots[parent].timer->deadline <= s->deadline) break;
        place_timer(pos, rt.slots[parent].timer);
        pos = parent;
    }
    place_timer(pos, s);
    return pos;
}

static void insert_timer(struct spring* s) {
    unsigned pos = sift_up(rt.timers, s);
    rt.timers++;
    // Every parked worker must recalculate an earlier deadline. A lone
    // designated timer waiter might block inside its next callback.
    if (!pos) while (rt.idle) notify_one();
}

static void remove_timer(struct spring* s) {
    unsigned pos = s->timer_pos - 1;
    s->timer_pos = 0;
    unsigned n = --rt.timers;
    struct spring* last = rt.slots[n].timer;
    rt.slots[n].timer = NULL;
    if (pos == n || sift_up(pos, last) != pos) return;
    while (2 * pos + 1 < n) {
        unsigned child = 2 * pos + 1;
        if (child + 1 < n && rt.slots[child + 1].timer->deadline <
                             rt.slots[child].timer->deadline) child++;
        if (last->deadline <= rt.slots[child].timer->deadline) break;
        place_timer(pos, rt.slots[child].timer);
        pos = child;
    }
    place_timer(pos, last);
}

// Match, close, timeout and cancellation serialize under control. Revoke
// every other registration before publishing the winner to a worker.
static void wake_channel(struct spring* s, struct arm* winner, int result, uintptr_t value) {
    struct channel_wait* wait = s->channel;
    if (winner) {
        if (wait->count > 1) rt.stats.selections++;
        wait->winner = winner - wait->arms;
        wait->value = value;
    }
    for (unsigned i = 0; i < wait->count; i++) {
        struct arm* a = &wait->arms[i];
        if (a->prev) a->prev->next = a->next;
        else a->queue->head = a->next;
        if (a->next) a->next->prev = a->prev;
        else a->queue->tail = a->prev;
    }
    if (s->timer_pos) remove_timer(s);
    rt.stats.channel_waiting--;
    if (result == ST_TIMEOUT) rt.stats.channel_timeouts++;
    s->result = result;
    s->channel = NULL;
    enqueue(self, s);
}

static void cancel_group(struct scope*, int, struct spring**);
static void deliver_cancellations(struct spring*);

static void expire(uint64_t now) {
    while (rt.timers && rt.slots[0].timer->deadline <= now) {
        struct spring* s = rt.slots[0].timer;
        if (s->parked == SCOPE_WAIT) {
            // cancel_group disarms this timer. Only leave_scope may
            // resume the parent whose stack contains the group record.
            struct spring* list = NULL;
            rt.stats.scope_timeouts++;
            cancel_group(s->owned, ST_TIMEOUT, &list);
            deliver_cancellations(list);
        } else if (s->parked == CHANNEL_WAIT) wake_channel(s, NULL, ST_TIMEOUT, 0);
        else {
            remove_timer(s);
            rt.stats.sleeping--;
            s->result = 0;
            enqueue(self, s);
        }
    }
}

st_channel* st_channel_create(size_t capacity) {
    if (!self || capacity > ((size_t)-1 - sizeof(st_channel)) / sizeof(uintptr_t))
        return NULL;
    st_channel* c = heap_alloc_shared(sizeof(*c) + capacity * sizeof(uintptr_t));
    if (c) *c = (st_channel){.capacity = capacity};
    return c;
}

int st_channel_close(st_channel* c) {
    if (!self || !c) return -1;
    lock(&rt.control);
    int result = c->closed ? ST_CLOSED : 0;
    c->closed = 1;
    while (c->senders.head)
        wake_channel(c->senders.head->owner, c->senders.head, ST_CLOSED, 0);
    while (c->receivers.head)
        wake_channel(c->receivers.head->owner, c->receivers.head, ST_CLOSED, 0);
    thread_mutex_unlock(&rt.control);
    return result;
}

int st_channel_destroy(st_channel* c) {
    if (self != &rt.pool[0] || rt.running || !c || !c->closed) return -1;
    free(c);
    return 0;
}

static void buffer_push(st_channel* c, uintptr_t value) {
    c->data[(c->head + c->count) % c->capacity] = value;
    c->count++;
    rt.stats.channel_sent++;
}

// Commit immediately or leave all channel state untouched.
static int try_case(const struct st_case* item, uintptr_t* value) {
    st_channel* c = item->channel;
    if (item->op == ST_SEND) {
        if (c->closed) return ST_CLOSED;
        struct arm* peer = c->receivers.head;
        if (peer) {
            wake_channel(peer->owner, peer, 0, item->value);
            rt.stats.channel_sent++;
            rt.stats.channel_received++;
        } else if (c->count < c->capacity) buffer_push(c, item->value);
        else return ST_TIMEOUT;
    } else {
        struct arm* peer = c->senders.head;
        if (c->count) {
            *value = c->data[c->head];
            c->head = (c->head + 1) % c->capacity;
            c->count--;
            if (peer) buffer_push(c, peer->value);
        } else if (peer) {
            *value = peer->value;
            rt.stats.channel_sent++;
        } else return c->closed ? ST_CLOSED : ST_TIMEOUT;
        if (peer) wake_channel(peer->owner, peer, 0, 0);
        rt.stats.channel_received++;
    }
    return 0;
}

// A probe of every alternative precedes registration, under one lock.
// Rotate the first candidate on each selection. Duplicate channels
// need independent queue links, including opposite directions.
static int choose(struct st_case* cases, unsigned count, unsigned* selected, long ms) {
    struct spring* s = current();
    if (!s || !cases || !count || !selected) return -1;
    for (unsigned i = 0; i < count; i++)
        if (!cases[i].channel || (cases[i].op != ST_SEND && cases[i].op != ST_RECV))
            return -1;

    struct arm local[4];
    struct arm* arms = count > 4 && ms ? heap_alloc_shared(count * sizeof(*arms)) : local;
    if (!arms) return -1;
    struct channel_wait wait = {.arms = arms, .count = count};
    int result = ST_CANCELLED;
    lock(&rt.control);
    if (s->cancelled) goto unlock;
    unsigned first = s->select_cursor % count;
    unsigned i = first;
    do {
        result = try_case(&cases[i], &wait.value);
        if (result != ST_TIMEOUT) {
            if (count > 1) rt.stats.selections++;
            wait.winner = i;
            goto unlock;
        }
        if (++i == count) i = 0;
    } while (i != first);
    if (!ms) goto unlock;

    do {
        st_channel* c = cases[i].channel;
        struct wait_queue* q = cases[i].op == ST_SEND ? &c->senders : &c->receivers;
        struct arm* a = &arms[i];
        *a = (struct arm){.owner = s, .queue = q, .prev = q->tail,
                          .value = cases[i].op == ST_SEND ? cases[i].value : 0};
        if (q->tail) q->tail->next = a;
        else q->head = a;
        q->tail = a;
        if (++i == count) i = 0;
    } while (i != first);
    s->state = CHANNEL_WAIT;
    s->channel = &wait;
    rt.stats.channel_waiting++;
    if (ms > 0) {
        s->deadline = now_ms() + ms;
        insert_timer(s);
    }
    suspend(); // returned() unlocks control after the switch
    result = s->result;
    goto done;
unlock:
    thread_mutex_unlock(&rt.control);
done:
    if (arms != local) free(arms);
    if (!result || result == ST_CLOSED) {
        *selected = wait.winner;
        if (count > 1) s->select_cursor = wait.winner + 1;
        if (!result && cases[wait.winner].op == ST_RECV)
            cases[wait.winner].value = wait.value;
    }
    return result;
}

int st_select(struct st_case* cases, unsigned count, unsigned* selected) {
    return choose(cases, count, selected, -1);
}

int st_select_timeout(struct st_case* cases, unsigned count, unsigned* selected, unsigned ms) {
    return choose(cases, count, selected, ms);
}

static int channel_op(st_channel* c, uintptr_t value, uintptr_t* out, long ms) {
    struct st_case item = {c, out ? ST_RECV : ST_SEND, value};
    unsigned index;
    int result = choose(&item, 1, &index, ms);
    if (!result && out) *out = item.value;
    return result;
}

int st_send(st_channel* c, uintptr_t value) {
    return channel_op(c, value, NULL, -1);
}

int st_recv(st_channel* c, uintptr_t* out) {
    return out ? channel_op(c, 0, out, -1) : -1;
}

int st_send_timeout(st_channel* c, uintptr_t value, unsigned ms) {
    return channel_op(c, value, NULL, ms);
}

int st_recv_timeout(st_channel* c, uintptr_t* out, unsigned ms) {
    return out ? channel_op(c, 0, out, ms) : -1;
}

int st_cancelled(void) {
    return current() && current()->cancelled;
}

// Only parked is stable under control. A running or queued Spring
// observes the sticky flag at a checkpoint. Mark before linking so the
// work list needs neither recursion nor allocation even for deep scopes.
static void request_cancel(struct spring* s, struct spring** list) {
    if (s->cancelled) return;
    s->cancelled = 1;
    rt.stats.cancellations++;
    s->cancel_next = *list;
    *list = s;
}

static void cancel_group(struct scope* group, int error, struct spring** list) {
    if (group->result) return;
    if (group->parent->timer_pos) remove_timer(group->parent);
    group->result = error;
    for (struct spring* it = group->members; it; it = it->group_next)
        request_cancel(it, list);
}

static void deliver_cancellations(struct spring* list) {
    while (list) {
        struct spring* s = list;
        list = s->cancel_next;
        s->cancel_next = NULL;
        switch (s->parked) {
        case SLEEPING:
            remove_timer(s);
            rt.stats.sleeping--;
            s->result = ST_CANCELLED;
            enqueue(self, s);
            break;
        case WAITING: {
            if (s->prev) s->prev->next = s->next;
            else s->waiting_on->joiners = s->next;
            if (s->next) s->next->prev = s->prev;
            s->waiting_on = NULL;
            rt.stats.waiting--;
            s->result = ST_CANCELLED;
            enqueue(self, s);
            break;
        }
        case CHANNEL_WAIT:
            wake_channel(s, NULL, ST_CANCELLED, 0);
            break;
        case IO_WAIT:
            s->last->cancel_io = 1;
            notify(s->last);
            break;
        case SCOPE_WAIT:
            // Parent storage stays live until the last child exits.
            cancel_group(s->owned, ST_CANCELLED, &list);
            break;
        default:
            break;
        }
    }
}

int st_cancel(st_id id) {
    if (!self) return -1;
    unsigned index = (unsigned)id - 1;
    lock(&rt.control);
    struct spring* s = index < rt.used ? rt.slots[index].active : NULL;
    int valid = s && s->id == id;
    if (valid) {
        struct spring* list = NULL;
        request_cancel(s, &list);
        deliver_cancellations(list);
    }
    thread_mutex_unlock(&rt.control);
    return valid ? 0 : -1;
}

static int run_scope(st_fn fn, void* arg, unsigned ms) {
    struct spring* s = current();
    if (!s || !fn) return -1;
    struct scope group = {.parent = s};
    lock(&rt.control);
    if (s->cancelled || !spawn_locked(fn, arg, ST_DEFAULT_STACK, &group)) {
        int result = s->cancelled ? ST_CANCELLED : -1;
        thread_mutex_unlock(&rt.control);
        return result;
    }
    if (ms) {
        s->deadline = now_ms() + ms;
        insert_timer(s);
    }
    s->owned = &group;
    s->state = SCOPE_WAIT;
    rt.stats.scope_waiting++;
    suspend();
    return group.result;
}

int st_scope(st_fn fn, void* arg) {
    return run_scope(fn, arg, 0);
}

int st_scope_timeout(st_fn fn, void* arg, unsigned ms) {
    return ms ? run_scope(fn, arg, ms) : -1;
}

int st_scope_fail(int error) {
    struct spring* s = current();
    if (!s || !s->group || !error) return -1;
    lock(&rt.control);
    struct spring* list = NULL;
    cancel_group(s->group, error, &list);
    deliver_cancellations(list);
    thread_mutex_unlock(&rt.control);
    return 0;
}

static void leave_scope(struct spring* s) {
    struct scope* group = s->group;
    if (s->group_prev) s->group_prev->group_next = s->group_next;
    else group->members = s->group_next;
    if (s->group_next) s->group_next->group_prev = s->group_prev;
    if (!group->members) {
        struct spring* parent = group->parent;
        if (parent->timer_pos) remove_timer(parent);
        parent->owned = NULL;
        rt.stats.scope_waiting--;
        enqueue(self, parent);
    }
}

static void stop_drive(int result) {
    rt.drive_result = result;
    rt.target = NULL;
    rt.running = 0;
    while (rt.idle) notify_one();
}

// All possible channel peers are Springs. With only indefinite channel
// waits, joins and scopes left there is no wake source. Return control
// to the leader, preserving the queues for a close or a new producer.
static int stalled(void) {
    return rt.stats.live && !rt.timers &&
           rt.stats.live == rt.stats.waiting + rt.stats.channel_waiting + rt.stats.scope_waiting;
}

static void finish(struct spring* s) {
    while (s->joiners) {
        struct spring* w = s->joiners;
        s->joiners = w->next;
        w->waiting_on = NULL;
        w->result = 0;
        rt.stats.waiting--;
        enqueue(self, w);
    }
    if (s->group) leave_scope(s);
    rt.slots[s->index].active = NULL;
    rt.stats.live--;
    rt.stats.completed++;
    if (!rt.stats.live || s == rt.target) stop_drive(0);
    recycle(s, s->cacheable && rt.slots[s->index].generation != ~0u &&
               rt.stats.cached < CACHE_LIMIT);
}

// Called only after switching back onto the private scheduler stack.
// Publishing a yielding Spring earlier would let a thief restore a
// half-saved context or even run the same stack concurrently.
static void returned(struct worker* w, struct spring* s) {
    if (s->state == READY) {
        if (!s->interrupted) w->yields++;
        lock(&w->lock);
        append(s->pins || s->rings || s->interrupted ? &w->bound : &w->mobile, s);
        int share = w->mobile.count && w->mobile.count + w->bound.count > 1;
        w->available = w->mobile.count;
        thread_mutex_unlock(&w->lock);
        if (share && rt.idle) {
            lock(&rt.control);
            notify_one();
            thread_mutex_unlock(&rt.control);
        }
        return;
    }
    // Join, channel and scope waits passed control across the switch.
    // Sleep and I/O must recheck cancellation after acquiring control
    // to cover a request racing the initial check and context save.
    if (s->state != WAITING && s->state != CHANNEL_WAIT && s->state != SCOPE_WAIT)
        lock(&rt.control);
    s->parked = s->state;
    if (s->state == IO_WAIT) {
        if (++rt.stats.io_waiting > rt.stats.io_peak)
            rt.stats.io_peak = rt.stats.io_waiting;
        if (s->cancelled) w->cancel_io = 1;
    } else if (s->state == SLEEPING) {
        if (s->cancelled) {
            s->result = ST_CANCELLED;
            enqueue(w, s);
        } else {
            rt.stats.sleeping++;
            insert_timer(s);
        }
    } else if (s->state == FINISHED) finish(s);
    if (rt.running && stalled()) stop_drive(ST_DEADLOCK);
    thread_mutex_unlock(&rt.control);
}

static struct spring* find_work(struct worker* w) {
    lock(&rt.control);
    struct spring* s = NULL;
    if (rt.running) {
        uint64_t now = (rt.timers || w->raw) ? now_ms() : 0;
        // An expired scope can cancel the last outstanding I/O on this
        // very worker. Process that cancellation before deciding to park.
        if (rt.timers) expire(now);
        uint64_t next = w->watch ? service_io(w, now) : 0;
        if (rt.retired.count) collect(2);
        if (rt.timers && (!next || next > rt.slots[0].timer->deadline))
            next = rt.slots[0].timer->deadline;
        // Publish idle before the final scan. A yielding producer either
        // sees this bit or has already published its available count.
        unsigned bit = 1u << w->index;
        rt.idle |= bit;
        s = local_pop(w);
        if (!s && rt.n > 1) s = steal(w);
        if (!s) {
            unsigned timeout = FUTEX_FOREVER;
            if (next) {
                uint64_t delay = next - now;
                timeout = delay >= FUTEX_FOREVER ? FUTEX_FOREVER - 1 : (unsigned)delay;
            }
            unsigned event = w->event;
            rt.stats.parks++;
            if (w->watch) rt.stats.io_parks++;
            thread_mutex_unlock(&rt.control);
            // The kernel checks the event and the ring levels in the
            // same critical section that parks the worker.
            if (w->watch)
                raw_syscall4(SYS_URING_PARK, w->watch, (uintptr_t)&w->event, event, timeout);
            else futex_wait(&w->event, event, timeout);
            lock(&rt.control);
        }
        rt.idle &= ~bit;
    }
    thread_mutex_unlock(&rt.control);
    return s;
}

// An interrupted instruction may have live TLS addresses. Keep its
// continuation on this worker until the next ordinary suspension.
// Two application ticks avoid slicing short callbacks that merely
// happened to start just before a tick. No lock is held on dispatch.
static int dispatch_spring(struct worker* w, struct spring* s) {
    uintptr_t* save = &w->tick.scheduler_sp;
    int tick = s->interrupted ? st_resume(save, &s->saved) : st_switch(save, s->sp);
    unsigned samples = 0;
    while (tick) {
        if (!thread_mutex_held() && !s->guarded && ++samples == 2) {
            w->preemptions++;
            // Give cooperative cancellation a final slice for cleanup.
            // A second expiry without any suspension retires the saved
            // stack through the normal join, scope and recycling path.
            if (s->cancelled && s->grace) {
                s->forced = 1;
                s->state = FINISHED;
            } else {
                s->grace = s->cancelled;
                s->saved = w->tick.capture;
                s->interrupted = 1;
                s->state = READY;
            }
            return 1;
        }
        tick = st_resume(save, &w->tick.capture);
    }
    s->interrupted = 0;
    s->grace = 0;
    return 0;
}

// Scheduler stack, before finish publishes completion to joins and scopes.
// No queue/control lock is held while detaching I/O or taking the heap lock.
// Normal returns may pass live objects back to the caller.
static void retire_resources(struct worker* w, struct spring* s) {
    while (s->rings) {
        int ring = __builtin_ctzll(s->rings);
        if (s->forced && !raw_syscall1(SYS_URING_FREE, ring)) w->reaped_rings++;
        st_ring_released(ring);
    }
    if (s->forced) {
        uint64_t result = raw_syscall1(SYS_SPRING_REAP, s->id);
        w->reaped_fds += (unsigned)result;
        w->cancelled_requests += result >> 32;
    }
    if (s->heap_used) w->reaped_blocks += heap_retire(&s->heap, s->forced);
    if (s->forced) w->forced_exits++;
}

static void schedule(struct worker* w) {
    unsigned budget = TIMER_INTERVAL;
    while (rt.running) {
        struct spring* s = NULL;
        if (budget || (!rt.timers && !w->watch)) s = local_pop(w);
        if (!s) {
            s = find_work(w);
            budget = TIMER_INTERVAL;
            if (!s) continue;
        }
        if (budget) budget--;
        if (s->last && s->last != w) w->migrations++;
        s->last = w;
        s->state = RUNNING;
        w->dispatches++;
        w->current = s;
        // Poll timers and I/O on the very next dispatch after a long slice.
        if (dispatch_spring(w, s)) budget = 0;
        w->current = NULL;
        if (s->state == FINISHED) retire_resources(w, s);
        returned(w, s);
    }
}

// One phase per drive. Even a late starter acknowledges an already
// completed phase. No pool or stack storage is freed until all workers
// have returned to their scheduler stacks and acknowledged the stop.
static int worker_main(void* arg) {
    self = arg;
    self->registered = register_tick(self) ? 2 : 1;
    futex_wake(&self->registered, 1);
    unsigned seen = 0;
    for (;;) {
        unsigned phase = rt.phase;
        if (rt.stopping) return 0;
        if (seen == phase) {
            futex_wait(&rt.phase, seen, FUTEX_FOREVER);
            continue;
        }
        seen = phase;
        schedule(self);
        if (!--rt.pending) futex_wake(&rt.pending, 1);
    }
}

static int drive(struct spring* target) {
    if (self != &rt.pool[0] || self->current || rt.running) return -1;
    // A native lock held by the leader would mask the whole drive.
    if (thread_mutex_held()) return -1;
    if (stalled()) return ST_DEADLOCK;
    rt.drive_result = 0;
    if (rt.stats.live) {
        rt.target = target;
        rt.pending = rt.n - 1;
        rt.running = 1;
        rt.phase++;
        if (rt.n > 1) futex_wake(&rt.phase, ~0u);
        schedule(self);
        unsigned left;
        while ((left = rt.pending)) futex_wait(&rt.pending, left, FUTEX_FOREVER);
    }
    collect(rt.retired.count);
    return rt.drive_result;
}

int st_run(void) {
    return drive(NULL);
}

int st_join(st_id id) {
    if (!self) return -1;
    unsigned index = (unsigned)id - 1;
    unsigned generation = id >> 32;
    lock(&rt.control);
    if (index >= rt.used || generation <= rt.floor ||
        generation > rt.slots[index].generation) goto invalid;
    struct spring* target = rt.slots[index].active;
    struct spring* s = current();
    if (!target || target->id != id || !s) {
        int completed = !target || target->id != id;
        thread_mutex_unlock(&rt.control);
        return completed ? 0 : drive(target);
    }
    if (s->cancelled) {
        thread_mutex_unlock(&rt.control);
        return ST_CANCELLED;
    }
    // A scope adds implicit parent -> member edges. Restrict joins by
    // members to their own group so a path cannot cross back upwards.
    if (s->group && s->group != target->group) goto invalid;
    for (struct spring* it = target; it; it = it->waiting_on)
        if (it == s) goto invalid;
    s->state = WAITING;
    s->waiting_on = target;
    s->prev = NULL;
    s->next = target->joiners;
    if (s->next) s->next->prev = s;
    target->joiners = s;
    rt.stats.waiting++;
    suspend(); // returned() unlocks control after the switch
    return s->result;
invalid:
    thread_mutex_unlock(&rt.control);
    return -1;
}
