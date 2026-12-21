"""Run Entire's Ring 3 SIMD tests on Bochs and optionally on QEMU TCG."""

import argparse
from collections import Counter
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
PREFIX = os.environ.get("CROSS_COMPILE", "x86_64-elf-" if sys.platform == "darwin"
                        else "x86_64-linux-gnu-")


def make_floppy(work):
    kernel = (work / "kernel.bin").read_bytes()
    if not 32 <= len(kernel) <= 0x80000:
        raise ValueError("test loader needs a kernel between 32 bytes and 512 KiB")
    magic, flags, checksum, header, base, end, bss, entry = struct.unpack_from("<8I", kernel)
    if (magic != 0x1badb002 or flags != 0x10002 or (magic + flags + checksum) % (1 << 32)
            or header != base or base != 0x100000 or end - base != len(kernel)
            or not base <= entry < end <= bss <= (127 << 20)):
        raise ValueError("expected Entire's flat x86-64 Multiboot image")
    sectors = (len(kernel) + 511) // 512
    subprocess.run([PREFIX + "as", "--64", "--defsym", f"SECTORS={sectors}",
                    ROOT / "tools/xm-boot.S", "-o", "boot.o"], cwd=work, check=True)
    subprocess.run([PREFIX + "ld", "-m", "elf_x86_64", "-Ttext", "0x7c00", "--oformat",
                    "binary", "boot.o", "-o", "boot.bin"], cwd=work, check=True)
    boot = (work / "boot.bin").read_bytes()
    if len(boot) != 512 or boot[-2:] != b"\x55\xaa":
        raise ValueError("invalid test boot sector")
    (work / "boot.img").write_bytes((boot + kernel).ljust(1474560, b"\0"))


def passed(serial):
    print(serial, end="", flush=True)
    lines = serial.splitlines()
    return ("XMTEST_OK" in lines and "ALLTESTS_EXIT status=0" in lines
            and "[FAIL]" not in serial)


def bochs(work, share):
    print("=== Bochs ===", flush=True)
    # Use private copies. The kernel may write to the root disk during boot.
    shutil.copyfile(work / "entire-locked.img", work / "disk.img")
    for name in ("BIOS-bochs-latest", "VGABIOS-lgpl-latest.bin"):
        shutil.copyfile(share / name, work / name)
    (work / "bochsrc").write_text("""\
megs: 128
cpu: model=corei7_haswell_4770, ips=50000000
display_library: nogui
romimage: file=BIOS-bochs-latest
vgaromimage: file=VGABIOS-lgpl-latest.bin
clock: sync=none
boot: floppy
floppya: 1_44=boot.img, status=inserted
ata0-master: type=disk, path=disk.img, mode=flat, cylinders=256, heads=16, spt=32
com1: enabled=1, mode=file, dev=serial.log
log: bochs.log
panic: action=fatal
""")
    serial = work / "serial.log"
    with (work / "console.log").open("w") as log, subprocess.Popen(
            ["bochs", "-q", "-f", "bochsrc"], cwd=work, stdin=subprocess.DEVNULL,
            stdout=log, stderr=subprocess.STDOUT) as vm:
        try:
            deadline = time.monotonic() + 90
            while vm.poll() is None and time.monotonic() < deadline:
                # The guest halts after writing QEMU's debug-exit port on Bochs.
                if serial.exists() and re.search(rb"ALLTESTS_EXIT status=-?\d+\r?\n",
                                                 serial.read_bytes()):
                    break
                time.sleep(0.05)
        finally:
            if vm.poll() is None:
                vm.kill()
                vm.wait()
    if serial.exists():
        output = serial.read_text(errors="replace")
        if "ALLTESTS_EXIT status=" in output:
            return passed(output)
        print(output)
    for name in ("console.log", "bochs.log"):
        if (work / name).exists():
            print((work / name).read_text(errors="replace")[-1500:])
    return False


def qemu(work):
    print("=== QEMU TCG ===", flush=True)
    vm = subprocess.run([
        os.environ.get("ENTIRE_QEMU", "qemu-system-x86_64"), "-accel", "tcg", "-cpu", "qemu64", "-m", "128",
        "-boot", "a", "-snapshot", "-drive", "file=boot.img,format=raw,if=floppy",
        "-drive", "file=entire-locked.img,format=raw,if=ide", "-serial", "stdio",
        "-monitor", "none", "-display", "none", "-nic", "none", "-no-reboot",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1", "-d", "int", "-D", "irq.log",
    ], cwd=work, timeout=90, stdout=subprocess.PIPE, text=True)
    vectors = Counter()
    user_xm = 0
    with (work / "irq.log").open() as log:
        for line in log:
            match = re.match(r"\s*\d+:\s+v=([0-9a-fA-F]+)\s", line)
            if match:
                vector = int(match[1], 16)
                vectors[vector] += 1
                if vector == 19 and " i=0 cpl=3 " in line:
                    user_xm += 1
    print(f"Interrupt trace recorded {user_xm} user #XM and {vectors[128]} int 0x80 entries")
    return (passed(vm.stdout) and vm.returncode == 33 and
            vectors[19] == user_xm == 4 and vectors[128] == 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compare", action="store_true", help="also run QEMU TCG")
    parser.add_argument("--share", type=Path, default=os.environ.get("BXSHARE"),
                        help="Bochs firmware directory (defaults to BXSHARE)")
    args = parser.parse_args()
    if not args.share:
        parser.error("set BXSHARE or pass --share with the Bochs firmware directory")
    if not shutil.which("bochs"):
        parser.error("bochs must be on PATH")
    with tempfile.TemporaryDirectory(prefix="entire-xm-") as directory:
        work = Path(directory)
        subprocess.run(["make", "-s", f"BUILD_DIR={work}",
                        "FS=ext4", "LOCK_ROOT=1", "all"], cwd=ROOT, check=True)
        (work / "ext4" / "entire-locked.img").rename(work / "entire-locked.img")
        if (work / "entire-locked.img").stat().st_size != 64 << 20:
            raise ValueError("Bochs disk geometry requires a 64 MiB image")
        make_floppy(work)
        ok = bochs(work, args.share)
        if args.compare:
            qemu_ok = qemu(work)
            ok = ok and qemu_ok
        return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
