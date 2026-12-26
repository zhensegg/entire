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
};

// One pool per process. Init, run and shutdown belong to the initial
// thread. ST_AUTO selects the number of online CPUs.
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
// Worker indices are zero-based. Pin before using thread-bound resources
// across a suspension. Pins nest and are local to the current Spring.
int st_worker_id(void);
int st_pin(void);
int st_unpin(void);
int st_sleep(unsigned milliseconds);

// Suspend the calling Spring until one transfer finishes. Timed calls
// detach the buffer on timeout. A write may already have reached disk.
#define ST_TIMEOUT URING_TIMED_OUT
int st_read(int fd, void* buffer, unsigned size);
int st_write(int fd, const void* buffer, unsigned size);
int st_read_timeout(int fd, void* buffer, unsigned size, unsigned ms);
int st_write_timeout(int fd, const void* buffer, unsigned size, unsigned ms);
void* st_local(void);
int st_set_local(void* value);

#endif
