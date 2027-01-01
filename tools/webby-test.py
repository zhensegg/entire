"""Load and drain the imported Webby server in a disposable QEMU guest."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

from disk_test_image import disk_options

GET = b"GET /health HTTP/1.1\r\nHost: localhost\r\n"


def install_firewall(disk):
    policy = disk.parent / "firewall.conf"
    policy.write_text("default in drop\ndefault out allow\n"
                      "allow in any state=established\nallow in tcp state=new dport=8081\n")
    for cmd in ("rm /etc/firewall.conf", "write firewall.conf /etc/firewall.conf",
                "sif /etc/firewall.conf mode 0100600"):
        subprocess.run(["debugfs", "-w", "-R", cmd, disk], check=True,
                       cwd=disk.parent, capture_output=True)


def exercise(args, work, cpus):
    disk, serial = work / "disk.img", work / "console"
    serial.unlink(missing_ok=True)
    shutil.copyfile(args.image, disk)
    install_firewall(disk)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    addr = ("127.0.0.1", port)
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none", "-m", "128",
               "-smp", str(cpus), "-no-reboot", "-serial", f"file:{serial}", "-monitor", "stdio",
               "-kernel", args.kernel, "-append", f"disk={args.disk} services",
               "-device", "e1000,netdev=n", "-netdev",
               f"user,id=n,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:8081",
               *disk_options(str(disk).replace(",", ",,"), args.disk)]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL) as vm:
        def wait(marker, count=1):
            until = time.monotonic() + 25
            while vm.poll() is None and time.monotonic() < until:
                if serial.exists() and serial.read_bytes().count(marker) >= count:
                    return
                time.sleep(.04)
            raise RuntimeError(f"missing console marker {marker!r}")

        def monitor(line):
            vm.stdin.write((line + "\n").encode())
            vm.stdin.flush()

        def enter(line, submit=True):
            keys = {" ": "spc", "\n": "ret", "/": "slash", ">": "shift-dot", "S": "shift-s"}
            for c in line + ("\n" if submit else ""):
                hold = 110 if cpus >= 24 else 20
                monitor(f"sendkey {keys.get(c, c)} {hold}")
                time.sleep(.17 if cpus >= 24 else .08 if cpus >= 16 else .055)

        def fetch(method, path, status, body):
            client = http.client.HTTPConnection(*addr, timeout=12)
            try:
                client.request(method, path)
                reply = client.getresponse()
                if (reply.status != status or reply.read() != body or
                        reply.getheader("Server") != "Webby"):
                    raise RuntimeError(f"unexpected Webby response for {method} {path}")
            finally:
                client.close()

        def rejected(wire, timeout=5, allow_timeout=False):
            try:
                with socket.create_connection(addr, timeout=timeout) as raw:
                    raw.sendall(wire)
                    if raw.recv(4096):
                        raise RuntimeError("unexpected response to rejected connection")
            except (ConnectionResetError, ConnectionRefusedError, BrokenPipeError):
                pass
            except TimeoutError:
                if not allow_timeout:
                    raise

        try:
            wait(f"entire: cpus={cpus}\n".encode())
            wait(b"entire: login started")
            time.sleep(.4)
            enter("root")
            time.sleep(.2)
            enter(args.password)
            time.sleep(.4)
            enter("whoami > /dev/ttyS0")
            wait(b"\nroot\n")
            enter("svc start webby")
            wait(b"webby: ready port=8081\n")
            fetch("GET", "/", 200, b"Webby on Zhensegg Entire\n")
            fetch("HEAD", "/health", 200, b"")
            fetch("GET", "/unknown", 404, b"not found\n")
            fetch("PUT", "/", 405, b"method not allowed\n")
            def request(i):
                # Stagger the connection burst at the host forwarding socket.
                time.sleep((i % 12) * .004)
                fetch("GET", "/health", 200, b"ok\n")

            with ThreadPoolExecutor(max_workers=12) as pool:
                list(pool.map(request, range(192)))
            for headers in (b"Content-Length: 1\r\n", b"Transfer-Encoding: chunked\r\n",
                            b"Content-Length: 0\r\nContent-Length: 0\r\n",
                            b"Bad\0Header: x\r\n", b"X: " + b"a"*4096 + b"\r\n"):
                rejected(GET + headers + b"\r\n")
            fetch("GET", "/health", 200, b"ok\n")

            enter("svc restart webby", submit=False)
            with socket.create_connection(addr, timeout=8) as active:
                active.sendall(GET)
                time.sleep(.20)
                enter("")
                wait(b"webby: draining\n")
                rejected(GET + b"\r\n", timeout=.35, allow_timeout=True)
                active.sendall(b"\r\n")
                with http.client.HTTPResponse(active) as reply:
                    reply.begin()
                    if reply.status != 200 or reply.read() != b"ok\n":
                        raise RuntimeError("accepted request did not complete during restart")
            wait(b"webby: drained\n")
            wait(b"webby: ready port=8081\n", count=2)
            fetch("GET", "/health", 200, b"ok\n")
            enter("svc stop webby")
            wait(b"webby: drained\n", count=2)
            enter("svc status webby > /dev/ttyS0")
            wait(b"webby  stopped  pid=0  attempts=2  failures=0  exit=0")
            monitor("quit")
            if vm.wait(timeout=10) != 0:
                raise RuntimeError("guest shutdown failed")
            print(f"WEBBY_LOAD_DRAIN_OK cpus={cpus} requests=192", flush=True)
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-1800:])
            raise
        finally:
            if vm.poll() is None:
                vm.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image", type=Path)
    parser.add_argument("--disk", required=True, choices=["ata", "nvme"])
    parser.add_argument("--cpus", required=True, type=int, nargs="+", choices=range(1, 33))
    args = parser.parse_args()
    args.password = (args.image.parent / "root-password.txt").read_text().strip()
    if len(args.password) != 24 or not set(args.password) <= set("0123456789abcdef"):
        raise RuntimeError("an unlocked development image is required")
    with tempfile.TemporaryDirectory(prefix="entire-webby-") as directory:
        for cpus in args.cpus:
            exercise(args, Path(directory), cpus)


if __name__ == "__main__":
    main()
