"""Exercise queue acknowledgements across VM crashes and backup restore."""

import argparse
from contextlib import contextmanager
import http.client
import os
import re
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

from disk_test_image import disk_options
from queue_backup import STATE, debugfs, export, restore


def setup(image, template, work):
    shutil.copyfile(image, template)
    debugfs(template, work, "dump /etc/services.conf manifest-original")
    (work / "manifest").write_text(
        (work / "manifest-original").read_text().replace(
            "queued   id=65531   type=notify   start=manual", "queued   id=65531   type=notify")
    )
    (work / "firewall").write_text("default in drop\ndefault out allow\n"
                                 "allow in any state=established\n"
                                 "allow in tcp state=new dport=8082\n")
    for path, file, mode in (("services.conf", "manifest", "0100644"),
                             ("firewall.conf", "firewall", "0100600")):
        dest = f"/etc/{path}"
        for cmd in (f"rm {dest}", f"write {file} {dest}", f"sif {dest} uid 0", f"sif {dest} gid 0",
                    f"sif {dest} mode {mode}"):
            debugfs(template, work, cmd, write=True)


@contextmanager
def guest(args, image, serial, invalid=False, fault=None):
    serial.unlink(missing_ok=True)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    path = str(image).replace(",", ",,")
    if fault is not None:
        config = image.with_suffix(".conf")
        config.write_text(f'[inject-error]\nevent = "write_aio"\nsector = "{fault}"\n'
                          'iotype = "write"\nerrno = "5"\nimmediately = "on"\n')
        path = f'blkdebug:{str(config).replace(",", ",,")}:{path}'
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none", "-m", "128",
               "-smp", str(args.cpus), "-no-reboot", "-serial", f"file:{serial}", "-monitor", "stdio",
               "-kernel", args.kernel, "-append", f"disk={args.disk} services",
               "-device", "e1000,netdev=n", "-netdev",
               f"user,id=n,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:8082",
               *disk_options(path, args.disk, ",werror=report")]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL) as vm:
        try:
            until = time.monotonic() + 30
            ready = b"queued: ready port=8082\n"
            expected = b"queued: invalid or unreadable snapshot\n" if invalid else ready
            while vm.poll() is None and time.monotonic() < until:
                log = serial.read_bytes() if serial.exists() else b""
                if expected in log and f"entire: cpus={args.cpus}\n".encode() in log:
                    break
                time.sleep(.05)
            else:
                raise RuntimeError(f"missing marker {expected!r}")
            if invalid and ready in log:
                raise RuntimeError("queue started with invalid state")
            yield port, vm
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-2000:])
            raise
        finally:
            if vm.poll() is None:
                vm.kill()


def request(port, method, path, status, body=None):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        connection.request(method, path)
        reply = connection.getresponse()
        data = reply.read()
        if reply.status != status or (body is not None and body != data):
            raise RuntimeError(f"{method} {path}: expected {status} {body!r}, got {reply.status} {data!r}")
    finally:
        connection.close()


def shutdown(vm):
    vm.stdin.write(b"quit\n")
    vm.stdin.flush()
    if vm.wait(timeout=10) != 0:
        raise RuntimeError("QEMU shutdown failed")


def console_send(vm, command, submit=True):
    keys = {" ": "spc", "\n": "ret", "/": "slash", ">": "shift-dot", "S": "shift-s"}
    for c in command + ("\n" if submit else ""):
        vm.stdin.write(f"sendkey {keys.get(c, c)} 20\n".encode())
        vm.stdin.flush()
        time.sleep(.075)


def wait_serial(serial, marker):
    until = time.monotonic() + 10
    while time.monotonic() < until:
        if marker in serial.read_bytes():
            return
        time.sleep(.05)
    raise RuntimeError(f"missing console marker {marker!r}")


