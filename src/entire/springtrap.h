#ifndef ENTIRE_SPRINGTRAP_H
#define ENTIRE_SPRINGTRAP_H

#include "kernel/stddef.h"
#include "abi/stack.h"

#define ST_AUTO 0
#define ST_DEFAULT_STACK STACK_MAX_BYTES

typedef uint64_t st_id;
typedef void (*st_fn)(void*);

struct st_stats {
    uint64_t spawned, completed, dispatches, yields, cache_hits;
    unsigned live, peak, ready, sleeping, waiting, cached, retired;
};

// One cooperative scheduler per calling thread. Stage 2 supports one
// native thread in the process. Status calls return 0 or -1 on error.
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
int st_sleep(unsigned milliseconds);
void* st_local(void);
int st_set_local(void* value);

#endif
