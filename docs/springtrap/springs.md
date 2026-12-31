# Springs and the M:N scheduler

A Spring is a C function that can suspend anywhere in its call chain.
The [scheduler](../../src/lib/springtrap/runtime.c) runs many Springs on
a pool of native workers. A Spring keeps its ID, stack, CPU context and
local pointer when it moves between workers. The kernel manages the
mappings and schedules the native threads. Only workers need kernel tasks.

## Parallel example

The build links `libspringtrap.a` into programs that reference the
[public API](../../src/entire/springtrap.h). Use the same linker script,
stack probes and x86-64 ABI as the programs under `src/user`.

```c
#include <entire/springtrap.h>

static unsigned results[1024];

static void square(void* arg) {
    unsigned* item = arg;
    unsigned value = *item;
    st_yield();
    *item = value * value;
}

int main(void) {
    if (st_init(ST_AUTO)) return 1;
    for (unsigned i = 0; i < 1024; i++) {
        results[i] = i;
        if (!st_spawn(square, &results[i])) return 1;
    }
    if (st_run() || st_shutdown()) return 1;
    for (unsigned i = 0; i < 1024; i++)
        if (results[i] != i * i) return 1;
    return 0;
}
```

Each Spring writes a separate element and keeps its local value across
a possible migration. The initial thread checks the array after the pool
has finished. Protect shared mutable data with atomics or short critical
sections. Use `st_init(1)` to run a single worker.

## API and ownership

