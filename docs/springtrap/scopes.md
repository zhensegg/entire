# Structured concurrency in Springtrap

Use `st_scope(fn, arg)` inside a Spring to start a child and wait for its
whole group. Every `st_spawn` or `st_spawn_sized` from a member joins that
group, including spawns from grandchildren. A nested `st_scope` starts a
new group. Its caller stays in the outer group until it returns.

## Example

Two workers publish results on separate channels. The receiver accepts
whichever result is ready first. A timeout or spawn failure stops the
group. The calling Spring owns the shared state and can safely inspect
it after `st_scope` returns.

```c
#include <entire/springtrap.h>

static st_channel *a, *b;
static int ok;

static void publish(void* arg) {
    st_channel* c = arg;
    if (st_send(c, c == a ? 12 : 30)) st_scope_fail(1);
}

static void sum(void* arg) {
    if (!st_spawn(publish, a) || !st_spawn(publish, b)) {
        st_scope_fail(2);
        return;
    }
    struct st_case cases[] = {{a, ST_RECV, 0}, {b, ST_RECV, 0}};
    for (unsigned left = 2; left; left--) {
        unsigned i;
        if (st_select_timeout(cases, left, &i, 1000)) {
            st_scope_fail(3);
            return;
        }
        *(uintptr_t*)arg += cases[i].value;
        cases[i] = cases[left - 1];
    }
}

static void run(void* unused) {
    (void)unused;
    uintptr_t result = 0;
    ok = !st_scope(sum, &result) && result == 42;
}

int main(void) {
    if (st_init(ST_AUTO)) return 1;
    a = st_channel_create(0);
    b = st_channel_create(0);
    if (!a || !b || !st_spawn(run, NULL) || st_run()) return 1;
    if (st_channel_close(a) || st_channel_close(b)) return 1;
    if (st_channel_destroy(a) || st_channel_destroy(b)) return 1;
    return st_shutdown() || !ok;
}
```

## Group ownership and errors

- `st_scope` parks the calling Spring. Its child may finish before the
  other members. The last member wakes the caller. Keep shared objects
  in the caller's frame or other storage valid for the whole group.
  A local variable in the child function expires when that function
  returns, even if it spawned more Springs.
- The result is zero on success or -1 for invalid use or failure to start.
  A member calls `st_scope_fail(nonzero_code)` to record a failure. The
  first error wins and requests cancellation of all members, including
  the reporter. The function returns zero after making the request. It
  does not unwind C frames. Check return values and report errors such
  as a failed spawn explicitly. Nested errors return to the immediate
  caller, which can handle them or pass them to `st_scope_fail`.
- Cancelling the parent cancels its group and propagates through nested
  scopes. If that request wins, `st_scope` returns `ST_CANCELLED` after
  cleanup. Cancelling an individual member leaves siblings running.
  A scope never starts new work after failure.
- Members can join another live member of the same group. A join from
  inside a group to a live Spring outside it fails with -1. This keeps
  scope dependencies directed from parent to child. Existing join-cycle
  checks still apply within a group.
- A pool with only indefinite channel waits, joins and scopes returns
  `ST_DEADLOCK` to the leader. A paused drive retains the whole group.
  The leader can cancel the parent and call `st_run()` to drain it.

## Scope deadlines

`st_scope_timeout(fn, arg, ms)` uses the same ownership rules as
`st_scope`. A positive millisecond budget covers the whole subtree.
Zero returns -1. Expiry records `ST_TIMEOUT`, cancels outstanding members
and waits for cleanup. The parent can start a new scope afterwards.
An earlier failure or parent cancellation keeps its original result.
The budget controls when cancellation is requested. Cleanup can extend
the observed duration, especially if a child blocks in a native call.

The parent occupies one timer heap entry regardless of the number of
children. The scheduler removes it on failure or when the last child
exits. It applies expired timers before servicing local I/O cancellation
so a worker cannot sleep on an accept or read it just cancelled.
The `scope_timeouts` field of `struct st_stats` counts deadlines that won the race.

## Cooperative cancellation

`st_cancel(id)` requests cancellation from a Spring or the idle leader.
Repeated requests for a live ID succeed. Unknown, completed and recycled
IDs return -1. A successful request marks the target permanently. Use
`st_join(id)` to wait for its actual exit. Even a callback cancelled
before dispatch runs with `st_cancelled()` true so it can release its
arguments. New spawns from a cancelled Spring return zero.

Check `st_cancelled()` to clean up and return. A compute loop that
never suspends can be [forcibly retired](preemption.md#cancelling-a-loop)
after a grace slice. The scheduler [reclaims private resources](preemption.md#resource-ownership)
before reporting completion. Remaining application code is skipped.
A native blocking call, a long guard or a callback that keeps yielding
but ignores cancellation can still delay a scope indefinitely.

| Operation | When cancellation wins |
| --- | --- |
| `st_yield()` | Yields and reports `ST_CANCELLED` on resumption. |
| `st_sleep(ms)`, pending `st_join`, channel operations and `st_select` | Unlink the wait and return `ST_CANCELLED`. An interrupted join leaves the target running. |
| libc `sleep(ms)` | Returns early. Check `st_cancelled()` because the libc function returns void. |
| Managed I/O including libc `read` and `write` | The owner cancels the tagged request and drains its completion before returning `ST_CANCELLED`. |
| Application-owned blocking `uring_wait` | The wait returns `ST_CANCELLED`. Requests remain live. Drain with a zero-timeout poll or call `uring_free` before releasing buffers. |

A delivery, completion or timeout can win before cancellation. In that
case the operation keeps its result and the cancellation flag remains
set. A cancelled write can have external effects. A partial read can
change the destination or advance an offset. Cancellation provides no
rollback. Closing files, closing channels, releasing a ring and unpinning
remain available during cleanup.

## Coordination and tests

The runtime publishes a parked Spring under its control mutex only after
the worker saves the stack. For sleep and I/O it rechecks the flag after
that save to catch requests made during the switch. Channel operations,
scope creation and joins hold the mutex through the switch. Cancellation
walks nested scopes with an intrusive work list and no recursion. Managed
ring owners wake via the existing event word and use [syscall 107](../syscalls.md).
The kernel detaches a running disk request under the lock used by disk
copies. A late device completion cannot overwrite a returned buffer.

`st_stats` counts newly cancelled Springs in `cancellations`, parked
parents in `scope_waiting` and committed multi-case choices including
closed channels in `selections`.

Run `make DISK=nvme LOCK_ROOT=1 scope-check` for all 32 CPU counts or
`make DISK=nvme LOCK_ROOT=1 CPUS=7 scopetests` for one guest. On macOS
use `DISK=nvme LOCK_ROOT=1 ./build_macos.sh scope-check`. The
[guest suite](../../src/user/scopetests.c) exercises 64 nested groups,
selective removal of joiners, cancellation after uring compaction, and
eight rounds of 128 selectors racing close, cancellation and deadlines.
Two waves of 48 producer/consumer pairs check every message with both
rendezvous and buffered channels. The separate `slowdisk` test throttles
a device and checks cancelled, timed-out and successful reads.
