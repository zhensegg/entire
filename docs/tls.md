# TLS in Entire

Entire applications can use [the TLS stream API](../src/entire/tls.h) over a
connected TCP descriptor. Handshakes, certificate validation and record
processing run in user space. [Mbed TLS and TF-PSA-Crypto](../vendor/README.md)
are built from the pinned sources in this tree. The kernel supplies TCP,
timed I/O, a monotonic timer and a UTC clock. Neither the kernel nor the
standard image contains a TLS private key or a default trust bundle.

## Run a private HTTPS endpoint

Install OpenSSL 3 and Python 3 with TLS 1.3 support on the build host, along
with the [normal build tools](../README.md#build-from-source). The harness
uses Homebrew's Apple Silicon OpenSSL when available. Set `OPENSSL` to an
absolute executable path to choose another installation.

```sh
make BUILD_DIR=build/https LOCK_ROOT=1 CPUS=4 DISK=nvme https
```

On macOS, use `BUILD_DIR=build/https LOCK_ROOT=1 CPUS=4 DISK=nvme ./build_macos.sh https`.
Run the printed `curl --cacert ...` command in another terminal. It verifies
the guest as `localhost` and requests `GET /health`. Expect HTTP 200 and
`ok`. Do not install the temporary CA in your system trust store.

The harness copies the image, generates short-lived credentials in a private
temporary directory, and starts the service manager with a dedicated firewall
policy. The CA signing key stays on the host. A random loopback port forwards
to TCP 8443 in the guest. Ctrl+C stops the VM and cleans up the temporary
files. The regular `make services` profile still serves HTTP on 8080.

## Provision a service

Use a private offline copy of the guest disk. Provision files before boot,
with the VM stopped. Keep the disk, host temporary storage and backups
private. Use a distinct key for each service. The example uses UID 65532.

| Path | Contents | Owner and mode |
| --- | --- | --- |
| `/etc/tls.crt` | PEM server certificate with DNS SAN, followed by any intermediate certificates in chain order | root, 0644 |
| `/etc/tls.key` | Matching unencrypted PEM signing key | 65532, 0400 |
| `/etc/tls-ca.crt` | PEM trust anchors for client authentication, needed with `mtls` | root, 0644 |

Use absolute paths to regular files of at most 64 KiB each. Each directory
and file must be owned by root or the effective user and must deny writes
to group and others. Private keys must deny all access to group and others.
The library rejects missing or mismatched keys, unsuitable key usages and
out-of-date leaf certificates. Replace credentials while the service is
stopped and restart it to reload. Existing contexts retain their credentials.

Add a line to [the service manifest](server.md#configure-a-service-graph)
using an unused service name and UID. For TLS 1.3 server authentication use

```text
https httpsd id=65532 type=notify restart=on-failure timeout=30000 memory=48 fds=64
```

Append ` -- mtls` to require a client certificate from the configured CA.
Use a CA dedicated to authorized clients. Any valid client of that CA can
access this endpoint. For application-specific authorization, use a separate
identity policy. Append ` -- tls12` to allow TLS 1.2 as well, or use
` -- mtls tls12` for both options. There is no plaintext fallback on 8443.

Allow port 8443 in [the firewall](firewall.md). For an isolated demo with
no other listeners the policy can be

```text
default in drop
default out allow
allow in any state=established
allow in tcp dport=8443
```

Boot with the `services` kernel option. With QEMU user networking add
`hostfwd=tcp:127.0.0.1:8443-:8443` to the netdev for this listener.
The service processes one request per connection. It uses four Springs,
up to four workers, a backlog of 32, a five-second handshake budget and
a separate five-second budget for a request of at most 2048 bytes. The
example implements a health endpoint only.

## Use the client

```text
tlsget 10.0.2.2 8443 example.test /etc/roots.crt
tlsget 10.0.2.2 8443 example.test /etc/roots.crt /etc/client.crt /etc/client.key
```

Supply the destination IPv4 address and the expected DNS name separately,
or use `-` for the address to [resolve the name](network.md) in the guest.
The client sends SNI and requires a matching DNS SAN, a valid certificate
chain and an explicit PEM trust file. There is no insecure mode. The
example requests `/health` over TLS 1.3, prints up to 1 MiB as terminal
text and fails on unauthenticated EOF. It does not interpret HTTP status
or follow redirects. Output may reach the serial console and service logs.

## Stream contract

Link applications as shown for `TLS_PROGRAMS` in the [Makefile](../Makefile).
See [httpsd](../src/user/bin/httpsd.c) for Springtrap and
[tlsget](../src/user/bin/tlsget.c) for native calls.

1. Call `tls_create` with a `struct tls_options`. The client needs `hostname`
   and `ca`. The server needs `certificate` and `key`. A server with `ca`
   requires mTLS. Keep the optional ALPN array and its strings alive.
2. Call `tls_handshake` on a connected TCP data descriptor. Zero means
   success. Check `tls_alpn` before using a protocol that requires ALPN.
   `tls_cipher` and `tls_version` expose the negotiated parameters.
3. `tls_read` can return fewer bytes than requested. Zero indicates the
   peer's authenticated close. `tls_write` loops until the full buffer
   is sent or an error occurs. A failed write may have sent a prefix.
   Never retry that buffer blindly. Each call needs a positive timeout in
   milliseconds. A single monotonic deadline covers all I/O within it.
4. After success or failure call `tls_disconnect`, then close the descriptor
   yourself. A positive disconnect timeout allows a best-effort close alert.
   The context can then serve another connection. Call `tls_destroy` to
   release credentials. Never continue a stream after a negative result.

One native thread or Spring owns a context at a time. Never reuse live TLS
state after fork, VM cloning or snapshot rollback. Native calls use a private
uring ring. Springs park on timed I/O and resume with the same context.
Keep the context under an explicit owner that can destroy it even when a
task is cancelled. Allocations shared by the cryptography library have
process lifetime until freed and are wiped on release.

## Policy and boundaries

* TLS 1.3 is the default. TLS 1.2 requires explicit opt-in. The configured
  suites use ephemeral key exchange, AES-GCM or ChaCha20-Poly1305, and
  certificate authentication. There are no PSKs, tickets, 0-RTT or static
  RSA key exchange.
* The platform requires AES-NI, PCLMULQDQ and RDRAND. Random requests
  fail if the CPU cannot supply bytes after bounded retries. There is no
  clock-based fallback. QEMU runs the TLS profile with `-cpu max`. Trust
  the host, use a normal nondeterministic VM and keep the RTC in UTC.
  The guest accepts calendar years 2020–2079. Timeouts use monotonic time.
* Trust is local to each context. There is no system root bundle, automatic
  certificate enrollment, OCSP or CRL checking. Plan short lifetimes,
  rotation and trust removal accordingly. These QEMU checks do not certify
  the system for public deployment.

## Tests

`make CPUS=4 DISK=nvme tlstests` runs the suite on one topology.
`make DISK=nvme tls-check` repeats the concurrent service test on each of
1 through 32 vCPUs. Use `DISK=ata` to exercise the other storage path.
`make audit64` includes the single-topology checks.

The [harness](../tools/tls-test.py) uses independent host TLS peers in
both directions and connects two Entire guests with mutual authentication.
It checks version policy, SNI, ALPN, RSA and ECDSA,
mutual authentication, a multi-record response, clean and truncated closes,
slow handshakes and concurrent requests. Negative cases include plaintext,
wrong DNS name, missing SAN, unknown CA, wrong certificate purpose, invalid
dates, bad key permissions, mismatched key and missing RDRAND.
