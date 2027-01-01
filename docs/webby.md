# Webby on Entire

Entire includes a port of the [Webby HTTP server](https://github.com/cyberkm/webby/tree/8f4b58796a9cf0e32d28f1236e0cc5faba010c88).
The image includes a manual service named `webby`. It runs as UID and GID
65532 and listens on TCP 8081. The default firewall policy leaves that port
closed.

Start a local QEMU instance with the optional loopback forward.

```sh
make WEBBY=1 DISK=nvme CPUS=4 services
```

Log in as root. To admit Webby traffic with the default QEMU network,
copy the active policy with `fw list > /root/webby-fw.conf`, append the rule
below using the editor, and apply it with `fw apply /root/webby-fw.conf`.

```text
allow in tcp src=10.0.2.2 state=new dport=8081
```

Run `svc start webby` in the guest, then
`curl http://127.0.0.1:8081/health` on the host. The response includes
`Server: Webby`. Use `svc stop webby` or `svc restart webby` to exercise
shutdown. Once draining starts, the service closes the listener and
finishes requests on accepted sockets within their deadlines. The service
manifest sets `stop_timeout=5000`.

## Port scope

The profile serves GET and HEAD on fixed routes. It closes the connection
after one response and accepts up to 24 clients with 4096-byte header buffers
and four-second connection deadlines. Requests with bodies, ambiguous
lengths, transfer encoding, upgrades or Expect headers are rejected.
WebSockets, arbitrary filesystem serving and TLS are outside this profile.

The Webby event loop uses TCP try-accept, try-read and try-write on Entire
descriptors. They report `TCP_PENDING` when work would block. The libc port
adds bounded formatting for `%s`, `%d`, `%u`, `%x`, `%X`, `%c` and `%%`,
plus case-insensitive ASCII comparison. These APIs are a focused porting
surface for future applications. The server uses plain HTTP and is intended
for the QEMU loopback profile.

## Tests

`make CPUS=4 DISK=nvme webby-check` runs the QEMU integration test with an
isolated disk copy. It checks routing, GET/HEAD, malformed requests,
192 requests with up to 12 concurrent clients, and an in-flight request
during restart. It also checks that a new request is refused during
drain and that a second generation starts on the same port.
