#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "lib/thread.h"

// A cancelled Spring cannot use managed output to report an assertion.
#define CHECK(expr) do { if (!(expr)) { \
    static const char message[] = "scope test failed: " #expr "\n"; \
    raw_syscall3(7, 1, (uintptr_t)message, sizeof(message) - 1); exit(1); \
} } while (0)

static struct st_stats stats(void) {
    struct st_stats s;
    CHECK(!st_stats(&s));
    return s;
}

static void drained(void) {
    struct st_stats s = stats();
    CHECK(!s.live && !s.ready && !s.waiting && !s.scope_waiting && !s.sleeping);
    CHECK(!s.io_waiting && !s.channel_waiting && !s.retired && s.spawned == s.completed);
}

static st_channel *a, *b;

static void create_channels(unsigned capacity) {
    a = st_channel_create(capacity);
    b = st_channel_create(capacity);
    CHECK(a && b);
}

static void destroy_channels(void) {
    CHECK(!st_channel_destroy(a) && !st_channel_destroy(b));
}

static void ready_cases(void* arg) {
    (void)arg;
    struct st_case cases[] = {{a, ST_SEND, 11}, {b, ST_SEND, 22}};
    unsigned index = 77;
    CHECK(st_select(NULL, 2, &index) == -1 && st_select(cases, 0, &index) == -1);
    cases[1].op = 99;
    CHECK(st_select(cases, 2, &index) == -1 && index == 77);
    cases[1].op = ST_SEND;
    for (unsigned i = 0; i < 100; i++) {
        CHECK(!st_select_timeout(cases, 2, &index, 0) && index == i % 2);
        uintptr_t value;
        CHECK(!st_recv(cases[index].channel, &value) && value == cases[index].value);
    }
    cases[0].op = cases[1].op = ST_RECV;
    CHECK(st_select_timeout(cases, 2, &index, 0) == ST_TIMEOUT);
    CHECK(st_select_timeout(cases, 2, &index, 20) == ST_TIMEOUT);
    CHECK(index == 1 && cases[0].value == 11 && cases[1].value == 22);
    CHECK(!st_channel_close(a) && st_select(cases, 2, &index) == ST_CLOSED && !index);
    CHECK(!st_channel_close(b));
}

// Opposite arms on a rendezvous channel must never match each other.
// Register duplicate alternatives on the heap and withdraw every loser.
static void mixed_cases(void* arg) {
    (void)arg;
    struct st_case cases[] = {{a, ST_RECV, 10}, {a, ST_SEND, 20}, {b, ST_RECV, 30},
                              {b, ST_RECV, 40}, {a, ST_SEND, 50}, {a, ST_RECV, 60}};
    unsigned index = 42;
    CHECK(st_select_timeout(cases, 6, &index, 20) == ST_TIMEOUT && index == 42);
    CHECK(!st_select(cases, 6, &index) && index == 1);
    CHECK(!st_select_timeout(cases, 6, &index, 60000) && index == 2);
    CHECK(cases[2].value == 123 && cases[3].value == 40);
    CHECK(st_select(cases, 6, &index) == ST_CLOSED && (index == 2 || index == 3));
    CHECK(!st_channel_close(a));
}

static void mixed_peer(void* arg) {
    (void)arg;
    uintptr_t value;
    CHECK(!st_recv(a, &value) && value == 20);
    CHECK(st_send_timeout(a, 42, 0) == ST_TIMEOUT);
    CHECK(!st_send(b, 123));
    CHECK(!st_channel_close(b));
}

static void select_basics(void) {
    create_channels(1);
    CHECK(st_spawn(ready_cases, NULL) && !st_run());
    destroy_channels();
    create_channels(0);
    CHECK(st_spawn(mixed_cases, NULL) && st_run() == ST_DEADLOCK);
    CHECK(stats().channel_waiting == 1 && st_spawn(mixed_peer, NULL) && !st_run());
    destroy_channels();
    drained();
    print("SELECT_OK\n");
}

