"""Boot the service profile with the guest port forwarded to local clients."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import socket
import subprocess
from tempfile import TemporaryDirectory
import time

from disk_test_image import disk_options


def exchange(address, first, count):
    # QEMU terminates loopback TCP before forwarding to the guest. Stage
    # connections through its small host listen queue, then release all
    # incomplete requests together, including clients beyond the worker cap.
    with ExitStack() as stack:
        batch = []
        for i in range(first, first + count):
            path = "/health" if i % 3 else "/missing"
            client = stack.enter_context(socket.create_connection(address, timeout=15))
            client.sendall(f"GET {path} HTTP/1.1\r\nHost: localhost\r\n".encode())
            batch.append((i, client))
            time.sleep(0.005)
        for _, client in reversed(batch):
            client.sendall(b"\r\n")
        for i, client in batch:
            with client.makefile("rb") as stream:
                response = stream.read(4096)
            headers, separator, body = response.partition(b"\r\n\r\n")
            status, expected = (b"200 OK", b"ok\n") if i % 3 else (b"404 Not Found", b"")
            if not separator or not headers.startswith(b"HTTP/1.1 " + status + b"\r\n") or body != expected:
                raise RuntimeError(f"request {i}: unexpected reply {response[:160]!r}")


def test(vm, log, address, count, cpus):
    def wait_for(marker):
        deadline = time.monotonic() + 60
        while vm.poll() is None and time.monotonic() < deadline:
            if log.exists() and marker in log.read_bytes().splitlines():
                return
            time.sleep(0.02)
        raise RuntimeError(f"service did not report {marker!r}")

    for marker in (b"SERVER_FD_LIMIT", b"SERVER_DROP_CQE", b"SERVER_FORCE_CLOSE"):
        wait_for(marker)
        with socket.create_connection(address, timeout=15) as client:
            if client.recv(1):
                raise RuntimeError(f"unexpected data during {marker!r}")
    wait_for(b"healthd: ready port=8080 uid=65534")
    wait_for(f"entire: cpus={cpus}".encode())
    print("SERVER_READY", flush=True)
    with socket.create_connection(address, timeout=15) as large:
        large.sendall(b"x" * 2048)
        with large.makefile("rb") as stream:
            if not stream.read(4096).startswith(b"HTTP/1.1 431 "):
                raise RuntimeError("request size limit not enforced")
    # A quiet client must expire while its siblings make progress.
    with socket.create_connection(address, timeout=15) as idle:
        idle.sendall(b"GET /hea")
        exchange(address, 1, 1)
        if idle.recv(1):
            raise RuntimeError("incomplete request received a response")
    print("SERVER_TIMEOUT_OK", flush=True)
    for first in range(0, count, 24):
        exchange(address, first, min(24, count - first))
    exchange(address, 1, 1)
    serial = log.read_bytes()
    if (vm.poll() is not None or serial.count(b"restart_ms=") != 1 or
            serial.count(b"exit=42 restart_ms=250") != 1 or serial.count(b"healthd: ready") != 1):
        raise RuntimeError("unexpected service restart count")
    print(f"SERVER_LOAD_OK requests={count}", flush=True)


def check_boot_options(command, disk):
    position = command.index("-append") + 1
    for option in ("service=", "service=../healthd", "service=one service=two",
                   "service=" + "z" * 32, "service.cpu=50", "service=x service.cpu=0",
                   "service=x service.cpu=3201", "service=x service.memory=4294967296",
                   "service=x service.fds=2", "service=x service.fds=8 service.fds=9",
                   "service=x service.memory=-1", "service=x service.fd=4"):
        probe = command + ["-serial", "stdio"]
        probe[position] = f"disk={disk} {option}"
        result = subprocess.run(probe, capture_output=True, timeout=30)
        if result.returncode != 35 or b"entire: invalid service configuration" not in result.stdout:
            raise RuntimeError(f"invalid selector accepted: {option}")
    print("SERVER_BOOT_OPTIONS_OK", flush=True)


def check_quotas(command, disk, cpus):
    percent = 50 if cpus == 1 else 150
    probe = command + ["-serial", "stdio"]
    probe[command.index("-append") + 1] = (
        f"disk={disk} service.cpu={percent} service=quotatests quotatests "
        "service.memory=4 service.fds=12")
    result = subprocess.run(probe, capture_output=True, timeout=60)
    if result.returncode != 33 or not all(
            f"QUOTA_{resource}_OK".encode() in result.stdout for resource in ("CPU", "MEMORY", "FDS")):
        print(result.stdout.decode(errors="replace")[-2048:])
        raise RuntimeError(f"quota test failed ({result.returncode}): {result.stderr!r}")
    print(f"SERVER_QUOTAS_OK cpu={percent} memory=4 fds=12", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", choices=("nvme", "ata"), required=True)
    parser.add_argument("--cpus", type=int, choices=range(1, 33), required=True)
    parser.add_argument("--count", type=int, default=128)
    parser.add_argument("--run", action="store_true")
    args = parser.parse_args()
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = 8080 if args.run else sock.getsockname()[1]
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none",
               "-no-reboot", "-snapshot", "-m", "128", "-smp", str(args.cpus),
               "-kernel", args.kernel, "-append", f"disk={args.disk} service=healthd" +
               ("" if args.run else " servertests"), "-monitor", "none",
               "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
               "-device", "e1000,netdev=u0", "-netdev",
               f"user,id=u0,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:8080",
               *disk_options(args.image.replace(",", ",,"), args.disk)]
    if args.run:
        for key, minimum, maximum in (("cpu", 1, args.cpus * 100), ("memory", 1, 2**32 - 1),
                                      ("fds", 3, 2**31 - 1)):
            name = "SERVICE_" + key.upper()
            value = os.getenv(name)
            if value is None:
                continue
            if (not value.isascii() or not value.isdecimal() or len(value) > 10 or
                    not minimum <= int(value) <= maximum):
                parser.error(f"{name} must be an integer in {minimum}..{maximum}")
            command[command.index("-append") + 1] += f" service.{key}={value}"
        print("GET http://127.0.0.1:8080/health", flush=True)
        os.execvp(command[0], command + ["-serial", "stdio"])
    check_boot_options(command, args.disk)
    check_quotas(command, args.disk, args.cpus)
    command[command.index("-append") + 1] += (
        f" service.cpu={100 * args.cpus} service.memory=64 service.fds=64")
    with TemporaryDirectory(prefix="entire-service-") as workdir:
        log = Path(workdir) / "serial"
        with subprocess.Popen(command + ["-serial", f"file:{log}"]) as vm:
            try:
                test(vm, log, ("127.0.0.1", port), args.count, args.cpus)
            except Exception:
                if log.exists():
                    print(log.read_text(errors="replace")[-4096:])
                raise
            finally:
                vm.kill()


if __name__ == "__main__":
    main()
