"""DHCP and DNS interoperability on private QEMU links. No host network required."""

import argparse
import os
from pathlib import Path
import select
import shutil
import socket
import struct
import subprocess
import tempfile
import time

from disk_test_image import disk_options

GUEST = bytes.fromhex("525400123456")
PEER = bytes.fromhex("025400123457")
ALL = b"\xff" * 4
GW = bytes([10, 23, 0, 1])
DNS = bytes([10, 23, 0, 2])
NEXT = bytes([10, 23, 0, 3])
FIRST = bytes([10, 23, 0, 55])
SECOND = bytes([10, 23, 0, 56])


def u16(n):
    return struct.pack("!H", n)


def u32(n):
    return struct.pack("!I", n)


def checksum(data):
    data += b"\0" * (len(data) % 2)
    s = sum(struct.unpack(f"!{len(data)//2}H", data))
    while s > 65535:
        s = (s & 65535) + (s >> 16)
    return u16(65535 - s)


def name(text):
    return b"".join(bytes([len(part)]) + part.encode() for part in text.split(".")) + b"\0"


def rr(kind, data, owner=b"\xc0\x0c"):
    return owner + u16(kind) + u16(1) + u32(30) + u16(len(data)) + data


def answer(query, server, tcp):
    host = query[12:-4]
    flags = 0x8180
    count, auth, records = 1, 0, b""
    if host == name("alias.test"):
        count = 3
        records = rr(5, name("real.test"))
        for last in (99 if server == NEXT else 77, 78):
            records += rr(1, bytes([192, 0, 2, last]), name("real.test"))
    elif host == name("chain.test"):
        records = rr(5, name("target.test"))
    elif host == name("fallback.test"):
        if server == DNS:
            flags, count = 0x8182, 0  # SERVFAIL, try the next resolver
        else:
            records = rr(1, bytes([192, 0, 2, 101]))
    elif host == name("missing.test"):
        flags, count, auth = 0x8183, 0, 1
        records = rr(6, name("ns.test") + name("mail.test") + bytes(16) + u32(20), name("test"))
    elif host == name("v6.test"):
        records = rr(28, bytes(15) + b"\1")
    elif host == name("77.2.0.192.in-addr.arpa"):
        records = rr(12, name("real.test"))
    elif host == name("stream.test"):
        if tcp:
            records = rr(1, bytes([192, 0, 2, 88]))
        else:
            flags, count = 0x8380, 0
    elif host == name("silent.test"):
        return None
    else:
        records = rr(1, bytes([192, 0, 2, 77]))
    return query[:2] + u16(flags) + u16(1) + u16(count) + u16(auth) + u16(0) + query[12:] + records


