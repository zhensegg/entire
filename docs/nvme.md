# NVMe storage on x86-64

## Boot and selection

Run `make DISK=nvme run` or `DISK=nvme ./build_macos.sh run` on macOS.
QEMU loads the kernel directly and exposes the usual raw disk image as an
NVMe namespace. The kernel mounts the [Ext4](ext4.md) or legacy Ext2 root from that namespace.
Use `make run` for the ATA PIO reference path. Both commands use the same
image in the selected build directory. Use separate build directories for
independent writable installations.

The kernel accepts one `disk=ata` or `disk=nvme` argument. Omitting it selects
ATA. An unknown or duplicate selector stops boot. If the requested NVMe
device cannot be initialized, the kernel stops before touching the ATA
disk. Check COM1 for `entire: block=nvme` or `entire: block=ata`.

## Driver design

The [PCI code](../src/drivers/nvme/probe.c) looks for the first NVMe
controller on bus 0 with a firmware-assigned memory BAR. The
[driver](../src/drivers/nvme/nvme.c) measures the BAR with decoding off,
maps registers and doorbells as supervisor-only uncached memory, disables
the previous controller configuration and sets up the admin queue.
Identify selects the first active namespace. The current block layer
requires 512-byte logical sectors without metadata or protection information.
The controller must support 4 KiB memory pages and the NVM command set.

One polled I/O queue pair serves the synchronous [block interface](../src/drivers/block/block.h).
The existing disk worker runs queued file operations in the background.
One command can be outstanding at a time. This matches the current VFS disk
lock. There is no interrupt-driven completion path or per-CPU queue.

The controller owns four queue pages and one transfer page for the lifetime
of the boot. Each command covers at most eight sectors using a single aligned
PRP. Larger requests advance a 64-bit LBA and reuse that page. Only the
driver sees the caller's buffer. For controllers with a volatile write
cache, a successful write requires a successful Flush. A failed operation
may already have changed the disk.

## Fault handling

The driver checks the completion phase, queue ID, command ID, submission
head and status before returning data. The first timeout fails the request
after five seconds. The next caller can wait up to five more seconds for
the outstanding command. Further calls check for completion once and fail
immediately while it is outstanding. The driver discards late read data
and flushes a successful late write when required. It never resubmits an
expired write. A fatal controller state or a mismatched completion stops
the controller and disables bus mastering. A permanently stalled or
offline controller requires a reboot if it cannot complete the command.

## Reproduce the checks

Use the [build dependencies](../README.md#boot-in-qemu), a host C compiler,
mtools, dosfstools, `qemu-img` and `qemu-io`. The following commands keep the
test image separate from a normal installation.

```sh
make BUILD_DIR=build/storage LOCK_ROOT=1 storage-check
make BUILD_DIR=build/storage LOCK_ROOT=1 DISK=nvme slowdisk diskoutage
make BUILD_DIR=build/storage LOCK_ROOT=1 DISK=ata slowdisk diskoutage
make DISK=nvme audit64
```

| Check | Coverage |
| --- | --- |
| `storage-check` | Host block tests, NVMe discovery and raw I/O, then the same `smoketest`, `filetests` and `diskfaults` on ATA and NVMe. The default fault runs verify Ext4 replay and check Ext2 and FAT32 on a separate control disk. |
| `nvmeprobe` | Missing controller, invalid selectors, absent namespace, unsupported 4 KiB sector format with ATA also present and PCI discovery on plain and fault-injecting backends. |
| `nvmeraw` | A separate test kernel uses disposable disks. NSID 7, two-entry queues, an unaligned buffer, 17 sectors crossing 2 TiB, end-of-namespace checks and an injected Flush failure. The host checks both images independently. |
| `slowdisk` | Delayed transfers and late read and write completions while other queued work progresses. |
| `diskoutage` | Repeated timeouts, recovery on the original descriptors, 8192 requests under persistent I/O errors, memory use and file integrity. |
| `audit64` | Fresh builds and the wider system regression suite including interactive login, low and high memory, processes, networking and mixed workloads. See the [QEMU SIMD notes](../tools/qemu/README.md) for the emulator used by the exception tests. |

These tests target QEMU. Injected command errors and remounts do not
establish crash consistency under arbitrary power loss.
