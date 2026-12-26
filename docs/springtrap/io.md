# Springtrap I/O

Use `st_read` and `st_write` inside a Spring. Each call submits one uring
request and suspends the caller. Other Springs on the same worker can run
until the result arrives. The [runtime](../../src/lib/springtrap/runtime.c)
owns the rings used by these calls. Applications that already manage their
own rings can keep calling [uring_wait](#application-owned-rings).

## One worker, two Springs

The reader runs first. It cannot finish until the writer has run on the
same native thread. The writer also parks briefly on a timer.

```c
#include <entire/springtrap.h>
#include "lib/lib.h"

static int ends[2], received, sent;

static void reader(void* unused) {
    (void)unused;
    char byte;
    received = st_read_timeout(ends[0], &byte, 1, 2000) == 1 && byte == 'x';
}

static void writer(void* unused) {
    (void)unused;
    if (!st_sleep(20)) sent = st_write(ends[1], "x", 1) == 1;
}

int main(void) {
    if (pipe(ends) || st_init(1)) return 1;
    if (!st_spawn(reader, NULL) || !st_spawn(writer, NULL)) return 1;
    if (st_run() || st_shutdown()) return 1;
    close(ends[0]);
    close(ends[1]);
    return !(received && sent);
}
```

## Transfer contract

| Call | Behavior |
| --- | --- |
| `st_read(fd, dst, bytes)` | Wait for a read. Zero bytes can indicate EOF. |
| `st_write(fd, src, bytes)` | Wait for one write. Check for a short result. |
| `st_read_timeout(fd, dst, bytes, ms)` | Read with a positive operation timeout. |
| `st_write_timeout(fd, src, bytes, ms)` | Write with a positive operation timeout. |

Each call returns the transferred byte count, -1 on failure or
`ST_TIMEOUT` when an operation deadline expires. Calling outside a
Spring, passing zero milliseconds to a timed transfer, exhausting ring
capacity or submitting an invalid buffer can fail immediately. Zero
length is allowed. As with other uring requests, the maximum length is
`INT_MAX`. Drivers must support the relevant uring operation.

Keep the buffer alive and exclusively available to the operation through
return. A local array on the Spring stack is suitable. The kernel retains
the open file across a close or descriptor reuse. On return the request
cannot access the buffer again, including after `ST_TIMEOUT`. A timeout
can leave a partial read, advance the file offset or allow a disk write
already in flight to reach the device. Check application state before
retrying a write. Deadlines use 10 ms PIT ticks. Dispatch, device polling
and other callbacks affect the observed delay.

Ordinary libc `read`, `write` and `sleep` remain synchronous. They can
block the worker and delay completion delivery for its Springs. Use
`st_sleep` for cooperative timers. A CPU-bound callback must still yield.

## Application-owned rings

The libc `uring_wait` wrapper detects the linked runtime. In a Spring it
first validates the output and tries a nonblocking collection. An empty
ring, zero timeout or available result returns immediately. When requests
are pending, the Spring waits on the owner worker. Another Spring cannot
wait on, submit to or free the same ring through libc during the wait.
Outside a Spring the native wait behavior is unchanged.

**A wait timeout returns zero and leaves requests outstanding.** Keep
their buffers alive until a subsequent completion or `uring_free`. This
differs from the operation deadlines of the timed transfer helpers.
The runtime keeps a waiting Spring on its native thread through the
wait. Use `st_pin()` before creating a manual ring and `st_unpin()` after
freeing it if any other call could yield in between. The kernel enforces
thread ownership. Use independent rings for independent consumers.

## Scheduling and lifetime

- A worker fills a ring with up to 32 simultaneous requests and opens
  more on demand. Empty managed rings are returned immediately. The
  system-wide pool holds 64 rings shared by all processes and workers.
  A full pool returns an error instead of parking a producer behind reads
  that might need that producer to finish.
- Each managed request carries its live Spring slot index. The owner
  checks tags in its own list of pending transfers. The slot cannot be
  recycled before completion. Only the owner drains its rings, after
  saving the outgoing context. The resumed Spring can migrate unless
  explicitly pinned.
- The scheduler services watched rings before parking and at least once
  per 64 dispatches while work remains runnable. An idle worker waits for
  any watched ring, a changed futex word or the next timer. The kernel
  checks readiness and enters the futex wait under the scheduler lock.
  A completion in the gap between the last check and sleep remains visible.
  No helper thread or per-Spring polling loop is required.
- The [kernel](../../src/kernel/uring.c) detaches a timed-out disk request
  under the same lock used to copy user memory. A running transfer keeps
  its file reference and uses its bounce buffer until the driver returns.
  Late completion cannot target the next user of that ring slot.
- An external join may pause a drive with I/O outstanding. Resume with
  `st_run()` or another join. Shutdown requires zero live Springs. After
  a single-worker libc fork, inherited waits in the child resume with -1
  because rings belong to the parent. The parent's requests continue.
  Process exit tears down rings before reclaiming the address space.

`st_stats` reports `io_waiting`, `io_peak`, `io_completed`, `io_timeouts`
and `io_parks`. Completions count resumed waits, including errors and
timeouts. Immediate probes are excluded. Parks count attempts to sleep
with watched rings, including events that race the sleep.

## Reproduce the tests

```sh
make BUILD_DIR=build/spring-io LOCK_ROOT=1 DISK=nvme springio-check
make BUILD_DIR=build/spring-io LOCK_ROOT=1 DISK=ata springio-check
make BUILD_DIR=build/spring-io LOCK_ROOT=1 DISK=nvme CPUS=7 nettests slowdisk
```

On macOS pass the variables through the environment and run
`./build_macos.sh springio-check`. Use `springio` with `CPUS` for a single
guest. The [guest suite](../../src/user/springio.c) checks one-worker
progress under continuous yields, operation and wait timeouts, ring
exhaustion, fork, process teardown, files on the root and FAT32 volumes,
and 128 pairs of Springs transferring tagged data in eight rounds.
The host checks both filesystems after each run. The network test checks
TCP and UDP against loopback peers. The slow disk test throttles reads,
expires a request and checks the old buffer after the next transfer.
