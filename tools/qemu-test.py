"""Run an Entire test mode and require both a guest result and a QEMU status."""

import argparse
import subprocess
import sys
from contextlib import nullcontext

from net_test_peer import network_peers


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", choices=("smoketest", "alltests", "nettests"))
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args()
    mode, marker = {
        "nettests": ("nettests", "ALLTESTS_EXIT status=0"),
        "smoketest": ("test_all", "BOOT_SMOKE_OK"),
        "alltests": ("alltests", "ALLTESTS_EXIT status=0"),
    }[args.test]

    network = "user,id=u0" if args.test == "nettests" else "user,id=u0,restrict=on"
    command = [
        "qemu-system-i386", "-display", "none", "-no-reboot", "-snapshot",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
        "-device", "e1000,netdev=u0", "-netdev", network,
        "-kernel", args.kernel, "-hda", args.image, "-append", mode,
        "-serial", "stdio", "-monitor", "none",
    ]
    try:
        with network_peers(args.timeout) if args.test == "nettests" else nullcontext():
            result = subprocess.run(
                command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                timeout=args.timeout,
            )
            sys.stdout.buffer.write(result.stdout)
            sys.stdout.buffer.flush()
            # isa-debug-exit encodes success (0x10) as (0x10 << 1) | 1.
            if result.returncode != 33 or marker.encode() not in result.stdout.splitlines():
                raise RuntimeError(f"{args.test}: QEMU exit status {result.returncode}, expected {marker}")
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
