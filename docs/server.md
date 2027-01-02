# Running services in Entire

The `services` boot option runs a dependency manager alongside login.
The `service=NAME` option runs a single headless program instead. The included
[healthd](../src/user/bin/healthd.c) serves a small HTTP health check over
TCP using Springtrap. This is a QEMU development profile for testing
long-running programs on a private host.

## Manage services from the console

Build a separate development image and boot with four CPUs.

```sh
BUILD_DIR=build/managed DISK=nvme CPUS=4 ./build_macos.sh services
# Linux
make BUILD_DIR=build/managed DISK=nvme CPUS=4 services
```

The launcher writes to the guest disk and forwards loopback port 8080.
Boot the same image again to retain logs and other guest changes. Rebuilding
the image replaces its contents. Keep a separate build directory for this mode.

The sample [manifest](../src/etc/services.conf) runs `netinfo` once,
then starts `healthd`. Use a development image with an enabled root account
to administer the guest. The initial local password is in
`build/managed/ext4/root-password.txt`. A locked image can run the
services without interactive administration.

```sh
svc list
svc status health
svc stop network
svc start health
svc restart health
logs sync
logs service health
```

The [IPv4 firewall](firewall.md) admits new TCP connections to port
8080 by default. A different listener needs a matching inbound rule and
a QEMU forward when using user networking. Inspect `fw status` for drops
before changing service startup or restart settings.

See [persistent logs](logging.md) for retention, failure handling and the
difference between the guest logs and the serial console.

Root and services with an explicit `manage=services` grant can inspect
services and change their desired state. See the [SSH service console](ssh.md)
for remote administration.
Commands return once accepted. Check `svc status NAME` for the resulting
state, PID, counts, dependencies and limits. Stopping `network` also stops
`health`, which stays blocked. Starting `health` enables its prerequisite
chain. Restarting `health` leaves a healthy `network` alone. Logout and
Ctrl+C in the shell do not terminate services. A normal boot without either
option still runs login alone.

### Configure a service graph

Edit `src/etc/services.conf` and rebuild the image. At boot the kernel reads
`/etc/services.conf` once. The file must be root-owned, regular, at most
16 KiB, without special mode bits or group/other write permission. Keep
the image, `/etc` and `/bin` under administrator control. An invalid
configuration stops startup before any service is launched.

```text
# NAME PROGRAM key=value ... [-- arguments ...]
health  healthd id=65534 type=notify requires=network cpu=100 memory=32 fds=64
network netinfo id=65533 type=oneshot retries=3 memory=4 fds=8
```

The file accepts 1–32 entries. Names and program basenames use 1–31
lowercase ASCII letters, digits, underscores or hyphens. The loader
requires a root-owned `/bin/PROGRAM.elf` with mode 0755. Words after
`--` become arguments, up to 30 words and 255 bytes including the
program name and spaces. Use spaces or tabs between words. A word beginning
with `#` starts a comment. There is no shell expansion or quoting.

