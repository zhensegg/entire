# x86-64 validation and security review

## Reproduce the checks

On macOS run `./build_macos.sh audit64`. On other hosts put the cross toolchain,
QEMU, e2fsprogs, e2tools, mtools, OpenSSL 3 and dosfstools on PATH and run
`make audit64` from the repository. Network tests use TCP and UDP
port 15555 on loopback. The largest guest is configured with 5 GiB of RAM.
Use `make CPUS=32 DISK=nvme audit64` for the 32-CPU matrix and
[`make smp-check`](smp.md) for all supported processor counts.

The runner builds locked and provisioned images in a private temporary
directory. The main suites use Ext4. The journal suite checks recovery
and independent replay. Ext2 sector fault fixtures run on control disks. Interactive input goes to a new QEMU instance via its
monitor. Only the newly generated password is used. Guests run against snapshots
or temporary copies. Each suite must return its expected status and print its
own completion markers. A failed suite leaves the final status nonzero.

## Review scope

The checks cover the guest boundary between Ring 3 and the kernel, process and
descriptor ownership, access to Ext4 objects under real and effective IDs,
and error handling during asynchronous operations. The trusted base includes
the build host, boot configuration, kernel and original disk image. The test
operator controls QEMU boot arguments, including modes that start privileged
test programs. Only use those modes on disposable images.

