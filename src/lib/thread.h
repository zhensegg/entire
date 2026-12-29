#ifndef ENTIRE_LIB_THREAD_H
#define ENTIRE_LIB_THREAD_H

#include "abi/thread.h"

// Thread IDs belong to one process. ID zero identifies the initial thread.
typedef int (*thread_fn)(void*);
int thread_create(thread_fn fn, void* arg);
void thread_exit(int status) __attribute__((noreturn));
int thread_join(int tid, int* status);
int thread_id(void);
unsigned thread_cpu_count(void);

// Wait while *word == expected. Retry the predicate after every wake.
int futex_wait(_Atomic unsigned* word, unsigned expected, unsigned timeout_ms);
int futex_wake(_Atomic unsigned* word, unsigned count);

typedef struct {
    _Atomic unsigned state;
} thread_mutex;

#define THREAD_MUTEX_INIT {0}

// Include the scheduler's fast acquisition path in the same per-thread
// count. A timer must not switch callbacks while a native mutex is held.
int thread_mutex_held(void);
int thread_mutex_trylock(thread_mutex* mutex);
void thread_mutex_lock(thread_mutex* mutex);
void thread_mutex_unlock(thread_mutex* mutex);

#endif
