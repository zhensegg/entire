# Timer preemption on x86-64

Springtrap time-slices application code by default. A compute loop can
run without calling `st_yield()`. Its worker can still run another Spring,
service a timer or collect an I/O completion. This includes a pool with
one worker and Springs pinned with `st_pin()`.

## Cancelling a loop

This deliberately uncooperative callback owns no resources. On a single
worker the second callback must get CPU time before it can cancel the
first one.

```c
#include <entire/springtrap.h>

static st_id busy;
static int stopped;

static void compute(void* unused) {
    (void)unused;
    for (;;) __asm__ volatile("pause");
}

static void stop(void* unused) {
    (void)unused;
    if (st_sleep(50)) return;
    stopped = !st_cancel(busy) && !st_join(busy);
}

int main(void) {
    if (st_init(1)) return 1;
    busy = st_spawn(compute, NULL);
    if (!busy || !st_spawn(stop, NULL)) return 1;
    if (st_run() || st_shutdown()) return 1;
    return !stopped;
}
```

Cancellation sets a sticky flag. A parked operation can return
[`ST_CANCELLED`](scopes.md#cooperative-cancellation) immediately. If a
running callback exhausts a slice with cancellation pending, it gets a
grace slice to notice `st_cancelled()` and return. A second expiry with
the flag set and no intervening voluntary suspension ends the Spring on
the scheduler stack. Joiners and scopes observe completion through the
normal retirement path. A voluntary suspension resets the grace period.

## Resource ownership

**A forced exit runs cleanup on the scheduler stack before joiners or
the enclosing scope can observe completion.** Ordinary returns, including
cooperative cancellation, leave lifetime decisions to the application.
This lets a callback return a live allocation or file to its caller.

1. The worker destroys private rings created by the Spring with libc
   `uring_create`. Each such ring keeps its creator on the owning worker.
2. On borrowed rings in the process, the kernel detaches pending
   `uring_submit` operations by the full Spring ID, even after migration.
   The ring owner must collect one `URING_CANCELLED` completion per
   detached request. Ready results and other submissions with the same
   `uarg` survive. A disk driver can finish a transfer using its kernel
   buffer. It cannot access the detached user buffer again.
3. The kernel closes descriptors still tagged to the Spring by `open`,
   `pipe` and `dup2`. Each slot has its own tag. Replacing a descriptor
   replaces its tag atomically. A self-duplication preserves it.
4. The allocator unlinks outstanding `malloc` blocks under its mutex.
   Memory returns to the process allocator for reuse. The heap break
   can stay at its high-water mark. If a foreign request still overlaps
   a block, allocation rechecks the block after the request detaches.
   The existing stack lifetime check also protects pending I/O.

Use `st_share_memory(ptr)`, `st_share_fd(fd)` or `st_share_ring(ring)`
**before** handing an owned resource to a longer-lived user. Each returns
zero for a successful handoff or -1 outside the owner or for an invalid
resource. Pass the original allocation pointer. The receiver takes over
cleanup. A shared ring remains bound to its native worker. Sharing it
leaves existing requests associated with their submitters.

For an atomic handoff, protect the short interval from release of ownership
through publication with a preemption guard and use synchronization across
CPUs. Keep a supervisor responsible for a shared object if delivery can
block or fail. Channels have an independent lifetime and require explicit
close and destruction. Never publish a pointer into an expiring stack.

There is no C stack unwinding or rollback of shared state or writes already
sent to a device. Raw syscalls bypass libc bookkeeping. Ownership tags
coordinate cleanup within a process whose threads share an address space.
A single-worker fork copies heap and descriptor ownership. The child
starts without rings. A fresh ELF image inherits untagged descriptors.

`st_stats` reports reclaimed blocks (including deferred blocks) in
`reaped_blocks`, closed descriptors in `reaped_fds`, destroyed private
rings in `reaped_rings` and detached requests on surviving rings in
`cancelled_requests`.

## Critical sections

- Single-worker code can now be interrupted between ordinary instructions.
  Use atomics or locks for shared state. Worker-local TLS can be shared by
  other Springs between two instructions.
- `st_preempt_disable()` defers time slicing and forced retirement for
  the current Spring until a matching `st_preempt_enable()`. Both return
  zero on success or -1 outside a Spring, on overflow or on an unmatched
  enable. Guards nest. Keep each guarded section short. A guard does not
  exclude other CPUs or prevent an explicit suspension.
- Native `thread_mutex` ownership automatically defers timer preemption.
  Do not yield, wait, call managed I/O or switch Springs while holding a
  native mutex. A drive started while its leader holds a native mutex
  fails. Pinning alone controls placement and still allows preemption.
- Runtime and libc instructions, kernel execution and native blocking
  calls are outside the preemption window. Code stuck in those paths or
  inside a guard can still stall a worker. Preemption is a scheduling
  mechanism for cooperating programs in a shared address space.

## Context and timing

The [linker script](../../src/arch/x86_64/user.ld) separates application
text from libc and Springtrap. Each worker registers the application
interval, an assembly entry outside it and an aligned capture slot in
the fixed ELF image. Initialization waits for every worker to register.
A single-worker fork inherits the registration with COW. Exec clears it.
Shutdown unregisters the leader and joins the other native threads.

1. On a PIT tick or an AP tick, the [kernel](../../src/arch/x86_64/user_stack.c)
   checks that the saved Ring 3 RIP is in the application interval and
   that RSP belongs to a live Spring reservation. It prepares the user
   destination for COW, copies the 176-byte interrupt frame and redirects
   the Ring 3 return to the worker's entry point.
2. The [entry stub](../../src/lib/springtrap/context.S) saves the x87 and
   SSE state with FXSAVE64 and restores the native scheduler stack. It
   needs no space below the interrupted RSP. The kernel never restores
   a privileged frame from the user slot.
3. Two eligible samples in one dispatch expire a slice. The first tick
   and guarded ticks return directly to the interrupted code. At expiry
   the [runtime](../../src/lib/springtrap/runtime.c) saves the entire
   continuation in the Spring record and appends it to the worker's
   bound queue. The scheduler checks pending timers and rings on the
   next dispatch. Preemption requires no heap allocation.
4. The worker restores all integer registers, FPU state, RIP, RSP and
   flags using FXRSTOR64 and a user-mode IRETQ. The interrupted code
   stays on its original worker until its next ordinary suspension,
   since a register may still hold a worker-local address.

With 100 Hz ticks, two samples normally take 10–20 ms of uninterrupted
application execution. Native scheduling, tick delivery and other queued
work affect latency. There is no real-time deadline. `st_stats` counts
expired slices in `preemptions` and forced retirements in `forced_exits`.
Only explicit yields count toward `yields`.

## Tests

Run `make DISK=nvme LOCK_ROOT=1 preempt-check` for every CPU count
from 1 through 32 or `make DISK=nvme LOCK_ROOT=1 CPUS=7 preempttests`
for one guest. On macOS use `DISK=nvme LOCK_ROOT=1 ./build_macos.sh preempt-check`.

The [guest suite](../../src/user/preempttests.c) checks registration errors,
COW, a 4 KiB stack, live x87 and SSE values, integer registers, carry
and direction flags, critical sections, paused drives, scope cancellation,
a pipe deadline and timer progress. A native barrier occupies every
worker before a controller can run. Four waves of infinite loops must
all terminate, leaving no runnable, waiting or retired Springs. Each
loop leaves live heap and stack reads, a pipe, an open file and a sparse
descriptor. The suite checks all 64 ring slots, heap growth after warmup,
descriptor reuse, handoffs, duplicate request tags and COW after fork.
`make DISK=nvme LOCK_ROOT=1 slowdisk` also forces cancellation during
a throttled read and verifies the reused buffer after disk recovery.
