# Springtrap channels

Use a channel to pass a machine word between Springs in one process. A
receiver waiting on an empty channel gives its worker back to the
scheduler. A sender does the same when no receiver or buffer slot is
available. Neither wait occupies a file descriptor or a uring entry.

## A producer and a consumer

This example works with one worker or with `ST_AUTO`. The two buffer
slots let the producer get ahead by at most two values. Set the capacity
to zero to require a receiver for every send.

```c
#include <entire/springtrap.h>

static st_channel* jobs;
static uintptr_t total;
static int produced, consumed;

static void produce(void* unused) {
    (void)unused;
    for (uintptr_t n = 1; n <= 100; n++) {
        if (st_send(jobs, n)) return;
    }
    produced = !st_channel_close(jobs);
}

static void consume(void* unused) {
    (void)unused;
    uintptr_t n;
    int status;
    while ((status = st_recv(jobs, &n)) == 0) total += n;
    consumed = status == ST_CLOSED;
}

int main(void) {
    if (st_init(ST_AUTO)) return 1;
    jobs = st_channel_create(2);
    if (!jobs || !st_spawn(consume, NULL) || !st_spawn(produce, NULL)) return 1;
    if (st_run() || st_channel_destroy(jobs) || st_shutdown()) return 1;
    return !(produced && consumed && total == 5050);
}
```

## Delivery and lifetime

- Create a channel after `st_init`. Capacity counts `uintptr_t` elements.
  Allocation failure or an overflowing capacity returns NULL. Zero and
  every other word value are valid messages.
- Only a running Spring can call `st_send(c, word)` or `st_recv(c, &word)`.
  Success returns zero. Invalid arguments or context return -1. A failed
  receive leaves its output unchanged. A successful send publishes the
  sender's prior writes to the corresponding receiver. If a word is a
  pointer, manage the pointed-to object's lifetime separately. A sender
  can return before the receiver reads the object.
- Waiting senders and receivers are matched in FIFO order. The scheduler
  can run their continuations in a different order. A receive from a full
  buffer immediately assigns the freed slot to the oldest queued sender.
- `st_send_timeout(c, word, ms)` and `st_recv_timeout(c, &word, ms)` use
  relative milliseconds. Zero makes one immediate attempt. `ST_TIMEOUT`
  means the message did not transfer. Positive deadlines use the same
  10 ms clock as `st_sleep`. When delivery, close and timer processing
  race, the first to claim the waiter under the scheduler lock wins.
- Call `st_channel_close(c)` from a Spring or the idle leader. The first
  close returns zero. Repeated closes and sends on a closed channel
  return `ST_CLOSED`. Blocked senders wake with `ST_CLOSED`. Receivers
  drain accepted messages in order, then observe `ST_CLOSED`.
- After all users finish, call `st_channel_destroy(c)` from the idle
  leader before `st_shutdown`. Destruction requires a closed channel and
  discards unread words. The caller must ensure no future callback
  accesses that channel, including callbacks paused by an external join.

## Select

Use `st_select(cases, count, &index)` to wait for one of several sends
or receives. `st_select_timeout(cases, count, &index, ms)` adds a deadline.
Zero milliseconds implements a default branch. For example, a Spring
can try to send work while listening for a stop message.

```c
struct st_case cases[] = {{jobs, ST_SEND, 42}, {stop, ST_RECV, 0}};
unsigned index;
int result = st_select_timeout(cases, 2, &index, 100);
```

On success exactly one operation commits. The zero-based `index` names
the case. A receive stores the word in `cases[index].value`. A closed
send or drained, closed receive is ready and returns `ST_CLOSED` with
its index. `ST_TIMEOUT`, `ST_CANCELLED` and -1 leave both outputs unchanged.
Keep the array and the index distinct and exclusive through return.
An empty list, NULL channel or invalid direction fails before any case
can commit. This API selects channel operations. For file descriptors
use [uring](io.md).

Each Spring rotates the first probe past its previous multi-case winner.
If no operation is ready, the runtime links all alternatives under the
same control lock. Every case gets its own link, including duplicates.
Opposite operations on the same channel cannot match each other within
a single call. A match, close, timeout or [cancellation](scopes.md)
removes every link before the Spring can resume. Up to four cases use
stack storage. Larger blocking calls allocate one temporary array and
can return -1 if allocation fails.

## Scheduling and recovery

Channel queues share the scheduler control lock. A waiting Spring passes
that lock to its scheduler until the assembly switch saves the complete
context. A wake unlinks the waiter and withdraws its timer before making
it runnable. Each timer records its heap position so withdrawal takes
O(log n). Pinned waiters return to their original worker. No allocation
is needed for ordinary single-channel waits or messages.

If every live Spring is waiting for a join, a scope or an indefinite
channel operation, `st_run` or an external `st_join` returns `ST_DEADLOCK`. The
leader can spawn the missing peer or close a channel, then drive the pool
again. Waiters and buffered messages survive. This check covers a fully
stalled pool. A pending timer, outstanding I/O or a runnable callback
keeps the drive active even when some Springs cannot make progress.

`st_stats` reports accepted sends, delivered messages, parked waiters
and expired waits in `channel_sent`, `channel_received`, `channel_waiting`
and `channel_timeouts`. Immediate probes do not increment the timeout
counter. Timed channel waits are separate from `sleeping`.

## Validation

Run [the M:N matrix](springs.md#reproduce-the-load-tests) with
`make DISK=nvme LOCK_ROOT=1 mn-check`. Each guest runs two waves of
64 producers and 64 consumers, first with direct handoffs and then with
seven slots. The test checks each of 16,384 messages exactly once.
Further cases exercise close during a full buffer, expiry in the middle
of a queue, pinning, restart after a stalled join, a uring timeout that
unblocks a channel peer and four rounds of competing sends, timeouts
and close with 96 receivers per round.
