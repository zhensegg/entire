# Springtrap I/O

Inside a Spring, libc `read` and `write` automatically submit one uring
request and suspend the caller. Other Springs on the same worker can run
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
    received = read(ends[0], &byte, 1) == 1 && byte == 'x';
}

static void writer(void* unused) {
    (void)unused;
    sleep(20);
    sent = write(ends[1], "x", 1) == 1;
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

## Ordinary libc calls

Programs need no new descriptors or setup. The libc wrappers check the
current Spring on the calling thread. Outside a Spring, including on the
thread that initialized an idle runtime, they use native system calls.
A weak link keeps Springtrap out of programs that never use it.

- Regular files on Ext4, Ext2 and FAT32 use the disk worker. TCP and UDP
  data sockets, pipes and devices use nonblocking polls. Reads can return
  short. A socket read with no data can wait indefinitely. Use
  `st_read_timeout` for a deadline.
- A pipe write of at most 4096 bytes waits for enough space to write the
  whole message. Larger writes can interleave and stay pending across
  polls on the original open file. If the last reader closes, the writer
  gets the number already transferred, or -1 if nothing was written.
- `/dev/tty0` checks the ring owner's session and foreground status for
  input and reads through newline or the supplied length. `/dev/ttyS0`
  supports output and reads as EOF. `/dev/null` discards writes.
- Negative lengths, invalid buffers, exhausted rings and unsupported
  operations return -1. There is no blocking retry.
- Inside a Spring, libc `sleep(ms)` uses the same scheduler timer as
  `st_sleep(ms)`. The duration is in milliseconds. `sleep(0)` yields.
  A sleeping Spring consumes no uring slot. Outside a Spring, libc
  continues to use the native sleep syscall.
- Calls such as `print` that use `write` can now suspend and resume on
  another worker. Avoid holding native locks across these calls. Pin
  the Spring when working with thread-owned resources.

## ICMP echo

Open one `/net/icmp/ctl` file per concurrent ping. In a Spring both
calls below use the worker's managed rings. Other Springs can run while
the kernel waits for ARP resolution or an echo reply.

```c
static void ping(void* unused) {
    (void)unused;
    int fd = open("/net/icmp/ctl");
    if (fd < 0) return;
    const char command[] = "ping 10.0.2.2";
    char reply[64];
    if (write(fd, command, sizeof(command) - 1) == sizeof(command) - 1) {
        int n = read(fd, reply, sizeof(reply));
        if (n > 0) write(1, reply, n);
    }
    close(fd);
}
```

The command accepts a dotted IPv4 address. A completed write returns the
command length. Read the same open file for the reply line or `no reply`.
The probe has a 1500 ms budget including ARP. A fresh open reads as empty.
Aliases created by `dup2` or `fork` share the last result. A second write
while a probe is pending on that open file returns -1.

For a shorter deadline use `st_write_timeout`. An operation timeout,
ring cancellation or owner exit unregisters the probe and preserves
the previous result. A wait timeout on a manual ring keeps the request
active. The kernel matches replies by peer, echo identifier and sequence.

## TCP servers

After writing `listen PORT BACKLOG` to an open `/net/tcp/ctl`, use
`st_accept(listener, ms)` inside a Spring. A zero timeout waits indefinitely.
The result is a new data descriptor, `ST_TIMEOUT`, `ST_CANCELLED` or -1.
Multiple acceptors may wait on the same listener. See the [service
example](../server.md#accepting-clients-in-a-spring).

A manual `URING_OP_ACCEPT` uses the listener FD, a null buffer, zero
length and no stream flag. The kernel retains the listener until completion.
An accepted file belongs to its queued completion until collection, when
the kernel installs the descriptor and returns its number in `cqe.res`.
Dropping the ring before collection closes that file. Closing a listener
descriptor alone leaves any submitted accepts alive through their file
references. Cancel those waits separately.

## Explicit transfers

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

[Cancelling a Spring](scopes.md#cooperative-cancellation) wakes its ring
owner. Managed requests use a unique live slot tag. A cancelled transfer
returns `ST_CANCELLED` after the kernel detaches its buffer. A completion
already queued keeps its result. Other requests on that ring continue.

[Timer preemption](preemption.md) lets the worker service rings during
an application compute loop. A long critical section can delay polling.

## Application-owned rings

The libc `uring_wait` wrapper detects the linked runtime. In a Spring it
first validates the output and tries a nonblocking collection. An empty
ring, zero timeout or available result returns immediately. When requests
are pending, the Spring waits on the owner worker. Another Spring cannot
wait on, submit to or free the same ring through libc during the wait.
Outside a Spring the native wait behavior is unchanged.

**A wait timeout returns zero and leaves requests outstanding.** A cancelled
blocking wait also leaves requests outstanding and returns `ST_CANCELLED`.
Zero-timeout polls remain available after cancellation. Keep
their buffers alive until a subsequent completion or `uring_free`. This
differs from the operation deadlines of the timed transfer helpers.
A ring created inside a Spring through libc is private and pins that
Spring until `uring_free`, `st_share_ring` or callback return. After
handoff, use `st_pin()` when borrowing a worker's ring across suspensions.
The kernel enforces thread ownership. A [forced exit](preemption.md#resource-ownership)
destroys private rings and cancels that Spring's pending submissions
on borrowed rings. Drain their completion records on the owning worker.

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
make BUILD_DIR=build/spring-io LOCK_ROOT=1 DISK=nvme CPUS=7 ttytests nettests slowdisk
```

On macOS pass the variables through the environment and run
`./build_macos.sh springio-check`. Use `springio` with `CPUS` for a single
guest. The [guest suite](../../src/user/springio.c) checks one-worker
progress under continuous yields, pipe writes across descriptor reuse,
reader exit, operation and wait timeouts, ring exhaustion, fork, process
teardown and files on the root and FAT32 volumes. In the load test 128
pairs of Springs alternate eight rounds of ordinary libc transfers with
eight rounds of timed operations on the same pipes. At the same time
16 Springs each run eight timer and gateway ping cycles. The single-worker
case checks a successful gateway ping while another open waits for an
unanswered ARP request on QEMU's private subnet. The suite also checks
timeout recovery, ring compaction and cancellation on process exit.
The host checks both filesystems after each run. The network test checks
TCP and UDP against loopback peers. The console test sends keystrokes
after a sibling Spring prints a prompt. The slow disk test expires a
request and keeps reads throttled until another Spring runs during
an ordinary file read. It checks the cancelled, timed-out and fresh buffers.