static int ends[2], other[2];
static st_id reader, manual, sleeper, joiner;
static _Atomic unsigned cleaned;

static void cancelled_reader(void* arg) {
    (void)arg;
    char byte = 0;
    CHECK(read(ends[0], &byte, 1) == ST_CANCELLED && !byte && st_cancelled());
    CHECK(st_read(ends[0], &byte, 1) == ST_CANCELLED);
    cleaned++;
}

static void survivor(void* arg) {
    (void)arg;
    char byte;
    CHECK(read(other[0], &byte, 1) == 1 && byte == 'x');
}

static void manual_reader(void* arg) {
    (void)arg;
    CHECK(!st_pin());
    int ring = uring_create(1);
    char byte = 0;
    struct uring_sqe sqe = {.op = URING_OP_READ, .fd = ends[0], .buf = &byte, .len = 1};
    struct uring_cqe cqe;
    CHECK(ring >= 0 && !uring_submit(ring, &sqe));
    CHECK(uring_wait(ring, &cqe, 1, 60000) == ST_CANCELLED);
    CHECK(!uring_wait(ring, &cqe, 1, 0) && !byte);
    CHECK(!uring_free(ring) && !st_unpin());
    cleaned++;
}

static void long_sleep(void* arg) {
    (void)arg;
    sleep(60000);
    CHECK(st_cancelled() && st_sleep(60000) == ST_CANCELLED);
    CHECK(st_yield() == ST_CANCELLED);
    cleaned++;
}

static void join_sleep(void* arg) {
    (void)arg;
    CHECK(st_join(sleeper) == ST_CANCELLED);
    cleaned++;
}

static void cancel_waiters(void* arg) {
    (void)arg;
    for (;;) {
        struct st_stats s = stats();
        if (s.io_waiting == 3 && s.sleeping == 1 && s.waiting == 1) break;
        CHECK(!st_yield());
    }
    CHECK(!st_cancel(joiner) && !st_cancel(sleeper));
    CHECK(!st_cancel(reader) && !st_cancel(manual));
    while (cleaned != 4) CHECK(!st_yield());
    CHECK(write(other[1], "x", 1) == 1);
}

static void pre_cancelled(void* arg) {
    (void)arg;
    CHECK(st_cancelled() && !st_spawn(long_sleep, NULL));
    CHECK(st_scope(long_sleep, NULL) == ST_CANCELLED);
}

static void cancel_io(void) {
    CHECK(!pipe(ends) && !pipe(other));
    cleaned = 0;
    reader = st_spawn(cancelled_reader, NULL);
    manual = st_spawn(manual_reader, NULL);
    sleeper = st_spawn(long_sleep, NULL);
    joiner = st_spawn(join_sleep, NULL);
    CHECK(reader && manual && sleeper && joiner && st_spawn(survivor, NULL));
    CHECK(st_spawn(cancel_waiters, NULL) && !st_run());
    CHECK(cleaned == 4 && st_cancel(sleeper) == -1 && !st_join(sleeper));
    st_id id = st_spawn(pre_cancelled, NULL);
    CHECK(id && !st_cancel(id) && !st_cancel(id) && !st_run());
    CHECK(!close(ends[0]) && !close(ends[1]) && !close(other[0]) && !close(other[1]));
    drained();
    print("CANCEL_IO_OK\n");
}

#define JOINERS 64
static st_id target, fans[JOINERS];

static void join_target(void* arg) {
    (void)arg;
    uintptr_t value;
    CHECK(!st_recv(a, &value) && value == 123);
}

static void fan(void* arg) {
    int cancelled = (uintptr_t)arg % 3 == 0;
    CHECK(st_join(target) == (cancelled ? ST_CANCELLED : 0));
    CHECK(st_cancelled() == cancelled);
    cleaned++;
}

static void finish_target(void* arg) {
    (void)arg;
    CHECK(!st_send(a, 123));
}

