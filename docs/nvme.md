# NVMe bring-up on x86-64

ATA PIO remains the boot disk. Ext2 and FAT32 use the same
[block interface](../src/drivers/block/block.h). The kernel can locate an
NVMe controller on PCI bus 0. It does not issue NVMe commands yet.

## Reproduce the baseline

Use the [build dependencies](../README.md#boot-in-qemu) plus a host C compiler,
mtools and dosfstools. Run from the repository root with a separate build
directory and a locked root account.

```sh
make BUILD_DIR=build/nvme LOCK_ROOT=1 storage-check
```

On macOS, `BUILD_DIR=build/nvme LOCK_ROOT=1 ./build_macos.sh storage-check`
also sets the Homebrew tool paths.

| Target | Expected result |
| --- | --- |
| `blocktests` | A mock device receives 64-bit sector addresses. Invalid ranges fail before dispatch. A failed write reaches the caller without a retry. |
| `nvmeprobe` | An ATA-only guest reports `NVME_PCI_MISSING`. NVMe-only guests report `NVME_PCI_OK` with both a plain image and a QEMU `blkdebug` backend. |
| `smoketest`, `filetests` | The guest reports `entire: block=ata`, boots from Ext2 and checks queued file transfers on Ext2 and FAT32. |
| `diskfaults` | Inject write failures on ATA, check the image, reboot from that same image without fault injection, verify files and run filesystem checks again. |

The PCI probe checks the class code and an assigned, page-aligned memory
BAR before exiting. It stops before mounting a filesystem, so the NVMe
`blkdebug` run only checks the QEMU configuration. The additional
`slowdisk` and `diskoutage` tests use ATA-specific monitor commands.

## Driver contract and next steps

Bind one device before mounting. The current filesystems require 512-byte
logical sectors. The exclusive sector limit for ATA is the LBA28 address
ceiling. For NVMe, use the capacity reported by the selected namespace.

1. Map BAR0, set up the admin queues and issue Identify with bounded waits.
   Reject unsupported namespaces before binding the disk.
2. Start with one polled I/O queue and driver-owned DMA buffers. Check
   reads against known image bytes before enabling writes. Quiesce DMA
   after a timeout before reusing or freeing queue and data pages.
3. Return success only after the full transfer and any required flush.
   A failed write may have modified the disk. Never retain caller buffers
   after returning.
4. Require the selected driver in the serial log. Run the same boot,
   file, fault and remount tests on each transport with fresh copies of
   the same image. Keep ATA available as the reference until both pass.
