"""Build fresh x86-64 images, then run isolated regression and protection checks."""

import argparse
import http.client
import socket
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from disk_test_image import disk_options

ROOT = Path(__file__).resolve().parents[1]
SUITES = (
    ("smoketest", (128,)),
    ("springio", (16, 128)),
    ("preempttests", (16, 128)),
    ("scopetests", (16, 128)),
    ("mntests", (16, 128)),
    ("springtests", (16, 128)),
    ("threadtests", (16, 128)),
    ("longmode", (16, 128, 5120)),
    ("alltests", (16, 128, 384)),
    ("ttytests", (128,)),
    ("filetests", (128, 5120)),
    ("vfstests", (128,)),
    ("slowdisk", (128,)),
    ("diskoutage", (128,)),
    ("diskfaults", (16, 128)),
    ("nettests", (128, 5120)),
    ("netstress", (128,)),
    ("stress64", (16, 128, 5120)),
    ("identitytests", (128,)),
    ("xmtests", (128,)),
)


def console_test(build, command=None, *, reuse=False, version=None, disk="ata", cpus=1, managed=False):
    # Only use the credential generated in this invocation's private directory.
    password = (build / "root-password.txt").read_text(encoding="ascii").strip()
    if len(password) != 24 or not set(password) <= set("0123456789abcdef"):
        raise RuntimeError("unexpected test credential format")
    serial = build / "console.log"
    serial.unlink(missing_ok=True)
    network = ["-nic", "none"]
    options = "disk=" + disk
    if managed:
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        network = ["-device", "e1000,netdev=u0", "-netdev",
                   f"user,id=u0,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:8080"]
        options += " services"
    command = command or [
        os.environ.get("ENTIRE_QEMU", "qemu-system-x86_64"), "-m", "128", "-display", "none", "-no-reboot",
        "-smp", str(cpus), "-monitor", "stdio", "-serial", f"file:{serial}", *network,
        "-kernel", build.parent / "kernel.bin", "-snapshot", "-append", options,
        *disk_options(str(build / "entire.img").replace(",", ",,"), disk),
    ]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL) as vm:
        deadline = time.monotonic() + 90

        def wait_for(line, count=1):
            while vm.poll() is None and time.monotonic() < deadline:
                if serial.exists() and serial.read_bytes().splitlines().count(line) >= count:
                    return
                time.sleep(0.05)
            raise RuntimeError("missing console marker " + line.decode())

        def enter(command, submit=True):
            keys = {" ": "spc", "\n": "ret", "/": "slash", ">": "shift-dot",
                    "|": "shift-backslash", "S": "shift-s"}
            for c in command + ("\n" if submit else ""):
                vm.stdin.write(f"sendkey {keys.get(c, c)} 20\n".encode("ascii"))
                vm.stdin.flush()
                time.sleep(0.055)

        try:
            wait_for(b"entire: x86_64 long mode active")
            wait_for(b"entire: login started")
            enter("root")
            enter(password)
            enter("whoami > /dev/ttyS0")
            wait_for(b"root")
            enter("fetch > /dev/ttyS0")
            if not reuse:
                enter("echo console64 > bootfile")
            enter("cat bootfile | cat > /dev/ttyS0")
            wait_for(b"console64")
            output = serial.read_bytes()
            if b"Zhensegg Entire (x86_64)" not in output:
                raise RuntimeError("fetch did not report x86_64")
            if version is not None and f"Entire {version}\n".encode() not in output:
                raise RuntimeError(f"fetch did not report Entire {version}")
            if managed:
                wait_for(b"healthd: ready port=8080 uid=65534")
                enter("svc status health > /dev/ttyS0")
                wait_for(b"requires network (done)")
                enter("svc restart network", submit=False)
                with socket.create_connection(("127.0.0.1", port), timeout=5) as active:
                    active.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\n")
                    time.sleep(.15)
                    enter("")
                    # The partial request is already in a worker. Probe a
                    # second connection before completing its headers.
                    time.sleep(.20)
                    with socket.create_connection(("127.0.0.1", port), timeout=2) as late:
                        late.settimeout(.18)
                        try:
                            late.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n")
                            if b"HTTP/1.1" in late.recv(4096):
                                raise RuntimeError("service admitted a request while draining")
                        except (TimeoutError, ConnectionResetError, BrokenPipeError):
                            pass
                    active.sendall(b"\r\n")
                    reply = http.client.HTTPResponse(active)
                    reply.begin()
                    if reply.status != 200 or reply.read() != b"ok\n":
                        raise RuntimeError("in-flight request did not drain before restart")
                wait_for(b"healthd: ready port=8080 uid=65534", 2)
                enter("logs sync")
                enter("logs service health > /dev/ttyS0")
                enter("echo logsread > /dev/ttyS0")
                wait_for(b"logsread")
                records = serial.read_bytes()
                if (records.count(b" manager health ready uid 65534") != 2 or
                        b" manager health exit status " not in records):
                    raise RuntimeError("health service log missing restart history")
            enter("exit")
            wait_for(b"entire: login started", 2)
            if managed:
                # The login session must not own or terminate the service.
                for _ in range(32):
                    client = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
                    try:
                        client.request("GET", "/health")
                        response = client.getresponse()
                        if response.status != 200 or response.read() != b"ok\n":
                            raise RuntimeError("health check failed after logout")
                    finally:
                        client.close()
                if serial.read_bytes().splitlines().count(b"healthd: ready port=8080 uid=65534") != 2:
                    raise RuntimeError("unexpected service restart on logout")
            vm.stdin.write(b"quit\n")
            vm.stdin.flush()
            if vm.wait(timeout=10) != 0:
                raise RuntimeError("QEMU failed to shut down")
        finally:
            if vm.poll() is None:
                vm.kill()
                vm.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cpus", type=int, choices=range(1, 33), default=1)
    parser.add_argument("--disk", choices=("ata", "nvme"), default="ata")
    args = parser.parse_args()
    qemu = os.environ.get("ENTIRE_QEMU", "qemu-system-x86_64")
    subprocess.run([qemu, "--version"], check=True)
    failures = []
    passed = 0
    with tempfile.TemporaryDirectory(prefix="entire-audit-") as workdir:
        build = Path(workdir)
        for fs in ("ext2", "ext4"):
            for locked in (1, 0):
                subprocess.run(["make", "-s", f"BUILD_DIR={build}", f"FS={fs}",
                                f"LOCK_ROOT={locked}", "all"], cwd=ROOT, check=True)
        recovery = subprocess.run(["make", "-s", f"BUILD_DIR={build}",
                                   f"DISK={args.disk}", f"CPUS={args.cpus}", "ext4-check"], cwd=ROOT)
        if recovery.returncode:
            failures.append("Ext4 journal recovery")
        else:
            passed += 1
        try:
            console_test(build / "ext4", disk=args.disk, cpus=args.cpus)
            print("PASS console login, pipe, logout", flush=True)
            passed += 1
        except (OSError, RuntimeError) as error:
            print(f"FAIL console: {error}", flush=True)
            failures.append("console")

        try:
            console_test(build / "ext4", disk=args.disk, cpus=args.cpus, managed=True)
            print("PASS service control, restart and HTTP after logout", flush=True)
            passed += 1
        except (OSError, RuntimeError, http.client.HTTPException) as error:
            print(f"FAIL managed console: {error}", flush=True)
            failures.append("managed console")

        server = subprocess.run(
            [sys.executable, "tools/server-test.py", build / "kernel.bin",
             build / "ext4" / "entire-locked.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if server.returncode:
            failures.append("supervised TCP service")
        else:
            passed += 1
            print("PASS supervised TCP service", flush=True)

        manager = subprocess.run(
            [sys.executable, "tools/service-test.py", build / "kernel.bin",
             build / "ext4" / "entire-locked.img", "--disk", args.disk,
             "--cpus", str(args.cpus), "--invalid"], cwd=ROOT,
        )
        if manager.returncode:
            failures.append("service manager")
        else:
            passed += 1
            print("PASS service manager", flush=True)

        logs = subprocess.run(
            [sys.executable, "tools/log-test.py", build / "kernel.bin",
             build / "ext4" / "entire-locked.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if logs.returncode:
            failures.append("persistent logs")
        else:
            passed += 1
            print("PASS log rotation and reboot", flush=True)

        webby = subprocess.run(
            [sys.executable, "tools/webby-test.py", build / "kernel.bin",
             build / "ext4" / "entire.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if webby.returncode:
            failures.append("Webby HTTP port")
        else:
            passed += 1
            print("PASS imported Webby HTTP server, load and graceful restart", flush=True)

        queue = subprocess.run(
            [sys.executable, "tools/queue-test.py", build / "kernel.bin",
             build / "ext4" / "entire.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if queue.returncode:
            failures.append("durable task queue")
        else:
            passed += 1
            print("PASS queue acknowledgements and recovery", flush=True)

        ssh = subprocess.run(
            [sys.executable, "tools/ssh-test.py", build / "kernel.bin",
             build / "ext4" / "entire-locked.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if ssh.returncode:
            failures.append("SSH operator service")
        else:
            passed += 1
            print("PASS SSH key authentication and service control", flush=True)

        firewall = subprocess.run(
            [sys.executable, "tools/firewall-test.py", build / "kernel.bin",
             build / "ext4" / "entire-locked.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if firewall.returncode:
            failures.append("IPv4 firewall")
        else:
            passed += 1
            print("PASS IPv4 firewall and policy recovery", flush=True)

        network = subprocess.run(
            [sys.executable, "tools/network-test.py", build / "kernel.bin",
             build / "ext4" / "entire-locked.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if network.returncode:
            failures.append("DHCP and DNS")
        else:
            passed += 1
            print("PASS DHCP lease lifecycle and DNS resolver", flush=True)

        tls = subprocess.run(
            [sys.executable, "tools/tls-test.py", build / "kernel.bin",
             build / "ext4" / "entire-locked.img", "--disk", args.disk,
             "--cpus", str(args.cpus)], cwd=ROOT,
        )
        if tls.returncode:
            failures.append("TLS")
        else:
            passed += 1
            print("PASS TLS client, HTTPS service and mutual authentication", flush=True)

        # Keep network peers sequential. Each guest uses its own snapshot or
        # disposable disk copy. A failure must not hide later suite results.
        for suite, sizes in SUITES:
            for mib in sizes:
                # Exercise a failed first password insertion as well as replacement.
                locked = suite == "diskfaults" and mib == 16
                root = build if suite == "diskfaults" else build / "ext4"
                image = "entire-locked.img" if locked else "entire.img"
                case = f"{suite} {mib} MiB" + (" locked" if locked else "")
                timeout = 300 if suite in ("identitytests", "stress64") else 120
                result = subprocess.run(
                    [sys.executable, "tools/qemu-test.py", suite, build / "kernel.bin",
                     root / image, "--memory", str(mib),
                     "--timeout", str(timeout), "--disk", args.disk, "--cpus", str(args.cpus)], cwd=ROOT,
                )
                if result.returncode:
                    failures.append(case)
                    print("FAIL", case, flush=True)
                else:
                    passed += 1
                    print("PASS", case, flush=True)

    print(f"Audit: {passed} passed, {len(failures)} failed")
    for case in failures:
        print(f"Failed: {case}")
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