// Force all join links to be present before removing a subset. Remaining
// waiters must survive removal of neighbors on both sides.
static void cancel_joins(void) {
    cleaned = 0;
    a = st_channel_create(0);
    target = st_spawn(join_target, NULL);
    CHECK(a && target);
    for (uintptr_t i = 0; i < JOINERS; i++) CHECK((fans[i] = st_spawn(fan, (void*)i)));
    CHECK(st_run() == ST_DEADLOCK && stats().waiting == JOINERS);
    for (unsigned i = 0; i < JOINERS; i += 3) CHECK(!st_cancel(fans[i]));
    CHECK(st_spawn(finish_target, NULL) && !st_run() && cleaned == JOINERS);
    CHECK(!st_channel_close(a) && !st_channel_destroy(a));
    drained();
    print("CANCEL_JOIN_OK\n");
}

static void tagged_cancel(void) {
    int ring = uring_create(3);
    CHECK(ring >= 0 && !pipe(ends));
    char bytes[3] = {0};
    for (unsigned i = 0; i < 3; i++) {
        struct uring_sqe sqe = {.op = URING_OP_READ, .fd = ends[0], .buf = &bytes[i],
                                .len = 1, .uarg = 10 + i};
        CHECK(!uring_submit(ring, &sqe));
    }
    struct uring_cqe result;
    CHECK(raw_syscall2(SYS_URING_CANCEL, ring, 11) == 1);
    CHECK(!raw_syscall2(SYS_URING_CANCEL, ring, 11));
    CHECK(uring_wait(ring, &result, 1, 0) == 1);
    CHECK(result.uarg == 11 && result.res == ST_CANCELLED);
    CHECK(raw_syscall2(SYS_URING_CANCEL, ring, 12) == 1);
    CHECK(uring_wait(ring, &result, 1, 0) == 1);
    CHECK(result.uarg == 12 && result.res == ST_CANCELLED);
    CHECK(write(ends[1], "k", 1) == 1 && uring_wait(ring, &result, 1, 2000) == 1);
    CHECK(result.uarg == 10 && result.res == 1 && bytes[0] == 'k' && !bytes[1] && !bytes[2]);
    CHECK(!uring_free(ring) && !close(ends[0]) && !close(ends[1]));
    print("CANCEL_TAG_OK\n");
}

#define DEPTH 64
static void nested(void* arg) {
    uintptr_t depth = (uintptr_t)arg;
    if (depth) {
        CHECK(st_scope(nested, (void*)(depth - 1)) == ST_CANCELLED);
    } else {
        struct st_case cases[] = {{a, ST_RECV, 7}, {b, ST_SEND, 9}};
        unsigned index = 11;
        CHECK(st_select(cases, 2, &index) == ST_CANCELLED);
        CHECK(index == 11 && cases[0].value == 7);
    }
    CHECK(st_cancelled());
    cleaned++;
}

static void cancel_tree(void) {
    cleaned = 0;
    create_channels(0);
    st_id root = st_spawn(nested, (void*)DEPTH);
    CHECK(root && st_run() == ST_DEADLOCK);
    CHECK(stats().scope_waiting == DEPTH && stats().channel_waiting == 1);
    CHECK(!st_cancel(root) && !st_run() && cleaned == DEPTH + 1);
    CHECK(!st_channel_close(a) && !st_channel_close(b));
    destroy_channels();
    drained();
    print("SCOPE_TREE_OK\n");
}

static st_id outer;
static void fail_member(void* arg) {
    (void)arg;
    CHECK(st_join(outer) == -1);
    while (stats().sleeping != 1 || stats().io_waiting != 1) CHECK(!st_yield());
    CHECK(!st_scope_fail(81) && !st_scope_fail(99));
    CHECK(st_cancelled());
}

static void fail_root(void* arg) {
    (void)arg;
    CHECK(st_spawn(long_sleep, NULL) && st_spawn(cancelled_reader, NULL));
    CHECK(st_spawn(fail_member, NULL));
}

