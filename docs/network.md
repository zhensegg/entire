# DHCPv4 and DNS

Entire can configure its e1000 interface with DHCPv4. User programs resolve
hostnames through a stub resolver that talks to recursive DNS servers over
IPv4. These are client facilities. The guest does not distribute leases or
serve a DNS zone.

## Quick start

```sh
make CPUS=4 DISK=nvme dhcp
```

On macOS use `CPUS=4 DISK=nvme ./build_macos.sh dhcp`. In a release package
use `python3 run-qemu.py --dhcp`. With a custom QEMU launcher select
`-cpu max` and add `ip=dhcp` to the kernel command line. The service manager
accepts `make DHCP=1 services`. Its restricted QEMU network can omit DNS
and Internet access. The regular `make run` profile retains 10.0.2.15/24,
gateway 10.0.2.2 and DNS 10.0.2.3.

Try these commands in the guest on a network that permits DNS.

```text
netinfo
dhcp status
dns server
dns example.org
dns example.org AAAA
dns 192.0.2.77 PTR
ping example.org
```

The example reverse query uses a documentation address. A negative answer is
expected unless a local test zone supplies that record. ICMP reachability
is independent of name resolution. `nc HOST PORT [DATA]` also accepts DNS
names. For TLS use `tlsget - PORT DNS-NAME CA-FILE [CERT KEY]`. The DNS
result selects the destination. The original DNS name remains the TLS
identity. See [TLS](tls.md) for certificate provisioning.

## Administration

Anyone can read the current settings. Only an effective UID of zero can
change them. Settings last until changed or rebooted.

| Command | Effect |
| --- | --- |
| `dhcp start` | Leave the static or down state and acquire a lease. Wait up to 15 seconds in the shell. Discovery continues in the background. |
| `dhcp renew` | Request early renewal of a bound lease. Check `dhcp status` for the resulting lease. |
| `dhcp release` | Attempt a unicast release, then immediately remove the address and stop discovery even if delivery fails. |
| `dhcp static` | Leave DHCP and restore the fixed QEMU profile. |
| `dns server IP [IP [IP]]` | Pin up to three resolvers across DHCP changes. |
| `dns server auto` | Use servers from the lease or the fixed profile again. |

Changing the local IP invalidates existing TCP streams, UDP reply windows,
queued datagrams and ICMP probes. TCP listeners survive address changes.
The kernel clears ARP entries when the route changes. Applications should
reconnect after losing an address. The read-only snapshot includes state,
address, subnet mask, default gateway, DNS addresses, DHCP server, remaining
lease and renewal times, and a configuration generation.

## Lease handling

The [client](../src/kernel/net/dhcp.c) runs in the existing network poller.
Its state, packet reception and configuration changes share the network
lock. No lease operation waits for I/O under this lock. The boot path waits
up to 12 seconds before continuing to login. With no valid lease the
interface stays unnumbered and discovery retries with bounded backoff.
The `netinfo` oneshot reports failure when no address is available. If a
dependency exhausts its retries, use `svc start network` after recovery.

* Discovery and requests use a random transaction ID. Replies must match
  the client MAC, transaction, phase, expected server or relay, and address.
  The [option parser](../src/kernel/net/dhcp_wire.c) checks lengths, masks,
  local gateway reachability, lease times and duplicate critical fields.
* Before publishing an address the client sends three ARP probes. A
  conflicting claim triggers DHCPDECLINE and a ten-second holdoff. A
  matching DHCPNAK removes the lease and restarts discovery.
* At T1 the client requests renewal directly from the server. At T2 it
  broadcasts to rebind. Lease times start at the request. Expiry removes
  the address, routes and automatic DNS servers. The client also understands
  an infinite lease. See [RFC 2131](https://www.rfc-editor.org/rfc/rfc2131.html)
  and [IPv4 address conflict detection](https://www.rfc-editor.org/rfc/rfc5227.html).
* UDP port 68 is reserved. The [firewall](firewall.md) evaluates outbound
  requests and validated inbound replies. The default established rule
  admits replies only to an active transaction. A deny policy still wins.

This profile expects one Ethernet interface, a contiguous subnet mask,
a usable host address and a lease of at least eight seconds in OFFER and
ACK. It takes the first router and up to three DNS servers. It does not
implement option overload, persistent lease reuse, continuous ARP defense,
IPv6 address configuration or authenticated DHCP.

## Resolver API and bounds

Include [entire/dns.h](../src/entire/dns.h) and link the two DNS objects
as shown by `DNS_PROGRAMS` in the Makefile. `dns_lookup(name, type, &answer,
timeout_ms)` returns `DNS_OK` or a distinct error such as `DNS_NXDOMAIN`,
`DNS_NODATA`, `DNS_TEMPORARY` or `DNS_TIMEOUT`. `resolve_ipv4` also handles
strict dotted-decimal literals locally. A query uses one monotonic budget
across retries, nameservers, aliases and TCP. Native threads use timed
uring operations. A Spring parks only for its own I/O.

* A and AAAA return up to eight addresses in wire order. CNAME and PTR
  return a target name. AAAA is a lookup only. The transport is IPv4.
  Hostnames use ASCII DNS labels, with an optional final dot.
* The resolver chooses a random UDP source port and query ID, uses a
  connected socket and checks the response question, class, ID and owner.
  It follows only aliases connected to that question. A matching truncated
  UDP reply triggers framed TCP on port 53. See
  [RFC 5452](https://www.rfc-editor.org/rfc/rfc5452.html) and
  [RFC 7766](https://www.rfc-editor.org/rfc/rfc7766.html).
* The parser caps responses at 8192 bytes, 128 total records, 64 answers,
  32 backward compression jumps per name and eight alias hops per message.
  It bounds follow-up queries as well. The process cache holds eight
  entries, with a one-hour positive TTL cap. Negative entries require an
  applicable SOA and expire within five minutes. Configuration changes
  invalidate cache entries through the generation number.
* DNS and DHCP require a working RDRAND source. Use a trusted network
  and hypervisor. These protocols do not authenticate the network operator.
  There is no DNSSEC validation or encrypted DNS transport. Pin resolvers
  when appropriate and verify service identities with TLS.

## Reproduce the checks

`make network-unit` runs the production wire codecs against fixed fixtures
and malformed inputs. `make CPUS=4 DISK=nvme networktests` adds QEMU.
`make network-check` covers 1, 2, 4, 8, 16 and 32 CPUs. The
[host harness](../tools/network-test.py) works with temporary disk copies.
It checks lockdown with a missing firewall policy, QEMU user networking on
a different subnet and a scripted socketpair link with no external DNS.
It exercises lease changes, lost renewal replies, rebinding, expiry, an
address conflict, a NAK, DNS caching and invalidation, resolver failover,
TCP fallback, timeouts and 24 concurrent Springs.
