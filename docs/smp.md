# Two-CPU scheduling in QEMU

Boot with `make CPUS=2 DISK=nvme run`. On macOS use
`CPUS=2 DISK=nvme ./build_macos.sh run`. The default remains one CPU
and ATA PIO. COM1 reports `entire: cpus=2` only after the second CPU
has initialized its local state and received a scheduling interrupt.

## Execution model

The [startup code](../src/arch/x86_64/smp.c) targets QEMU PC with
`fw_cfg` and xAPIC IDs 0 and 1. The bootstrap CPU copies a stackless
trampoline to physical address `0x8000` before replacing the initial page
tables. INIT and SIPI bring the second processor into long mode. It loads
the kernel page tables and a guarded stack before calling C.

Each CPU owns a GDT, a TSS, emergency stacks, an idle task, a current task
pointer and a slot for retiring a task after switching stacks. The IDT
is shared. SYSCALL and interrupts from user mode use SWAPGS to access
CPU-local state. The PIT on CPU 0 advances the clock once per tick and
sends a scheduling IPI to CPU 1. Both CPUs preempt user code and save
x87 and SSE state.

The shared run queue uses fixed CPU affinity. Kernel workers and initial
user processes start on CPU 0. Each process places its first child on
the other CPU and alternates subsequent children. An executing task must
unwind on its own CPU when signalled. There is no task migration, dynamic
load balancing, CPU hotplug or general ACPI topology discovery.

## Coordination

- The outermost IRQ-disabled section takes a shared ticket lock. A context
  switch releases it on the new stack only when returning to an interruptible
  frame. An IRQ-disabled continuation resumes holding it.
- Guard-page changes and copy-on-write updates to a remotely active address
  space require a TLB flush on the peer. A CPU waiting for the ticket lock
  services flush requests even with interrupts disabled. Failure to acknowledge
  a shootdown stops execution before unsafe page reuse.
- Filesystem transfers retain one recursive disk lock and one background
  disk worker. The lock owner is acquired atomically. Disk waits leave
  interrupts enabled. A task waiting for an I/O completion sleeps until
  a completion, a signal or its deadline.

## Verification

Run the following targets sequentially. The network peers share loopback
port 15555. Use the [QEMU build notes](../tools/qemu/README.md) for SIMD
exception testing with `audit64`.

```sh
make BUILD_DIR=build/smp LOCK_ROOT=1 smp-check
make BUILD_DIR=build/smp LOCK_ROOT=1 CPUS=2 storage-check
make CPUS=2 DISK=nvme audit64
```

`smp-check` runs the same [mixed workload](../src/user/stress64.c) on one
and two CPUs with both ATA and NVMe. Each run forks four workers per round
for 32 rounds. Workers verify their data on Ext2 and FAT32, exercise queued
I/O and report their local APIC ID from Ring 3. The parent checks isolation,
exit status and memory use. The host checks both filesystems after shutdown.

The runner requires `WORKER_CPUS_2_OK` for two CPUs. Both CPU IDs must
appear in **every** round. A separate child keeps a read-only translation
hot while the poll worker breaks COW, then spins without making syscalls
until the parent sends a signal. `LIVE_COW_SIGNAL_OK` confirms that the
child saw the update, the parent retained its own data and the child was
reaped. These checks cover correctness and forward progress. They do not
measure throughput scaling.
