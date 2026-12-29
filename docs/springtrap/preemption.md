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

**Forced termination skips the remaining C code.** There is no stack
unwinding, automatic release of application resources or rollback of
partially updated data. Keep ownership of resources used by cancellable
compute loops in a supervising Spring. Use a scope or join before the
owner frees them. In particular, keep application-owned uring requests
and their buffers alive through completion or ring teardown.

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
all terminate, leaving no runnable, waiting or retired Springs.
