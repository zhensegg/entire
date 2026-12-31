# Persistent system and service logs

Entire starts a background writer after mounting the root filesystem.
Normal boots record the kernel version, CPU count, network state, login
session boundaries and selected disk errors. The [service manager](server.md)
adds lifecycle events to both the system log and the affected service's log.
Service output goes to its own log and to COM1. Treat both as sensitive.
The logger does not capture keyboard input or shell commands.

## Read the logs

Run `make BUILD_DIR=build/managed DISK=nvme CPUS=4 services` and log in
as root. With the default manifest, try these commands in the guest.

```sh
svc restart health
svc status health
logs sync
logs
logs service health
logs service network
logs status
```

The manager accepts commands asynchronously. Wait for the desired service
state before calling `logs sync`. Running `logs` or `logs system` prints
the retained system records in generation order. `logs service NAME`
can also read a previous service's files after its configuration is removed.
Readers check each segment independently and report missing or damaged files.
A read during rotation can span two generations of the retention window.

Use the same guest disk on the next boot. `make services` persists **all**
guest changes. Rebuilding the image replaces it. The single-service
`make server` demo discards its snapshot when QEMU exits.

## Interpreting records

```text
boot=2026-12-8T13:42:19Z +510ms pid=7 manager health ready uid 65534
boot=2026-12-8T13:42:19Z +520ms pid=7 stderr retrying
```

The boot field records the hardware clock in UTC at logger startup.
The offset is monotonic time since boot in milliseconds. Use the offset
for intervals within a boot. PID 0 denotes a system event without a
specific user process.

The original stdout and stderr handles retain their stream identity across
`dup2`, `fork` and queued uring writes. Redirecting output to a different
file bypasses capture. Long writes are split into records of at most 192
input bytes. A record can be shorter when a device accepts a partial write.
One trailing newline is removed. Embedded control bytes, backslashes and
non-ASCII bytes are escaped as `\xHH` on disk. COM1 still receives raw output.

## Retention and failure handling

Each stream has four files of up to 16 KiB each under `/var/log` (0700).
Root owns the files (0600). System files are named `system.0.log` through
`system.3.log`. Service files use `svc-NAME.0.log` through `svc-NAME.3.log`.
Rotation bounds each name to 64 KiB of file contents. Retired service names
retain their files until an administrator removes them.

Each segment starts with a version, 64-bit generation and CRC32C over the
header prefix, generation and body. On first write the kernel scans the
four slots and resumes from the newest valid generation. A batch that
doesn't fit moves to the next slot, replacing the oldest generation.
On Ext4, a single filesystem transaction replaces one file. After a lost
acknowledgement, the writer checks the intended generation, byte count,
checksum and trailing batch before retrying. Ext2 lacks Ext4's crash
recovery guarantees.

The kernel queues up to 256 records per source, including writes in flight.
A round-robin writer wakes at 32 records or after 50 ms, fills at most one
segment per turn and retries failed storage operations
after one second. A full queue drops new records for that source. The writer
adds a loss count when space returns. A sudden reset can lose queued records.

`logs sync` waits up to ten seconds for records accepted before the call.
A failed flush returns an error and leaves queued records eligible for retry.
Check `logs status` for current-boot counters. `written` includes records
already rotated out, `queued` includes in-flight records, and `dropped`
counts records rejected before persistence. `errors` counts allocation or
storage failures. `damaged` records bad segments seen on the first scan.
The generation stays zero until the first successful commit of this boot.

## Reproduce the tests

```sh
make LOCK_ROOT=1 DISK=nvme CPUS=4 logtests
make LOCK_ROOT=1 DISK=nvme logs-check
make LOCK_ROOT=1 DISK=ata FS=ext2 CPUS=4 logtests
```

The matrix runs two services on every CPU count from 1 to 32. One service
writes three bursts of 160 records with a flush and restart between bursts.
The other starts a thread per CPU and exercises inherited and queued writes.
The host checks ordering across PIDs, permissions, stream separation and
checksums, reboots each private disk copy and runs read-only e2fsck.
Additional cases use the first CPU count to exercise overflow during an
unpaced 480-write burst, a refused write, a lost acknowledgement,
a deliberately damaged record and, with Ext4, QEMU exits immediately before
and after writing the JBD2 commit sector during rotation. Fault hooks are
linked only into the test kernel.
