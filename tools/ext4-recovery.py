"""Reboot Entire on disposable ext4 images at each transaction boundary."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from disk_test_image import disk_options

OLD = b"x" * 4096
NEW = bytes.fromhex("c03b3998") + bytes((i * 37 + 13) & 255 for i in range(4, 8211))
NEIGHBOR = bytes(range(256)) * 37


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def command(*args):
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=dict(os.environ, LC_ALL="C"), text=True, timeout=30)
    require(not result.returncode, result.stdout)
    return result.stdout


def check(image, expected):
    command("e2fsck", "-fn", image)
    for name, contents in [("journal", expected), ("neighbor", NEIGHBOR)]:
        output = image.with_suffix(".dump")
        output.unlink(missing_ok=True)
        command("debugfs", "-R", f"dump /{name}.bin {output}", image)
        require(output.read_bytes() == contents, f"{name}.bin contents changed")


def boot(args, image, mode, status=33, marker="EXT4_TEST_OK", fault=None):
    qemu = [os.environ.get("ENTIRE_QEMU", "qemu-system-x86_64"),
            "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
            "-nic", "none", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x1",
            "-smp", args.cpus, "-kernel", args.kernel, "-append", f"disk={args.disk} {mode}"]
    path = str(image).replace(",", ",,")
    if fault is not None:
        config = image.with_suffix(".conf")
        config.write_text(
            f'[inject-error]\nevent = "write_aio"\nsector = "{fault}"\n'
            'iotype = "write"\nerrno = "5"\nimmediately = "on"\n'
        )
        path = f"blkdebug:{str(config).replace(',', ',,')}:{path}"
    result = subprocess.run(qemu + disk_options(path, args.disk, ",werror=report"),
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
    require(result.returncode == status and marker in result.stdout, f"{mode}: {result.stdout}")
    if status == 33:
        require("root=ext4 data=journal" in result.stdout, result.stdout)
    return result.stdout


def geometry_tests(args, work):
    disk = work / "disk.img"
    base = work / "geometry.img"
    copy = work / "independent.img"
    for size in (1024, 2048, 4096):
        base.unlink(missing_ok=True)
        command("mke2fs", "-q", "-F", "-t", "ext4", "-b", str(size), "-I", "256",
                "-O", "none,extent,filetype,has_journal,sparse_super,large_file",
                "-E", "lazy_itable_init=0", base, str((64 << 20) // size))
        for name, contents in [("journal", OLD), ("neighbor", NEIGHBOR)]:
            seed = work / name
            seed.write_bytes(contents)
            command("debugfs", "-w", "-R", f"write {seed} /{name}.bin", base)
        block = bytes.fromhex("c03b3998") + bytes((i * 37 + 13) & 255 for i in range(4, size))
        expected = block * 224
        shutil.copyfile(base, disk)
        output = boot(args, disk, "large")
        check(disk, expected)
        commit = int(re.search(r"COMMIT=(\d+)", output).group(1))
        for point in (commit - 1, commit):
            shutil.copyfile(base, disk)
            boot(args, disk, f"large cut={point}", 37, "EXT4_POWER_CUT")
            shutil.copyfile(disk, copy)
            boot(args, disk, "mount")
            require("recovering journal" in command("e2fsck", "-fy", copy), "no replay")
            for image in (disk, copy):
                check(image, OLD if point < commit else expected)
        print(f"EXT4_LARGE_TRANSACTION_OK block={size}", flush=True)

    # Fill all four leaf pointers with an independent extent writer.
    # Insert into the first leaf, then check every hole and delete the tree.
    contents = bytearray(1356 * 8192)
    contents[4096::8192] = b"A" * 1356
    seed = work / "tree"
    seed.write_bytes(contents)
    command("debugfs", "-w", "-R", f"write {seed} /tree", base)
    boot(args, base, "split")
    check(base, OLD)
    for i in range(12):
        contents[i * 8192] = ord("Z")
    dump = work / "after"
    command("debugfs", "-R", f"dump /tree {dump}", base)
    require(dump.read_bytes() == contents, "extent split lost data")
    require(re.search(r"^ *0/ *2 ", command("debugfs", "-R", "extents /tree", base), re.M),
            "expected depth two")
    boot(args, base, "unlink")
    check(base, OLD)
    print("EXT4_TREE_SPLIT_OK", flush=True)


def namespace_recovery(args, work, base):
    fixture, disk = work / "namespace.img", work / "namespace-test.img"
    shutil.copyfile(base, fixture)
    seed = work / "victim"
    seed.write_bytes(b"Victim\n")
    command("debugfs", "-w", "-R", f"write {seed} /victim", fixture)

    def contents(path, expected):
        target = work / "namespace.dump"
        target.unlink(missing_ok=True)
        output = command("debugfs", "-R", f"dump {path} {target}", disk)
        if expected is None:
            require(not target.exists() and "File not found" in output, f"{path} still present")
        else:
            require(target.exists() and target.read_bytes() == expected, f"wrong data at {path}")

    for mode in ("rename", "orphan"):
        shutil.copyfile(fixture, disk)
        trace = boot(args, disk, mode)
        commit, writes = map(int, re.search(r"COMMIT=(\d+) WRITES=(\d+)", trace).groups())
        require(0 < commit < writes, trace)
        for point in range(1, writes + 1):
            shutil.copyfile(fixture, disk)
            boot(args, disk, f"{mode} cut={point}", 37, "EXT4_POWER_CUT")
            boot(args, disk, "mount")
            command("e2fsck", "-fn", disk)
            contents("/neighbor.bin", NEIGHBOR)
            contents("/journal.bin", OLD if point < commit else None)
            contents("/victim", OLD if mode == "rename" and point >= commit else seed.read_bytes())
        print(f"VFS_{mode.upper()}_RECOVERY_OK cuts={writes}", flush=True)

    # A clean journal can still have unlinked inodes after VM loss.
    shutil.copyfile(fixture, disk)
    boot(args, disk, "orphan_pair")
    pending = work / "orphans-pending.img"
    shutil.copyfile(disk, pending)
    trace = boot(args, disk, "mount")
    commit, writes = map(int, re.search(r"COMMIT=(\d+) WRITES=(\d+)", trace).groups())
    require(0 < commit < writes, trace)
    for point in (1, commit - 1, commit, commit + 2, writes):
        shutil.copyfile(pending, disk)
        boot(args, disk, f"mount cut={point}", 37, "EXT4_POWER_CUT")
        boot(args, disk, "mount")
        command("e2fsck", "-fn", disk)
        contents("/journal.bin", None)
        contents("/victim", None)
        contents("/neighbor.bin", NEIGHBOR)

    shutil.copyfile(fixture, disk)
    boot(args, disk, "orphan_order")
    command("e2fsck", "-fn", disk)
    contents("/journal.bin", None)
    contents("/victim", None)
    contents("/neighbor.bin", NEIGHBOR)
    print("VFS_ORPHAN_CHAIN_OK", flush=True)


def exercise(args, work):
    base = work / "base.img"
    disk = work / "disk.img"
    saved = work / "committed.img"
    pending = work / "pending.img"
    shutil.copyfile(args.image, base)
    for name, contents in [("journal", OLD), ("neighbor", NEIGHBOR)]:
        seed = work / name
        seed.write_bytes(contents)
        command("debugfs", "-w", "-R", f"write {seed} /{name}.bin", base)
    check(base, OLD)
    output = command("debugfs", "-R", "bmap <8> 0", base)
    journal = int(output.strip().splitlines()[-1])
    shutil.copyfile(base, disk)
    output = boot(args, disk, "write")
    commit, writes = map(int, re.search(r"COMMIT=(\d+) WRITES=(\d+)", output).groups())
    require(5 < commit < writes - 2, output)
    check(disk, NEW)
    for point in range(1, writes + 1):
        shutil.copyfile(base, disk)
        boot(args, disk, f"cut={point}", 37, "EXT4_POWER_CUT")
        if point in (commit - 1, commit):
            shutil.copyfile(disk, saved if point == commit else pending)
        output = boot(args, disk, "mount")
        if point == commit - 1:
            require("discarded incomplete" in output, output)
        if commit <= point < writes - 1:
            require("replayed committed" in output, output)
        check(disk, OLD if point < commit else NEW)
    print(f"{args.disk}: {writes} power cuts, commit at {commit}", flush=True)

    # Stop inside a multi-sector write, on both sides of the commit.
    for point in (4, commit + 1):
        shutil.copyfile(base, disk)
        boot(args, disk, f"partial cut={point}", 37, "EXT4_POWER_CUT")
        boot(args, disk, "mount")
        check(disk, OLD if point < commit else NEW)
    print("EXT4_PARTIAL_TRANSFER_OK", flush=True)

    # Interrupted replay must be repeatable even after updating the bitmap.
    for point in range(1, writes - commit + 1):
        shutil.copyfile(saved, disk)
        boot(args, disk, f"mount cut={point}", 37, "EXT4_POWER_CUT")
        boot(args, disk, "mount")
        check(disk, NEW)
    for point in (1, 4, commit - 1, commit, commit + 1, writes - 1, writes):
        shutil.copyfile(base, disk)
        output = boot(args, disk, f"fail cut={point}")
        require("journal I/O failed" in output, output)
        boot(args, disk, "mount")
        check(disk, OLD if point <= commit else NEW)
    print("EXT4_REPLAY_AND_IO_FAILURES_OK", flush=True)

    # Real block-device EIO during journal preparation and checkpoint.
    home = int(command("debugfs", "-R", "bmap /journal.bin 0", base).splitlines()[-1])
    for block, expected in [(journal + 2, OLD), (home, NEW)]:
        shutil.copyfile(base, disk)
        output = boot(args, disk, "fail", fault=block * 8)
        require("journal I/O failed" in output, output)
        boot(args, disk, "mount")
        check(disk, expected)
    print("EXT4_BLKDEBUG_OK", flush=True)

    # Independent decoder and recovery implementation. Any fsck repair
    # (including exit code 1) beyond replay fails this check.
    for image, expected in [(pending, OLD), (saved, NEW)]:
        shutil.copyfile(image, disk)
        require("recovering journal" in command("e2fsck", "-fy", disk), "no independent replay")
        check(disk, expected)
    print("EXT4_E2FSCK_REPLAY_OK", flush=True)

    # Flip a bit in each class of checksummed block. Mount must fail
    # without changing a single byte, including the recovery flag.
    with saved.open("rb") as f:
        f.seek(journal * 4096)
        log = f.read(70 * 4096)
    end = log.find(bytes.fromhex("c03b399800000002"))
    require(end > 8192 and end % 4096 == 0, "missing commit block")
    # Also refuse an unsupported filesystem flag before attempting replay.
    for offset in (64, 4096 + 30, 8192 + 57, end + 19, None):
        shutil.copyfile(saved, disk)
        with disk.open("r+b") as f:
            if offset is None:
                f.seek(1024 + 96)
                flags = f.read(1)[0]
                f.seek(1024 + 96)
                f.write(bytes([flags | 0x80]))  # EXT4_FEATURE_INCOMPAT_64BIT
            else:
                f.seek(journal * 4096 + offset)
                f.write(bytes([log[offset] ^ 1]))
        before = hashlib.sha256(disk.read_bytes()).digest()
        boot(args, disk, "mount", 35, "root mount failed")
        require(before == hashlib.sha256(disk.read_bytes()).digest(), "modified corrupt image")
    print("EXT4_CHECKSUM_REJECTION_OK", flush=True)

    # The committed file growth does not touch the inode bitmap. Damage
    # to this unjournaled block must stop replay before any home write.
    for source in (base, saved):
        shutil.copyfile(source, disk)
        with disk.open("r+b") as f:
            f.seek(4096 + 4)
            inode_map = int.from_bytes(f.read(4), "little")
            f.seek(inode_map * 4096)
            bits = f.read(1)[0]
            f.seek(inode_map * 4096)
            f.write(bytes([bits & ~2]))
        before = hashlib.sha256(disk.read_bytes()).digest()
        boot(args, disk, "mount", 35, "root mount failed")
        require(before == hashlib.sha256(disk.read_bytes()).digest(), "replayed invalid volume")
    print("EXT4_BITMAP_REJECTION_OK", flush=True)

    shutil.copyfile(base, disk)
    boot(args, disk, "sparse")
    check(disk, OLD)
    output = work / "sparse"
    command("debugfs", "-R", f"dump /sparse/data {output}", disk)
    expected = bytearray(9 * 8192 + 6)
    expected[5::8192] = b"ABCDEFGHIJ"
    require(output.read_bytes() == expected, "sparse file mismatch")
    boot(args, disk, "remove")
    check(disk, OLD)
    print("EXT4_SPARSE_AND_UNLINK_OK", flush=True)

    for mode in ("mkdir", "rmdir"):
        before = work / "before.img"
        shutil.copyfile(base, before)
        if mode == "rmdir":
            boot(args, before, "mkdir")
        shutil.copyfile(before, disk)
        output = boot(args, disk, mode)
        commit = int(re.search(r"COMMIT=(\d+)", output).group(1))
        require(commit > 1, output)
        for point in (commit - 1, commit, commit + 2):
            shutil.copyfile(before, disk)
            boot(args, disk, f"{mode} cut={point}", 37, "EXT4_POWER_CUT")
            boot(args, disk, "mount")
            check(disk, OLD)
            listing = command("debugfs", "-R", "ls -p /", disk)
            exists = any("/atomic/" in line and not line.startswith("/0/")
                         for line in listing.splitlines())
            require(exists == ((point >= commit) == (mode == "mkdir")), mode)
    print("EXT4_DIRECTORY_RECOVERY_OK", flush=True)

    # Leave one free page for a write that needs two.
    shutil.copyfile(base, disk)
    with disk.open("rb") as f:
        f.seek(1024 + 12)
        free = int.from_bytes(f.read(4), "little")
    filler = work / "filler"
    with filler.open("wb") as f:
        for _ in range(free - 1):
            f.write(b"!" * 4096)
    command("debugfs", "-w", "-R", f"write {filler} /filler", disk)
    with disk.open("rb") as f:
        f.seek(1024 + 12)
        require(int.from_bytes(f.read(4), "little") == 1, "full disk fixture")
    boot(args, disk, "full")
    check(disk, OLD + b"z")
    print("EXT4_ENOSPC_ROLLBACK_OK", flush=True)
    namespace_recovery(args, work, base)
    geometry_tests(args, work)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", choices=("ata", "nvme"), required=True)
    parser.add_argument("--cpus", default="1")
    with tempfile.TemporaryDirectory(prefix="entire-ext4-") as directory:
        exercise(parser.parse_args(), Path(directory))
