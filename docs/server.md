# Running a supervised service in Entire

Entire can boot directly into a single unprivileged service. The included
[healthd](../src/user/bin/healthd.c) serves a small HTTP health check over
TCP using Springtrap. This is a QEMU development profile for testing
long-running programs on a private host.

## Start the demo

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
  application instruction. Account and group creation reserve this number.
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

`make DISK=nvme LOCK_ROOT=1 server-check` runs the host and guest integration
suite on 1, 2, 7, 16 and 32 CPUs. Use `make CPUS=4 DISK=ata servertests` for
a single guest. The harness uses an ephemeral loopback port and disposable
snapshot. It checks an undrained accept completion, forced cancellation
with a live client, exit with 16 pending accepts, rebinding, fragmented
requests, idle and oversized clients, and 128 responses in batches of up
to 24 concurrent connections. The [full regression suite](x86_64-validation.md)
also runs this test.

The service profile supervises one foreground program. It has no service
dependency manager, persistent log rotation, per-service resource quotas
or built-in TLS. The example implements only a small HTTP subset. The
network configuration uses QEMU's fixed IPv4 settings. The scheduler has
[preemption limits](springtrap/preemption.md#critical-sections), and the
system-wide uring pool has 64 rings with 32 requests each. Keep this
profile on a trusted development host. Tests do not establish production
availability or suitability for public Internet traffic.
