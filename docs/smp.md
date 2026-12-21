# SMP on QEMU PC

Use `make CPUS=32 DISK=nvme run` or, on macOS,
`CPUS=32 DISK=nvme ./build_macos.sh run`. The default remains one logical
CPU and ATA PIO. Select any CPU count from 1 through 32. The serial line
`entire: cpus=N` appears once all N processors have initialized and every
secondary CPU has received a scheduling interrupt.

## Startup and scheduling

The [bootstrap processor](../src/arch/x86_64/smp.c) reads the present CPU
count from QEMU fw_cfg. It rejects counts outside the supported range
before sending INIT. It prepares the shared page tables and one guarded
idle stack per secondary CPU before broadcasting INIT and SIPI. In the
[stackless trampoline](../src/arch/x86_64/boot.asm) each AP claims a unique
slot with LOCK XADD and checks its bounds before loading RSP.

The BSP is logical CPU 0. Secondary CPUs may start in any order. Each
publishes its physical xAPIC ID and initialized state with a release store.
The BSP checks for duplicate and broadcast IDs before publishing the group.
Physical IDs can have gaps and can exceed 31. Array indices and TLB target
bits always use the dense logical slots.

Each CPU owns its GDT, TSS, emergency stacks, syscall scratch state, idle
task, current task, retirement slot and circular task list. The IDT is
shared. Each parent places successive children on successive CPUs, starting
with the CPU after its own and wrapping at the online count. Initial tasks
and I/O workers stay on CPU 0. Affinity is fixed for the task's lifetime.
[Springtrap native threads](springtrap/README.md) share their process's
address space and file context. Nested creates use the leader's placement
cursor. The scheduler restores the incoming thread's FS base on each switch.

The PIT on the BSP advances the system clock. It sends at most one pending
scheduling IPI per AP with work, including sleepers with deadlines. An
empty queue can remain halted. Each CPU preempts user code, saves x87 and
SSE state and switches CR3 locally. A running task handles a signal on its
own CPU. Stack reclamation happens after switching to the new stack.

## Locking and memory ordering

- The scheduler lock protects task lists, context switches, wait transitions
  and outer IRQ-disabled sections. A short spin attempts to claim an empty
  queue. After bounded contention the caller reserves a FIFO ticket. New
  arrivals cannot pass an outstanding ticket. A switch into an IRQ-disabled
  continuation transfers lock ownership to that continuation.
- Removing a direct-map stack alias requires invalidation on all peers.
  A COW replacement targets CPUs running the affected address space. The
  sender holds the scheduler lock, publishes each target address, sends
  IPIs and waits for every acknowledgement before dropping the old frame
  reference. The IPI handler and IRQ-disabled lock waiters can both service
  the local mailbox with INVLPG. Neither needs the sender's lock to do so.
  A missed acknowledgement stops the kernel to prevent unsafe frame reuse.
- Filesystem access uses a recursive disk lock with a FIFO of sleeping
  tasks. Queue insertion, handoff and wakeup are serialized by the scheduler
  lock. A signal can wake a waiter early. It must recheck ownership and
  unwind its syscall before exiting. Device waits allow interrupts. One
  worker handles queued disk requests. Workers borrow user page tables only
  while holding the scheduler lock and defer transfers during fork.

The current scope is QEMU PC with xAPIC and BSP ID 0. There is no CPU
hotplug, task migration, general ACPI enumeration or physical-machine
validation. Shared critical sections and serialized storage limit scaling.
The tests check correctness and forward progress. Throughput scaling remains unmeasured.

## Regression tests

Run these sequentially. Network tests use host loopback port 15555.
See the [QEMU build notes](../tools/qemu/README.md) for SIMD exceptions.

```sh
make BUILD_DIR=build/smp LOCK_ROOT=1 smp-check
make BUILD_DIR=build/smp LOCK_ROOT=1 CPUS=32 DISK=ata slowdisk
make BUILD_DIR=build/smp LOCK_ROOT=1 CPUS=32 DISK=nvme slowdisk
make CPUS=32 DISK=nvme audit64
```

- `smp-topology` runs the kernel and Ring 3 long-mode tests at 16 MiB for
  every CPU count, sparse APIC IDs, empty CPU slots and SMT. It also checks
  that a 33-CPU guest fails startup. Two non-yielding workers per CPU
  verify preemption, private address spaces and floating-point state. A
  separate test warms a shared translation and masks interrupts on all APs
  while the BSP removes the mapping. Every CPU must fault on the next write.
- `smp-check` includes the topology suite and a host-side relay test.
  The latter sends 256 KiB through small socket buffers before reading
  any response, checking for blocked writes and reordered data.
- The same target runs
  [stress64](../src/user/stress64.c) on 1, 2, 7 and 32 CPUs with both
  ATA and NVMe. A pipe barrier synchronizes 32 children. Their children
  write distinct records through one inherited file description. The parent
  checks exact coverage, record integrity, EOF and private COW values.
  Another test runs a signal target in a tight loop while a worker breaks
  COW on its behalf.
- Each mixed run also starts 128 disk workers in 32 rounds. Ring 3 CPUID
  reports must cover every active processor exactly once per complete
  rotation. The runner compares the number of distinct IDs with QEMU's
  requested count. Workers check the root disk and FAT32 contents, queued I/O,
  pipe timeouts and cleanup. The host checks both filesystems after exit.
- `slowdisk` parks three tasks behind the disk worker and sends SIGKILL to
  the middle waiter. The other two must return successfully and the disk
  queue must recover after both a read timeout and a write timeout.
