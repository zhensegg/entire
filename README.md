<p align="center">
  <img src="assets/logo.png" alt="Zhensegg Entire logo" width="640">
</p>

<h1 align="center">Zhensegg Entire</h1>

<p align="center">
  A 32-bit x86 operating system built around its own kernel, drivers, and user space.
</p>

Entire boots in QEMU, mounts an Ext2 root filesystem, and runs ELF programs in user mode. Files, pipes, and sockets share a common descriptor interface. Its asynchronous I/O queue can write a multi-megabyte file with a single request while the kernel reuses a 32 KiB transfer buffer. The same queue can receive TCP or UDP data, with a timed wait that leaves pending requests available for later completion.

## Inside Entire

| Subsystem | What it does |
| --- | --- |
| **Kernel and user space** | Multiboot entry, x86 paging, user-mode ELF execution, preemptive scheduling, and an `int 0x80` syscall interface. The shell supports pipelines and background jobs. |
| **Storage** | Ext2 and FAT32 support reads and writes over ATA PIO. Ext2 supports doubly indirect data blocks. Its Unix-style access model includes user and group IDs, permission bits, and umask. |
| **Asynchronous I/O** | Process-owned `uring` queues execute requests in the background. A request retains its open file after the original descriptor is closed or reused. A dedicated disk worker streams large requests in chunks and returns one completion. |
| **Networking** | An Intel e1000 driver and an IPv4 stack with ARP, ICMP, UDP, and TCP. User programs access sockets through `/net`. Socket lifetime follows the open-file references held by descriptors and pending I/O. |

## Boot in QEMU

Download the QEMU package from [GitHub Releases](https://github.com/zhensegg/entire/releases)
and follow its [quick-start guide](docs/qemu-release.md) to start without a cross-compiler.

### Build from source

The macOS build uses Homebrew and Python 3.

```sh
brew install i686-elf-gcc i686-elf-binutils e2fsprogs e2tools mtools python qemu
./build_macos.sh all
./build_macos.sh run
```

The build produces `build/kernel.bin` and `build/entire.img`. At the QEMU login prompt,
use `root` and the initial password in `build/root-password.txt`. The build generates
a new initial password each time it creates an image. Keep the password file private.

Use `useradd <name>` to create an account and `passwd` to change your password.
`exit` ends the console session and returns to the login prompt.
New images store password verifiers in root-only `/etc/shadow`. Back up legacy disk
images before rebuilding, create accounts in the new image, and copy user data across.
Rebuilding over an existing image replaces its contents.

### x86-64 port

The x86-64 kernel boots through Multiboot, enters long mode and builds four-level
page tables from the firmware memory map. A 100 Hz PIT drives round-robin
scheduling of kernel tasks and Ring 3 processes. Each task has a guarded kernel
stack and its own x87 and SSE state. The build embeds two static ELF64 programs
in the kernel image. A normal boot runs `/bin/hello.elf` and prints its output
on COM1. Use the default `ARCH=i386` for the disk-backed shell, network and
asynchronous I/O.

```sh
brew install x86_64-elf-gcc x86_64-elf-binutils qemu
ARCH=x86_64 ./build_macos.sh check
```

The check runs QEMU with 128 MiB, 16 MiB and 5 GiB of RAM. Each run tests
page protection and copy-on-write through real page faults. It also checks
timed wakeups and preemption using two CPU-bound tasks in separate address
spaces. Each task verifies its x87 and XMM registers after switching. The
Ring 3 test forks a child, runs `hello.elf` through `exec`, and checks wait
statuses for normal exits, signals and CPU exceptions.
The small guest exercises allocation failures during cloning and copy-on-write. The large guest
must allocate and access physical memory above 4 GiB. For a single 128 MiB
run, use `make ARCH=x86_64 smoketest`.

On Linux, use `make ARCH=x86_64 check` with the `x86_64-linux-gnu-`
toolchain. Set `CROSS_COMPILE` to select a different toolchain prefix.
QEMU loads `build-x86_64/kernel.bin`. The matching `kernel.elf` contains debug
symbols. Run `make ARCH=x86_64 run` to see the greeting in the terminal.

## Verify the system

The headless QEMU tests use disk snapshots and report failures through their exit status.

| Command | What it verifies |
| --- | --- |
| `./build_macos.sh test` | Kernel boot and a read from the Ext2 boot image. |
| `./build_macos.sh identitytests` | Console authentication, account creation, password changes, and protection of the password database. |
| `./build_macos.sh alltests` | Process lifecycle, file I/O, permissions, pipes, and queue ownership and cleanup. |
| `./build_macos.sh filetests` | A **3 MiB + 19 byte** round trip on both Ext2 and FAT32, with one queued write and one queued read per filesystem. The test compares every byte, checks EOF and a one-byte overwrite, and exercises a pipe timeout while disk I/O is queued. |
| `./build_macos.sh diskfaults` | Injected write errors on Ext2 and FAT32, followed by a fresh QEMU boot from the same disk. Checks partial writes, failed file extension, neighboring files, and filesystem consistency. |
| `./build_macos.sh nettests` | An ICMP gateway reply, 300 open TCP sockets, TCP and UDP exchanges through `uring`, and host-side timing of a 200 ms wait. |
| `./build_macos.sh netstress` | A 128 KiB TCP echo with packet loss and reordering, 32 simultaneous TCP streams with byte-for-byte checks, queued writes followed by close, and 256 UDP datagrams. |

The network tests use TCP and UDP port `15555` on host loopback. The disk tests build a temporary FAT32 partition with `mformat`. The fault test checks the image after the fault and again after reboot using read-only `e2fsck` and `fsck.fat` from dosfstools.

## Read the code

- [Boot and kernel architecture](docs/kernel.md)
- [Memory map](docs/memory_map.md)
- [System call ABI](docs/syscalls.md)
- [I/O queues and the disk worker](src/kernel/uring.c)
- [Ext2](src/fs/ext2/ext2.c) and [FAT32](src/fs/fat32/fat32.c)
- [Network stack](src/kernel/net) and [e1000 driver](src/drivers/net/e1000.c)

<sub>Zhensegg Entire is an experimental systems engineering project. QEMU is its primary development and verification target.</sub>

[License](LICENSE)