| Area | Evidence required |
| --- | --- |
| Image | Both builds have root-owned system files, a private shadow database and the expected modes for login, shell, su and passwd. Each installed program matches its build output. ELF64 load ranges must be page-disjoint with an executable entry and no writable executable segment. |
| Console | Keyboard login as root, identity, file redirection, pipeline and return to login. TTY tests check background isolation, Ctrl+C and pipeline recovery. |
| Memory and interrupts | Kernel text, constants, writable data, guard pages, direct-map exclusions, user mapping flags, copy-on-write, low-memory rollback, high frames, all 256 IDT descriptors, TSS and emergency stacks. |
| Processes | Preemption, x87/SSE state, fork and exec, exit status, orphan and zombie cleanup, signal permissions, denied waits and interruption during pipe reads or a timed queue wait. |
| Accounts | Input boundaries, clearing incomplete input, account creation, password changes, real and effective IDs, protected files and disk worker credentials. |
| Root filesystem access | Directory search and enumeration have separate checks. Changing entries requires write and search. Ownership must fit the on-disk fields. Unprivileged writes clear set-ID bits. |
| VFS | `make vfstests` checks atomic replacement, shared offsets, permissions and open Ext4 inode lifetime across unlink, fork, dup2 and uring. `make ext4-check` interrupts namespace updates and orphan reclamation, then verifies a clean image with e2fsck. |
| Storage | Byte equality after multi-megabyte queued transfers on Ext4 and FAT32, overwrites around sector/page/indirect boundaries, shared offsets across fork, injected disk errors, remount and read-only filesystem checks. |
| Descriptors and queues | 4096 open files, sparse descriptors, short reads, atomic pipe writes, pending reads after close, timeout followed by completion, partial CQE collection and cleanup across exec. |
| [DHCPv4 and DNS](network.md) | Verify the lease lifecycle and DNS lookups on an isolated Ethernet link, check firewall lockdown and boot the guest on a different QEMU subnet. |
| [Transport Layer Security](tls.md) | Verify both directions with independent OpenSSL peers, mTLS, certificate and key rejection, deadlines and shutdown. Run `make tls-check` for concurrent HTTPS at all 32 CPU counts. |
| [IPv4 firewall](firewall.md) | Concurrent policy publication, access control, ingress and egress decisions, UDP rate limiting, log entries, reboot and startup in lockdown. Run `make firewall-check` for all 32 CPU counts. |
| [Service shutdown](server.md) | Drain an active HTTP request during a dependency restart, reject fresh requests during the drain, and verify timeout escalation, dependency order and resource reclamation. |
| [Persistent logs](logging.md) | Concurrent output, separate stdout and stderr, root-only access, checksummed rotation, and a second boot of the same image. Run `make logs-check` for the CPU matrix and fault injection. |
| [Service manager](server.md#configure-a-service-graph) | Dependency ordering, automatic recovery, quotas, control from the login shell and HTTP after logout. |
| [Service mode](server.md) | TCP readiness after process restart, forced cancellation, undrained completions, request deadlines and responses under concurrent load. |
| Network | ICMP, TCP and UDP round trips, socket aliases after fork and dup2, concurrent streams, queue pressure, packet loss and reordering in the QEMU test setup. |

## Springs

Use `make springio-check` for the [Springtrap I/O matrix](springtrap/io.md#reproduce-the-tests).
The audit runs `springio` with 16 and 128 MiB. The suite checks ordinary
libc timers and transfers, including large pipe writes across descriptor
replacement. Concurrent ICMP clients share workers with pipe consumers.
The suite checks that a blocked probe releases its file on cancellation
or exit and that an independent gateway ping can finish on the same worker.
`nettests` checks cooperative TCP and UDP transfers. `ttytests` checks line
input and foreground restrictions. `slowdisk` verifies that another Spring
can run during an ordinary file read after an earlier request timed out.

Use `make preempt-check` to exercise [timer preemption](springtrap/preemption.md)
on 1–32 CPUs. The audit runs `preempttests` with 16 and 128 MiB.
Every worker must time-slice a pinned infinite loop and retire it on
cancellation. The single-worker cases also check I/O and timer progress.

Use `make scope-check` on 1–32 CPUs for [structured concurrency](springtrap/scopes.md#coordination-and-tests).
The audit includes `scopetests` at 16 and 128 MiB. The slow disk case
checks that a cancelled read cannot modify a reused buffer.

Run `make mn-check` on [all 32 CPU configurations](springtrap/springs.md#reproduce-the-load-tests).
Each guest checks actual APIC IDs and steals a suspended stack while its
original worker is blocked. [Channel tests](springtrap/channels.md#validation)
check FIFO order, exactly-once delivery, close and timeout races, and
recovery when all Springs are parked. The audit includes `mntests` at 16 and 128 MiB.
The smaller guest forces partial pool startup and checks rollback.

The audit runs [the single-worker scheduler tests](springtrap/springs.md#reproduce-the-load-tests)
at 16 and 128 MiB. Use `make spring-check` to include the 1 GiB guest with
100,000 runnable Springs, one million explicit yields and a second wave
of timers. Guest CPU counts vary while the runtime uses one worker.

## Native threads

The audit runs [Springtrap stage 1](springtrap/README.md) with 16 and
128 MiB at the selected CPU count. The 16 MiB guest must recover from
repeated thread creation failures under memory pressure. Run
`make thread-check` to exercise the separate CPU matrix. Each guest
verifies the logical CPU count against distinct APIC IDs observed from
Ring 3. These checks cover correctness and forward progress. Timing
comparisons require separate benchmarks.

## Mixed workload

Run `make stress64` for one 128 MiB guest. The full audit also runs it with
16 MiB and 5 GiB. Each boot starts a TCP and UDP test alongside the first
group of workers. In each of 32 rounds the parent forks four children, two
per filesystem. Each child times out on an empty pipe, then queues a write
and a read of the same file through separate descriptors. It closes both
descriptors and checks all three completions individually, in any order.
The file contains 96 KiB plus 19 bytes. The child compares every byte and
checks that the byte beyond EOF was untouched.

Workers alternate between freeing a ring with a pending read and leaving
it for exit cleanup. The parent checks CPU placement and its own
buffers for changes and verifies that no child remains. After four warm-up
rounds, allocated physical memory must stay within 64 KiB above the baseline
to allow for heap reuse. This bound catches sustained growth and can miss
smaller leaks. The host checks both filesystems on the disposable disk
after QEMU stops.

## Native syscall ABI results

The complete audit passed all 23 scenarios on Apple silicon with the
[local QEMU 11.0.2 TCG build](../tools/qemu/README.md). The release check
also verified that the launcher rejects an existing v2.0.0 disk. A separate
trace of the negative syscall test showed the Ring 3 software interrupt
followed by #GP at the same instruction with error code `0x402`.

## Delayed disk writes

With ten CPU workers on the host, the 128 MiB mixed workload reproduced
short writes on Ext2 and FAT32. A second run with eight workers traced
the failure to the ATA driver. It exhausted 200,000 status reads while
the device was still busy flushing its cache. One Ext2 write completed
with 63,488 of 98,323 bytes. The queue reported the length returned by
the filesystem.

Each ATA wait now has a five-second deadline measured by the guest PIT.
The driver yields between polling batches and keeps the command in flight.
Ext2 uses the VFS disk lock during metadata updates so timer interrupts
can run. The separate `diskfaults` suite checks actual write errors.

Run `make slowdisk` to reproduce the delay without saturating the host.
QEMU limits a disposable disk to eight writes per second. On each filesystem
the test extends a one-byte file, closes the descriptor and waits 30 ms.
A pipe read on the same ring must finish before the single full-length write
completion. The guest checks the data and EOF. After shutdown the host
checks both filesystems, compares both files and verifies the FAT32 free
cluster count when the original FSInfo count was known.

### Recovery after an ATA timeout

During a second boot the monitor limits writes to 64 bytes per second,
then applies the same limit to reads in a separate phase. It lifts each
limit only after the guest receives the corresponding error completion.
Both timeouts and all recovery checks run on the same ring in one VM.
The root disk overwrite uses identical bytes because a timed-out command can
still reach the disk.

A late read used to leave DRQ asserted with status `0x58`. The next
request waited for DRQ to clear and also timed out. The driver now tracks
the unfinished phase under the ATA lock. It discards the late sector
and flushes a completed write without resending the data.
If a write times out before data transfer starts and the drive later
requests those bytes, the driver resets the channel. This prevents a
subsequent request from supplying data to the expired command.

In each phase a pipe must make progress. Two queued reads and a FAT32
write must complete once each. A descriptor duplicated with `dup2` checks
that the failed operation preserved the file offset. The failed read
must leave its destination untouched. The test then refills the ring
with new writes and reads on both filesystems. The host checks for exactly
two ATA timeouts, verifies distinct file contents and runs both filesystem
checkers after shutdown.

### Repeated timeouts and persistent disk errors

Run `make diskoutage` to stall reads and then writes in the same guest.
The monitor sets the affected direction to one byte per second until the
guest drains both rings. A busy controller gets a five-second command
wait and one five-second recovery wait. While the device remains stuck,
later requests probe its status and fail promptly. The driver preserves
the pending transfer and resumes recovery when the device responds.
A write reported as failed may still reach disk. The test uses identical
bytes for that reason.

Each outage fills two 32-entry rings twice with reads and writes on
Ext2 and FAT32. All 128 requests must return exactly one error completion
with the correct tag, operation and descriptor. A child sleeps and writes
to a pipe on a separate ring during each wait. After each stall the guest
reads the original files on the same descriptors to verify recovery and
unchanged offsets.

A separate boot uses QEMU `blkdebug`. The first guest write fails and
switches on read errors at every sector for the rest of the boot. Writes
continue to fail. The guest submits 8,192 requests in 128 batches while
the timer, pipe and child processes still run. After the first two batches
the guest checks that memory use stays within 64 KiB above the baseline.
The tests also check that directory operations report failures. After each
boot the host compares both files with the original data and runs read-only
filesystem checks.

## Baseline before retiring the interrupt ABI

Test environment on 2026-12-20 (Moscow time) used QEMU 11.0.2 with TCG on
Apple silicon and x86_64-elf GCC 16.2.0. The installed QEMU binary listed
only TCG for x86-64.

| Check | Guest RAM in MiB | Result |
| --- | --- | --- |
| Locked and provisioned images | Host checks | 40 installed ELF64 programs checked per image |
| Console, smoke boot and TTY | 128 | Passed |
| Long mode and process tests | 16, 128, 5120 | Passed |
| General tests | 16, 128, 384 | 108, 108 and 109 passed respectively |
| File and network transfers | 128, 5120 | Passed |
| Disk faults and remount | 16, 128 | Locked and provisioned images respectively. Both filesystems and the shadow database are checked after each boot. |
| Network stress | 128 | Passed |
| Mixed workload | 16, 128, 5120 | Passed all 32 rounds per boot and both filesystem checks after each run |
| Account and disk worker identity | 128 | Passed, including line input cleanup and denied reads and writes |
| SIMD exception delivery in QEMU TCG | 128 | Masked operation passed. Both unmasked operations failed. |

The baseline QEMU audit passed **20 of 21 scenarios**. Only `xmtests` failed.
All three SIMD cases passed on Bochs 3.1 with the same build.
The image checks run before the guest scenarios and are counted separately.
The disk fault test covers both the first insertion into an empty shadow
database and replacement of an existing record. The original test assumed
root already had a password and stopped before the write on locked images.
The host now compares the complete database with its original bytes after
the failed write and again after remount.

Separate runs of the unpacked release passed file transfers and injected
disk faults at 16 and 384 MiB. General tests on the release passed at 32,
64 and 256 MiB. The launcher also passed two consecutive boots with login,
`fetch`, a shell pipeline and a file retained between boots. Six additional
network stress runs passed, two each at 16, 128 and 384 MiB, with packet
loss and reordering in both protocols.

## SIMD exception delivery across emulators

A separate run used the same kernel, test boot sector, initial Ext2 image
and 128 MiB of RAM on both backends. The original Ring 3 test runs each `divss` in
a child and checks the parent's MXCSR and XMM7 after each wait.

| Backend | Masked 1/0 | Unmasked 1/0 | Unmasked 0/0 |
| --- | --- | --- | --- |
| Bochs 3.1, corei7_haswell_4770 | Passed | SIGFPE, status 136 | SIGFPE, status 136 |
| QEMU 11.0.2 TCG, qemu64 | Passed | Returned with ZE set | Returned with IE set |

In a Bochs debugger run with the v2.0.0 interrupt ABI, a breakpoint at the kernel's `vector_19`
stub fired twice. Both saved instruction pointers matched the user-mode
`divss` with CS `0x2b`. MXCSR was `0x1d84` and `0x1f01` respectively.
Both backends reported CR4 `0x620`, including OSXMMEXCPT. QEMU's interrupt
trace recorded system calls and zero vector 19 entries. The children
continued past the faulting operation and exited with diagnostic status 2.
This isolates the observed failure to exception delivery in the tested TCG
configuration. Physical x86-64 hardware and KVM remain untested.

The current test covers seven cases. It checks masked and unmasked
division by zero and invalid operations, an exact division with a sticky
flag, a second division by zero with that flag already set, and packed
division with a fault in the last lane. Four children must receive SIGFPE.
The parent checks MXCSR and XMM7 after each wait. The kernel handles
vector 19 directly and never infers an exception from sticky flags.

To repeat the check, put the x86-64 build tools and Bochs 3.1 with the
`nogui` plugin on PATH. Set `BXSHARE` to the directory containing
`BIOS-bochs-latest` and `VGABIOS-lgpl-latest.bin`. On Apple silicon with
Homebrew, run the following from the repository root.

```sh
export PATH="/opt/homebrew/opt/e2fsprogs/bin:/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$PATH"
export BXSHARE="$(brew --prefix bochs)/share/bochs"
python3 tools/xm-backends.py
# After building the optional backend with make qemu-xm
ENTIRE_QEMU="$PWD/build-qemu-xm/bin/qemu-system-x86_64" python3 tools/xm-backends.py --compare
```

By default the script tests Bochs alone. With `--compare` it builds
once in a private temporary directory and runs both emulators. It requires
both guests to pass and QEMU's interrupt trace to contain four #XM entries
and zero entries for vector 0x80. Bochs 3.1 and the [patched QEMU build](../tools/qemu/README.md)
passed all seven cases. Stock QEMU 11.0.2 TCG still fails the four unmasked
cases. The audit reports those as failures.

The long mode suite separately verifies all IDT gate privileges and attempts
`int 0x80` from a child. The parent must receive status 139 and continue using
native system calls.

## Remaining hardening work

1. Repeat the SIMD checks on physical x86-64 or with hardware virtualization.
2. The x86-64 build uses fixed-address static programs and disables the
   compiler stack protector. Page guards and non-executable mappings cover
   different properties. Plan stack canaries and a position-independent
   loader separately and validate both in the guest.

## Limits

This is a regression and defensive configuration review. It does not certify
isolation against arbitrary hostile programs or disk images. The checks support 1–32
virtual CPUs, a trusted boot path, emulated devices and local test peers.
Real hardware, systems above 32 CPUs, physical power loss and external networks
remain outside this matrix. FAT32 is tested for data integrity and recovery.
Unix ownership applies to both Ext4 and Ext2.