class Link:
    """One deterministic in-memory Ethernet peer on a socketpair with QEMU."""
    def __init__(self, sock):
        self.sock = sock
        self.buffer = b""
        self.sent = 0
        self.expiring = False
        self.rebound = False
        self.declined = self.nak = False
        self.recovered = False
        self.queries = {}
        self.tcp = b""
        self.tcp_sent = False

    def send(self, proto, data):
        frame = GUEST + PEER + u16(proto) + data
        self.sock.sendall(u32(len(frame)) + frame)

    def ip(self, src, dst, proto, segment):
        header = b"\x45\0" + u16(20 + len(segment)) + bytes(4) + bytes([64, proto]) + bytes(2) + src + dst
        pseudo = src + dst + bytes([0, proto]) + u16(len(segment))
        off = 6 if proto == 17 else 16
        segment = segment[:off] + checksum(pseudo + segment) + segment[off+2:]
        self.send(0x800, header[:10] + checksum(header) + header[12:] + segment)

    def udp(self, src, dst, sport, dport, data):
        self.ip(src, dst, 17, u16(sport) + dport + u16(8 + len(data)) + bytes(2) + data)

    def dhcp(self, data, dst):
        kind = data[242]
        if kind == 4:
            self.declined = True
            return
        if kind == 1 and self.expiring:
            self.recovered = True
        addr = SECOND if self.recovered else FIRST
        resolver = DNS
        if data[12:16] != bytes(4):
            if self.expiring:
                self.rebound |= dst == ALL
                return
            if dst != GW or data[12:16] != FIRST:
                raise RuntimeError("expected unicast renewal")
            self.expiring = True
            resolver = NEXT
        lease, t1, t2 = (10, 4, 7) if resolver == NEXT else (24, 13, 19)
        opts = bytes([53, 1, 2 if kind == 1 else 5, 54, 4]) + GW
        servers = DNS + NEXT if resolver == DNS else NEXT
        opts += b"\x01\x04\xff\xff\xff\0\x03\x04" + GW + bytes([6, len(servers)]) + servers
        opts += b"\x33\x04" + u32(lease) + b"\x3a\x04" + u32(t1) + b"\x3b\x04" + u32(t2) + b"\xff"
        reply = bytearray(240)
        reply[:8] = b"\x02\x01\x06\0" + data[4:8]
        reply[16:20] = addr
        reply[28:34] = GUEST
        reply[236:] = bytes.fromhex("63825363")
        if not self.sent:
            wrong = reply.copy()
            wrong[4] ^= 1
            wrong[16:20] = SECOND
            self.udp(GW, ALL, 67, u16(68), wrong + opts)
        if self.recovered and self.declined and not self.nak and kind == 3:
            self.nak = True
            reply[16:20] = bytes(4)
            self.udp(GW, ALL, 67, u16(68), reply + bytes([53, 1, 6, 54, 4]) + GW + bytes([255]))
            return
        self.sent += 1
        self.udp(GW, ALL if kind == 1 else addr, 67, u16(68), reply + opts)

    def frame(self, frame):
        if frame[12:14] == u16(0x806):
            arp = frame[14:]
            target = arp[24:28]
            if target == SECOND and not self.declined and arp[14:18] == bytes(4):
                self.send(0x806, arp[:6] + u16(2) + PEER + target + GUEST + bytes(4))
            if arp[6:8] == u16(1) and target in (DNS, GW, NEXT):
                self.send(0x806, arp[:6] + u16(2) + PEER + target + GUEST + arp[14:18])
            return
        if frame[12:14] != u16(0x800):
            return
        p = frame[14:]
        src, dst = p[12:16], p[16:20]
        seg = p[20:int.from_bytes(p[2:4], "big")]
        if p[9] == 17:
            if seg[:4] == u16(68) + u16(67):
                self.dhcp(seg[8:], dst)
            elif seg[2:4] == u16(53):
                q = seg[8:]
                key = (dst, q[12:-4])
                self.queries[key] = self.queries.get(key, 0) + 1
                result = answer(q, dst, False)
                if result:
                    if q[12:-4] == name("alias.test"):
                        self.udp(dst, src, 53, seg[:2], bytes([result[0] ^ 1]) + result[1:])
                    self.udp(dst, src, 53, seg[:2], result)
        elif p[9] == 6 and seg[2:4] == u16(53):
            seq = int.from_bytes(seg[4:8], "big")
            payload = seg[(seg[12] >> 4) * 4:]

            def respond(flags, local, ack, data=b""):
                self.ip(dst, src, 6, u16(53) + seg[:2] + u32(local) + u32(ack & 0xffffffff) +
                        bytes([80, flags]) + u16(8192) + bytes(4) + data)

            if seg[13] & 2:
                respond(0x12, 100, seq + 1)
            elif payload and not self.tcp_sent:
                self.tcp += payload
                if len(self.tcp) == int.from_bytes(self.tcp[:2], "big") + 2:
                    result = answer(self.tcp[2:], dst, True)
                    wire = u16(len(result)) + result
                    respond(0x18, 101, seq + len(payload), wire[:1])
                    respond(0x19, 102, seq + len(payload), wire[1:])
                    self.tcp_sent = True

    def poll(self):
        if not select.select([self.sock], [], [], .05)[0]:
            return
        chunk = self.sock.recv(16384)
        if not chunk:
            raise RuntimeError("guest link closed")
        self.buffer += chunk
        while len(self.buffer) >= 4:
            n = int.from_bytes(self.buffer[:4], "big")
            if len(self.buffer) < 4 + n:
                return
            self.frame(self.buffer[4:4+n])
            self.buffer = self.buffer[4+n:]


