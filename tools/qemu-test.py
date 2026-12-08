"""Run an Entire test mode and require both a guest result and a QEMU status."""

import argparse
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", choices=("smoketest", "alltests"))
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args()
    mode, marker = {
        "smoketest": ("test_all", "BOOT_SMOKE_OK"),
        "alltests": ("alltests", "ALLTESTS_EXIT status=0"),
    }[args.test]

    command = [
        "qemu-system-i386", "-display", "none", "-no-reboot", "-snapshot",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
        "-device", "e1000,netdev=u0", "-netdev", "user,id=u0,restrict=on",
        "-kernel", args.kernel, "-hda", args.image, "-append", mode,
        "-serial", "stdio", "-monitor", "none",
    ]
    try:
        result = subprocess.run(
            command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            timeout=args.timeout,
        )
    except subprocess.TimeoutExpired as error:
        sys.stdout.buffer.write(error.stdout or b"")
        print(f"{args.test} timed out after {args.timeout:g} seconds", file=sys.stderr)
        return 1
    except OSError as error:
        print(f"Could not launch QEMU: {error}", file=sys.stderr)
        return 1

    sys.stdout.buffer.write(result.stdout)
    sys.stdout.buffer.flush()
    # isa-debug-exit encodes the guest value as (value << 1) | 1.
    if result.returncode != 33 or marker.encode() not in result.stdout.splitlines():
        print(f"{args.test} failed (QEMU exit status {result.returncode})", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
