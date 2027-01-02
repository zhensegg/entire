<p align="center">
  <img src="assets/logo.png" alt="Zhensegg Entire logo" width="640">
</p>

<h1 align="center">Zhensegg Entire</h1>

<p align="center">
  An x86-64 operating system built around its own kernel, drivers, and user space.
</p>

Entire boots in QEMU, mounts a [journaled Ext4](docs/ext4.md) root filesystem by default, and runs ELF64 programs in user mode. Files, pipes, and sockets share a common descriptor interface. Its asynchronous I/O queue can write a multi-megabyte file with a single request while the kernel reuses a 32 KiB transfer buffer. The same queue can receive TCP or UDP data, with a timed wait that leaves pending requests available for later completion.

## Inside Entire

| Subsystem | What it does |
| --- | --- |
| **Kernel and user space** | Multiboot entry into long mode, four-level paging, user-mode ELF64 execution, preemptive scheduling on up to 32 logical CPUs, and native `syscall`/`sysretq`. The shell supports pipelines and background jobs. |
| **Storage** | Ext2, Ext4 and FAT32 support reads and writes over [NVMe](docs/nvme.md) and ATA PIO. Ext4 journals data and metadata together, checks CRC32C and replays committed changes on boot. |
| **Springtrap** | A [preemptive M:N scheduler](docs/springtrap/preemption.md) runs lightweight Springs on up to 32 workers. [FIFO channels](docs/springtrap/channels.md) support direct handoffs, bounded queues and `select`. [Scopes](docs/springtrap/scopes.md) coordinate cancellation and wait for every child to finish. |
| **Asynchronous I/O** | Thread-owned `uring` queues execute requests in the background. [Springtrap](docs/springtrap/io.md) routes ordinary `read()` and `write()` calls through these queues and suspends only the calling Spring. A request retains its open file after the original descriptor is closed or reused. A dedicated disk worker streams large requests in chunks and returns one completion. |
| **Server mode** | [Manage services](docs/server.md) with dependency ordering, readiness checks, restart policies, separate identities, [rotating logs](docs/logging.md) and [resource quotas](docs/server.md#resource-quotas). Springtrap accepts TCP connections through uring and applies deadlines to request scopes. |
| **Networking** | An Intel e1000 driver and an IPv4 stack with ARP, ICMP, UDP, and TCP. A [stateful IPv4 firewall](docs/firewall.md) filters both directions before delivery. User programs access sockets through `/net`. [DHCPv4 and DNS](docs/network.md) provide dynamic configuration and hostname lookup. Socket lifetime follows the open-file references held by descriptors and pending I/O. |

## Boot in QEMU

Entire requires an x86-64 CPU with NX and SYSCALL/SYSRET support.
For a prebuilt package, follow the guide bundled with your
[release](https://github.com/zhensegg/entire/releases).

**ABI change after v2.0.0.** Rebuild the kernel and user programs together.
Keep the v2.0.0 VM with its original kernel. Binaries that issue `int 0x80`
now terminate with SIGSEGV.

### Build from source

On macOS with Homebrew, run

```sh
brew install openssl@3 x86_64-elf-gcc x86_64-elf-binutils e2fsprogs e2tools mtools python qemu
./build_macos.sh all
./build_macos.sh run
```

On Linux, use `make` and `make run` with the `x86_64-linux-gnu-` toolchain,
Python 3, QEMU, e2fsprogs and e2tools on PATH. Set `CROSS_COMPILE` to select
another toolchain prefix.

ATA PIO is the default. To mount the same image over NVMe, use
`make DISK=nvme run` or `DISK=nvme ./build_macos.sh run`. The same selector
works with the QEMU test targets and `audit64`.

Use `make CPUS=32 DISK=nvme run` or `CPUS=32 DISK=nvme ./build_macos.sh run`
for [SMP scheduling](docs/smp.md) on QEMU PC. The default is one CPU.

The build places `kernel.bin` and `kernel.elf` in `build-x86_64/`.
The default [Ext4](docs/ext4.md) disk is `build-x86_64/ext4/entire.img`.
Log in as `root` with the password in `build-x86_64/ext4/root-password.txt`.
Keep it private. Rebuilding the selected image replaces its contents and
generates a new password. Back up your VM before rebuilding.

`make FS=ext2 run` selects the optional Ext2 build. The default Ext4 build
keeps the previous Ext2 image and password in `build-x86_64/` untouched.
There is no automatic conversion of existing disks.

Use `useradd <name>` to create an account and `passwd` to change your password.
`exit` ends the console session and returns to the login prompt.

### Build the QEMU distribution

Run `make release` or `./build_macos.sh release` to create
`dist/zhensegg-entire-x86_64-qemu.tar.gz` and `dist/SHA256SUMS`. Packaging
builds a fresh Ext4 template with root locked. The [release launcher](docs/qemu-release.md)
creates a private VM and a unique password on first use.

Run `make release-check` to build, verify and unpack the archive, then boot
it twice in QEMU. This checks login, `fetch`, a shell pipeline, logout and
file persistence between launches.

## Configure networking

Run `make dhcp` or `./build_macos.sh dhcp` to acquire IPv4 settings from
QEMU. In the guest, try `dhcp status`, `dns server` and `dns example.org`.
The [network guide](docs/network.md) covers resolver overrides, lease
renewal, firewall rules and the static QEMU profile.

## Try a server in QEMU

Entire includes a port of the [Webby HTTP server](docs/webby.md) as a
manually started service. Run `make webby-check` to test it under QEMU
load and during a graceful restart.

The [SSH service console](docs/ssh.md) lets a key-authenticated operator
inspect and manage services from an OpenSSH client.

The [durable task queue](docs/queue.md) exercises the server stack with
persistent state and offline backup and restore. Run `make queue-check`
to verify recovery in QEMU.

For [HTTPS with TLS 1.3](docs/tls.md), run
`BUILD_DIR=build/https LOCK_ROOT=1 CPUS=4 ./build_macos.sh https` or
`make BUILD_DIR=build/https LOCK_ROOT=1 CPUS=4 https`. Run the printed
`curl --cacert ...` command in another terminal. It verifies the guest's
certificate against a temporary CA and requests `/health`. Ctrl+C stops
the guest and removes the demo credentials. This requires OpenSSL 3 and
Python with TLS 1.3 support.

For an interactive service manager, run `CPUS=4 ./build_macos.sh services`
or `make CPUS=4 services`. Log in as root and try `svc list`,
`svc restart network`, `fw list`, `fw status`, `logs sync` and `logs service health`. The managed
guest writes directly to the image. [System and service logs](docs/logging.md)
survive a reboot of the same disk. See the
[configuration guide](docs/server.md#configure-a-service-graph).

For the single-service demo, use a locked image.

Run `BUILD_DIR=build/server LOCK_ROOT=1 DISK=nvme CPUS=4 ./build_macos.sh server`
on macOS, or `make BUILD_DIR=build/server LOCK_ROOT=1 DISK=nvme CPUS=4 server`
on Linux. Once `healthd` is ready, run `curl http://127.0.0.1:8080/health`.
The [development profile](docs/server.md) uses loopback forwarding and a
disposable snapshot. Normal boots continue to start login.

## Verify the system

Run `make check` or `./build_macos.sh check` to boot QEMU with 128 MiB,
16 MiB and 5 GiB of RAM. This covers page protection, copy-on-write,
preemption, x87/SSE state, Ring 3, `fork`, `exec`, `wait`, signals and a
timed pipe read through `uring`. The small guest tests allocation failures.
The large guest must access physical memory above 4 GiB. For one 128 MiB
run, use `make longmode`.

The headless QEMU tests use snapshots or private disk copies and report failures through their exit status.

Run `./build_macos.sh audit64` or `make audit64` for the
[x86-64 validation matrix](docs/x86_64-validation.md). It builds fresh images
in a private temporary directory and leaves existing VM disks alone. Install
dosfstools for the filesystem checks and OpenSSL 3 for TLS tests. The command returns a failure if any
case fails, including unmasked SIMD exception delivery (`xmtests`).
Stock QEMU 11.0.2 TCG misses unmasked SIMD traps. Run `make qemu-xm`
once to build the [optional local QEMU](tools/qemu/README.md) with a fix
for the tested arithmetic operations. For an independent check, see the
[Bochs and QEMU comparison](docs/x86_64-validation.md#simd-exception-delivery-across-emulators).

| Command | What it verifies |
| --- | --- |
| `./build_macos.sh test` | Kernel boot and a read from the Ext4 boot image. |
| `./build_macos.sh identitytests` | Console authentication, account creation, password changes, and protection of the password database. |
| `./build_macos.sh ttytests` | Keyboard input isolation and Ctrl+C during a foreground pipeline. |
| `./build_macos.sh alltests` | Process lifecycle, file I/O, permissions, pipes, and queue ownership and cleanup. |
| `./build_macos.sh storage-check` | [ATA and NVMe comparison](docs/nvme.md). Checks large file transfers, write errors and remounts on both drivers. Also verifies NVMe I/O across 2 TiB and flush errors using disposable disks. Requires `qemu-img` and `qemu-io`. |
| `./build_macos.sh vfstests` | Exercises Ext4 rename and unlink, open descriptors across fork and uring, positional I/O and permission checks. |
| `./build_macos.sh filetests` | A **3 MiB + 19 byte** round trip on both Ext4 and FAT32, with one queued write and one queued read per filesystem. The test compares every byte, checks EOF and a one-byte overwrite, and exercises a pipe timeout while disk I/O is queued. |
| `./build_macos.sh slowdisk` | Ext4 and FAT32 writes at eight disk writes per second. Checks pipe progress, wait timeouts and data after shutdown. A second boot forces write and read timeouts, then verifies queued and fresh I/O on the same ring without a reboot. |
| `./build_macos.sh diskoutage` | Repeated disk timeouts and persistent read/write errors. Checks two full rings, fork, timer and pipe progress, recovery on the original descriptors, and file integrity. |
| `./build_macos.sh ext4-check` | Interrupt Ext4 writes and recovery in QEMU, inject disk errors, and verify independent journal replay with e2fsck. |
| `./build_macos.sh diskfaults` | Ext4 recovery plus injected write errors and remounts on a separate Ext2 and FAT32 control disk. Checks partial writes, failed file extension, neighboring files, and filesystem consistency. |
| `./build_macos.sh nettests` | An ICMP gateway reply, 300 open TCP sockets, TCP and UDP exchanges through `uring`, and host-side timing of a 200 ms wait. |
| `./build_macos.sh netstress` | A 128 KiB TCP echo with packet loss and reordering, 32 simultaneous TCP streams with byte-for-byte checks, queued writes followed by close, and 256 UDP datagrams. |
| `./build_macos.sh springio-check` | Exercises cooperative sleep, 16 concurrent ICMP clients, 128 pipes, uring deadlines, cleanup and filesystem consistency on 1–32 CPUs. |
| `./build_macos.sh network-check` | Exercises DHCP lease recovery, DNS cache invalidation, resolver failover, UDP and TCP replies, and concurrent Springs on 1, 2, 4, 8, 16 and 32 CPUs. |
| `./build_macos.sh tls-check` | Tests guest TLS client and server interoperability, mutual authentication, certificate rejection, truncated streams and concurrent HTTPS on 1–32 CPUs. |
| `./build_macos.sh firewall-check` | Exercises policy changes, TCP and UDP filtering, rate limits and persistence on 1–32 CPUs, then tests startup with unusable configuration files. |
| `./build_macos.sh logs-check` | Tests concurrent logging, rotation and reboot on every CPU count from 1 to 32, then checks failed writes, corruption and Ext4 recovery. |
| `./build_macos.sh services-check` | Tests the dependency manager, group teardown and restart policies on every CPU count from 1 to 32. |
| `./build_macos.sh server-recovery-check` | Runs HTTP and queue traffic with SSH service control, kills QEMU, and checks queue data, logs and Ext4 after reboot. |
| `./build_macos.sh server-check` | Tests service quotas, restart, TCP accept, idle deadlines and concurrent HTTP requests on 1, 2, 7, 16 and 32 CPUs. |
| `./build_macos.sh preempt-check` | Saturates every worker on 1–32 CPUs with infinite loops, then checks [resource cleanup](docs/springtrap/preemption.md#resource-ownership) on forced cancellation, context restoration, timer and I/O progress. |
| `./build_macos.sh scope-check` | Runs channel selection, nested cancellation, group cleanup and shared-ring tests on 1–32 CPUs. |
| `./build_macos.sh mn-check` | Runs the M:N scheduler on every CPU count from 1 through 32, checking APIC placement, work stealing, migration, joins, channel delivery, timeout races and shutdown. |
| `./build_macos.sh spring-check` | Tests the single-worker scheduler with up to 100,000 Springs on one native thread, guarded stack growth, joins and timers. |
| `./build_macos.sh smp-check` | Tests 1–32 CPUs, sparse APIC IDs, SMT and the CPU limit. Compares concurrent fork and disk I/O on 1, 2, 7 and 32 CPUs over ATA and NVMe. |
| `./build_macos.sh stress64` | 32 rounds of four concurrent workers on Ext4 and FAT32, with TCP and UDP during the first round. Checks copy-on-write, queued I/O, timeouts, process cleanup and both filesystems after shutdown. |

The network tests use TCP and UDP port `15555` on host loopback. The disk tests build a temporary FAT32 partition with `mformat`. `stress64`, `slowdisk`, `diskoutage` and `diskfaults` use read-only `e2fsck` and `fsck.fat` checks. Install e2fsprogs and dosfstools for these commands. The fault test repeats the checks after reboot.

## Read the code

- [Boot and kernel architecture](docs/kernel.md)
- [Springtrap and native threads](docs/springtrap/README.md)
- [Memory map](docs/memory_map.md)
- [System call ABI](docs/syscalls.md)
- [I/O queues and the disk worker](src/kernel/uring.c)
- [Ext2](src/fs/ext2/ext2.c), [Ext4](src/fs/ext4/ext4.c), [JBD2](src/fs/ext4/jbd2.c) and [FAT32](src/fs/fat32/fat32.c)
- [Network stack](src/kernel/net) and [e1000 driver](src/drivers/net/e1000.c)

<sub>Zhensegg Entire is an experimental systems engineering project. QEMU is its primary development and verification target.</sub>

[License](LICENSE)
