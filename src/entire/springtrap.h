#ifndef ENTIRE_SPRINGTRAP_H
#define ENTIRE_SPRINGTRAP_H

#include "kernel/stddef.h"
#include "abi/stack.h"
#include "abi/uring.h"

#define ST_AUTO 0
#define ST_MAX_WORKERS 32u
#define ST_DEFAULT_STACK STACK_MAX_BYTES

typedef uint64_t st_id;
typedef void (*st_fn)(void*);

struct st_stats {
    uint64_t spawned, completed, dispatches, yields, cache_hits;
    uint64_t steals, stolen, migrations, parks;
    uint64_t io_completed, io_timeouts, io_parks;
    unsigned io_waiting, io_peak;
    unsigned workers, active_workers;
    unsigned live, peak, ready, sleeping, waiting, cached, retired;
    uint64_t channel_sent, channel_received, channel_timeouts;
    unsigned channel_waiting;
    unsigned scope_waiting;
    uint64_t cancellations, selections, scope_timeouts;
    uint64_t preemptions, forced_exits;
    uint64_t reaped_blocks, reaped_fds, reaped_rings, cancelled_requests;
};

// One pool per process. Init, run and shutdown belong to the initial
// thread. ST_AUTO selects the number of online CPUs. A drive (st_run
// or external st_join) returns ST_DEADLOCK if all remaining Springs
// are blocked on joins, scopes and untimed channel operations.
#define ST_DEADLOCK (-4)
int st_init(unsigned workers);
int st_run(void);
int st_shutdown(void);
int st_stats(struct st_stats* out);

// A zero ID indicates failure. A successful spawn never runs inline.
st_id st_spawn(st_fn fn, void* arg);
st_id st_spawn_sized(st_fn fn, void* arg, size_t stack_bytes);
st_id st_current(void);
int st_join(st_id id);
int st_yield(void);

// A cancelled compute loop can be retired after a grace quantum.
// Guard short critical regions with balanced disable/enable calls.
int st_preempt_disable(void);
int st_preempt_enable(void);
#define ST_CANCELLED URING_CANCELLED
int st_cancel(st_id id);
int st_cancelled(void);

// Release ownership before publishing a resource to a longer-lived user.
// A shared ring remains worker-local. Existing submissions keep their owner.
int st_share_memory(void* ptr);
int st_share_fd(int fd);
int st_share_ring(int ring);

// Run a child and its transitive spawns as one scope. Returns only
// after every member has exited. The first nonzero failure wins.
int st_scope(st_fn fn, void* arg);
// A deadline cancels the subtree and still waits for the last child.
int st_scope_timeout(st_fn fn, void* arg, unsigned ms);
int st_scope_fail(int error);

// Worker indices are zero-based. Pin before using thread-bound resources
// across a suspension. Pins nest and are local to the current Spring.
int st_worker_id(void);
int st_pin(void);
int st_unpin(void);
int st_sleep(unsigned milliseconds);

// FIFO channels carry one machine word per message. Capacity zero
// requires a direct handoff. Only a Spring may send or receive.
// Zero ms probes once. A cancelled wait returns ST_CANCELLED.
#define ST_CLOSED (-2)
typedef struct st_channel st_channel;
st_channel* st_channel_create(size_t capacity);
int st_send(st_channel* channel, uintptr_t value);
int st_recv(st_channel* channel, uintptr_t* out);
int st_send_timeout(st_channel* channel, uintptr_t value, unsigned ms);
int st_recv_timeout(st_channel* channel, uintptr_t* out, unsigned ms);
int st_channel_close(st_channel* channel);

enum st_case_op { ST_RECV, ST_SEND };
struct st_case {
    st_channel* channel;
    enum st_case_op op;
    uintptr_t value;
};
// Return 0 or ST_CLOSED with the winning index. On success a receive
// updates only the selected case. Other errors leave both outputs alone.
int st_select(struct st_case* cases, unsigned count, unsigned* selected);
int st_select_timeout(struct st_case* cases, unsigned count, unsigned* selected, unsigned ms);

// Destroy a closed channel from the idle leader after its last user.
int st_channel_destroy(st_channel* channel);

// Suspend the calling Spring until one transfer finishes. Timed calls
// detach the buffer on timeout. A write may already have reached disk.
#define ST_TIMEOUT URING_TIMED_OUT
// Accept a TCP data descriptor. Zero ms waits until completion or cancellation.
int st_accept(int listener, unsigned ms);
int st_read(int fd, void* buffer, unsigned size);
int st_write(int fd, const void* buffer, unsigned size);
int st_read_timeout(int fd, void* buffer, unsigned size, unsigned ms);
int st_write_timeout(int fd, const void* buffer, unsigned size, unsigned ms);
void* st_local(void);
int st_set_local(void* value);

#endif
