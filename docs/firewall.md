# IPv4 firewall

Entire filters traffic for the local host on both receive and transmit.
The kernel loads [the image policy](../src/etc/firewall.conf) from
`/etc/firewall.conf` before it enables the e1000 or starts services.
The supplied configuration permits outbound traffic, replies and new TCP
connections to port 8080. It drops other new inbound traffic, including
echo requests. The port rule applies to **any** listener on 8080. Remove
it on images that do not need the sample HTTP service.

## Inspect and change a policy

Boot `make CPUS=4 DISK=nvme services` and log in as root. The managed
launcher keeps the guest disk between boots. An image rebuild replaces it.
Keep local console access while changing network policy.

```sh
fw status
fw list
fw list > /root/next.conf
edit /root/next.conf
fw check /root/next.conf
fw apply /root/next.conf
```

Use a new scratch filename. In the editor, Ctrl+O saves and Ctrl+X exits.
After applying a change, check the service from the host, inspect `fw status`
again and choose whether to persist it. The editor recreates files on save.
Use `fw save` to update the protected configuration with its original permissions.

| Command | Effect |
| --- | --- |
| `fw` or `fw status` | Show the current generation, totals, counters by source line and suppressed packet log count. |
| `fw list` | Print the active configuration, including comments. During lockdown it prints the two effective drop defaults. |
| `fw check FILE` | Validate a candidate without changing the kernel or disk. |
| `fw apply FILE` | Replace the active policy for this boot. |
| `fw save FILE` | Validate, replace the on-disk configuration, then publish the same bytes. |
| `fw reload` | Load the saved file again. This rolls back a temporary change. |
| `fw reset` | Clear statistics while retaining policy, connection state and token balances. |

The file must be regular, owned by root with group root and mode 0600.
The parent directory must be root-owned and protected against group and
other writes. A missing, invalid or unreadable configuration at boot leaves
IPv4 closed in both directions. The local console remains available.
Generation zero indicates this state. On older images, provision the file
with the correct ownership and mode or build a fresh image. An untrusted
or missing destination prevents `fw save` from overwriting it.

## Rules

Provide exactly one default per direction and up to 128 ordered rules in
16 KiB of ASCII. Use LF or CRLF and separate fields with spaces or tabs.
A token beginning with `#` starts a comment. A matching rule ends the search.
Defaults apply only if no rule matches. This example restricts the HTTP
listener to the QEMU subnet and limits new connection attempts.

```text
default in drop log
default out allow
allow in any state=established
allow in tcp src=10.0.2.0/24 dport=8080 state=new rate=20 burst=40 log
allow in icmp type=8 src=10.0.2.2 rate=2 burst=4
```

Each rule starts with `allow` or `drop`, then `in` or `out`, then `tcp`,
`udp`, `icmp` or `any`. Omitted fields match any value.

| Field | Meaning |
| --- | --- |
| `src`, `dst` | IPv4 address or aligned network, for example `10.0.2.0/24`. Use the source and destination as seen by the guest. |
| `sport`, `dport` | TCP or UDP port 1–65535 or inclusive range such as `8000-8099`. |
| `type` | ICMP type. The stack implements echo requests (8) and replies (0). |
| `state` | `new` or `established`. See the transport definitions below. |
| `rate`, `burst` | Inbound allow rules only. A shared token bucket per rule starts full and refills at `rate` packets per second. Capacity defaults to one second of tokens. Values range from 1 to 1000000. Excess packets are dropped immediately. |
| `log` | Record decisions in the [system log](logging.md). Also valid after a default action. |

Place an unconditional deny before a broad established rule to cut off an
existing peer. A rule for new connections alone leaves existing flows intact.
QEMU user networking can translate addresses and ports before packets reach
the guest. A host forward and an inbound allow rule are independent.

## State and delivery

* TCP uses the kernel's live local port and remote address/port tuple.
  Opening SYNs, including retransmissions, are new. Replies and subsequent
  segments for a matching connection are established. A listener by itself
  grants no reply access. A denied SYN cannot allocate a child. Denied
  outbound segments terminate the affected connection on the next TCP tick.
* UDP starts new. A successful send opens a 30-second window for the
  connected peer on that local port. Sending again refreshes the window.
  Connecting again, rebinding to a new port or closing clears it. Unsolicited
  datagrams to a listener require an explicit rule.
* [DHCPv4](network.md) reserves UDP 68. Only replies to a pending client
  transaction that pass the DHCP checks are classified as established.
  A restrictive outbound policy must permit UDP 68 to 67 for DHCP and
  UDP and TCP to port 53 on the intended resolvers for DNS.
* ICMP requests are new. Incoming replies must match a live probe, including
  its token, peer and deadline. Generated echo replies are established.

The stack discards fragments, invalid checksums and unsupported traffic
before delivery. IPv4 permits a zero UDP checksum. Counters track decisions
at the filter, including IP header bytes, and do not count every rejected
Ethernet frame. An allow decision does not guarantee delivery by the NIC
or application. The filter does not provide routing, NAT, IPv6 or ARP
filtering. It does not recall data already queued for a socket or device.

## Concurrency, recovery and tests

The control path copies and parses each candidate in private memory.
The disk lock serializes updates. Publication swaps the complete policy
under the scheduler lock used by packet processing, with no disk access
or allocation in the packet matcher. A successful replacement starts a new
generation with fresh counters and buckets. A failed operation leaves the
live generation unchanged. Ext4 replaces the file in one journal transaction.
After a storage error with uncertain commit status, inspect the disk file and
reload it explicitly. Packet logs are capped at four per second across rules
and contain addresses, ports, protocol and rule line, without payload bytes.

```sh
make firewall-unit
make DISK=nvme CPUS=4 fwtests
make DISK=nvme firewall-check
```

The host unit test uses a virtual clock for refill and burst boundaries.
The QEMU tests use private disk copies and loopback forwards. They change
policies concurrently, deny the inbound SYN and outbound SYN-ACK separately,
check 32 HTTP responses, apply a UDP limit, inspect logged decisions and
boot again from the saved disk. The full matrix repeats traffic and reboot
on every CPU count from 1 to 32. The first count also checks startup with
a missing file, an invalid rule and a file writable by other users.

The HTTP client uses a five-second host timeout. Run the matrix separately
from other large QEMU jobs to measure guest behavior. If a timeout occurs,
repeat the same CPU count with `make CPUS=N fwtests` and compare the last
serial marker with the host's HTTP result. A host timeout alone cannot
establish whether a rule dropped a packet.
