"""Run an Entire test mode and require both a guest result and a QEMU status."""

import argparse
import subprocess
import sys
from contextlib import nullcontext

from disk_test_image import disk_test_image
from net_faults import frame_faults
from net_test_peer import network_peers


def boot(command, mode, marker, disk_options, timeout):
    result = subprocess.run(
        command + ["-append", mode] + disk_options, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, timeout=timeout,
    )
    sys.stdout.buffer.write(result.stdout)
    sys.stdout.buffer.flush()
    # isa-debug-exit encodes success (0x10) as (0x10 << 1) | 1.
    if result.returncode != 33 or marker.encode() not in result.stdout.splitlines():
        raise RuntimeError(f"{mode}: QEMU exit status {result.returncode}, expected {marker}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", choices=("smoketest", "alltests", "nettests", "netstress", "filetests", "diskfaults"))
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args()
    mode, marker = {
        "diskfaults": ("diskfaults", "ALLTESTS_EXIT status=0"),
        "filetests": ("filetests", "ALLTESTS_EXIT status=0"),
        "netstress": ("netstress", "ALLTESTS_EXIT status=0"),
        "nettests": ("nettests", "ALLTESTS_EXIT status=0"),
        "smoketest": ("test_all", "BOOT_SMOKE_OK"),
        "alltests": ("alltests", "ALLTESTS_EXIT status=0"),
    }[args.test]

    stress = args.test == "netstress"
    network_test = stress or args.test == "nettests"
    network = "user,id=u0" if network_test else "user,id=u0,restrict=on"
    command = [
        "qemu-system-i386", "-display", "none", "-no-reboot",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
        "-device", "e1000,netdev=u0", "-netdev", network,
        "-kernel", args.kernel,
        "-serial", "stdio", "-monitor", "none",
    ]
    try:
        peers = network_peers(args.timeout, stress) if network_test else nullcontext()
        faults = frame_faults(args.timeout) if stress else nullcontext([])
        disk_faults = args.test == "diskfaults"
        disk = (disk_test_image(args.image, disk_faults)
                if disk_faults or args.test == "filetests" else nullcontext((["-hda", args.image], None, None)))
        if not disk_faults:
            command.append("-snapshot")
        with disk as (disk_options, remount, check_disk), peers, faults as fault_options:
            boot(command, mode, marker, disk_options + fault_options, args.timeout)
            if remount:
                check_disk()
                boot(command, "diskremount", marker, remount, args.timeout)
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
