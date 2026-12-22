#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

#define CACHE_LIMIT 16u
#define TIMER_INTERVAL 64u
#define STEAL_LIMIT 32u
#define NO_SLOT (~0u)

enum state { READY, RUNNING, SLEEPING, WAITING, FINISHED };

struct worker;

// Stable for the lifetime of the Spring, even when the slot array moves.
struct spring {
    uintptr_t sp;
    st_id id;
    st_fn fn;
    void *arg, *local;
    struct spring *next, *prev, *waiting_on, *joiners;
    struct worker* last;
    uint64_t deadline;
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
} __attribute__((aligned(64)));

// control protects the slot table, timers, lifecycle, join graph and
// parking protocol. Lock order: control -> one queue. Local dispatch and
// yield need only their queue. No callback runs with either lock held.
struct runtime {
    thread_mutex control;
    struct worker pool[ST_MAX_WORKERS];
    struct spring *cache, *retired, *target;
    struct slot* slots;
    unsigned capacity, used, first_free, floor, highest;
    unsigned n, cursor;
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

int st_sleep(unsigned ms) {
    if (!current()) return -1;
    if (!ms) return st_yield();
    current()->state = SLEEPING;
    current()->deadline = now_ms() + ms;
    suspend();
    return 0;
}

static void insert_timer(struct spring* s) {
    unsigned pos = rt.stats.sleeping++;
    while (pos) {
        unsigned parent = (pos - 1) / 2;
        if (rt.slots[parent].timer->deadline <= s->deadline) break;
        rt.slots[pos].timer = rt.slots[parent].timer;
        pos = parent;
    }
    rt.slots[pos].timer = s;
    rt.timers = rt.stats.sleeping;
    // Every parked worker must recalculate an earlier deadline. A lone
    // designated timer waiter might block inside its next callback.
    if (!pos) while (rt.idle) notify_one();
}

static void expire(uint64_t now) {
    while (rt.stats.sleeping && rt.slots[0].timer->deadline <= now) {
        enqueue(self, rt.slots[0].timer);
        unsigned n = --rt.stats.sleeping;
        struct spring* last = rt.slots[n].timer;
        unsigned pos = 0;
        while (2 * pos + 1 < n) {
            unsigned child = 2 * pos + 1;
            if (child + 1 < n && rt.slots[child + 1].timer->deadline <
                                 rt.slots[child].timer->deadline) child++;
            if (last->deadline <= rt.slots[child].timer->deadline) break;
            rt.slots[pos].timer = rt.slots[child].timer;
            pos = child;
        }
        rt.slots[pos].timer = last;
        rt.slots[n].timer = NULL;
    }
    rt.timers = rt.stats.sleeping;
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
    if (!rt.stats.live || s == rt.target) {
        rt.target = NULL;
        rt.running = 0;
        while (rt.idle) notify_one();
    }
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
    // st_join passes control to this scheduler on the same native
    // thread. Completion cannot publish a waiter until this unlock.
    if (s->state != WAITING) {
        lock(&rt.control);
        if (s->state == SLEEPING) insert_timer(s);
        else finish(s);
    }
    thread_mutex_unlock(&rt.control);
}

static struct spring* find_work(struct worker* w) {
    lock(&rt.control);
    struct spring* s = NULL;
    if (rt.running) {
        uint64_t now = rt.timers ? now_ms() : 0;
        if (rt.timers) expire(now);
        // Publish idle before the final scan. A yielding producer either
        // sees this bit or has already published its available count.
        unsigned bit = 1u << w->index;
        rt.idle |= bit;
        s = local_pop(w);
        if (!s && rt.n > 1) s = steal(w);
        if (!s) {
            unsigned timeout = FUTEX_FOREVER;
            if (rt.timers) {
                uint64_t delay = rt.slots[0].timer->deadline - now;
                timeout = delay >= FUTEX_FOREVER ? FUTEX_FOREVER - 1 : (unsigned)delay;
            }
            unsigned event = w->event;
            rt.stats.parks++;
            thread_mutex_unlock(&rt.control);
            futex_wait(&w->event, event, timeout);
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
        if (budget || !rt.timers) s = local_pop(w);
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
    return 0;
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