def run(args, work, cpus, slirp, blocked=False):
    disk, serial = work / "test.img", work / "serial"
    serial.unlink(missing_ok=True)
    shutil.copyfile(args.image, disk)
    if blocked:
        # Removing the firewall policy must leave the interface unconfigured.
        subprocess.run(["debugfs", "-w", "-R", "rm /etc/firewall.conf", disk], check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    elif not slirp:
        (work / "services").write_text("check networktests id=65532 type=oneshot restart=never timeout=90000\n")
        for cmd in ("rm /etc/services.conf", "write services /etc/services.conf",
                    "sif /etc/services.conf uid 0", "sif /etc/services.conf gid 0",
                    "sif /etc/services.conf mode 0100644"):
            subprocess.run(["debugfs", "-w", "-R", cmd, disk], check=True, cwd=work,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    host, child = socket.socketpair()
    with host, child:
        peer = Link(host)
        backend = ("user,id=n,net=10.44.0.0/24,dhcpstart=10.44.0.55" if slirp else
                   f"socket,id=n,fd={child.fileno()}")
        cmd = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none", "-m", "128",
               "-no-reboot", "-monitor", "none", "-cpu", "max", "-smp", str(cpus),
               "-kernel", args.kernel, "-serial", f"file:{serial}",
               "-append", f"disk={args.disk} ip=dhcp services",
               "-device", "e1000,netdev=n,mac=52:54:00:12:34:56", "-netdev", backend,
               *disk_options(str(disk).replace(",", ",,"), args.disk)]
        with subprocess.Popen(cmd, pass_fds=(child.fileno(),)) as vm:
            child.close()
            try:
                until = time.monotonic() + 85
                while time.monotonic() < until and vm.poll() is None:
                    if slirp:
                        time.sleep(.05)
                    else:
                        peer.poll()
                    log = serial.read_bytes() if serial.exists() else b""
                    if b"NETWORK_FAIL" in log:
                        raise RuntimeError("guest check failed")
                    if f"entire: cpus={cpus}\n".encode() not in log:
                        continue
                    if blocked and b"entire: login started" in log:
                        if peer.sent or b"firewall: lockdown" not in log or b"net: ip=0.0.0.0" not in log:
                            raise RuntimeError("DHCP should respect lockdown")
                        print(f"DHCP_LOCKDOWN_OK cpus={cpus}", flush=True)
                        return
                    if slirp and b"healthd: ready" in log:
                        if b"ip=10.44.0.55 mask=255.255.255.0 gw=10.44.0.2" not in log:
                            raise RuntimeError("unexpected QEMU lease")
                        print(f"SLIRP_DHCP_OK cpus={cpus}", flush=True)
                        return
                    if b"NETWORK_RECOVERED_OK" in log:
                        if not all((peer.rebound, peer.tcp_sent, peer.recovered, peer.declined,
                                    peer.nak, b"dhcp: nak" in log, b"dhcp: address conflict" in log)):
                            raise RuntimeError("incomplete protocol exchange")
                        for domain in ("alias.test", "missing.test"):
                            if peer.queries.get((DNS, name(domain))) != 1:
                                raise RuntimeError("DNS cache miss")
                        print(f"DHCP_DNS_OK cpus={cpus} queries={len(peer.queries)}", flush=True)
                        return
                raise RuntimeError("network test timed out")
            except Exception:
                if serial.exists():
                    print(serial.read_text(errors="replace")[-1400:])
                print(peer.queries)
                raise
            finally:
                vm.terminate()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", required=True, choices=["ata", "nvme"])
    parser.add_argument("--cpus", required=True, type=int, nargs="+", choices=range(1, 33))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="entire-network-") as directory:
        work = Path(directory).resolve()
        run(args, work, args.cpus[0], False, blocked=True)
        for cpus in args.cpus:
            run(args, work, cpus, False)
            run(args, work, cpus, True)


if __name__ == "__main__":
    main()
