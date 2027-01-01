"""Run an Entire test mode and require both a guest result and a QEMU status."""

import argparse
import os
import subprocess
import sys
import time
from contextlib import nullcontext
from pathlib import Path
from tempfile import TemporaryDirectory

from disk_test_image import disk_test_image, disk_options
from net_faults import frame_faults
from net_test_peer import network_peers
from nvme_test import raw_tests


def boot(command, mode, marker, disk_options, timeout, extra_markers=(), *, expected_status=33):
    result = subprocess.run(
        command + ["-append", mode] + disk_options, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, timeout=timeout,
    )
    sys.stdout.buffer.write(result.stdout)
    sys.stdout.buffer.flush()
    # isa-debug-exit encodes success (0x10) as (0x10 << 1) | 1.
    lines = result.stdout.splitlines()
    missing = [expected for expected in (marker, *extra_markers) if expected.encode() not in lines]
    if result.returncode != expected_status or missing:
        sys.stderr.buffer.write(result.stderr[-4096:])
        detail = f", missing {', '.join(missing)}" if missing else ""
        raise RuntimeError(f"{mode}: QEMU exit status {result.returncode}{detail}")


def monitor_test(command, mode, disk_options, timeout, steps, markers):
    with TemporaryDirectory(prefix="entire-monitor-") as workdir:
        log = Path(workdir) / "serial.log"
        # QEMU logs every injected NVMe error to stderr. Keep diagnostics
        # separate from serial markers and bound output on failure.
        errors = Path(workdir) / "qemu.log"
        with errors.open("wb") as error_log, subprocess.Popen(
            command + ["-serial", f"file:{log}", "-monitor", "stdio",
                       "-append", mode] + disk_options,
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=error_log,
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
            except Exception:
                sys.stderr.buffer.write(errors.read_bytes()[-4096:])
                raise
            finally:
                if qemu.poll() is None:
                    qemu.kill()
                    qemu.wait()
                if log.exists():
                    sys.stdout.buffer.write(log.read_bytes())
                    sys.stdout.buffer.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", choices=("nvmeraw", "nvmeprobe", "smoketest", "alltests", "nettests", "netstress", "filetests", "vfstests", "diskfaults", "slowdisk", "diskoutage",
                                         "identitytests", "ttytests", "longmode", "xmtests", "springio", "preempttests", "scopetests", "mntests", "springtests", "threadtests", "stress64", "smptopology"))
    parser.add_argument("kernel")
    parser.add_argument("image", nargs="?")
    parser.add_argument("--timeout", type=float,
                        help="timeout in seconds (default: 30, or 240 for identitytests/stress64/springtests/mntests/preempttests/scopetests/springio)")
    parser.add_argument("--memory", type=int, default=128, help="guest RAM in MiB")
    parser.add_argument("--cpus", type=int, choices=range(1, 33), default=1)
    parser.add_argument("--disk", choices=("ata", "nvme"), default="ata")
    args = parser.parse_args()
    if not args.image and args.test != "nvmeraw":
        parser.error("this test requires an image")
    selected = "entire: block=" + args.disk
    cpus = f"entire: cpus={args.cpus}"
    timeout_marker = (args.disk + ": device wait timed out").encode()
    throttle = b"block_set_io_throttle entire_disk 0 "
    long_mode = args.test in ("longmode", "smptopology")
    mixed = args.test == "stress64"
    if args.timeout is None:
        args.timeout = 240 if mixed or args.test in ("identitytests", "springtests", "mntests", "preempttests", "scopetests", "springio") else 30
    mode, marker = {
        "nvmeraw": ("", ""),
        "nvmeprobe": ("nvmeprobe", "NVME_PCI_OK"),
        "xmtests": ("xmtests", "XMTEST_OK"),
        "smptopology": ("longmode", "entire: x86_64 long mode active"),
        "longmode": ("longmode", "entire: x86_64 long mode active"),
        "diskoutage": ("diskoutage", "ALLTESTS_EXIT status=0"),
        "slowdisk": ("slowdisk", "ALLTESTS_EXIT status=0"),
        "diskfaults": ("diskfaults", "ALLTESTS_EXIT status=0"),
        "vfstests": ("vfstests", "VFS_OK"),
        "filetests": ("filetests", "ALLTESTS_EXIT status=0"),
        "springio": ("springio", "ALLTESTS_EXIT status=0"),
        "preempttests": ("preempttests", "ALLTESTS_EXIT status=0"),
        "scopetests": ("scopetests", "ALLTESTS_EXIT status=0"),
        "mntests": ("mntests", "ALLTESTS_EXIT status=0"),
        "springtests": ("springtests", "ALLTESTS_EXIT status=0"),
        "threadtests": ("threadtests", "ALLTESTS_EXIT status=0"),
        "stress64": ("stress64", "ALLTESTS_EXIT status=0"),
        "netstress": ("netstress", "ALLTESTS_EXIT status=0"),
        "nettests": ("nettests", "ALLTESTS_EXIT status=0"),
        "smoketest": ("test_all", "BOOT_SMOKE_OK"),
        "alltests": ("alltests", "ALLTESTS_EXIT status=0"),
        "identitytests": ("identitytests", "ALLTESTS_EXIT status=0"),
        "ttytests": ("ttytests", "TTYTEST_OK"),
    }[args.test]

    suffix = " disk=" + args.disk
    mode += suffix
    stress = args.test == "netstress"
    network_test = mixed or stress or args.test == "nettests"
    network = "user,id=u0" if network_test else "user,id=u0,restrict=on"
    command = [
        os.environ.get("ENTIRE_QEMU", "qemu-system-x86_64"),
        "-display", "none", "-no-reboot", "-m", str(args.memory),
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
        "-kernel", args.kernel,
    ]
    if args.test != "smptopology":
        command.extend(["-smp", str(args.cpus)])
    try:
        if args.test == "nvmeraw":
            command.extend(["-serial", "stdio", "-monitor", "none", "-nic", "none"])
            raw_tests(command, boot, args.timeout)
            return 0
        base_disk = disk_options(args.image.replace(",", ",,"), args.disk)
        if args.test == "nvmeprobe":
            command.extend(["-serial", "stdio", "-monitor", "none", "-nic", "none"])
            # An IDE-only guest must take the explicit missing-controller path.
            boot(command, mode, "NVME_PCI_MISSING", ["-snapshot", "-hda", args.image],
                 args.timeout, expected_status=35)
            boot(command, "disk=nvme test_all", "nvme: no controller", ["-snapshot", "-hda", args.image],
                 args.timeout, ["entire: cannot bind boot disk"], expected_status=35)
            for selector in ("disk=unknown", "disk=ata disk=nvme"):
                boot(command, selector + " test_all", "entire: cannot bind boot disk",
                     ["-snapshot", "-hda", args.image], args.timeout, expected_status=35)
            boot(command, "disk=nvme test_all", "nvme: no active namespace",
                 ["-device", "nvme,serial=Empty"], args.timeout,
                 ["entire: cannot bind boot disk"], expected_status=35)
            # Even with a working ATA disk, an unsupported namespace must fail closed.
            boot(command, "disk=nvme test_all", "nvme: unsupported namespace format",
                 ["-snapshot", "-hda", args.image, "-drive", "if=none,id=fourk,format=raw,file=null-co://",
                  "-device", "nvme,drive=fourk,serial=FourK,logical_block_size=4096,physical_block_size=4096"],
                 args.timeout, ["entire: cannot bind boot disk"], expected_status=35)
            with disk_test_image(args.image, write_faults=True, transport="nvme") as (faults, clean, verify):
                for options in (clean, faults):
                    boot(command, mode, marker, options, args.timeout)
                verify()
            return 0
        if long_mode:
            command.extend(["-serial", "stdio", "-monitor", "none", "-nic", "none"])
            checks = ["PAGING_PROTECTION_OK", "KERNEL_PAGE_FLAGS_OK", "IDT_TSS_OK", "COW_OK", "MEMORY_OK",
                      "PIT_TIMER_OK", "SMP_GUARD_SHOOTDOWN_OK", "PREEMPTION_OK", "X87_SSE_CONTEXT_OK",
                      "RING3_OK", "INT80_BLOCKED_OK", "SYSCALL_ABI_OK",
                      "URING_TIMEOUT_OK", "URING_COMPACTION_OK",
                      "EXEC_IO_LIFETIME_OK", "INTERRUPTED_IO_OK", "PROCESS_PERMISSIONS_OK",
                      "FORK_WAIT_OK", "\x1b[92mHello from a user process!\x1b[0m",
                      "ELF64_ARG_OK", "EXEC_OK", "SIGNALS_OK"]
            if args.memory == 16:
                checks.append("COW_OOM_OK")
            if args.memory > 4096:
                checks.append("PHYSICAL_ABOVE_4G_OK")
            if args.test == "smptopology":
                # Non-power-of-two core counts leave holes in physical APIC IDs.
                # Exercise IDs above 31 and distinguish present from possible CPUs.
                topologies = [str(n) for n in range(1, 33)] + [
                    "30,sockets=10,cores=3,threads=1",
                    "6,maxcpus=12,sockets=4,cores=3,threads=1",
                    "32,sockets=2,cores=8,threads=2",
                ]
                for topology in topologies:
                    print(f"Testing -smp {topology}", flush=True)
                    expected = "entire: cpus=" + topology.split(",")[0]
                    boot(command + ["-smp", topology], mode, marker, ["-snapshot"] + base_disk,
                         args.timeout, checks + [selected, expected])
                boot(command + ["-smp", "33"], "test_all", "entire: unsupported CPU count",
                     [], args.timeout, ["entire: SMP startup failed"], expected_status=35)
                print("SMP_TOPOLOGY_OK")
            else:
                boot(command, mode, marker, ["-snapshot"] + base_disk, args.timeout, checks + [selected, cpus])
            return 0
        command.extend(["-device", "e1000,netdev=u0", "-netdev", network])
        if args.test == "diskoutage":
            with disk_test_image(args.image, outage=True, transport=args.disk) as (drive, failed, verify):
                resume = throttle + b"0 0 0 0 0\nsendkey g"
                monitor_test(command, mode, drive, args.timeout, [
                    (b"OUTAGE_READY", throttle + b"1 0 0 0 0\nsendkey r", 0),
                    (b"READ_OUTAGE_DRAINED", resume, 0),
                    (b"WRITE_OUTAGE_READY", throttle + b"0 1 0 0 0\nsendkey w", 0),
                    (b"WRITE_OUTAGE_DRAINED", resume, 0),
                ], {selected.encode(): 1, cpus.encode(): 1, timeout_marker: 4, b"OUTAGE_RECOVERED": 2})
                verify()
                monitor_test(command, mode, failed, args.timeout, [
                    (b"OUTAGE_READY", b"sendkey e", 0),
                ], {selected.encode(): 1, cpus.encode(): 1, timeout_marker: 0, b"EIO_8192_MEMORY_OK": 1, b"OUTAGE_EIO_OK": 1})
                verify()
            return 0
        if args.test == "ttytests":
            monitor_test(command, mode, ["-snapshot"] + base_disk, args.timeout, [
                (b"TTYTEST_FOREGROUND_READY", b"sendkey ctrl-c", 0),
                (b"TTYTEST_IDLE_READY", b"sendkey ctrl-c", 0.25),
                (b"TTYTEST_IDLE_READY", b"sendkey x", 0),
                (b"TTYTEST_SPRING_READY", b"sendkey s", 0.2),
                (b"TTYTEST_SPRING_READY", b"sendkey ret", 0),
                (b"TTYTEST_PIPELINE_READY", b"sendkey ctrl-c", 0),
            ], {cpus.encode(): 1, b"TTYTEST_OK": 1})
            return 0
        headless = command + ["-serial", "stdio", "-monitor", "none"]
        peers = network_peers(args.timeout, stress) if network_test else nullcontext()
        faults = frame_faults(args.timeout) if stress else nullcontext([])
        disk_faults = args.test == "diskfaults"
        slow = args.test == "slowdisk"
        if mixed or disk_faults or slow or args.test in ("filetests", "springio"):
            disk = disk_test_image(args.image, disk_faults, slow=slow, transport=args.disk)
        else:
            disk = nullcontext((base_disk, None, None))
        if not (mixed or disk_faults or slow or args.test == "springio"):
            headless.append("-snapshot")
        checks = {
            "xmtests": ["[PASS] xm/masked-divide", "[PASS] xm/masked-invalid",
                        "[PASS] xm/unmasked-divide", "[PASS] xm/unmasked-invalid",
                        "[PASS] xm/sticky-exact", "[PASS] xm/sticky-repeat", "[PASS] xm/packed"],
            "nettests": ["SOCKET_ALIAS_OK", "UDP_ROUNDTRIP_OK", "TCP_ROUNDTRIP_OK", "SPRING_NET_OK"],
            "springio": [f"IO_WORKERS_{args.cpus}_OK", "IO_ONE_OK", "IO_RAW_OK", "IO_LIBC_OK",
                         "IO_SLEEP_OK", "IO_PING_OK", "IO_TIMEOUT_OK", "IO_FORK_OK", "IO_FILES_OK", "IO_LOAD_OK", "IO_EXIT_OK"],
            "preempttests": ["PREEMPT_ABI_OK", "PREEMPT_CONTEXT_OK", "PREEMPT_GUARD_OK",
                             "PREEMPT_PAUSE_OK", "PREEMPT_IO_OK", "PREEMPT_OWNERSHIP_OK",
                             "PREEMPT_BUFFER_OK", "PREEMPT_SCOPE_OK", "PREEMPT_FORK_OK", "PREEMPT_LOAD_OK"],
            "scopetests": ["SCOPE_DEADLINE_OK", "SELECT_OK", "CANCEL_TAG_OK", "CANCEL_IO_OK", "CANCEL_JOIN_OK",
                           "SCOPE_TREE_OK", "SCOPE_FAIL_OK", "SELECT_RACE_OK", "SCOPE_LOAD_OK"],
            "mntests": [f"MN_CPUS_{args.cpus}_OK", "MN_MIGRATE_OK", "MN_PINS_OK",
                        "MN_JOIN_OK", "MN_PHASES_OK", "MN_CHANNEL_FIFO_OK",
                        "MN_CHANNEL_RECOVERY_OK", "MN_CHANNEL_RACE_OK", "MN_CHANNEL_LOAD_OK",
                        "MN_LOAD_OK", "MN_STOP_OK"],
            "springtests": ["SPRING_CONTEXT_OK", "SPRING_JOIN_OK", "SPRING_TIMERS_OK",
                            "SPRING_STACK_OK", "SPRING_COW_OK", "SPRING_URING_OK", "SPRING_CONTINUOUS_OK",
                            "SPRING_CLEANUP_OK", "SPRING_LOAD_OK"],
            "threadtests": [f"THREAD_CPUS_{args.cpus}_OK", "THREAD_COW_OK", "THREAD_TLS_HEAP_OK", "THREAD_FUTEX_OK",
                            "THREAD_FILES_OK", "THREAD_JOIN_OK", "THREAD_EXIT_OK"],
            "stress64": ["SOCKET_ALIAS_OK", "UDP_ROUNDTRIP_OK", "TCP_ROUNDTRIP_OK",
                         "LIVE_COW_SIGNAL_OK", "SMP_SHARED_OFFSET_OK", f"WORKER_CPUS_{args.cpus}_OK",
                         "MIXED_COW_IO_OK", "MIXED_REAP_OK"],
            "netstress": ["UDP_STRESS_OK", "UDP_QUEUE_OK", "TCP_STRESS_OK", "TCP_CONCURRENT_OK"],
            "filetests": ["ROOT_BACKGROUND_IO_OK", "FAT32_BACKGROUND_IO_OK",
                          "ROOT_OFFSETS_OK", "FAT32_OFFSETS_OK"],
            "slowdisk": ["ROOT_SLOW_URING_OK", "FAT32_SLOW_URING_OK"],
            "diskfaults": ["EXT2_WRITE_FAULT_OK", "EXT2_METADATA_WRITE_FAULT_OK",
                           "SHADOW_INODE_WRITE_FAULT_OK", "FAT32_WRITE_FAULT_OK"],
            "alltests": ["[PASS] access/no-search", "[PASS] access/write-setid",
                         "[PASS] fork/cow-oom", "[PASS] uring/timeout", "[PASS] fd/4096-open"],
            "identitytests": ["[PASS] auth/input boundaries and buffer clearing",
                              "[PASS] auth/worker credentials",
                              "[PASS] auth/shadow and system executables protected",
                              "[PASS] auth/login, account creation and password changes under real UID/GID"],
        }.get(args.test, [])
        checks.extend([selected, cpus])
        if args.test == "mntests" and args.memory == 16:
            checks.append("MN_PARTIAL_OK")
        if args.test == "springtests":
            if args.memory == 16:
                checks.append("SPRING_OOM_OK")
            if args.memory >= 1024:
                checks.append("SPRING_100000_OK")
        if args.test == "threadtests" and args.memory == 16:
            checks.append("THREAD_OOM_RECOVERY_OK")
        if args.test == "alltests" and args.memory >= 160:
            checks.append("[PASS] memory/above-128m")
        with disk as (drive, remount, check_disk), peers, faults as fault_options:
            boot(headless, mode, marker, drive + fault_options, args.timeout, checks)
            if mixed or remount or args.test == "springio":
                check_disk()
            if slow:
                resume = throttle + b"0 0 0 0 0"
                monitor_test(command, mode, remount, args.timeout, [
                    (b"DISK_TIMEOUT_URING_OK", resume, 0),
                    (b"DISK_ARM_READ", throttle + b"64 0 0 0 0\nsendkey r", 0),
                    (b"DISK_READ_TIMEOUT_OK", resume, 0),
                    (b"SPRING_DISK_ARM", throttle + b"64 0 0 0 0\nsendkey s", 0),
                    (b"SPRING_DISK_DETACHED", resume, 0),
                ], {selected.encode(): 1, cpus.encode(): 1, timeout_marker: 2,
                    b"DISK_WAITER_SIGNAL_OK": 2, b"DISK_RECOVERY_OK": 1,
                    b"SPRING_DISK_REAP_OK": 1, b"SPRING_DISK_CANCEL_OK": 1, b"SPRING_DISK_RECOVERED": 1})
                check_disk(recovered=True)
            elif remount:
                boot(headless, "diskremount" + suffix, marker, remount, args.timeout,
                     [selected, cpus, "EXT2_REMOUNT_OK", "EXT2_METADATA_WRITE_RETRY_OK", "FAT32_REMOUNT_OK"])
                check_disk()
    except subprocess.TimeoutExpired as error:
        sys.stdout.buffer.write(error.stdout or b"")
        print(f"{args.test} timed out after {args.timeout:g} seconds", file=sys.stderr)
        return 1
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"QEMU test failed: {error}", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
