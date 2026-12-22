# Springs on one native thread

A Spring is a C function that can suspend anywhere in its call chain.
The [scheduler](../../src/lib/springtrap/runtime.c) runs ready Springs in
FIFO order on the calling thread. Each has a stable stack, an ID and a
local pointer. The kernel manages the mappings and schedules the native
thread. It has no task record or run queue entry for an individual Spring.

## Example

The build links `libspringtrap.a` into programs that reference the
[public API](../../src/entire/springtrap.h). Use the same linker script,
stack probes and x86-64 ABI as the programs under `src/user`.

```c
#include <entire/springtrap.h>
#include "lib/lib.h"

static void delayed(void* text) {
    st_sleep(20);
    print(text);
}

static void immediate(void* text) {
    print(text);
}

int main(void) {
    if (st_init(ST_AUTO)) return 1;
    st_id first = st_spawn(delayed, "second\n");
    st_id second = st_spawn(immediate, "first\n");
    if (!first || !second) return 1;
    if (st_run() || st_shutdown()) return 1;
    return 0;
}
```

The first Spring parks on a timer. The second prints and returns. With
no other work ready the scheduler sleeps until the earliest deadline.

## API and ownership

| Call | Contract |
| --- | --- |
| `st_init(ST_AUTO)` or `st_init(1)` | Start an empty runtime on the caller. Repeated initialization and larger worker counts fail. |
| `st_spawn(fn, arg)` | Enqueue a callback without running it inline. Returns a nonzero ID or zero on failure. |
| `st_spawn_sized(fn, arg, bytes)` | Set the stack limit, rounded up to 4 KiB. Accepts 1 through 1,048,576 bytes. |
| `st_run()` | Drive the queue until all callbacks, including nested spawns, return. Recursive entry fails. |
| `st_yield()` | Move the current Spring to the tail and switch to the scheduler. |
| `st_sleep(ms)` | Park the current Spring. Zero is equivalent to yield. |
| `st_join(id)` | Wait for a Spring. Outside a callback, drive the scheduler until that target finishes. Other work can remain ready. |
| `st_current()` | Return the active ID or zero outside a callback. |
| `st_set_local(ptr)`, `st_local()` | Store or read one caller-owned pointer per Spring. Starts at NULL. C thread-local variables remain shared by Springs on the same thread. |
| `st_stats(&snapshot)` | Copy live, peak, ready, sleeping, waiting, cached and retired counts, plus cumulative dispatch, yield, spawn, completion and cache hit counts. |
| `st_shutdown()` | Release the runtime and cached stacks. Fails if running, if tasks remain or if outstanding I/O still holds a retired stack. |

Status calls return 0 on success and -1 on failure. Keep the arguments
and any referenced objects alive through their last use. Returning from a
callback completes that Spring. Calling `exit` ends the process. A busy
loop must yield explicitly. A synchronous blocking call such as `read`,
`sleep` or `uring_wait` suspends the entire worker. Do not hold a native
mutex across a suspension if another Spring may acquire it.

Joins support multiple waiters. An ID consists of a 32-bit generation and
a one-based slot number. Repeated joins on a completed ID succeed until
shutdown, even after slot reuse. An unknown ID, self-join or cycle of
join dependencies fails. IDs from an earlier runtime on this thread are
invalid. A join synchronizes completion only. It never keeps the target's
local variables alive.

## Context and scheduling

The [assembly switch](../../src/lib/springtrap/context.S) saves RSP, the
six SysV callee-saved integer registers and an aligned FXSAVE64 image.
The return address stays on the suspended stack. A new stack receives a
synthetic frame with the default x87 control word and MXCSR. The first
return lands in an assembly stub that calls C with normal ABI alignment.
Switching between ready tasks uses no syscall. Timers, allocation, page
faults and reclamation can enter the kernel.

The timer queue is a binary min-heap. It uses the 64-bit monotonic PIT
clock with 10 ms ticks. With runnable work the scheduler samples pending
timers at least once per 64 dispatches. It always checks before sleeping.
A deadline makes the Spring eligible to run. The actual delay also
depends on how often other callbacks yield.

## Stack mappings and cleanup

The [VM code](../../src/arch/x86_64/user_stack.c) reserves a sparse region
below the native stack arena with 524,288 possible slots per process.
Each slot provides up to 1 MiB and a permanent 4 KiB guard. Physical
memory limits the number of live stacks. The first page contains the
Spring record at its high end and the initial switch frame below it.
The stack budget includes runtime overhead. New mappings are writable,
user accessible and non-executable.

On a non-present data fault the kernel checks the reservation and user
RSP. It commits the gap down to the faulting address or RSP, whichever
is lower, allowing a push just below RSP. A syscall can also be the
first access to a newly allocated output frame. The build probes large
C frames to prevent skipping a guard. Addresses stay stable during
growth. A guard fault or failure to grow a running stack terminates the
process with status 139. Failure to allocate a new stack returns a zero
ID and leaves existing Springs runnable.

The scheduler reclaims stacks after switching off them. It retains up
to 16 default stacks trimmed to one page for reuse. Other mappings are
released immediately. A pending uring request overlapping the reservation
prevents both trimming and recycling. The scheduler retries at the end of
a drive and during shutdown. Drain the operation or free its ring and
retry shutdown. This check is a safeguard. Callers must still respect C
object lifetimes and complete I/O before returning from a callback that
supplied a local buffer.

A fork copies the reservation index and inherits the runtime snapshot
using the usual COW rules. The child has no inherited uring queues.
Exec and process exit discard the index. Finish and join all native
workers before spawning Springs. Creating a native worker while any
Spring stack exists fails, including while stacks are cached. Call
`st_shutdown()` first. This stage keeps a single native caller so that
stack release cannot invalidate another thread's in-flight user copy.

## Kernel ABI

The [stack ABI](../../src/abi/stack.h) uses the normal x86-64 syscall
registers. Application code should use the runtime wrappers.

| Number | Call | Arguments | Result |
| --- | --- | --- | --- |
| 45 | Stack create | Slot index, page-aligned limit in bytes | Exclusive stack top or zero |
| 46 | Stack release | Exact top, 0 to release or 1 to keep the top page | 0 or -1 |
| 47 | Monotonic time | None | 64-bit milliseconds since boot |

## Reproduce the load tests

```sh
make BUILD_DIR=build/springs LOCK_ROOT=1 DISK=ata spring-check
make BUILD_DIR=build/springs LOCK_ROOT=1 DISK=nvme spring-check
```

On macOS use `BUILD_DIR=build/springs LOCK_ROOT=1 DISK=nvme ./build_macos.sh spring-check`.
For a single configuration use `springtests` with `CPUS`.
The [test program](../../src/user/springtests.c) checks FIFO ordering
on every round, context preservation, timers, joins, stable stack addresses,
COW, guard and NX faults, and pending uring buffers. It also runs `exec`
from a Spring and checks memory reclamation after killing a process
with 128 Springs parked on timers.

| QEMU RAM | vCPUs | Live Springs | Explicit yields | Additional coverage |
| --- | --- | --- | --- | --- |
| 16 MiB | 1 | 512 | 102,400 | Exhaust stack allocations, drain, then restart |
| 128 MiB | 2, 7, 32 | 10,000 | 1,000,000 | Repeat the same schedule across guest configurations |
| 1 GiB | 4 | 100,000 | 1,000,000 | Second wave of 100,000 timers |

The guest prints the change in system-wide used KiB between the initial
sample and the fully populated ready queue. This includes page tables and
runtime allocations. The matrix checks correctness on one worker.
Parallel execution across workers is planned for the M:N stage.
