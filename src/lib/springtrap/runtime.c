#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CACHE_LIMIT 16u
#define TIMER_INTERVAL 64u
#define STEAL_LIMIT 32u
#define NO_SLOT (~0u)

enum state { READY, RUNNING, SLEEPING, WAITING, CHANNEL_WAIT, IO_WAIT, FINISHED };

struct worker;

// Stable for the lifetime of the Spring, even when the slot array moves.
struct spring {
    uintptr_t sp;
    st_id id;
    st_fn fn;
    void *arg, *local;
    struct spring *next, *prev, *waiting_on, *joiners;
    struct worker* last;
    struct channel_wait* channel;
    unsigned timer_pos; // One-based heap position, zero when untimed.
    uint64_t deadline;
    struct uring_cqe* cqes;
    int io_result, max_cqes;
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

struct st_channel {
    struct queue senders, receivers;
    size_t capacity, head, count;
    int closed;
    uintptr_t data[];
};

// Lives on the caller's suspended stack. Never publish an application
// output pointer to another worker. Copy out only after resumption.
struct channel_wait {
    struct queue* queue;
    uintptr_t value;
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
    uintptr_t scheduler_sp;
    _Atomic uint64_t dispatches, yields, migrations;
    uint64_t watch, raw;
    struct lane lanes[URING_MAX_RINGS];
} __attribute__((aligned(64)));

// control protects slots, timers, channels, lifecycle, joins and
// parking protocol. Lock order: control -> one queue. Local dispatch and
// yield need only their queue. No callback runs with either lock held.
struct runtime {
    thread_mutex control;
    struct worker pool[ST_MAX_WORKERS];
    struct spring *cache, *retired, *target;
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
extern void st_switch(uintptr_t* save, uintptr_t restore);

static struct spring* current(void) {
    return self ? self->current : NULL;
}

// Re-read FS on every suspension. Inlining into start() lets GCC hoist
// the TLS base across a callback that may resume on a different worker.
static __attribute__((noipa)) void suspend(void) {
    st_switch(&self->current->sp, self->scheduler_sp);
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
        unsigned expected = 0;
        if (!__atomic_load_n(&m->state, __ATOMIC_RELAXED) &&
            __atomic_compare_exchange_n(&m->state, &expected, 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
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
    unsigned pinned = s->pins;
    if (pinned) w = s->last;
    s->state = READY;
    lock(&w->lock);
    append(s->pins ? &w->bound : &w->mobile, s);
    w->available = w->mobile.count;
    thread_mutex_unlock(&w->lock);
    if (pinned) notify(w);
    else notify_one();
}

static int expand(void) {
    if (rt.capacity >= STACK_MAX_SLOTS) return -1;
    unsigned capacity = rt.capacity ? rt.capacity * 2 : 64;
    struct slot* slots = malloc(capacity * sizeof(*slots));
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

// Always called from the scheduler stack. Defer reuse when an outstanding
// uring request still refers to this memory. No allocations on retirement.
static void recycle(struct spring* s, int cache) {
    unsigned index = s->index;
    if (raw_syscall2(SYS_STACK_RELEASE, top_of(s), cache)) {
        s->next = rt.retired;
        rt.retired = s;
        rt.stats.retired++;
    } else if (cache) {
        s->next = rt.cache;
        rt.cache = s;
        rt.stats.cached++;
    } else if (rt.slots[index].generation != ~0u) {
        rt.slots[index].next_free = rt.first_free;
        rt.first_free = index;
    }
}

static void collect(void) {
    struct spring* pending = rt.retired;
    rt.retired = NULL;
    rt.stats.retired = 0;
    while (pending) {
        struct spring* next = pending->next;
        recycle(pending, 0);
        pending = next;
    }
}

static int worker_main(void* arg);

static void stop_pool(unsigned created) {
    rt.stopping = 1;
    rt.phase++;
    if (created > 1) futex_wake(&rt.phase, ~0u);
    for (unsigned i = 1; i < created; i++)
        thread_join(rt.pool[i].tid, NULL);
    self = NULL;
}

int st_init(unsigned workers) {
    if (self || workers > ST_MAX_WORKERS || thread_id() || epoch == ~0u) return -1;
    if (!workers) workers = thread_cpu_count();
    if (!workers || workers > ST_MAX_WORKERS) return -1;
    rt = (struct runtime){.first_free = NO_SLOT, .floor = epoch,
                          .highest = epoch, .n = workers};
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
    collect();
    if (rt.retired) return -1;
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
    for (unsigned i = 0; i < rt.n; i++) {
        struct worker* w = &rt.pool[i];
        lock(&w->lock);
        snapshot.ready += w->mobile.count + w->bound.count;
        thread_mutex_unlock(&w->lock);
        uint64_t runs = w->dispatches;
        snapshot.active_workers += runs != 0;
        snapshot.dispatches += runs;
        snapshot.yields += w->yields;
        snapshot.migrations += w->migrations;
    }
    thread_mutex_unlock(&rt.control);
    *out = snapshot;
    return 0;
}

static st_id spawn_locked(st_fn fn, void* arg, size_t bytes) {
    if (!fn || !bytes || bytes > STACK_MAX_BYTES) return 0;
    bytes = (bytes + STACK_PAGE_BYTES - 1) & ~(STACK_PAGE_BYTES - 1);
    struct spring* s;
    unsigned index;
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
    st_id id = spawn_locked(fn, arg, bytes);
    thread_mutex_unlock(&rt.control);
    return id;
}

st_id st_spawn(st_fn fn, void* arg) {
    return st_spawn_sized(fn, arg, ST_DEFAULT_STACK);
}

st_id st_current(void) {
    return current() ? current()->id : 0;
}

int st_worker_id(void) {
    return current() ? (int)self->index : -1;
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
    current()->state = READY;
    suspend();
    return 0;
}

static uint64_t now_ms(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

// Ring metadata belongs exclusively to its native worker. A managed ring
// multiplexes one request per suspended Spring. The slot stays live until
// completion, so the kernel needs only an index, never a Spring pointer.
int st_uring_reserved(int ring) {
    return self && (unsigned)ring < URING_MAX_RINGS && (self->watch & (1ull << ring));
}

static int await_io(struct spring* s, unsigned ring) {
    struct lane* lane = &self->lanes[ring];
    s->state = IO_WAIT;
    s->next = lane->head;
    lane->head = s;
    lane->count++;
    self->watch |= 1ull << ring;
    suspend();
    return s->io_result;
}

// The libc wait contract includes immediate return for an empty ring,
// validation of the output range, and no cancellation on a wait timeout.
int st_uring_wait(int ring, struct uring_cqe* cqes, int max, unsigned ms) {
    if (st_uring_reserved(ring)) return -1;
    struct spring* s = current();
    if (!s || !ms || max <= 0)
        return raw_syscall4(SYS_URING_WAIT, ring, (uintptr_t)cqes, max, ms);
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
    uint64_t available = self->watch & ~self->raw;
    while (available && self->lanes[__builtin_ctzll(available)].count == URING_MAX_SQES)
        available &= available - 1;
    int ring = available ? __builtin_ctzll(available) : uring_create(URING_MAX_SQES);
    if (ring < 0) return -1;
    struct uring_sqe sqe = {.op = op, .fd = fd, .buf = buffer, .len = size, .uarg = s->index};
    if (raw_syscall3(SYS_URING_SUBMIT_TIMED, ring, (uintptr_t)&sqe, ms)) {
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
    s->io_result = result;
    rt.stats.io_waiting--;
    rt.stats.io_completed++;
    if (timeout) rt.stats.io_timeouts++;
    enqueue(self, s);
}

// Single-worker fork copies suspended stacks but no kernel rings. Fail
// inherited waits before the child can reuse any of the parent's IDs.
void st_after_fork(void) {
    if (!self || !self->watch) return;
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
    current()->state = SLEEPING;
    current()->deadline = now_ms() + ms;
    suspend();
    return 0;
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

// Match, close and timeout all claim a waiter under control. Remove both
// links before enqueue, which can publish the stack to another CPU.
static void wake_channel(struct spring* s, int result) {
    struct channel_wait* wait = s->channel;
    struct queue* q = wait->queue;
    if (s->prev) s->prev->next = s->next;
    else q->head = s->next;
    if (s->next) s->next->prev = s->prev;
    else q->tail = s->prev;
    q->count--;
    if (s->timer_pos) remove_timer(s);
    rt.stats.channel_waiting--;
    if (result == ST_TIMEOUT) rt.stats.channel_timeouts++;
    wait->result = result;
    s->channel = NULL;
    enqueue(self, s);
}

static void expire(uint64_t now) {
    while (rt.timers && rt.slots[0].timer->deadline <= now) {
        struct spring* s = rt.slots[0].timer;
        if (s->state == CHANNEL_WAIT) wake_channel(s, ST_TIMEOUT);
        else {
            remove_timer(s);
            rt.stats.sleeping--;
            enqueue(self, s);
        }
    }
}

st_channel* st_channel_create(size_t capacity) {
    if (!self || capacity > ((size_t)-1 - sizeof(st_channel)) / sizeof(uintptr_t))
        return NULL;
    st_channel* c = malloc(sizeof(*c) + capacity * sizeof(uintptr_t));
    if (c) *c = (st_channel){.capacity = capacity};
    return c;
}

int st_channel_close(st_channel* c) {
    if (!self || !c) return -1;
    lock(&rt.control);
    int result = c->closed ? ST_CLOSED : 0;
    c->closed = 1;
    while (c->senders.head) wake_channel(c->senders.head, ST_CLOSED);
    while (c->receivers.head) wake_channel(c->receivers.head, ST_CLOSED);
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

// NULL out means send. A negative wait means no deadline. In the full
// buffer case refill before unlocking so a new producer cannot overtake
// the oldest queued sender.
static int channel_op(st_channel* c, uintptr_t value, uintptr_t* out, long ms) {
    struct spring* s = current();
    if (!s || !c) return -1;
    int result = 0;
    lock(&rt.control);
    if (!out && c->closed) result = ST_CLOSED;
    else if (!out && c->receivers.head) {
        struct spring* peer = c->receivers.head;
        peer->channel->value = value;
        wake_channel(peer, 0);
        rt.stats.channel_sent++;
        rt.stats.channel_received++;
    } else if (!out && c->count < c->capacity) {
        buffer_push(c, value);
    } else if (out && c->count) {
        value = c->data[c->head];
        c->head = (c->head + 1) % c->capacity;
        c->count--;
        rt.stats.channel_received++;
        if (c->senders.head) {
            buffer_push(c, c->senders.head->channel->value);
            wake_channel(c->senders.head, 0);
        }
    } else if (out && c->senders.head) {
        value = c->senders.head->channel->value;
        wake_channel(c->senders.head, 0);
        rt.stats.channel_sent++;
        rt.stats.channel_received++;
    } else if (c->closed) result = ST_CLOSED;
    else if (!ms) result = ST_TIMEOUT;
    else {
        struct channel_wait wait = {.queue = out ? &c->receivers : &c->senders,
                                    .value = value};
        s->state = CHANNEL_WAIT;
        s->channel = &wait;
        append(wait.queue, s);
        rt.stats.channel_waiting++;
        if (ms > 0) {
            s->deadline = now_ms() + ms;
            insert_timer(s);
        }
        suspend(); // returned() unlocks control after the switch
        if (!wait.result && out) *out = wait.value;
        return wait.result;
    }
    thread_mutex_unlock(&rt.control);
    if (!result && out) *out = value;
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

static void stop_drive(int result) {
    rt.drive_result = result;
    rt.target = NULL;
    rt.running = 0;
    while (rt.idle) notify_one();
}

// All possible channel peers are Springs. With only indefinite channel
// waits and joins left there is no internal wake source. Return control
// to the leader, preserving the queues for a close or a new producer.
static int stalled(void) {
    return rt.stats.live && !rt.timers &&
           rt.stats.live == rt.stats.waiting + rt.stats.channel_waiting;
}

static void finish(struct spring* s) {
    while (s->joiners) {
        struct spring* w = s->joiners;
        s->joiners = w->next;
        w->waiting_on = NULL;
        rt.stats.waiting--;
        enqueue(self, w);
    }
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
        w->yields++;
        lock(&w->lock);
        append(s->pins ? &w->bound : &w->mobile, s);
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
    // Join and channel waits pass control to this scheduler on the
    // same native thread. No waiter can be published until this unlock.
    if (s->state != WAITING && s->state != CHANNEL_WAIT) {
        lock(&rt.control);
        if (s->state == IO_WAIT) {
            if (++rt.stats.io_waiting > rt.stats.io_peak)
                rt.stats.io_peak = rt.stats.io_waiting;
        } else if (s->state == SLEEPING) {
            rt.stats.sleeping++;
            insert_timer(s);
        } else finish(s);
    }
    if (rt.running && stalled()) stop_drive(ST_DEADLOCK);
    thread_mutex_unlock(&rt.control);
}

static struct spring* find_work(struct worker* w) {
    lock(&rt.control);
    struct spring* s = NULL;
    if (rt.running) {
        uint64_t now = (rt.timers || w->raw) ? now_ms() : 0;
        uint64_t next = w->watch ? service_io(w, now) : 0;
        if (rt.timers) expire(now);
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
        st_switch(&w->scheduler_sp, s->sp);
        w->current = NULL;
        returned(w, s);
    }
}

// One phase per drive. Even a late starter acknowledges an already
// completed phase. No pool or stack storage is freed until all workers
// have returned to their scheduler stacks and acknowledged the stop.
static int worker_main(void* arg) {
    self = arg;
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
    collect();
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
    for (struct spring* it = target; it; it = it->waiting_on)
        if (it == s) goto invalid;
    s->state = WAITING;
    s->waiting_on = target;
    s->next = target->joiners;
    target->joiners = s;
    rt.stats.waiting++;
    suspend(); // returned() unlocks control after the switch
    return 0;
invalid:
    thread_mutex_unlock(&rt.control);
    return -1;
}