| Call | Contract |
| --- | --- |
| `st_init(n)` | Start a pool of 1–32 workers including the initial thread. `ST_AUTO` selects the online CPU count. On partial failure the runtime stops and joins the workers it created. |
| `st_worker_id()` | Current zero-based worker index or -1 outside a callback. It can change at suspension points. |
| `st_preempt_disable()`, `st_preempt_enable()` | Nest [short critical sections](preemption.md#critical-sections) that defer timer preemption. |
| `st_pin()`, `st_unpin()` | Bind the current Spring to its worker until the last matching unpin. Pins nest. An unmatched unpin fails. |
| `st_spawn(fn, arg)` | Enqueue a callback without running it inline. Returns a nonzero ID or zero on failure. |
| `st_spawn_sized(fn, arg, bytes)` | Set the stack limit, rounded up to 4 KiB. Accepts 1 through 1,048,576 bytes. |
| `st_run()` | Drive the queue until all callbacks, including nested spawns, return. Recursive entry fails. |
| `st_yield()` | Move the current Spring to the tail and switch to the scheduler. |
| `sleep(ms)` or `st_sleep(ms)` | Park the current Spring. Zero is equivalent to yield. |
| libc `read` and `write`, `st_read`, `st_write` and their `_timeout` variants | [Transfer data through uring](io.md) while other Springs run. |
| `st_send`, `st_recv` and their `_timeout` variants | Exchange a word over a [FIFO channel](channels.md). Only the calling Spring parks. |
| `st_select`, `st_select_timeout` | [Choose one channel operation](channels.md#select) with an optional deadline. |
| `st_cancel(id)`, `st_cancelled()` | Request or observe [cancellation](preemption.md#cancelling-a-loop). |
| `st_share_memory(ptr)`, `st_share_fd(fd)`, `st_share_ring(ring)` | Transfer [cleanup responsibility](preemption.md#resource-ownership) before publishing a resource. |
| `st_accept(listener, ms)` | Retrieve a [TCP data descriptor](io.md#tcp-servers) from a persistent listener. |
| `st_scope_timeout(fn, arg, ms)` | Cancel a subtree at its [deadline](scopes.md#scope-deadlines) and wait for cleanup. |
| `st_scope(fn, arg)`, `st_scope_fail(code)` | [Run a group](scopes.md) to completion or request cleanup after an error. |
| `st_join(id)` | Wait for a Spring. Outside a callback, drive the scheduler until that target finishes. Other work can remain ready. |
| `st_current()` | Return the active ID or zero outside a callback. |
| `st_set_local(ptr)`, `st_local()` | Store or read one caller-owned pointer per Spring. Starts at NULL. C thread-local variables remain shared by Springs on the same thread. |
| `st_stats(&snapshot)` | Read task, queue and worker counts, steals, stolen tasks, migrations, parks and dispatches. Running workers can advance during sampling. |
| `st_shutdown()` | Stop and join the pool and release cached stacks. Fails if running, if tasks remain or if outstanding I/O still holds a retired stack. |

The process leader owns initialization, external joins, `st_run` and
shutdown. Workers persist between runs. Outside a drive the pool is
quiescent. Within a drive, a nested spawn can start on a different worker
before its caller receives the ID. Publish inputs before spawning. Avoid
`thread_exit` and direct joins of runtime-owned native threads.

Status calls normally return 0 on success and -1 on failure.
[Channel operations](channels.md#delivery-and-lifetime) also report close
and timeout. A drive returns [`ST_DEADLOCK`](channels.md#scheduling-and-recovery)
when every remaining Spring is parked on joins, scopes or untimed channel
waits. Cancelled operations can return `ST_CANCELLED`.

Keep arguments and referenced objects alive through their last use.
Returning from a callback completes that Spring. Calling `exit` ends the
process. [Timer preemption](preemption.md) lets other Springs run during
compute loops. The libc calls [`read`, `write`](io.md) and
[`uring_wait`](io.md#application-owned-rings) suspend only the calling
Spring. This includes output via `print` and [ICMP echo](io.md#icmp-echo).
The libc `sleep` wrapper uses the scheduler timer inside a Spring. Do not
hold a native mutex across a suspension.

Joins support multiple waiters. An ID consists of a 32-bit generation and
a one-based slot number. Repeated joins on a completed ID succeed until
shutdown, even after slot reuse. An unknown ID, self-join or cycle of
join dependencies fails. A [scope member](scopes.md) can join live
Springs only within its own group. IDs from an earlier runtime in this process are
invalid. A join synchronizes completion only. It never keeps the target's
local variables alive.

## Work stealing

Each worker consumes a local FIFO and alternates with its private queue
of pinned Springs when both contain work. New spawns go to the producer.
An idle worker scans the mobile queue counts, rotating tie breaks. It
tries the largest queue, detaches half of its tail rounded up, capped at
32 Springs, and dispatches the first item. The rest become local work.
If the owner took the last item, the thief tries the remaining workers.
A steal can move several tasks. A migration counts only a previously
dispatched Spring that resumes on another worker.

The pool follows four synchronization rules.

1. Save a suspended context completely before publishing its stack. Only
   the worker returning from the assembly switch can enqueue a yield.
2. Take the control mutex before a queue mutex when both are needed.
   Release the victim queue before locking the destination. Local yields
   and dispatches use the local queue directly. Control serializes steals,
   slot allocation, retirement, timer updates, channel operations and join
   graph changes.
3. Check join cycles and link the waiter under control. The scheduler on
   the same native thread releases the mutex after the context save.
   Completion can then wake all registered waiters safely.
4. Publish the idle bit before the final queue scan. A producer increments
   the selected worker's event word before waking its futex. A waiter
   that missed the wake observes a changed word and retries. An earlier
   timer prompts parked workers to recompute their timeouts.

Each drive has a generation. An external join requests a stop when its
target completes. Workers acknowledge the stop on a voluntary suspension,
a timer preemption or callback return. The leader waits for each worker
to acknowledge the generation. Native blocking calls and long critical
sections can delay this step.

## Context and scheduling

The voluntary [assembly switch](../../src/lib/springtrap/context.S) saves RSP, the
six SysV callee-saved integer registers and an aligned FXSAVE64 image.
The return address stays on the suspended stack. A new stack receives a
synthetic frame with the default x87 control word and MXCSR. The first
return lands in an assembly stub that calls C with normal ABI alignment.
Voluntary switches run entirely in user space. [Timer switches](preemption.md)
also preserve caller-saved registers and flags. Timers, contention,
worker parking, allocation, page faults and reclamation can enter the kernel.

FS stays with the native worker. Use `st_local` for Spring-specific state.
The compiler can cache a TLS address across a function call. Pin for the
entire scope accessing C thread-local data across suspension, including
calls that may yield indirectly. A private libc ring automatically pins
its creator until release or handoff. Pin explicitly while borrowing a
thread-owned ring across suspensions.

The timer queue is a binary min-heap. It uses the 64-bit monotonic PIT
clock with 10 ms ticks. With runnable work the scheduler samples pending
timers at least once per 64 dispatches and after each expired slice.
It always checks before sleeping. A deadline makes the Spring eligible
to run. Native scheduling and other ready work affect the actual delay.

## Stack mappings and cleanup

The [VM code](../../src/arch/x86_64/user_stack.c) reserves a sparse region
below the native stack arena with 524,288 possible slots per process.
Each slot provides up to 1 MiB and a permanent 4 KiB guard. Physical
memory limits the number of live stacks. The first page contains the
Spring record including a 688-byte preemption context at its high end
and the initial switch frame below it.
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
prevents both trimming and recycling. New spawns and scheduler polls retry
up to two retired stacks in FIFO order. This also reclaims memory during
a long-running server drive. The scheduler checks the entire queue at the
end of a drive and during shutdown. Drain the operation or free its ring and
retry shutdown. This check is a safeguard. Callers must still respect C
object lifetimes and complete I/O before returning from a callback that
supplied a local buffer.

The kernel pins validated stack buffers through syscall return, including
blocking calls. Under the scheduler lock, release checks the process's
pins, TLS bases and all its rings. A closing slot rejects new pins, faults
and allocations until unmapping and TLB invalidation finish. User code is
responsible for ordinary pointers shared between callbacks.

With a multi-worker pool, shut it down before `fork`, `exec`, credential
changes or heap shrink. The native thread restrictions apply even while
workers are parked. With a single worker, fork inherits the runtime and
reservation index using COW. The child has no inherited uring queues.
The libc fork wrapper resumes copied I/O waiters with -1 in the child.
Exec and process exit discard the index.

## Kernel ABI

The [stack ABI](../../src/abi/stack.h) uses the normal x86-64 syscall
registers. Application code should use the runtime wrappers.

| Number | Call | Arguments | Result |
| --- | --- | --- | --- |
| 45 | Stack create | Slot index, page-aligned limit in bytes | Exclusive stack top or zero |
| 46 | Stack release | Exact top, 0 to release or 1 to keep the top page | 0 or -1 |
| 47 | Monotonic time | None | 64-bit milliseconds since boot |
| 48 | [Spring tick](preemption.md#context-and-timing) | First application PC, exclusive end, handler, aligned capture slot. Four zeros unregister. | 0 or -1 |
| 49 | Owned open | Path, Spring ID | FD or negative error |
| 50 | Owned pipe | Output FD pair, Spring ID | 0 or -1 |
| 51 | Owned dup2 | Source FD, target FD, Spring ID | Target FD or -1 |
| 52 | Share FD | FD, owning Spring ID | 0 or -1 |
| 53 | Reap | Nonzero Spring ID in the current process | Detached requests in high 32 bits, closed FDs in low 32 bits |
| 54 | Buffer busy | Heap address, byte length | 1 for pending I/O, 0 if clear, -1 for invalid bounds |

## Reproduce the load tests

### Multiple workers

```sh
make BUILD_DIR=build/spring-mn LOCK_ROOT=1 DISK=nvme mn-check
make BUILD_DIR=build/spring-mn LOCK_ROOT=1 DISK=ata CPUS=7 mntests
```

On macOS use `DISK=nvme LOCK_ROOT=1 ./build_macos.sh mn-check`.
The [M:N tests](../../src/user/mntests.c) run every guest size from 1 to
32 CPUs. A native barrier checks that each worker reaches a distinct
APIC ID. A separate two-worker test forces a stack to migrate with live
x87 and SSE control state, even on a single CPU. Other cases cover cyclic
joins, shared targets, repeated external joins, pinned callbacks, remote
stack buffers, [channel delivery and recovery](channels.md#validation),
group kill and pool restart. The main load starts 1,024
Springs on one queue and checks 1,024 yields per Spring, including each
task's exact sequence number and the total dispatch count. The guest
reports how many distinct workers participated in this load and the
numbers of stolen and migrated tasks during the load alone. Counts vary with host
scheduling. The APIC barrier tests the entire pool separately.

### Single worker

```sh
make BUILD_DIR=build/springs LOCK_ROOT=1 DISK=ata spring-check
make BUILD_DIR=build/springs LOCK_ROOT=1 DISK=nvme spring-check
```

On macOS use `BUILD_DIR=build/springs LOCK_ROOT=1 DISK=nvme ./build_macos.sh spring-check`.
For a single configuration use `springtests` with `CPUS`.
The [test program](../../src/user/springtests.c) guards its voluntary
yield loop to check exact FIFO ordering on every round. It checks context
preservation, timers, joins, stable stack addresses, COW, guard and NX
faults, and pending uring buffers. It also runs `exec`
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
