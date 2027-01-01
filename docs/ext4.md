# Ext4 in Entire

Entire boots a journaled Ext4 root disk by default on ATA PIO and NVMe.
The same kernel can boot an existing Ext2 image. The build keeps the
Ext4 image and its generated root password in `build-x86_64/ext4/`.
Use the image produced by this build for development. Keep backups before
rebuilding or experimenting with disk faults.

```sh
make DISK=nvme CPUS=4 run
make DISK=nvme CPUS=4 alltests filetests stress64 identitytests
make DISK=nvme CPUS=4 ext4-check
make DISK=ata CPUS=2 ext4-check
```

On macOS, use `DISK=nvme CPUS=4 ./build_macos.sh run` and
`DISK=nvme CPUS=4 ./build_macos.sh ext4-check`. The recovery suite uses a
locked template and disposable copies. The identity suite needs a normal,
provisioned image. Release packaging always builds a fresh locked Ext4
template. `make FS=ext2 run` keeps the legacy development workflow available.
The default `diskfaults` target runs Ext4 recovery first, then the original
Ext2 and FAT32 failure tests on an isolated control image.

## On-disk profile

The format follows the Linux documentation for
[extent trees](https://docs.kernel.org/filesystems/ext4/ifork.html) and
[JBD2](https://docs.kernel.org/filesystems/ext4/journal.html).
The Makefile builds a 64 MiB image with e2fsprogs using these options.

```sh
mke2fs -t ext4 -b 4096 -I 256 \
  -O none,extent,filetype,has_journal,sparse_super,large_file \
  -E lazy_itable_init=0 IMAGE
```

* The driver supports one root volume, 1, 2 or 4 KiB blocks, 128 or 256 byte
  inodes, 32-bit block addresses and a single descriptor table block
  (32, 64 or 128 groups respectively).
  The internal journal occupies a single extent in inode 8.
* Regular files and linear directories start with four inline extents.
  The tree grows to depth four. Lookup walks a single path. Insertion
  splits full leaves and propagates index splits to the inode root.
  Deletion walks the tree in postorder. Sparse file reads return zeroes.
  The file size limit is 2 GiB minus one byte. Ownership uses 16-bit IDs.
* The driver rejects unsupported feature flags at mount. Common default
  Linux formats enable features outside this profile, including `64bit`,
  `metadata_csum`, `flex_bg` and indexed directories. External journals,
  unwritten extents, extended attributes, symbolic links
  and hard-link creation are outside the profile. The driver supports the
  legacy orphan list for its own unlinked regular files.
  Unsupported inode layouts fail on access. Use trusted images.
* Each open Ext4 regular file is bound to an inode. Replacement by rename
  and unlink leave open descriptions usable until their last reference is
  closed. This includes inherited descriptors and in-flight uring I/O.
  Directory listings use the existing placeholder timestamp.

## Namespace and positional I/O

`rename(old, new)` moves a file or directory within one Ext4 mount in one
journal transaction. It can replace a regular file or an empty directory
of the same kind. The transaction covers both directory entries, parent
link counts, a moved directory's `..` entry, and any displaced inode.
Directory moves into their own subtree are rejected. Entire keeps current
working directories as paths and rejects moves or removals of directories
in use as a current working directory or its ancestor. Use `mv SOURCE
DESTINATION` in the shell to invoke rename directly.

Unlink or replacement of a still-open regular file drops the last
directory reference and links its inode into the on-disk orphan list in
the same transaction. The final close queues reclamation in the disk
worker. Mount replays a pending transaction, then reclaims leftover
orphans. Both transactions can be interrupted and replayed.

`pread` and `pwrite` use a byte offset without updating the position shared
by `read`, `write`, `dup2` and `fork`. They work on regular disk files in
Ext4, Ext2 and FAT32, with a file size limit of 2 GiB minus one byte. These calls
are synchronous. Atomic rename and open-after-unlink semantics are
available on Ext4. Ext2 and FAT32 retain path-based descriptors.

`fsync(fd)` is a synchronous barrier on a regular disk file. Disk writes
already include a hardware persistence barrier, and Ext4 also waits for
the journal checkpoint. `fsync` reports an outstanding write failure on
the open description and refuses an offline Ext4 mount. Collect pending
uring write completions before syncing. Directory operations on Ext4
are durable when the operation succeeds.

## Durability contract

[The driver](../src/fs/ext4/ext4.c) serializes mutations under the VFS
disk lock, including operations issued by the uring worker. It stages up
to 256 distinct blocks in physical pages. Reads within a transaction see
the staged versions. Allocation failure, insufficient space or a read
error during preparation discards all edits before publishing anything.

[The journal](../src/fs/ext4/jbd2.c) uses full data journaling. Each
transaction contains both user data and the associated changes to inodes,
directory entries, extent leaves, allocation bitmaps and free counts.
JBD2 headers are big-endian. The driver uses checksum v3 tags, CRC32C
and escaping for payloads beginning with the JBD2 magic value.

1. Mark recovery required in the Ext4 superblock. Clear the future commit
   block and the following block before exposing a new log position.
2. Persist the payloads and descriptors, then publish the journal start
   and sequence. A zero commit block still means the old state wins.
3. Persist the commit record. **From this point the new state wins**,
   even if the caller has yet to receive a successful return.
4. Copy the staged blocks to their home addresses. Retire the log, advance
   its sequence and clear the recovery flag only after those writes persist.

A successful operation has completed its checkpoint. The driver permits
one outstanding transaction and reuses the start of the journal after
each checkpoint. This removes the need for revocations between transactions
and costs extra synchronous writes. The driver groups journal payloads
into transfers of up to 32 KiB. Multiple descriptors can share one commit.
Before replay writes anything, the driver checks the committed payloads
and validates the resulting superblock, group layout, reserved bitmap bits,
free counts, journal location and root mapping. An inconsistent volume
fails to mount. These checks do not replace a full filesystem check.

A timeout while setting the initial recovery flag occurs before any log
or home writes. The next access waits for device recovery and reconciles
that flag. A later ambiguous publication error leaves the disk offline
until reboot to preserve evidence for replay.

The guarantee assumes ordered durable writes with working flushes and
atomic 512-byte sector updates. The tests cover interruptions between
completed writes, partial multi-sector transfers and reported I/O errors. They cannot establish hardware
behavior during a torn sector write or a lost cache flush.

| Operation | Atomic unit |
| --- | --- |
| Create, mkdir, unlink, rename, remove empty directory, chmod, chown | One transaction per operation |
| Conditional root-only file replacement | One transaction for old and new sizes up to 64 KiB |
| Ordinary write | Up to 224 data blocks per batch (896 KiB at 4 KiB). The remaining 32 slots cover metadata and alignment. Earlier batches can survive a later error. |
| Large uring write | The worker issues 32 KiB chunks. A recovered file can contain a committed prefix. |

## Recovery verification

The [test kernel](../tests/ext4.c) wraps block writes at link time.
Production kernels contain no fault switches. The [host runner](../tools/ext4-recovery.py)
boots fresh QEMU instances on writable copies, stops after each durable
write and interrupts recovery itself. It checks the original and extended
file contents around commit, a neighboring file, directory creation and
removal, sparse extent growth, rollback with one block free, and rejection
of corrupted journal blocks and allocation bitmaps. Additional cases
verify a full batch on all three block sizes, independent replay of
multi-descriptor transactions and a fragmented file with over 1,360
extents across an index split. It also uses QEMU blkdebug to fail actual
device writes during journal preparation and checkpoint.

After recovery, `e2fsck -fn` must succeed and `debugfs` must return the
expected bytes. Separate copies taken immediately before and after commit go to
`e2fsck -fy` for independent replay. The runner requires the journal recovery
message, exit status zero and matching data. Any additional filesystem
repair fails the test.
