# entire/springtrap

Springtrap provides two layers of concurrency for Entire x86-64.

- [Springs](springs.md) are [preemptible tasks](preemption.md) with growable stacks, local
  storage, timers, joins and [channels](channels.md). Use
  [select](channels.md#select) to wait for a channel operation and
  [scopes](scopes.md) to manage child lifetimes and cancellation.
  The [M:N scheduler](springs.md#work-stealing)
  distributes them over a pool of up to 32 native workers.
- Native workers are preemptible kernel tasks with static ELF TLS, private
  futexes and a mutex in libc. Their API is documented below.

Use `st_init(ST_AUTO)` to run one worker per online CPU or `st_init(1)`
for a single worker. [Springtrap I/O](io.md) parks the calling Spring
during libc `sleep`, `read`, `write` and `uring_wait`. Other Springs on the
worker can run during timers and [ICMP ping](io.md#icmp-echo).

For a complete application, see the [supervised service](../server.md).
It keeps a bounded set of acceptors and gives each client a timed scope.

## Start a worker

Include [lib/thread.h](../../src/lib/thread.h) and link with the standard
Entire user objects and [linker script](../../src/arch/x86_64/user.ld).

```c
#include "lib/thread.h"

static _Thread_local int local = 10;

static int run(void* arg) {
    local += *(int*)arg;
    return local;
}

int main(void) {
    int delta = 32, result;
    int tid = thread_create(run, &delta);
    if (tid < 0 || thread_join(tid, &result) < 0) return 1;
    return result == 42 && local == 10 ? 0 : 1;
}
```

The worker may begin before `thread_create` returns. Publish its arguments
before creation and keep them alive through the last access. A successful
join observes the worker's writes. Protect concurrent changes with atomics
or a `thread_mutex` initialized with `THREAD_MUTEX_INIT`. The mutex is
nonrecursive. Unlock it on the acquiring thread before returning. There
is no owner-death recovery.

## Lifetime and resource ownership

- The initial thread has ID 0. Workers receive positive IDs local to the
  process. A failed create returns -1. IDs increase monotonically and
  creation fails at exhaustion. A worker can create and join other workers.
- Returning from a worker function is equivalent to `thread_exit(result)`.
  The kernel releases its uring queues and retires the kernel stack after
  switching away. One caller can consume the result with
  `thread_join(tid, &result)`. Pass NULL to discard the result. The call
  returns 0 on success and -1 for an invalid, consumed or already claimed
  ID, a self-join, or a cycle of joins. Every worker is joinable.
- Calling `thread_exit` on the initial thread lets workers finish. Its
  status becomes the process status on normal completion. Returning from
  `main`, calling `exit` on any thread, a fatal user exception, SIGINT or
  SIGKILL terminates the group. The first group exit records the status.
  Blocked workers wake and unwind their system calls before the leader
  closes the shared files, releases the address space and reports exit
  to the parent. A child process can be waited for by one thread.
- Workers share one PID, page table, heap, descriptor table, socket
  bindings, current directory, umask and console session. Effective
  credentials are fixed while any worker record exists. All threads can
  access each other's user memory. Use separate processes for isolation.
- Join every worker before `fork`, `fork_foreground`, `exec`, legacy ELF
  launch, `setuid`, `setgid` or shrinking the heap. The kernel rejects
  these operations with -1 until then. Heap growth is serialized. Use
  libc allocation exclusively when multiple threads allocate memory.
- A synchronous read, write or seek retains the open file through the
  operation, even if a sibling closes and reuses the descriptor number.
  The existing uring ABI still assigns each ring to its creating thread.
  The limits are 64 rings system-wide and 32 requests per ring. A
  wait timeout leaves a request pending. Keep buffers mapped and alive
  until completion or ring teardown. In particular, do not lend another
  thread a pointer into a stack that may be recycled before I/O finishes.

## Scheduling and memory

The [native scheduler](../../src/arch/x86_64/thread.c) places workers
by stack slot. Slot zero starts on the CPU after the leader, with
subsequent slots wrapping around the online CPUs. Recreating a pool
after a fork or a previous pool preserves this distribution.
Affinity is fixed. `thread_cpu_count()` returns the number of online CPUs.
Each task has a kernel stack, register frame, FXSAVE state and FS base.
The leader owns the address space and stays alive while workers use it.
The existing scheduler lock serializes publication, join claims,
sleep/wake transitions and retirement.

Each worker has a 32 KiB writable NX user stack with a 4 KiB guard below
it. The kernel reserves an address range of 1 GiB below the initial stack
guard. Stacks are mapped on creation. A joined slot can be reused. The
pool retains its high-water footprint until the last join or group exit
so a concurrent blocking syscall cannot lose a validated mapping. A guard
fault terminates the process with status 139. Native stacks do not grow.

The static linker supplies an initialized TLS template and the extent of
zero-filled TLS. The C startup path creates the initial block in BSS.
Worker trampolines allocate their blocks on their own stacks. The TLS
budget is 8 KiB per thread with alignment up to 64 bytes. Reserve space
for TLS when sizing local variables. FS:0 contains the thread pointer.
A fork inherits the caller's TLS. Exec clears FS base before entering the
new image. GS remains reserved for per-CPU kernel state.

## Futex contract

Use an aligned, writable `_Atomic unsigned` in the process. The key is
the process and virtual address. A wait compares the word and queues
the task under the same scheduler lock used by wake. The caller must
publish its change before calling wake and must loop on the predicate.

```c
static _Atomic unsigned ready;

static int await_ready(void) {
    while (!ready) {
        if (futex_wait(&ready, 0, FUTEX_FOREVER) < 0) return -1;
    }
    return 0;
}

static void publish_ready(void) {
    ready = 1;
    futex_wake(&ready, ~0u);
}
```

Wait returns 0 after a wake, `FUTEX_CHANGED` for a mismatched value,
`FUTEX_TIMEOUT` at a deadline and -1 for an invalid word. A zero timeout
checks immediately. Finite waits use relative milliseconds rounded to
PIT ticks at 100 Hz. `FUTEX_FOREVER` omits the deadline. Wake returns
the number selected, up to the supplied count, or -1 on invalid input.
Keep the word alive until all waiters have returned.

## Native syscall ABI

The [shared numbers](../../src/abi/thread.h) extend the
[Entire syscall ABI](../syscalls.md). Prefer the C wrappers for TLS setup
and conversion of signed exit codes.

| Number | Call | Arguments | Result |
| --- | --- | --- | --- |
| 37 | Thread create | Executable trampoline, executable function, opaque argument | Positive TID or -1 |
| 38 | Thread exit | Signed 32-bit status | Does not return |
| 39 | Thread join | Worker TID | Zero-extended 32-bit result or all 64 bits set on failure |
| 40 | Thread ID | None | Process-local ID |
| 41 | Set TLS | Aligned, writable user TCB pointer | 0 or -1 |
| 42 | Futex wait | Word, expected value, timeout in ms | Wake, mismatch, timeout or error |
| 43 | Futex wake | Word, maximum count | Count or -1 |
| 44 | CPU count | None | Online logical CPUs available under the [service quota](../server.md#resource-quotas), rounded up |

## Validation

```sh
make BUILD_DIR=build/springtrap LOCK_ROOT=1 CPUS=7 DISK=nvme threadtests
make BUILD_DIR=build/springtrap LOCK_ROOT=1 DISK=ata thread-check
make BUILD_DIR=build/springtrap LOCK_ROOT=1 DISK=nvme thread-check
```

On macOS pass the same variables through the environment and run
`./build_macos.sh thread-check`. The matrix boots 16 MiB guests with
1, 2, 4, 7, 8, 16 and 32 CPUs. [Ring 3 tests](../../src/user/threadtests.c)
check APIC IDs across a 32-worker wave in a forked COW image, TLS and x87
isolation, allocator contention, futex wake counts and timeouts, shared
files and blocked reads, abandoned rings, competing and cyclic joins,
fatal faults, signals, guard pages and recovery after allocation failure.
The full `audit64` suite also runs the thread tests at 16 and 128 MiB.