def graceful(args, restored, serial):
    password = (Path(args.image).parent / "root-password.txt").read_text().strip()
    if not re.fullmatch(r"[a-f0-9]{24}", password):
        raise ValueError("the test requires an unlocked development image")
    with guest(args, restored, serial) as (port, vm):
        request(port, "POST", "/tasks/last", 201)
        wait_serial(serial, b"entire: login started")
        time.sleep(.3)
        console_send(vm, "root")
        time.sleep(.2)
        console_send(vm, password)
        time.sleep(.3)
        console_send(vm, "whoami > /dev/ttyS0")
        wait_serial(serial, b"\nroot\n")
        console_send(vm, "svc stop queue", submit=False)
        with socket.create_connection(("127.0.0.1", port), timeout=5) as conn:
            conn.sendall(b"DELETE /tasks/last HTTP/1.1\r\nHost: localhost\r\n")
            time.sleep(.20)
            console_send(vm, "")
            wait_serial(serial, b"queued: draining\n")
            conn.sendall(b"\r\n")
            response = http.client.HTTPResponse(conn)
            response.begin()
            if response.status != 204:
                raise RuntimeError("active request did not commit while draining")
            response.close()
        wait_serial(serial, b"queued: drained\n")
        shutdown(vm)
    with guest(args, restored, serial) as (port, vm):
        request(port, "GET", "/tasks", 204)
        shutdown(vm)
    print("QUEUE_GRACEFUL_COMMIT_OK", flush=True)


def exercise(args, work):
    template, disk, serial = work / "template.img", work / "disk.img", work / "console"
    setup(args.image, template, work)
    shutil.copyfile(template, disk)
    with guest(args, disk, serial) as (port, vm):
        request(port, "GET", "/tasks", 204)
        for task in ("first", "second", "third"):
            request(port, "POST", "/tasks/" + task, 201)
        request(port, "POST", "/tasks/second", 200)
        request(port, "DELETE", "/tasks/third", 409)
        request(port, "POST", "/tasks/" + "a"*49, 404)
        request(port, "GET", "/tasks", 200, b"first")
        vm.kill()
        vm.wait(timeout=10)
    with guest(args, disk, serial) as (port, vm):
        request(port, "GET", "/tasks", 200, b"first")
        request(port, "DELETE", "/tasks/first", 204)
        vm.kill()
        vm.wait(timeout=10)
    with guest(args, disk, serial) as (port, vm):
        request(port, "GET", "/tasks", 200, b"second")
        request(port, "POST", "/tasks/fourth", 201)
        shutdown(vm)
    print("QUEUE_CRASH_RECOVERY_OK", flush=True)

    backup, restored = work / "queue.backup", work / "restored.img"
    export(disk, backup)
    restore(backup, template, restored)
    with guest(args, restored, serial) as (port, vm):
        for task in ("second", "third", "fourth"):
            request(port, "GET", "/tasks", 200, task.encode())
            request(port, "DELETE", "/tasks/" + task, 204)
        request(port, "GET", "/tasks", 204)
        shutdown(vm)
    print("QUEUE_BACKUP_RESTORE_OK", flush=True)
    graceful(args, restored, serial)

    fault_disk = work / "fault.img"
    shutil.copyfile(template, fault_disk)
    directory_block = int(debugfs(fault_disk, work, "bmap /var/queue 0").stdout.strip())
    # The standard image has 4 KiB blocks. Fail the home write to the
    # queue directory while the guest is trying to create its temp file.
    with guest(args, fault_disk, serial, fault=directory_block * 8) as (port, vm):
        request(port, "POST", "/tasks/uncommitted", 503, b"storage error\n")
        shutdown(vm)
    with guest(args, fault_disk, serial) as (port, vm):
        request(port, "GET", "/tasks", 204)
        request(port, "POST", "/tasks/recovered", 201)
        request(port, "GET", "/tasks", 200, b"recovered")
        shutdown(vm)
    print("QUEUE_WRITE_FAILURE_OK", flush=True)

    damaged = work / "damaged.img"
    shutil.copyfile(template, damaged)
    (work / "broken").write_bytes(backup.read_bytes() + b"x")
    for cmd in (f"rm {STATE}", f"write broken {STATE}", f"sif {STATE} uid 65531",
                f"sif {STATE} gid 65531", f"sif {STATE} mode 0100600"):
        debugfs(damaged, work, cmd, write=True)
    with guest(args, damaged, serial, invalid=True) as (_, vm):
        shutdown(vm)
    try:
        restore(work / "broken", template, work / "should-not-exist.img")
    except ValueError:
        pass
    else:
        raise RuntimeError("restored a broken snapshot")
    print("QUEUE_CORRUPTION_REJECTED", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", required=True, choices=["ata", "nvme"])
    parser.add_argument("--cpus", required=True, type=int, choices=range(1, 33))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="entire-queue-") as directory:
        exercise(args, Path(directory))


if __name__ == "__main__":
    main()
