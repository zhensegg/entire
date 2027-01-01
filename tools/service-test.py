"""Exercise the service manager against disposable QEMU disks."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory

from disk_test_image import disk_options

CONFIG = """# Deliberately reverse the diamond and mix independent services.
leaf servicetests id=65503 type=notify requires=left,right memory=8 fds=16 stop_timeout=1300 -- leaf
left servicetests id=65504 type=notify requires=base memory=6 fds=14 stop_timeout=400 -- left
right servicetests id=65505 type=notify requires=base memory=6 fds=14 stop_timeout=400 -- right
base servicetests id=65506 type=notify requires=once cpu=75 memory=4 fds=12 stop_timeout=400 -- base
once servicetests id=65507 type=oneshot -- once
load servicetests id=65508 type=notify memory=16 fds=12 stop_timeout=400 -- load
silent servicetests id=65509 type=notify timeout=200 restart=never -- silent
blocked servicetests id=65510 requires=silent -- blocked
fail servicetests id=65511 restart=on-failure retries=2 -- fail
bad missing id=65512 restart=never
manual servicetests id=65513 start=manual type=notify memory=6 fds=14 stop_timeout=400 -- manual
"""

INVALID = (
    "a hello id=65503 requires=b\nb hello id=65504 requires=a",
    "a hello id=65503 requires=missing",
    "a hello id=65503\na hello id=65504",
    "a hello id=65503\nb hello id=65503",
    "a hello id=0",
    "a hello id=65503 memory=4294967296",
    "a hello id=65503 fds=4 fds=5",
    "a hello id=65503 stop_timeout=0",
    "a hello id=65503 stop_timeout=3600001",
    "a ../hello id=65503",
    "a hello id=65503 type=oneshot restart=always",
    "a hello id=65503\0b hello id=65504",
)


def fixture(image, work, config, mode="0100644"):
    path = work / "disk.img"
    shutil.copyfile(image, path)
    (work / "services").write_text(config)
    for command in ("rm /etc/services.conf", "write services /etc/services.conf",
                    "sif /etc/services.conf uid 0", "sif /etc/services.conf mode " + mode):
        subprocess.run(["debugfs", "-w", "-R", command, path], cwd=work, check=True,
                       capture_output=True)
    return path


def probe(args, image, cpus, valid):
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none",
               "-no-reboot", "-snapshot", "-m", "128", "-smp", str(cpus),
               "-kernel", args.kernel, "-append", f"disk={args.disk} services servicetests",
               "-monitor", "none", "-serial", "stdio", "-nic", "none",
               "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
               *disk_options(str(image).replace(",", ",,"), args.disk)]
    try:
        result = subprocess.run(command, timeout=360 if args.sustained else 100, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
    except subprocess.TimeoutExpired as e:
        print((e.stdout or b"").decode(errors="replace")[-2000:])
        raise
    output = result.stdout
    if valid:
        markers = (b"MANAGER_POLICY_OK", b"MANAGER_CRASH_CASCADE_OK",
                   b"MANAGER_CONTROL_OK", b"MANAGER_DRAIN_OK", b"MANAGER_SMP_CLEANUP_OK", b"requires left")
        ok = (result.returncode == 33 and all(m in output for m in markers)
              and f"entire: cpus={cpus}".encode() in output.splitlines())
    else:
        ok = (result.returncode == 35 and b"service manager startup failed" in output and
              b"service manager started" not in output)
    if not ok:
        print(output.decode(errors="replace")[-3000:])
        raise RuntimeError(f"manager check failed on {cpus} CPUs (exit {result.returncode})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", choices=("nvme", "ata"), required=True)
    parser.add_argument("--cpus", type=int, choices=range(1, 33), nargs="+", required=True)
    parser.add_argument("--invalid", action="store_true")
    parser.add_argument("--sustained", action="store_true")
    args = parser.parse_args()
    with TemporaryDirectory(prefix="entire-manager-") as directory:
        work = Path(directory).resolve()
        if args.invalid:
            for config in INVALID:
                probe(args, fixture(args.image, work, config), 1, False)
            probe(args, fixture(args.image, work, CONFIG, "0100666"), 1, False)
            # Exercise bit 31 of the graph by moving the shared one-shot
            # prerequisite to the very last slot in a full configuration.
            units = CONFIG.splitlines()
            once = next(line for line in units if line.startswith("once "))
            units.remove(once)
            units.extend(f"spare{i} hello id={i} start=manual" for i in range(65514, 65535))
            full = "\n".join([*units, once, ""])
            probe(args, fixture(args.image, work, full), 1, True)
            probe(args, fixture(args.image, work, full + "overflow hello id=65503"), 1, False)
            print("MANAGER_CONFIG_OK", flush=True)
        config = CONFIG.replace("-- load", "-- sustained") if args.sustained else CONFIG
        image = fixture(args.image, work, config)
        for cpus in args.cpus:
            probe(args, image, cpus, True)
            print(f"MANAGER_LOAD_OK cpus={cpus}", flush=True)


if __name__ == "__main__":
    main()