static void handle_failure(void* arg) {
    (void)arg;
    CHECK(st_scope_fail(81) == -1 && st_scope(fail_root, NULL) == 81);
    CHECK(cleaned == 2 && !st_cancelled() && !st_yield());
}

static void scope_failure(void) {
    cleaned = 0;
    CHECK(!pipe(ends));
    outer = st_spawn(handle_failure, NULL);
    CHECK(outer && !st_run() && !close(ends[0]) && !close(ends[1]));
    drained();
    print("SCOPE_FAIL_OK\n");
}

#define WAITERS 128
static st_id racers[WAITERS];
static _Atomic unsigned accepted, received;

static void race_recv(void* arg) {
    uintptr_t n = (uintptr_t)arg;
    struct st_case cases[] = {{a, ST_RECV, 0}, {b, ST_RECV, 0}, {a, ST_RECV, 0}};
    unsigned index = 77;
    int result = st_select_timeout(cases, 3, &index, 10 + (n % 5) * 10);
    if (!result) {
        CHECK(index < 3 && cases[index].value == (index == 1 ? 2u : 1u));
        received++;
    } else if (result == ST_CLOSED) CHECK(index < 3);
    else CHECK((result == ST_TIMEOUT || result == ST_CANCELLED) && index == 77);
    cleaned++;
}

static void race_send(void* arg) {
    (void)arg;
    struct st_case cases[] = {{a, ST_SEND, 1}, {b, ST_SEND, 2}};
    for (unsigned i = 0; i < WAITERS; i++) {
        unsigned index;
        int result = st_select_timeout(cases, 2, &index, 10);
        if (result == ST_CLOSED) break;
        if (!result) accepted++;
        else CHECK(result == ST_TIMEOUT);
        CHECK(!st_yield());
    }
}

static void race_stop(void* arg) {
    (void)arg;
    for (unsigned i = 0; i < WAITERS; i += 2) {
        st_cancel(racers[i]); // A completed or recycled ID can lose this race.
        CHECK(!st_yield());
    }
    CHECK(!st_sleep(20) && !st_channel_close(a) && !st_channel_close(b));
}

static void select_race(void) {
    for (unsigned round = 0; round < 8; round++) {
        create_channels(0);
        cleaned = accepted = received = 0;
        for (uintptr_t i = 0; i < WAITERS; i++)
            CHECK((racers[i] = st_spawn(race_recv, (void*)i)));
        CHECK(st_spawn(race_send, NULL) && st_spawn(race_stop, NULL));
        CHECK(!st_run() && cleaned == WAITERS && received == accepted);
        destroy_channels();
        drained();
    }
    print("SELECT_RACE_OK\n");
}

#define PAIRS 48
#define WORDS 128
struct pipeline {
    _Atomic unsigned active;
    _Atomic unsigned consumers;
};
static _Atomic unsigned delivered[PAIRS * WORDS];

static void consume(void* arg) {
    struct pipeline* p = arg;
    struct st_case cases[] = {{a, ST_RECV, 0}, {b, ST_RECV, 0}};
    unsigned count = 2;
    while (count) {
        unsigned index;
        int result = st_select_timeout(cases, count, &index, 30000);
        CHECK((!result || result == ST_CLOSED) && index < count);
        if (result == ST_CLOSED) {
            cases[index] = cases[--count];
            continue;
        }
        uintptr_t value = cases[index].value;
        CHECK(value < PAIRS * WORDS && !delivered[value]++);
        if (!(value % 29)) CHECK(!st_yield());
    }
    p->consumers++;
}

static void produce(void* arg) {
    struct pipeline* p = arg;
    unsigned base = (unsigned)(uintptr_t)st_local();
    for (unsigned i = 0; i < WORDS; i++) {
        struct st_case cases[] = {{a, ST_SEND, base + i}, {b, ST_SEND, base + i}};
        unsigned index;
        CHECK(!st_select(cases, 2, &index) && index < 2);
    }
    if (!--p->active) CHECK(!st_channel_close(a) && !st_channel_close(b));
}

