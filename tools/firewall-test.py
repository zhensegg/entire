"""Exercise the IPv4 filter on private guest disks and loopback QEMU forwards."""

import argparse
import http.client
import os
from pathlib import Path
import shutil
import socket
import subprocess
from tempfile import TemporaryDirectory
import time

from disk_test_image import disk_options


def port(kind):
    with socket.socket(type=kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def exercise(vm, serial, tcp, udp):
    def wait(marker):
        deadline = time.monotonic() + 40
        while vm.poll() is None and time.monotonic() < deadline:
            if serial.exists() and marker in serial.read_bytes().splitlines():
                return
            time.sleep(0.02)
        raise RuntimeError(f"missing marker {marker!r}")

    with socket.socket(type=socket.SOCK_DGRAM) as sender:
        # SLIRP accepts the host connection before the guest sees the SYN.
        # Require both a guest drop counter and absence of an HTTP reply.
        for marker in (b"FW_DROP_READY", b"FW_REPLY_READY"):
            wait(marker)
            with socket.create_connection(("127.0.0.1", tcp), timeout=3) as client:
                client.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n")
                if marker == b"FW_DROP_READY":
                    sender.sendto(b"deny", ("127.0.0.1", udp))
                client.settimeout(0.2)
                try:
                    if client.recv(1):
                        raise RuntimeError("HTTP response during drop policy")
                except (TimeoutError, ConnectionResetError):
                    pass
        wait(b"FW_ALLOW_READY")
        for _ in range(32):
            client = http.client.HTTPConnection("127.0.0.1", tcp, timeout=5)
            try:
                client.request("GET", "/health")
                response = client.getresponse()
                if response.status != 200 or response.read() != b"ok\n":
                    raise RuntimeError("unexpected health response")
            finally:
                client.close()
        for _ in range(16):
            sender.sendto(b"pass", ("127.0.0.1", udp))


def boot(args, cpus, disk, mode, marker):
    serial = disk.parent / "serial"
    serial.unlink(missing_ok=True)
    tcp, udp = port(socket.SOCK_STREAM), port(socket.SOCK_DGRAM)
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none",
               "-m", "128", "-smp", str(cpus), "-no-reboot", "-monitor", "none",
               "-kernel", args.kernel, "-serial", f"file:{serial}",
               "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
               "-append", f"disk={args.disk} services fwtests {mode}",
               "-device", "e1000,netdev=u0", "-netdev",
               f"user,id=u0,restrict=on,hostfwd=tcp:127.0.0.1:{tcp}-:8080,"
               f"hostfwd=udp:127.0.0.1:{udp}-:7878",
               *disk_options(str(disk).replace(",", ",,"), args.disk)]
    with subprocess.Popen(command) as vm:
        try:
            if not mode:
                exercise(vm, serial, tcp, udp)
            code = vm.wait(timeout=45)
            lines = serial.read_bytes().splitlines()
            if code != 33 or marker not in lines or f"entire: cpus={cpus}".encode() not in lines:
                raise RuntimeError(f"guest failed status={code}, cpus={cpus}, mode={mode}")
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-2000:])
            raise
        finally:
            if vm.poll() is None:
                vm.kill()
    subprocess.run(["e2fsck", "-fn", disk], check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.PIPE)
    print(f"{marker.decode()} cpus={cpus}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", choices=("nvme", "ata"), required=True)
    parser.add_argument("--cpus", type=int, choices=range(1, 33), nargs="+", required=True)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="entire-fw-") as work:
        disk = Path(work) / "disk.img"
        for cpus in args.cpus:
            shutil.copyfile(args.image, disk)
            boot(args, cpus, disk, "", b"FW_TRAFFIC_OK")
            journal = b"".join(subprocess.check_output(
                ["debugfs", "-R", f"cat /var/log/system.{slot}.log", disk],
                stderr=subprocess.PIPE) for slot in range(4))
            if b"kernel fw out drop " not in journal or b"firewall saved and activated" not in journal:
                raise RuntimeError("firewall events missing from the system journal")
            boot(args, cpus, disk, "fwverify", b"FW_REBOOT_OK")
        for cmd in ("sif /etc/firewall.conf mode 0100666", "rm /etc/firewall.conf"):
            subprocess.run(["debugfs", "-w", "-R", cmd, disk], check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            boot(args, args.cpus[0], disk, "fwlocked", b"FW_LOCKDOWN_OK")
        invalid = Path(work) / "invalid"
        invalid.write_text("default in allow\ndefault out allow\nallow in tcp dport=0\n")
        for cmd in ("write invalid /etc/firewall.conf", "sif /etc/firewall.conf uid 0",
                    "sif /etc/firewall.conf gid 0", "sif /etc/firewall.conf mode 0100600"):
            subprocess.run(["debugfs", "-w", "-R", cmd, disk], check=True, cwd=work,
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        boot(args, args.cpus[0], disk, "fwlocked", b"FW_LOCKDOWN_OK")


if __name__ == "__main__":
    main()
