"""Load Webby and Queue, control services over SSH and reboot a crashed guest."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing, contextmanager
import http.client
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import subprocess
from tempfile import TemporaryDirectory
import time

from disk_test_image import disk_options
from guest_log import debugfs, read_log
from ssh_test_support import credentials, install, pin_host, ssh

SERVICES = {"health": 8080, "webby": 8081, "queue": 8082, "ssh": 8022}
REQUESTS = 192
TASKS = tuple(f"job-{i:02}" for i in range(40))
LAST = "at-crash"
INCOMPLETE_HTTP = b"GET /health HTTP/1.1\r\nHost: localhost\r\n"


def configure(image, work):
    disk = work / "disk.img"
    shutil.copyfile(image, disk)
    manifest = debugfs(disk, "cat /etc/services.conf").decode()
    units = [line.replace("start=manual", "start=auto") if line.split()[:1] in
             (["ssh"], ["queue"], ["webby"]) else line for line in manifest.splitlines()]
    (work / "services").write_text("\n".join(units) + "\n")
    # Keep the stock firewall's default action and add only the test listeners.
    policy = debugfs(disk, "cat /etc/firewall.conf").decode().rstrip() + "\n"
    policy += "".join(f"allow in tcp state=new dport={SERVICES[name]}\n"
                      for name in ("webby", "queue", "ssh"))
    (work / "firewall").write_text(policy)
    install(disk, work, "host.der", "ssh-host.der", "0100400", 65530)
    install(disk, work, "authorized", "ssh-operator.pub", "0100644")
    install(disk, work, "services", "services.conf", "0100644")
    install(disk, work, "firewall", "firewall.conf", "0100600")
    return disk


def free_ports():
    with ExitStack() as stack:
        ports = {}
        for name in SERVICES:
            listener = stack.enter_context(socket.socket())
            listener.bind(("127.0.0.1", 0))
            ports[name] = listener.getsockname()[1]
        return ports


@contextmanager
def boot(args, cpus, disk, serial):
    ports = free_ports()
    pin_host(disk.parent, ports["ssh"])
    forwards = ",".join(f"hostfwd=tcp:127.0.0.1:{port}-:{SERVICES[name]}"
                        for name, port in ports.items())
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"),
               "-display", "none", "-m", "128", "-cpu", "max", "-smp", str(cpus),
               "-no-reboot", "-serial", f"file:{serial}", "-monitor", "stdio",
               "-kernel", args.kernel, "-append", f"disk={args.disk} services",
               "-device", "e1000,netdev=n", "-netdev", f"user,id=n,restrict=on,{forwards}",
               *disk_options(str(disk).replace(",", ",,"), args.disk, ",cache=writeback")]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL) as vm:
        try:
            markers = (f"entire: cpus={cpus}", "entire: root=ext4 data=journal",
                       "healthd: ready port=8080", "webby: ready port=8081",
                       "queued: ready port=8082", "sshd: ready port=8022")
            deadline = time.monotonic() + 40
            while vm.poll() is None and time.monotonic() < deadline:
                log = serial.read_text(errors="replace") if serial.exists() else ""
                if all(marker in log for marker in markers):
                    break
                time.sleep(.05)
            else:
                raise RuntimeError(f"boot incomplete ({serial.name})")
            yield vm, ports
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-3500:], flush=True)
            raise
        finally:
            if vm.poll() is None:
                vm.kill()
                vm.wait(timeout=10)


def request(port, method, path, status, body, server=None):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        connection.request(method, path)
        with connection.getresponse() as reply:
            data = reply.read()
            if (reply.status != status or data != body or
                    (server and reply.getheader("Server") != server)):
                raise RuntimeError(f"{method} {path}: expected {status} {body!r}, "
                                   f"got {reply.status} {data[:160]!r}")
    except (OSError, http.client.HTTPException) as error:
        raise RuntimeError(f"{method} {path} on localhost:{port}: {error}") from error
    finally:
        connection.close()


def webby(port):
    request(port, "GET", "/health", 200, b"ok\n", "Webby")


def enqueue(port, name):
    request(port, "POST", f"/tasks/{name}", 201, b"queued\n")


def dequeue(port, name):
    request(port, "GET", "/tasks", 200, name.encode())
    request(port, "DELETE", f"/tasks/{name}", 204, b"")


def svc(work, port, command):
    reply = ssh(work, port, f"svc {command}")
    if reply.returncode:
        raise RuntimeError(f"svc {command}: {reply.returncode} {reply.stdout!r} {reply.stderr!r}")
    return reply.stdout


def action(work, port, command):
    if svc(work, port, command) != "accepted\n":
        raise RuntimeError(f"no acknowledgement for svc {command}")


def await_service(work, port, name, state, old_pid=None):
    deadline = time.monotonic() + 15
    output = ""
    while time.monotonic() < deadline:
        output = svc(work, port, f"status {name}")
        match = re.fullmatch(rf"{name} {state} pid=(\d+) exit=-?\d+\n", output)
        if match and int(match[1]) != old_pid:
            return int(match[1])
        time.sleep(.1)
    raise RuntimeError(f"{name} did not reach {state}: {output!r}")


def queue_load(port):
    request(port, "GET", "/tasks", 204, b"")
    for task in TASKS[:8]:
        enqueue(port, task)
        dequeue(port, task)
    for task in TASKS:
        enqueue(port, task)
    request(port, "GET", "/tasks", 200, TASKS[0].encode())


def load(work, ports):
    ssh_port = ports["ssh"]
    initial = await_service(work, ssh_port, "health", "running")

    def get(index):
        time.sleep((index % 8) * .004)
        webby(ports["webby"])

    with ThreadPoolExecutor(max_workers=9) as pool:
        queue = pool.submit(queue_load, ports["queue"])
        http = [pool.submit(get, i) for i in range(REQUESTS)]
        action(work, ssh_port, "restart health")
        await_service(work, ssh_port, "health", "running", old_pid=initial)
        queue.result()
        for result in http:
            result.result()


def crash(vm, ports):
    # One full enqueue races the crash. The client never reads its result,
    # so recovery may legitimately include or omit it, after the known prefix.
    with socket.create_connection(("127.0.0.1", ports["webby"]), timeout=10) as http, \
            socket.create_connection(("127.0.0.1", ports["queue"]), timeout=10) as queue:
        http.sendall(INCOMPLETE_HTTP)
        queue.sendall(f"POST /tasks/{LAST} HTTP/1.1\r\nHost: localhost\r\n"
                      "Content-Length: 0\r\n\r\n".encode())
        vm.kill()
        if vm.wait(timeout=10) != -signal.SIGKILL:
            raise RuntimeError("QEMU did not exit via SIGKILL")


def recover(work, ports):
    ssh_port, queue_port = ports["ssh"], ports["queue"]
    listing = svc(work, ssh_port, "list")
    for service in SERVICES:
        if f"{service} running " not in listing:
            raise RuntimeError(f"missing recovered service {service}: {listing!r}")
    webby(ports["webby"])
    action(work, ssh_port, "stop health")
    await_service(work, ssh_port, "health", "stopped")
    action(work, ssh_port, "start health")
    await_service(work, ssh_port, "health", "running")
    queue_pid = await_service(work, ssh_port, "queue", "running")
    action(work, ssh_port, "restart queue")
    await_service(work, ssh_port, "queue", "running", old_pid=queue_pid)

    for task in TASKS:
        dequeue(queue_port, task)
    with closing(http.client.HTTPConnection("127.0.0.1", queue_port, timeout=15)) as connection:
        connection.request("GET", "/tasks")
        with connection.getresponse() as reply:
            tail = reply.status, reply.read()
    if tail == (200, LAST.encode()):
        dequeue(queue_port, LAST)
    elif tail != (204, b""):
        raise RuntimeError(f"unexpected queue tail after replay: {tail!r}")
    request(queue_port, "GET", "/tasks", 204, b"")
    enqueue(queue_port, "after-reboot")
    dequeue(queue_port, "after-reboot")
    return tail[0] == 200


def exercise(args, work, cpus):
    disk = configure(args.image, work)
    with boot(args, cpus, disk, work / "before.serial") as (vm, ports):
        load(work, ports)
        print(f"SERVER_COMBINED_LOAD_OK disk={args.disk} cpus={cpus} "
              f"webby_requests={REQUESTS} acknowledged_tasks={len(TASKS)}", flush=True)
        crash(vm, ports)
    # Boot the original crashed image directly. No host fsck or repair first.
    with boot(args, cpus, disk, work / "after.serial") as (vm, ports):
        tail = recover(work, ports)
        vm.stdin.write(b"quit\n")
        vm.stdin.flush()
        if vm.wait(timeout=10) != 0:
            raise RuntimeError("QEMU failed to exit after recovery")

    checked = subprocess.run(["e2fsck", "-fn", disk], capture_output=True, text=True)
    if checked.returncode:
        raise RuntimeError(f"Ext4 check after guest recovery failed:\n{checked.stdout}{checked.stderr}")
    _, system = read_log(disk, "system")
    _, health = read_log(disk, "svc-health")
    _, queue = read_log(disk, "svc-queue")
    if (system.count(b"kernel boot Entire") != 2 or b"manager health restart " not in system or
            b"manager health restart " not in health or b"manager health stop " not in health or
            b"manager queue restart " not in queue):
        raise RuntimeError("could not read both boots and service history from persistent logs")
    print(f"SERVER_CRASH_RECOVERY_OK disk={args.disk} cpus={cpus} crash_enqueue={int(tail)}",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image", type=Path)
    parser.add_argument("--disk", required=True, choices=["ata", "nvme"])
    parser.add_argument("--cpus", required=True, type=int, nargs="+", choices=range(1, 33))
    args = parser.parse_args()
    for cpus in args.cpus:
        with TemporaryDirectory(prefix="entire-server-recovery-") as directory:
            work = Path(directory).resolve()
            credentials(work)
            exercise(args, work, cpus)


if __name__ == "__main__":
    main()