struct job {
    struct pipeline* pipe;
    unsigned base;
};

static void pair(void* arg) {
    struct job* job = arg;
    CHECK(st_spawn(consume, job->pipe));
    CHECK(!st_set_local((void*)(uintptr_t)job->base));
    int owner = st_worker_id();
    CHECK(!st_pin());
    produce(job->pipe);
    CHECK(st_worker_id() == owner && !st_unpin());
}

static void launch(void* arg) {
    struct job* jobs = arg;
    for (unsigned i = 0; i < PAIRS; i++) CHECK(st_spawn(pair, &jobs[i]));
    // The root returns before its grandchildren have finished.
}

static void pipeline(void* arg) {
    (void)arg;
    struct pipeline p = {.active = PAIRS};
    struct job jobs[PAIRS];
    for (unsigned i = 0; i < PAIRS; i++) jobs[i] = (struct job){&p, i * WORDS};
    CHECK(!st_scope(launch, jobs));
    CHECK(!p.active && p.consumers == PAIRS);
}

static void load(void) {
    for (unsigned round = 0; round < 2; round++) {
        create_channels(round ? 7 : 0);
        struct st_stats before = stats();
        CHECK(st_spawn(pipeline, NULL) && !st_run());
        struct st_stats after = stats();
        CHECK(after.channel_sent - before.channel_sent == PAIRS * WORDS);
        CHECK(after.channel_received - before.channel_received == PAIRS * WORDS);
        CHECK(after.selections - before.selections >= PAIRS * WORDS);
        for (unsigned i = 0; i < PAIRS * WORDS; i++) CHECK(delivered[i]-- == 1);
        destroy_channels();
        drained();
    }
    print("SCOPE_LOAD_OK\n");
}

static void wait_forever(void* arg) {
    uintptr_t word;
    CHECK(st_recv(arg, &word) == ST_CANCELLED);
}

static void nested_timeout(void* arg) {
    CHECK(st_scope_timeout(wait_forever, arg, 60000) == ST_CANCELLED);
}

static void fail_early(void* arg) {
    (void)arg;
    CHECK(!st_scope_fail(17));
}

static void indefinite_read(void* arg) {
    char byte;
    CHECK(read(*(int*)arg, &byte, 1) == ST_CANCELLED);
}

static void deadline_parent(void* arg) {
    (void)arg;
    CHECK(st_scope_timeout(wait_forever, a, 0) < 0);
    CHECK(st_scope_timeout(nested_timeout, a, 100) == ST_TIMEOUT);
    CHECK(!st_cancelled() && !stats().scope_waiting && !stats().channel_waiting);
    int fds[2];
    CHECK(!pipe(fds));
    CHECK(st_scope_timeout(indefinite_read, fds, 100) == ST_TIMEOUT);
    CHECK(!stats().io_waiting && !close(fds[0]) && !close(fds[1]));
    CHECK(st_scope_timeout(fail_early, NULL, 5000) == 17);
    CHECK(!st_sleep(20));
}

static void deadlines(void) {
    CHECK((a = st_channel_create(0)));
    uint64_t before = stats().scope_timeouts;
    CHECK(st_spawn(deadline_parent, NULL) && !st_run());
    CHECK(stats().scope_timeouts == before + 2);
    CHECK(!st_channel_close(a) && !st_channel_destroy(a));
    drained();
    print("SCOPE_DEADLINE_OK\n");
}

int main(void) {
    CHECK(!st_init(1));
    CHECK(st_scope(launch, NULL) == -1 && st_cancel(0) == -1 && !st_cancelled());
    deadlines();
    select_basics();
    tagged_cancel();
    cancel_io();
    CHECK(!st_shutdown());
    CHECK(!st_init(ST_AUTO) && stats().workers == thread_cpu_count());
    cancel_io();
    deadlines();
    cancel_joins();
    cancel_tree();
    scope_failure();
    select_race();
    load();
    CHECK(!st_shutdown());
    return 0;
}
