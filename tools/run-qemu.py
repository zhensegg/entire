"""Prepare and run the Zhensegg Entire x86-64 QEMU release image."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

QEMU = os.environ.get("ENTIRE_QEMU", "qemu-system-x86_64")
STATE_DIR = "vm-x86_64"
VM_ABI = b"x86_64-syscall\n"


def provision(package, state):
    if state.exists():
        if not (state / "entire.img").is_file():
            raise RuntimeError(f"Incomplete VM directory: {state}")
        marker = state / "architecture"
        if not marker.is_file() or marker.read_bytes() != VM_ABI:
            raise RuntimeError(f"Unrecognized or incompatible VM in {state}. "
                               "Choose a new --state-dir for the native syscall ABI.")
        return

    debugfs = shutil.which("debugfs")
    if debugfs is None:
        raise RuntimeError("Install e2fsprogs and add debugfs to PATH before the first launch.")
    state.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=state.parent) as work:
        staging = Path(work) / "vm"
        staging.mkdir(mode=0o700)
        shutil.copyfile(package / "entire.img", staging / "entire.img")
        subprocess.run(
            [sys.executable, str(package / "init-credentials.py"), str(staging)],
            check=True, stdout=subprocess.DEVNULL,
        )

        def debug(*args):
            return subprocess.check_output([debugfs, *args, "entire.img"], cwd=staging)

        # The template stays locked. Publish only the validated private copy.
        if debug("-R", "cat /etc/shadow"):
            raise RuntimeError("Expected a release template with an empty password database.")
        for operation in ("rm /etc/shadow", "write shadow /etc/shadow",
                          "sif /etc/shadow uid 0", "sif /etc/shadow gid 0",
                          "sif /etc/shadow mode 0100600"):
            debug("-w", "-R", operation)
        inode = debug("-R", "stat /etc/shadow")
        if (not re.search(rb"Mode:\s+0600\b", inode)
                or not re.search(rb"User:\s+0\s+Group:\s+0\b", inode)
                or debug("-R", "cat /etc/shadow") != (staging / "shadow").read_bytes()):
            raise RuntimeError("Could not provision a private password database.")
        (staging / "shadow").unlink()
        (staging / "architecture").write_bytes(VM_ABI)
        staging.rename(state)
    print(f"Initial root password saved in {state / 'root-password.txt'}", flush=True)


def main():
    package = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--state-dir", type=Path, default=package / STATE_DIR)
    parser.add_argument("--dhcp", action="store_true", help="obtain IPv4 settings by DHCP")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--setup-only", action="store_true", help="prepare the VM without starting QEMU")
    modes.add_argument("--headless", action="store_true",
                       help="use the QEMU monitor on stdin and write COM1 to the VM's console.log")
    args = parser.parse_args()
    state = args.state_dir.absolute()
    os.umask(0o077)

    try:
        if not args.setup_only and shutil.which(QEMU) is None:
            raise RuntimeError(f"Install QEMU and add {QEMU} to PATH.")
        provision(package, state)
        if args.setup_only:
            return 0
        password_file = state / "root-password.txt"
        if password_file.is_file():
            print(f"Login as root. The initial password is in {password_file}.", flush=True)
        disk = str(state / "entire.img").replace(",", ",,")
        command = [
            QEMU, "-cpu", "max", "-name", "Zhensegg Entire", "-m", "128",
            "-kernel", str(package / "kernel.bin"), "-drive", f"file={disk},format=raw,if=ide",
            "-device", "e1000,netdev=u0", "-netdev", "user,id=u0",
        ]
        if args.dhcp:
            command.extend(["-append", "ip=dhcp"])
        if args.headless:
            command.extend(["-display", "none", "-no-reboot", "-monitor", "stdio",
                            "-serial", f"file:{state / 'console.log'}"])
        os.execvp(QEMU, command)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"Entire: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
