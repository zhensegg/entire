# Ext4 in Entire

Entire can boot from a journaled Ext4 root disk on either ATA PIO or NVMe.
The same kernel also boots the default Ext2 image. The build keeps the
Ext4 image and its generated root password in `build-x86_64/ext4/`.
Use the image produced by this build for development. Keep backups before
rebuilding or experimenting with disk faults.

```sh
make FS=ext4 DISK=nvme CPUS=4 run
make FS=ext4 DISK=nvme CPUS=4 alltests filetests stress64 identitytests
make DISK=nvme CPUS=4 ext4-check
make DISK=ata CPUS=2 ext4-check
```

On macOS, use `FS=ext4 DISK=nvme CPUS=4 ./build_macos.sh run` and
`DISK=nvme CPUS=4 ./build_macos.sh ext4-check`. The recovery suite uses a
locked template and disposable copies. The identity suite needs a normal,
provisioned image. Release packaging and the original Ext2 fault tests
continue to use Ext2.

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

* The driver supports one root volume, 4 KiB blocks, 128 or 256 byte
  inodes, 32-bit block addresses and up to 128 classic block groups.
  The internal journal occupies a single extent in inode 8.
* Regular files and linear directories use up to four inline extents or
  four leaf blocks with 340 entries each. Sparse file reads return zeroes.
  The file size limit is 2 GiB minus one byte. Ownership uses 16-bit IDs.
* The driver rejects unsupported feature flags at mount. Common default
  Linux formats enable features outside this profile, including `64bit`,
  `metadata_csum`, `flex_bg` and indexed directories. External journals,
  unwritten extents, deeper trees, extended attributes, symbolic links,
  hard-link creation and Linux orphan processing are outside the profile.
  Unsupported inode layouts fail on access. Use trusted images.
* As elsewhere in Entire, disk descriptors resolve paths on I/O. Unlink
  does not preserve a private open inode. The VFS has no rename or fsync
  API. Directory listings use the existing placeholder timestamp.

## Durability contract

[The driver](../src/fs/ext4/ext4.c) serializes mutations under the VFS
disk lock, including operations issued by the uring worker. It stages up
to 64 distinct blocks in physical pages. Reads within a transaction see
the staged versions. Allocation failure, insufficient space or a read
error during preparation discards all edits before publishing anything.

[The journal](../src/fs/ext4/jbd2.c) uses full data journaling. Each
transaction contains both user data and the associated changes to inodes,
directory entries, extent leaves, allocation bitmaps and free counts.
JBD2 headers are big-endian. The driver uses checksum v3 tags, CRC32C
and escaping for payloads beginning with the JBD2 magic value.

1. Mark recovery required in the Ext4 superblock. Clear the future commit
   block and the following block before exposing a new log position.
2. Persist the payloads and descriptor, then publish the journal start
   and sequence. A zero commit block still means the old state wins.
3. Persist the commit record. **From this point the new state wins**,
   even if the caller has yet to receive a successful return.
4. Copy the staged blocks to their home addresses. Retire the log, advance
   its sequence and clear the recovery flag only after those writes persist.

A successful operation has completed its checkpoint. The driver permits
one outstanding transaction and reuses the start of the journal after
each checkpoint. This removes the need for revocations between transactions
and costs extra synchronous writes. Recovery accepts this single-descriptor
layout. It checks all committed payloads before applying any, then repeats
the checkpoint. An ambiguous I/O failure during publication takes the
volume offline until reboot. A bad committed checksum stops the mount.

The guarantee assumes ordered durable writes with working flushes and
atomic 512-byte sector updates. The tests cover interruptions between
completed writes and reported I/O errors. They cannot establish hardware
behavior during a torn sector write or a lost cache flush.

| Operation | Atomic unit |
| --- | --- |
| Create, mkdir, unlink, remove empty directory, chmod, chown | One transaction per operation |
| Conditional root-only file replacement | One transaction for old and new sizes up to 64 KiB |
| Ordinary write | Batches of at most 64 KiB. Earlier batches can survive a later error. |
| Large uring write | The worker issues 32 KiB chunks. A recovered file can contain a committed prefix. |

## Recovery verification

The [test kernel](../tests/ext4.c) wraps block writes at link time.
Production kernels contain no fault switches. The [host runner](../tools/ext4-recovery.py)
boots fresh QEMU instances on writable copies, stops after each durable
write and interrupts recovery itself. It checks the original and extended
file contents around commit, a neighboring file, directory creation and
removal, sparse extent growth, rollback with one block free, and rejection
of corrupted journal blocks. It also uses QEMU blkdebug to fail actual
device writes during journal preparation and checkpoint.

After recovery, `e2fsck -fn` must succeed and `debugfs` must return the
expected bytes. Separate copies taken immediately before and after commit go to
`e2fsck -fy` for independent replay. The runner requires the journal recovery
message, exit status zero and matching data. Any additional filesystem
repair fails the test.