| Key | Meaning |
| --- | --- |
| `id` | Required unique UID and GID from 65503 through 65534. Keep IDs stable across edits and check older images for existing owners before using this range. |
| `requires` | Comma-separated service names. Forward references work. Unknown names, duplicate edges and cycles fail validation. |
| `start` | `auto` (default) or `manual`. A manual prerequisite blocks consumers until explicitly started or pulled in by `svc start`. |
| `type` | `simple` (default) becomes ready at process publication. `notify` waits for the leader process to call `service_ready()` once. `oneshot` succeeds on exit code zero and stays `done` until stopped or restarted. |
| `timeout` | Startup deadline for `notify` and `oneshot` in ms, 1–3600000, default 10000. It starts when the process is published. |
| `stop_timeout` | Grace period in ms, 1–3600000, default 7000. It starts when the service is asked to drain, after its dependents have exited. |
| `restart` | `always` (default), `on-failure`, or `never`. One-shot jobs default to `on-failure` and reject `always`. |
| `retries` | Automatic retries after the first launch, 0–1000000. Omit for unlimited retries. |
| `manage` | Optional `services` grant to inspect and control every service. Grant only to trusted programs. |
| `cpu`, `memory`, `fds` | Optional [group limits](#resource-quotas) in percent of one CPU, MiB and open descriptors. |

The manager activates providers before consumers. An explicit stop drains
the affected graph in reverse order. A lost provider invalidates its
transitive consumers. They restart only after the provider is ready again.
Unrelated branches continue running. Each generation has one leader.

When draining starts, `service_stopping()` returns 1 for all processes and
threads in the service. It returns 0 during normal execution and -1
outside a supervised service. This is a cooperative notification. Call
it at work boundaries, use bounded waits, finish active requests and
join workers and children before returning from the leader. During
drain the TCP stack rejects new connections and pending accepts for
the service. Already accepted sockets stay open. The built-in
`healthd` and `httpsd` finish active requests within their request
deadlines. HTTPS also attempts to send its TLS close notification.

If any members remain at the deadline, the watchdog records
`stop timeout_ms` and sends signal 9 to the whole group. Repeated stop
commands do not reset the deadline. The manager waits for every
member before reusing the group. Startup timeouts and leader crashes
still force cleanup immediately.

Launch failure, startup timeout, nonzero exit and exit before notification
count as failures. The previous status is shown as `-1` for a failed load
and `-2` for a timeout. Automatic retries use 250 ms, 500 ms, 1 s, 2 s,
4 s, 8 s and then 16 s. A minute of uptime resets the retry streak.
Administrative restarts and dependency stops do not consume the retry
budget. A failed service can be started again with `svc start NAME`.
The manager does not reload the manifest or persist control commands
across boots.

## Start the single-service demo

Use a separate locked build directory to keep the demo independent of a
personal VM image. On macOS run

```sh
BUILD_DIR=build/server LOCK_ROOT=1 DISK=nvme CPUS=4 ./build_macos.sh server
```

On Linux use `make BUILD_DIR=build/server LOCK_ROOT=1 DISK=nvme CPUS=4 server`.
The launcher takes a temporary disk snapshot, restricts guest networking
and forwards only host loopback port 8080 to guest TCP port 8080. The host
port must be free. After the serial log reports readiness, run in another
terminal

```sh
curl -i http://127.0.0.1:8080/health
```

Expect HTTP 200 and a body of `ok` followed by a newline. Other request lines
return 404. The demo accepts one request per connection. It caps headers at
2 KiB, runs 16 client handlers and applies a two-second scope deadline to
each request. It closes incomplete requests after the deadline and sends
431 when the header buffer fills without a terminator. Stop the VM with
Ctrl+C. Changes made to the demo disk disappear on exit.

## Boot and process lifetime

The kernel option `service=NAME` selects `/bin/NAME.elf` in place of the
interactive login. Without that option the usual login remains available.
Use a single name of 1–31 lowercase ASCII letters, digits, underscores or
hyphens. The image must be root-owned with mode 0100755. Boot configuration
and the image are trusted inputs. Keep the service binary and its parent
directories under administrator control.

- The kernel assigns UID and GID 65534 and umask 0077 before the first
  application instruction. Account and group creation reserve IDs 65503–65534.
  Check existing images for conflicts before enabling the profile. Set-ID bits are ignored on subsequent program loads
  in this session. The service and its descendants cannot use the VGA
  console. Standard input is `/dev/null` and output goes to COM1.
- The supervisor waits for the leader. When it exits, the session's
  descendants are signalled to stop. The supervisor logs the path, exit
  status and delay, then retries, including after a clean exit. The delay
  doubles from 250 ms to 16 seconds and resets after a minute of uptime.
  A live process that stops responding needs an external watchdog.
- Add a program under `src/user/bin/`, rebuild a fresh image and select its
  name on the kernel command line. The `server` Make target specifically
  runs the health demo. Choose persistent storage separately for a service
  that needs durable data.

## Resource quotas

To run the demo with up to 1.5 CPUs, 32 MiB and 64 descriptors, use

```sh
make BUILD_DIR=build/server LOCK_ROOT=1 DISK=nvme CPUS=4 \
  SERVICE_CPU=150 SERVICE_MEMORY=32 SERVICE_FDS=64 server
```

The equivalent kernel command line is
`service=healthd service.cpu=150 service.memory=32 service.fds=64`.
Each limit is optional. Omit a setting to leave that resource uncapped.
Values must be positive decimal integers. Unknown `service.*` options,
duplicates, malformed values and quotas without a service stop boot.

| Option | Unit | Enforcement |
| --- | --- | --- |
| `service.cpu` | Percent of one CPU, up to 100 × online CPUs | All tasks share whole CPUs and evenly spaced time slots on one more CPU for the remainder. |
| `service.memory` | MiB | Physical pages charged to the service, including its private kernel heap. |
| `service.fds` | Open slots, at least 3 | Includes standard descriptors, aliases and both ends of a pipe. |

One budget follows the service through `fork`, `exec`, native threads and
Springs. The supervisor keeps it across restarts. A resource still in use
remains charged, even when a different CPU or a kernel worker releases it.
Restarting a service does not reset peak usage or failure counters.

- At 150%, the first assigned CPU is eligible every tick and the next
  every other tick. In managed mode the first CPU is the zero-based
  manifest position modulo the CPU count. CPU sets wrap at the end.
  `thread_cpu_count()` returns 2, including for Springtrap's automatic
  worker selection. A single thread stays on its assigned CPU. Unused
  slots expire. The 100 Hz timer sets the granularity. A 1% limit can
  leave the service waiting almost a second. Interrupt delays, termination
  cleanup and work performed by separate kernel workers can affect measured
  CPU use. No CPU time is reserved for the service.
- Memory includes ELF pages, page tables, committed stacks, process and
  thread records, descriptor trees, pipes, socket objects and TCP/UDP queue
  pages. Shared COW pages count once until copied. Allow room for both
  images during `exec`. A failing allocation returns an error when the
  syscall permits it. An unsatisfied user page fault terminates the process.
  Global kernel tables, filesystem scratch space and the shared uring pool
  are outside this budget. The cap does not reserve RAM.
- Each process pays for its inherited descriptors. Native threads share
  one table. Replacing an occupied descriptor costs no extra slot.
  `accept` consumes a slot when the completion is collected. If no slot
  remains, the connection is released and the completion reports failure.

A service can call `get_service_usage(&usage)` with a
[`struct service_usage`](../src/abi/system.h) to inspect its own group.
The snapshot reports limits, current and peak counts, quota denials,
CPU activity sampled at timer ticks, a bitmap of sampled CPUs and the
number of runnable candidates skipped by throttling. Page counts use
4 KiB units. The syscall returns `-1` outside a supervised service.

## Accepting clients in a Spring

Open `/net/tcp/ctl` and write `listen PORT BACKLOG` once. The existing
`announce PORT` command still supports a single connection. A persistent
listener stays bound across accepts. The backlog from 1 to 128 includes
handshakes and established connections awaiting acceptance. A full queue
drops new SYNs until space becomes available. Unclaimed children expire
after 30 seconds. Accepted streams can outlive the listener.

```c
static void serve_one(void* context) {
    int listener = *(int*)context;
    int client = st_accept(listener, 5000);
    if (client < 0) return;
    st_scope_timeout(handle_request, &client, 2000);
    close(client);
}
```

The example assumes a callback `void handle_request(void*)`. The accepting
Spring owns the descriptor and keeps its stack live through scope cleanup.
A timeout or failure in one request leaves sibling handlers running. Check
short reads and writes. Keep the listener alive until all acceptors exit.
Use the [ownership API](springtrap/preemption.md#resource-ownership) before
transferring a descriptor to a longer-lived callback.

## Verification and limits

`make DISK=nvme LOCK_ROOT=1 services-check` runs the manager tests on
**every CPU count from 1 to 32**. Use `make CPUS=4 servicetests` for
a single guest. The fixture replaces the manifest only on a temporary
disk copy. It exercises a diamond of dependencies, simultaneous CPU and
pipe work, repeated leader crashes, blocked descendants, startup timeouts,
retry exhaustion, independent quotas and reclamation. The full matrix also
rejects malformed, cyclic and writable configurations.

For continuous syscall pressure on all workers, use the same test runner
with `--sustained` after building the locked image. This case can be much
slower on oversubscribed QEMU hosts.

```sh
python3 tools/service-test.py build-x86_64/kernel.bin \
  build-x86_64/ext4/entire-locked.img --disk nvme --cpus 32 --sustained
```

`make DISK=nvme LOCK_ROOT=1 server-check` runs the host and guest integration
suite on 1, 2, 7, 16 and 32 CPUs. Use `make CPUS=4 DISK=ata servertests` for
a single guest. The harness uses an ephemeral loopback port and disposable
snapshot. A guest with a 4 MiB budget and 12 descriptors exercises fork,
exec, COW, allocation rollback, worker fairness at 50% or 150% CPU and
reclamation after exit. The TCP test checks descriptor exhaustion while
collecting a connection, an undrained accept completion, forced cancellation
with a live client, exit with 16 pending accepts, rebinding, fragmented
requests, idle and oversized clients, and 128 responses in batches of up
to 24 concurrent connections. The [full regression suite](x86_64-validation.md)
also runs this test.

Service output shares COM1 and is recorded in separate [rotating logs](logging.md).
The default `healthd` example serves plain HTTP. For a separate HTTPS
listener with optional mutual authentication, see [TLS](tls.md). The network
configuration defaults to QEMU's fixed IPv4 settings. Use
`make DHCP=1 services` to enable [DHCPv4](network.md). The scheduler has
[preemption limits](springtrap/preemption.md#critical-sections), and the
system-wide uring pool has 64 rings with 32 requests each. Keep this
profile on a trusted development host. Tests do not establish production
availability or suitability for public Internet traffic.

## Combined server crash check

Run `make server-recovery-check DISK=nvme` or
`DISK=nvme ./build_macos.sh server-recovery-check` on macOS. It uses OpenSSH,
OpenSSL 3, e2fsprogs and QEMU. The default CPU counts are 1, 4 and 32. Set
`SERVER_RECOVERY_CPUS=4` for a single run, or `DISK=ata` to test the ATA path.

Each run provisions disposable SSH keys and starts a private locked Ext4
guest. It sends 192 concurrent-client Webby requests alongside queue
traffic, and restarts the health service over SSH. It sends one further
enqueue without reading its reply and kills QEMU with SIGKILL. The next boot
uses the same disk. The test verifies the exact FIFO order of acknowledged
jobs, accepts either outcome for the unacknowledged enqueue, and checks
fresh queue writes and Webby after recovery. SSH stops and starts the health
service and restarts Queue while preserving its recovered jobs. It also
checks persistent log segment checksums and service history. The final
`e2fsck -fn` reports filesystem consistency after guest recovery.

This test models a QEMU process crash with a live host. The host can retain
writes in its cache across the crash.
