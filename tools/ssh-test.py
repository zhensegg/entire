"""Verify the SSH operator service against OpenSSH in a disposable QEMU guest."""

import argparse
import base64
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

from disk_test_image import disk_options

CURVE = "ecdsa-sha2-nistp256"


def install(disk, work, source, name, mode, uid=0):
    for cmd in (f"rm /etc/{name}", f"write {source} /etc/{name}",
                f"sif /etc/{name} uid {uid}", f"sif /etc/{name} gid 0",
                f"sif /etc/{name} mode {mode}"):
        subprocess.run(["debugfs", "-w", "-R", cmd, disk], check=True,
                       cwd=work, capture_output=True)


def credentials(work):
    for name in ("host", "operator", "stranger"):
        subprocess.run(["ssh-keygen", "-q", "-t", "ecdsa", "-b", "256", "-m", "PEM",
                        "-N", "", "-f", work / name], check=True)
    subprocess.run([os.getenv("OPENSSL", "openssl"), "ec", "-in", work / "host", "-param_enc", "named_curve", "-outform", "DER",
                    "-out", work / "host.der"], check=True, capture_output=True)
    if not (work / "host.der").stat().st_size:
        raise RuntimeError("set OPENSSL to OpenSSL 3 to encode the named-curve host key")
    shutil.copyfile(work / "operator.pub", work / "public-only.pub")
    kind, blob, *_ = (work / "operator.pub").read_text().split()
    if kind != CURVE:
        raise RuntimeError("unexpected operator key format")
    (work / "authorized").write_bytes(base64.b64decode(blob, validate=True))


def exercise(args, work, cpus):
    disk, serial = work / "disk.img", work / "serial"
    serial.unlink(missing_ok=True)
    shutil.copyfile(args.image, disk)
    manifest = (Path(__file__).resolve().parents[1] / "src/etc/services.conf").read_text()
    units = [line.replace("start=manual", "start=auto") if line.split()[:1] == ["ssh"]
             else line for line in manifest.splitlines()]
    (work / "services").write_text("\n".join(units) + "\n")
    (work / "firewall").write_text("default in drop\ndefault out allow\n"
        "allow in any state=established\nallow in tcp state=new dport=8022\n")
    install(disk, work, "host.der", "ssh-host.der", "0100400", 65530)
    install(disk, work, "authorized", "ssh-operator.pub", "0100644")
    install(disk, work, "services", "services.conf", "0100644")
    install(disk, work, "firewall", "firewall.conf", "0100600")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    pin = work / "known"
    pin.write_text(f"[127.0.0.1]:{port} " +
                   " ".join((work / "host.pub").read_text().split()[:2]) + "\n")

    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none", "-m", "128",
               "-cpu", "max", "-smp", str(cpus), "-no-reboot", "-serial", f"file:{serial}",
               "-monitor", "none", "-kernel", args.kernel,
               "-append", f"disk={args.disk} services", "-device", "e1000,netdev=n",
               "-netdev", f"user,id=n,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:8022",
               *disk_options(str(disk).replace(",", ",,"), args.disk)]
    with subprocess.Popen(command) as vm:
        def ssh(cmd=None, *, identity="operator", user="operator", pinfile=pin, input=None,
                password_only=False, options=()):
            auth = "password,keyboard-interactive" if password_only else "publickey"
            command = ["ssh", "-F", "/dev/null", "-T", "-p", str(port),
                       "-oBatchMode=yes", "-oStrictHostKeyChecking=yes", "-oIdentitiesOnly=yes",
                       f"-oUserKnownHostsFile={pinfile}", "-oGlobalKnownHostsFile=/dev/null",
                       f"-oPreferredAuthentications={auth}", "-oConnectTimeout=12",
                       "-i", work / identity, *options, f"{user}@127.0.0.1"]
            if cmd is not None:
                command.append(cmd)
            return subprocess.run(command, input=input or "", text=True, capture_output=True, timeout=25)

        def good(cmd, expected):
            result = ssh(cmd)
            if result.returncode or expected not in result.stdout:
                raise RuntimeError(f"{cmd!r}: status {result.returncode} {result.stdout!r} {result.stderr!r}")

        def state(expected):
            until = time.monotonic() + 15
            while time.monotonic() < until:
                result = ssh("svc status queue")
                if not result.returncode and f"queue {expected} " in result.stdout:
                    return result.stdout
                time.sleep(.1)
            raise RuntimeError(f"queue did not become {expected}: {result.stdout!r} {result.stderr!r}")

        try:
            until = time.monotonic() + 25
            while vm.poll() is None and time.monotonic() < until:
                out = serial.read_bytes() if serial.exists() else b""
                if b"sshd: ready port=8022\n" in out and f"entire: cpus={cpus}\n".encode() in out:
                    break
                time.sleep(.05)
            else:
                raise RuntimeError("SSH service did not start")

            for opts in ({"identity": "stranger"}, {"identity": "public-only.pub"},
                         {"user": "root"}, {"password_only": True}):
                result = ssh("svc list", **opts)
                if result.returncode != 255 or "Permission denied" not in result.stderr:
                    raise RuntimeError(f"authentication bypass or protocol error: {result}")
            wrong_pin = work / "wrong"
            wrong_pin.write_text(f"[127.0.0.1]:{port} " +
                                 " ".join((work / "stranger.pub").read_text().split()[:2]) + "\n")
            result = ssh("svc list", pinfile=wrong_pin)
            if result.returncode != 255 or "Host key verification failed" not in result.stderr:
                raise RuntimeError("client accepted incorrect server pin")

            result = ssh("sftp", options=("-s",))
            if result.returncode != 255 or "subsystem request failed" not in result.stderr:
                raise RuntimeError(f"SFTP subsystem was not rejected: {result}")
            result = ssh(options=("-W", "127.0.0.1:8080"))
            if result.returncode != 255 or "forwarding failed" not in result.stderr:
                raise RuntimeError(f"TCP forwarding was not rejected: {result}")

            good("svc list", "ssh running")
            result = ssh(input="svc status queue\nexit\n")
            if result.returncode or "Entire service console" not in result.stdout or "queue stopped" not in result.stdout:
                raise RuntimeError(f"interactive operator console failed: {result}")
            result = ssh("svc list ; whoami")
            if result.returncode != 2 or "Use svc" not in result.stdout:
                raise RuntimeError("arbitrary command was not rejected")
            good("svc start queue", "accepted")
            before = state("running")
            good("svc restart queue", "accepted")
            until = time.monotonic() + 15
            while time.monotonic() < until:
                if state("running") != before:
                    break
            else:
                raise RuntimeError("queue PID did not change")
            good("svc stop queue", "accepted")
            state("stopped")
            print(f"SSH_AUTH_AND_SERVICE_CONTROL_OK cpus={cpus}", flush=True)
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-2300:])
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
    with tempfile.TemporaryDirectory(prefix="entire-ssh-") as directory:
        work = Path(directory).resolve()
        credentials(work)
        for cpus in args.cpus:
            exercise(args, work, cpus)


if __name__ == "__main__":
    main()
