"""Run an Entire test mode and require both a guest result and a QEMU status."""

import argparse
import os
import subprocess
import sys
import time
from contextlib import nullcontext
from pathlib import Path
from tempfile import TemporaryDirectory

from disk_test_image import disk_test_image
from net_faults import frame_faults
from net_test_peer import network_peers


def boot(command, mode, marker, disk_options, timeout, extra_markers=(), *, expected_status=33):
    result = subprocess.run(
        command + ["-append", mode] + disk_options, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, timeout=timeout,
    )
    sys.stdout.buffer.write(result.stdout)
    sys.stdout.buffer.flush()
    # isa-debug-exit encodes success (0x10) as (0x10 << 1) | 1.
    lines = result.stdout.splitlines()
    missing = [expected for expected in (marker, *extra_markers) if expected.encode() not in lines]
    if result.returncode != expected_status or missing:
        detail = f", missing {', '.join(missing)}" if missing else ""
        raise RuntimeError(f"{mode}: QEMU exit status {result.returncode}{detail}")


def monitor_test(command, mode, disk_options, timeout, steps, markers):
    with TemporaryDirectory(prefix="entire-monitor-") as workdir:
        log = Path(workdir) / "serial.log"
        with subprocess.Popen(
            command + ["-serial", f"file:{log}", "-monitor", "stdio",
                       "-append", mode] + disk_options,
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
        ) as qemu:
            deadline = time.monotonic() + timeout

            def wait_for(marker):
                while qemu.poll() is None and time.monotonic() < deadline:
                    if log.exists() and marker in log.read_bytes().splitlines():
                        return
                    time.sleep(0.01)
                raise RuntimeError(f"{mode}: guest did not report {marker.decode()}")

            try:
                for marker, action, delay in steps:
                    wait_for(marker)
                    qemu.stdin.write(action + b"\n")
                    qemu.stdin.flush()
                    if delay:
                        time.sleep(delay)
                status = qemu.wait(timeout=max(0, deadline - time.monotonic()))
                lines = log.read_bytes().splitlines()
                if status != 33 or b"ALLTESTS_EXIT status=0" not in lines:
                    raise RuntimeError(f"{mode}: unexpected guest result (QEMU exit status {status})")
                for marker, count in markers.items():
                    if lines.count(marker) != count:
                        raise RuntimeError(f"{mode}: expected {count} occurrences of {marker.decode()}")
            finally:
                if qemu.poll() is None:
                    qemu.kill()
                    qemu.wait()
                if log.exists():
                    sys.stdout.buffer.write(log.read_bytes())
                    sys.stdout.buffer.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", choices=("nvmeprobe", "smoketest", "alltests", "nettests", "netstress", "filetests", "diskfaults", "slowdisk", "diskoutage",
                                         "identitytests", "ttytests", "longmode", "xmtests", "stress64"))
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--timeout", type=float,
                        help="timeout in seconds (default: 30, or 240 for identitytests/stress64)")
    parser.add_argument("--memory", type=int, default=128, help="guest RAM in MiB")
    args = parser.parse_args()
    long_mode = args.test == "longmode"
    mixed = args.test == "stress64"
    if args.timeout is None:
        args.timeout = 240 if mixed or args.test == "identitytests" else 30
    mode, marker = {
        "nvmeprobe": ("nvmeprobe", "NVME_PCI_OK"),
        "xmtests": ("xmtests", "XMTEST_OK"),
        "longmode": ("longmode", "entire: x86_64 long mode active"),
        "diskoutage": ("diskoutage", "ALLTESTS_EXIT status=0"),
        "slowdisk": ("slowdisk", "ALLTESTS_EXIT status=0"),
        "diskfaults": ("diskfaults", "ALLTESTS_EXIT status=0"),
        "filetests": ("filetests", "ALLTESTS_EXIT status=0"),
        "stress64": ("stress64", "ALLTESTS_EXIT status=0"),
        "netstress": ("netstress", "ALLTESTS_EXIT status=0"),
        "nettests": ("nettests", "ALLTESTS_EXIT status=0"),
        "smoketest": ("test_all", "BOOT_SMOKE_OK"),
        "alltests": ("alltests", "ALLTESTS_EXIT status=0"),
        "identitytests": ("identitytests", "ALLTESTS_EXIT status=0"),
        "ttytests": ("ttytests", "TTYTEST_OK"),
    }[args.test]

    stress = args.test == "netstress"
    network_test = mixed or stress or args.test == "nettests"
    network = "user,id=u0" if network_test else "user,id=u0,restrict=on"
    command = [
        os.environ.get("ENTIRE_QEMU", "qemu-system-x86_64"),
        "-display", "none", "-no-reboot", "-m", str(args.memory),
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
        "-kernel", args.kernel,
    ]
    try:
        if args.test == "nvmeprobe":
            command.extend(["-serial", "stdio", "-monitor", "none", "-nic", "none"])
            # An IDE-only guest must take the explicit missing-controller path.
            boot(command, mode, "NVME_PCI_MISSING", ["-snapshot", "-hda", args.image],
                 args.timeout, expected_status=35)
            # Exercise both QEMU topologies without issuing any NVMe I/O yet.
            with disk_test_image(args.image, write_faults=True, transport="nvme") as (faults, clean, verify):
                for options in (clean, faults):
                    boot(command, mode, marker, options, args.timeout)
                verify()
            return 0
        if long_mode:
            command.extend(["-serial", "stdio", "-monitor", "none", "-nic", "none"])
            checks = ["PAGING_PROTECTION_OK", "KERNEL_PAGE_FLAGS_OK", "IDT_TSS_OK", "COW_OK", "MEMORY_OK",
                      "PIT_TIMER_OK", "PREEMPTION_OK", "X87_SSE_CONTEXT_OK",
                      "RING3_OK", "INT80_BLOCKED_OK", "SYSCALL_ABI_OK",
                      "URING_TIMEOUT_OK", "URING_COMPACTION_OK",
                      "EXEC_IO_LIFETIME_OK", "INTERRUPTED_IO_OK", "PROCESS_PERMISSIONS_OK",
                      "FORK_WAIT_OK", "\x1b[92mHello from a user process!\x1b[0m",
                      "ELF64_ARG_OK", "EXEC_OK", "SIGNALS_OK"]
            if args.memory == 16:
                checks.append("COW_OOM_OK")
            if args.memory > 4096:
                checks.append("PHYSICAL_ABOVE_4G_OK")
            boot(command, mode, marker, ["-snapshot", "-hda", args.image], args.timeout, checks)
            return 0
        command.extend(["-device", "e1000,netdev=u0", "-netdev", network])
        if args.test == "diskoutage":
            with disk_test_image(args.image, outage=True) as (drive, failed, verify):
                throttle = b"block_set_io_throttle outage 0 "
                resume = throttle + b"0 0 0 0 0\nsendkey g"
                monitor_test(command, mode, drive, args.timeout, [
                    (b"OUTAGE_READY", throttle + b"1 0 0 0 0\nsendkey r", 0),
                    (b"READ_OUTAGE_DRAINED", resume, 0),
                    (b"WRITE_OUTAGE_READY", throttle + b"0 1 0 0 0\nsendkey w", 0),
                    (b"WRITE_OUTAGE_DRAINED", resume, 0),
                ], {b"ata: device wait timed out": 4, b"OUTAGE_RECOVERED": 2})
                verify()
                monitor_test(command, mode, failed, args.timeout, [
                    (b"OUTAGE_READY", b"sendkey e", 0),
                ], {b"ata: device wait timed out": 0, b"EIO_8192_MEMORY_OK": 1, b"OUTAGE_EIO_OK": 1})
                verify()
            return 0
        if args.test == "ttytests":
            monitor_test(command, mode, ["-snapshot", "-hda", args.image], args.timeout, [
                (b"TTYTEST_FOREGROUND_READY", b"sendkey ctrl-c", 0),
                (b"TTYTEST_IDLE_READY", b"sendkey ctrl-c", 0.25),
                (b"TTYTEST_IDLE_READY", b"sendkey x", 0),
                (b"TTYTEST_PIPELINE_READY", b"sendkey ctrl-c", 0),
            ], {b"TTYTEST_OK": 1})
            return 0
        headless = command + ["-serial", "stdio", "-monitor", "none"]
        peers = network_peers(args.timeout, stress) if network_test else nullcontext()
        faults = frame_faults(args.timeout) if stress else nullcontext([])
        disk_faults = args.test == "diskfaults"
        slow = args.test == "slowdisk"
        if mixed or disk_faults or slow or args.test == "filetests":
            disk = disk_test_image(args.image, disk_faults, slow=slow)
        else:
            disk = nullcontext((["-hda", args.image], None, None))
        if not (mixed or disk_faults or slow):
            headless.append("-snapshot")
        checks = {
            "xmtests": ["[PASS] xm/masked-divide", "[PASS] xm/masked-invalid",
                        "[PASS] xm/unmasked-divide", "[PASS] xm/unmasked-invalid",
                        "[PASS] xm/sticky-exact", "[PASS] xm/sticky-repeat", "[PASS] xm/packed"],
            "nettests": ["SOCKET_ALIAS_OK", "UDP_ROUNDTRIP_OK", "TCP_ROUNDTRIP_OK"],
            "stress64": ["SOCKET_ALIAS_OK", "UDP_ROUNDTRIP_OK", "TCP_ROUNDTRIP_OK",
                         "MIXED_COW_IO_OK", "MIXED_REAP_OK"],
            "netstress": ["UDP_STRESS_OK", "UDP_QUEUE_OK", "TCP_STRESS_OK", "TCP_CONCURRENT_OK"],
            "filetests": ["EXT2_BACKGROUND_IO_OK", "FAT32_BACKGROUND_IO_OK",
                          "EXT2_OFFSETS_OK", "FAT32_OFFSETS_OK"],
            "slowdisk": ["EXT2_SLOW_URING_OK", "FAT32_SLOW_URING_OK"],
            "diskfaults": ["EXT2_WRITE_FAULT_OK", "EXT2_METADATA_WRITE_FAULT_OK",
                           "SHADOW_INODE_WRITE_FAULT_OK", "FAT32_WRITE_FAULT_OK"],
            "alltests": ["[PASS] access/no-search", "[PASS] access/write-setid",
                         "[PASS] fork/cow-oom", "[PASS] uring/timeout", "[PASS] fd/4096-open"],
            "identitytests": ["[PASS] auth/input boundaries and buffer clearing",
                              "[PASS] auth/worker credentials",
                              "[PASS] auth/shadow and system executables protected",
                              "[PASS] auth/login, account creation and password changes under real UID/GID"],
        }.get(args.test, [])
        if args.test in ("smoketest", "filetests", "diskfaults"):
            checks.append("entire: block=ata")
        if args.test == "alltests" and args.memory >= 160:
            checks.append("[PASS] memory/above-128m")
        with disk as (disk_options, remount, check_disk), peers, faults as fault_options:
            boot(headless, mode, marker, disk_options + fault_options, args.timeout, checks)
            if mixed or remount:
                check_disk()
            if slow:
                throttle = b"block_set_io_throttle slowdrive 0 "
                resume = throttle + b"0 0 0 0 0"
                monitor_test(command, mode, remount, args.timeout, [
                    (b"ATA_TIMEOUT_URING_OK", resume, 0),
                    (b"ATA_ARM_READ", throttle + b"64 0 0 0 0\nsendkey r", 0),
                    (b"ATA_READ_TIMEOUT_OK", resume, 0),
                ], {b"ata: device wait timed out": 2, b"ATA_RECOVERY_OK": 1})
                check_disk(recovered=True)
            elif remount:
                boot(headless, "diskremount", marker, remount, args.timeout,
                     ["entire: block=ata", "EXT2_REMOUNT_OK", "EXT2_METADATA_WRITE_RETRY_OK", "FAT32_REMOUNT_OK"])
                check_disk()
    except subprocess.TimeoutExpired as error:
        sys.stdout.buffer.write(error.stdout or b"")
        print(f"{args.test} timed out after {args.timeout:g} seconds", file=sys.stderr)
        return 1
    except (OSError, RuntimeError) as error:
        print(f"QEMU test failed: {error}", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
