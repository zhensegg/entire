"""Check durable rotations across real QEMU restarts, using only private disk copies."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
from tempfile import TemporaryDirectory

from disk_test_image import disk_options


def debugfs(image, command, write=False):
    return subprocess.check_output(["debugfs", *(["-w"] if write else []), "-R", command,
                                    image], cwd=image.parent, stderr=subprocess.PIPE)


def fixture(image, work, fault):
    path = work / "disk.img"
    shutil.copyfile(image, path)
    role = "flood" if fault else "alpha"
    (work / "services").write_text(
        f"alpha logtests id=65503 type=oneshot start=manual timeout=30000 restart=never -- {role}\n"
        "beta logtests id=65504 type=oneshot start=manual timeout=30000 restart=never -- beta\n")
    for command in ("rm /etc/services.conf", "write services /etc/services.conf",
                    "sif /etc/services.conf uid 0", "sif /etc/services.conf mode 0100644"):
        debugfs(path, command, True)
    return path


def boot(args, image, cpus, mode=""):
    kernel = args.fault_kernel if mode in ("logfault", "logbefore", "logafter") else args.kernel
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none",
               "-no-reboot", "-m", "128", "-smp", str(cpus), "-kernel", kernel,
               "-append", f"disk={args.disk} services logtests {mode}",
               "-monitor", "none", "-serial", "stdio", "-nic", "none",
               "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
               *disk_options(str(image).replace(",", ",,"), args.disk)]
    try:
        result = subprocess.run(command, timeout=100, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
    except subprocess.TimeoutExpired as e:
        print((e.stdout or b"")[-1200:])
        raise
    if mode in ("logbefore", "logafter"):
        if result.returncode != 37:
            raise RuntimeError(f"rotation cut not reached: {result.returncode} {result.stdout[-300:]!r}")
        return
    marker = {"logfault": b"LOG_RETRY_OK", "logverify": b"LOG_REBOOT_OK",
              "": b"LOG_ROTATION_OK"}[mode]
    output = result.stdout
    if (result.returncode != 33 or marker not in output or
            f"entire: cpus={cpus}".encode() not in output.splitlines() or
            b"stderr ASYNC-STDERR" not in output):
        print(output[:800], output[-1400:])
        raise RuntimeError(f"journal guest failed cpus={cpus} mode={mode} exit={result.returncode}")
    subprocess.run(["e2fsck", "-fn", image], check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.PIPE)
    return output


def crc32c(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    return crc ^ 0xffffffff


def read_log(image, name):
    parts = []
    for slot in range(4):
        content = debugfs(image, f"cat /var/log/{name}.{slot}.log")
        if not content:
            continue
        header, _, body = content.partition(b"\n")
        match = re.fullmatch(rb"# entire-v1 ([0-9a-f]{16}) ([0-9a-f]{8})", header)
        if not match or len(content) > 16384 or not body.endswith(b"\n"):
            raise RuntimeError(f"bad segment {name} {slot}")
        gen, crc = (int(value, 16) for value in match.groups())
        if (gen - 1) % 4 != slot or crc != crc32c(header[:-8] + body):
            raise RuntimeError(f"bad generation or checksum {name} {slot}")
        parts.append((gen, body))
    parts.sort()
    if not parts or [g for g, _ in parts] != list(range(max(1, parts[-1][0] - 3), parts[-1][0] + 1)):
        raise RuntimeError(f"broken rotation for {name}")
    return parts[-1][0], b"".join(body for _, body in parts)


def check(args, work, cpus, fault):
    image = fixture(args.image, work, fault)
    output = boot(args, image, cpus, "logfault" if fault else "")
    listing = debugfs(image, "ls -p /var/log")
    if len(re.findall(rb"/100600/0/0/(?:system|svc-alpha|svc-beta)\.[0-3]\.log/", listing)) != 12:
        raise RuntimeError(f"unexpected files or permissions: {listing!r}")
    gen, alpha = read_log(image, "svc-alpha")
    _, beta = read_log(image, "svc-beta")
    _, system = read_log(image, "system")
    if fault:
        status = re.search(rb"service alpha generation=\d+ written=(\d+) queued=0 dropped=(\d+)", output)
        losses = re.findall(rb"logger queue overflow dropped=(\d+)", alpha)
        if not status or not losses:
            raise RuntimeError("no loss accounting")
        written, dropped = map(int, status.groups())
        # 480 writes, three manager records and one record per reported loss batch.
        if dropped != sum(map(int, losses)) or written + dropped != 483 + len(losses):
            raise RuntimeError("overflow marker and counters disagree")
    else:
        leaders = re.findall(rb"pid=(\d+) manager alpha started uid ", system)
        if len(set(leaders)) != 3 or len(leaders) != 3 or gen <= 4 or b"manager alpha start 0" in alpha:
            raise RuntimeError("missing restart or retention window did not move")
        # Every restart gets a new PID. Only the prefix of this history can
        # disappear when the oldest slot is reused.
        expected = [(pid, i) for pid in leaders for i in range(160)]
        actual = [(pid, int(i)) for pid, i in
                  re.findall(rb"pid=(\d+) stdout (\d{3})a{156}\n", alpha)]
        if len(actual) < 160 or actual != expected[-len(actual):]:
            raise RuntimeError(f"missing, reordered or duplicate alpha writes: {len(actual)}")
    workers = sorted(map(int, re.findall(rb"stdout WORKER-(\d+)-END\n", beta)))
    if (workers != list(range(cpus)) or beta.count(b"stderr ASYNC-STDERR\n") != 1 or
            beta.count(rb"stderr CHILD\x0aFAKE\x1b\x00END") != 1 or b"\nFAKE" in beta or
            b"WORKER-" in alpha + system or b"manager beta exit status 0" not in system):
        raise RuntimeError(f"mixed, lost or duplicated records: {beta!r} {system!r}")
    boot(args, image, cpus, "logverify")
    if (read_log(image, "svc-beta")[1] != beta or read_log(image, "svc-alpha")[1] != alpha or
            read_log(image, "system")[1].count(b"kernel boot Entire") != 2):
        raise RuntimeError("reboot lost previous logs")
    print(f"LOG_{'FAULT' if fault else 'LOAD'}_OK cpus={cpus} generations={gen}", flush=True)
    if fault:
        # Keep a valid header and length, change only one byte of the payload.
        slot = "/var/log/system.0.log"
        data = bytearray(debugfs(image, f"cat {slot}"))
        data[-2] ^= 1
        (work / "damaged").write_bytes(data)
        for command in (f"rm {slot}", f"write damaged {slot}", f"sif {slot} uid 0",
                        f"sif {slot} gid 0", f"sif {slot} mode 0100600"):
            debugfs(image, command, True)
        if debugfs(image, f"cat {slot}") != data:
            raise RuntimeError("failed to prepare damaged slot")
        boot(args, image, cpus, "logverify")
        if (read_log(image, "system")[1].count(b"kernel boot Entire") != 1 or
                read_log(image, "svc-beta")[1] != beta or read_log(image, "svc-alpha")[1] != alpha):
            raise RuntimeError("damaged slot was used or affected another stream")
        print("LOG_CRC_RECOVERY_OK", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", choices=("nvme", "ata"), required=True)
    parser.add_argument("--cpus", type=int, choices=range(1, 33), nargs="+", required=True)
    parser.add_argument("--fault-kernel")
    parser.add_argument("--ext4", action="store_true")
    args = parser.parse_args()
    with TemporaryDirectory(prefix="entire-log-") as directory:
        work = Path(directory).resolve()
        for cpus in args.cpus:
            check(args, work, cpus, False)
        if args.fault_kernel:
            check(args, work, args.cpus[0], True)
            if args.ext4:
                for mode, generation in (("logbefore", 4), ("logafter", 5)):
                    image = fixture(args.image, work, False)
                    boot(args, image, args.cpus[0], mode)
                    output = boot(args, image, args.cpus[0], "logverify")
                    marker = (b"ext4: discarded incomplete transaction" if mode == "logbefore"
                              else b"ext4: replayed committed transaction")
                    if marker not in output.splitlines():
                        raise RuntimeError(f"missing journal recovery marker after {mode}")
                    gen, data = read_log(image, "svc-alpha")
                    if gen != generation or (b"manager alpha start 0" in data) != (gen == 4):
                        raise RuntimeError(f"incorrect rotation after {mode}: {gen}")
                    print(f"LOG_POWER_CUT_OK {mode} generation={gen}", flush=True)


if __name__ == "__main__":
    main()
