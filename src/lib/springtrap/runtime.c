#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"

#define CACHE_LIMIT 16u
#define TIMER_INTERVAL 64u
#define NO_SLOT (~0u)

enum state { READY, RUNNING, SLEEPING, WAITING, FINISHED };

// A Spring lives at the high end of its first page. All references held
// across a switch point here, never into the growable slot array.
struct spring {
    uintptr_t sp;
    st_id id;
    st_fn fn;
    void *arg, *local;
    struct spring *next, *waiting_on, *joiners;
    uint64_t deadline;
    unsigned index, cacheable;
    enum state state;
} __attribute__((aligned(16)));

// IDs include a generation, so a join arriving after slot reuse cannot
// accidentally block on the replacement. timer is a separate binary heap
// indexed by heap position, independent of the slot's own lifecycle.
struct slot {
    struct spring *active, *timer;
    unsigned generation, next_free;
};

struct runtime {
    struct spring *head, *tail, *current, *cache, *retired;
    struct slot* slots;
    unsigned capacity, used, first_free, floor, highest;
    int initialized, running;
    uintptr_t scheduler_sp;
    struct st_stats stats;
};

static _Thread_local struct runtime rt;
static _Thread_local unsigned epoch;

extern void st_enter(void);
extern void st_switch(uintptr_t* save, uintptr_t restore);

static void suspend(void) {
    st_switch(&rt.current->sp, rt.scheduler_sp);
}

static void start(void) {
    struct spring* s = rt.current;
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

static void enqueue(struct spring* s) {
    s->state = READY;
    s->next = NULL;
    if (rt.tail) rt.tail->next = s;
    else rt.head = s;
    rt.tail = s;
    rt.stats.ready++;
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

int st_init(unsigned workers) {
    if (workers > 1 || rt.initialized || epoch == ~0u) return -1;
    rt = (struct runtime){.initialized = 1, .first_free = NO_SLOT,
                          .floor = epoch, .highest = epoch};
    return 0;
}

int st_shutdown(void) {
    if (!rt.initialized || rt.running || rt.stats.live) return -1;
    while (rt.cache) {
        struct spring* s = rt.cache;
        rt.cache = s->next;
        rt.stats.cached--;
        recycle(s, 0);
    }
    collect();
    if (rt.retired) return -1;
    epoch = rt.highest;
    free(rt.slots);
    rt = (struct runtime){0};
    return 0;
}

int st_stats(struct st_stats* out) {
    if (!rt.initialized || !out) return -1;
    *out = rt.stats;
    return 0;
}

st_id st_spawn_sized(st_fn fn, void* arg, size_t bytes) {
    if (!rt.initialized || !fn || !bytes || bytes > STACK_MAX_BYTES) return 0;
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
    enqueue(s);
    rt.stats.spawned++;
    if (++rt.stats.live > rt.stats.peak) rt.stats.peak = rt.stats.live;
    return id;
}

st_id st_spawn(st_fn fn, void* arg) {
    return st_spawn_sized(fn, arg, ST_DEFAULT_STACK);
}

st_id st_current(void) {
    return rt.current ? rt.current->id : 0;
}

void* st_local(void) {
    return rt.current ? rt.current->local : NULL;
}

int st_set_local(void* value) {
    if (!rt.current) return -1;
    rt.current->local = value;
    return 0;
}

int st_yield(void) {
    if (!rt.current) return -1;
    rt.stats.yields++;
    enqueue(rt.current);
    suspend();
    return 0;
}

static uint64_t now_ms(void) {
    return raw_syscall0(SYS_MONOTONIC_MS);
}

int st_sleep(unsigned ms) {
    if (!rt.current) return -1;
    if (!ms) return st_yield();
    struct spring* s = rt.current;
    s->state = SLEEPING;
    s->deadline = now_ms() + ms;
    unsigned pos = rt.stats.sleeping++;
    while (pos) {
        unsigned parent = (pos - 1) / 2;
        if (rt.slots[parent].timer->deadline <= s->deadline) break;
        rt.slots[pos].timer = rt.slots[parent].timer;
        pos = parent;
    }
    rt.slots[pos].timer = s;
    suspend();
    return 0;
}

static void expire(uint64_t now) {
    while (rt.stats.sleeping && rt.slots[0].timer->deadline <= now) {
        enqueue(rt.slots[0].timer);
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
}

static void finish(struct spring* s) {
    while (s->joiners) {
        struct spring* w = s->joiners;
        s->joiners = w->next;
        w->waiting_on = NULL;
        rt.stats.waiting--;
        enqueue(w);
    }
    rt.slots[s->index].active = NULL;
    rt.stats.live--;
    rt.stats.completed++;
    recycle(s, s->cacheable && rt.slots[s->index].generation != ~0u &&
               rt.stats.cached < CACHE_LIMIT);
}

static int drive(struct spring* target) {
    if (!rt.initialized || rt.running) return -1;
    rt.running = 1;
    int result = 0;
    unsigned budget = 0;
    while (rt.stats.live) {
        // Amortize clock reads when there is runnable work. Always check
        // before parking the native thread, even with budget left.
        if (rt.stats.sleeping && (!rt.head || !budget)) {
            budget = TIMER_INTERVAL;
            uint64_t now = now_ms();
            expire(now);
            if (!rt.head) {
                sleep(rt.slots[0].timer->deadline - now);
                continue;
            }
        }
        struct spring* s = rt.head;
        if (!s) {
            result = -1;
            break;
        }
        rt.head = s->next;
        if (!rt.head) rt.tail = NULL;
        rt.stats.ready--;
        if (budget) budget--;
        rt.stats.dispatches++;
        s->state = RUNNING;
        rt.current = s;
        st_switch(&rt.scheduler_sp, s->sp);
        rt.current = NULL;
        if (s->state == FINISHED) {
            int stop = s == target;
            finish(s);
            if (stop) break;
        }
    }
    collect();
    rt.running = 0;
    return result;
}

int st_run(void) {
    return drive(NULL);
}

int st_join(st_id id) {
    unsigned index = (unsigned)id - 1;
    unsigned generation = id >> 32;
    if (!rt.initialized || index >= rt.used || generation <= rt.floor ||
        generation > rt.slots[index].generation) return -1;
    struct spring* target = rt.slots[index].active;
    if (!target || target->id != id) return 0;
    struct spring* s = rt.current;
    if (!s) return drive(target);
    for (struct spring* it = target; it; it = it->waiting_on)
        if (it == s) return -1;
    s->state = WAITING;
    s->waiting_on = target;
    s->next = target->joiners;
    target->joiners = s;
    rt.stats.waiting++;
    suspend();
    return 0;
}
