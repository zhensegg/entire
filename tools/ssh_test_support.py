"""Disposable credentials and the pinned OpenSSH client used by guest tests."""

import base64
import os
import shutil
import subprocess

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
    subprocess.run([os.getenv("OPENSSL", "openssl"), "ec", "-in", work / "host",
                    "-param_enc", "named_curve", "-outform", "DER", "-out", work / "host.der"],
                   check=True, capture_output=True)
    if not (work / "host.der").stat().st_size:
        raise RuntimeError("set OPENSSL to OpenSSL 3 to encode the named-curve host key")
    shutil.copyfile(work / "operator.pub", work / "public-only.pub")
    kind, blob, *_ = (work / "operator.pub").read_text().split()
    if kind != CURVE:
        raise RuntimeError("unexpected operator key format")
    (work / "authorized").write_bytes(base64.b64decode(blob, validate=True))


def pin_host(work, port):
    pin = work / "known"
    pin.write_text(f"[127.0.0.1]:{port} " +
                   " ".join((work / "host.pub").read_text().split()[:2]) + "\n")


def ssh(work, port, cmd=None, *, identity="operator", user="operator", pinfile=None, input=None,
        password_only=False, options=()):
    auth = "password,keyboard-interactive" if password_only else "publickey"
    command = ["ssh", "-F", "/dev/null", "-T", "-p", str(port),
               "-oBatchMode=yes", "-oStrictHostKeyChecking=yes", "-oIdentitiesOnly=yes",
               f"-oUserKnownHostsFile={pinfile or work / 'known'}", "-oGlobalKnownHostsFile=/dev/null",
               f"-oPreferredAuthentications={auth}", "-oConnectTimeout=12",
               "-i", work / identity, *options, f"{user}@127.0.0.1"]
    if cmd is not None:
        command.append(cmd)
    return subprocess.run(command, input=input or "", text=True, capture_output=True, timeout=25)
