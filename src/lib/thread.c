#include "thread.h"
#include "syscall_raw.h"
#include "lib.h"

// Static x86-64 ELF TLS (variant II). The linker supplies a read-only
// initialization template. FS:0 points at the TCB just beyond the TLS block.
extern char __tls_start[], __tls_file_end[], __tls_end[];

void thread_init_tls(void* storage) {
    size_t filesz = (uintptr_t)__tls_file_end - (uintptr_t)__tls_start;
    size_t size = (uintptr_t)__tls_end - (uintptr_t)__tls_start;
    void** tcb = (void**)((char*)storage + size);
    memcpy(storage, __tls_start, filesz);
    memset((char*)storage + filesz, 0, size - filesz);
    *tcb = tcb;
    if (raw_syscall1(SYS_SET_TLS, (uintptr_t)tcb)) exit(127);
}

static void start_thread(thread_fn fn, void* arg) {
    size_t size = (uintptr_t)__tls_end - (uintptr_t)__tls_start;
    void* storage = __builtin_alloca_with_align(size + sizeof(void*), 512);
    thread_init_tls(storage);
    thread_exit(fn(arg));
}

int thread_create(thread_fn fn, void* arg) {
    return raw_syscall3(SYS_THREAD_CREATE, (uintptr_t)start_thread, (uintptr_t)fn, (uintptr_t)arg);
}

void thread_exit(int status) {
    raw_syscall1(SYS_THREAD_EXIT, status);
    __builtin_unreachable();
}

int thread_join(int tid, int* status) {
    uintptr_t result = raw_syscall1(SYS_THREAD_JOIN, tid);
    if (result == (uintptr_t)-1) return -1;
    if (status) *status = (int)result;
    return 0;
}

int thread_id(void) {
    return raw_syscall0(SYS_THREAD_ID);
}

unsigned thread_cpu_count(void) {
    return raw_syscall0(SYS_CPU_COUNT);
}

int futex_wait(_Atomic unsigned* word, unsigned expected, unsigned timeout_ms) {
    return raw_syscall3(SYS_FUTEX_WAIT, (uintptr_t)word, expected, timeout_ms);
}

int futex_wake(_Atomic unsigned* word, unsigned count) {
    return raw_syscall2(SYS_FUTEX_WAKE, (uintptr_t)word, count);
}

static _Thread_local unsigned thread_mutex_depth;

int thread_mutex_held(void) {
    return thread_mutex_depth != 0;
}

int thread_mutex_trylock(thread_mutex* mutex) {
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&mutex->state, &expected, 1, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    thread_mutex_depth++;
    return 1;
}

// 0 = free, 1 = locked, 2 = locked with potential sleepers. Contenders
// keep the wake chain alive even when a fresh caller wins the fast path.
void thread_mutex_lock(thread_mutex* mutex) {
    if (thread_mutex_trylock(mutex)) return;
    while (__atomic_exchange_n(&mutex->state, 2, __ATOMIC_ACQUIRE))
        futex_wait(&mutex->state, 2, FUTEX_FOREVER);
    thread_mutex_depth++;
}

void thread_mutex_unlock(thread_mutex* mutex) {
    thread_mutex_depth--;
    if (__atomic_exchange_n(&mutex->state, 0, __ATOMIC_RELEASE) == 2)
        futex_wake(&mutex->state, 1);
}
