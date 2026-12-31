"""Check the files actually installed in a fresh Entire root image."""

import argparse
from pathlib import Path
import struct
import subprocess
import tempfile


def directory(image, path):
    listing = subprocess.check_output(["debugfs", "-R", f"ls -p {path}", image],
                                      text=True, stderr=subprocess.PIPE)
    entries = {}
    for line in listing.splitlines():
        if not line.startswith("/"):
            continue
        _, _, mode, uid, gid, name, size, *_ = line.split("/")
        if name in entries:
            raise ValueError(f"{path}: duplicate entry {name}")
        entries[name] = (int(mode, 8), int(uid), int(gid), int(size or 0))
    return entries


def require(entries, name, mode):
    if name not in entries or entries[name][:3] != (mode, 0, 0):
        raise ValueError(f"expected root:root and mode {mode:o} for {name}")


# Keep ELF loads below both reserved stack arenas (arch/x86_64/paging.h).
NATIVE_STACK_BASE = (1 << 47) - 5 * 4096 - (1 << 30)
USER_BRK_LIMIT = NATIVE_STACK_BASE - (512 * 1024) * ((1 << 20) + 4096)


def check_elf64(data, name):
    if len(data) < 64 or data[:7] != b"\x7fELF\x02\x01\x01":
        raise ValueError(f"{name}: expected little-endian ELF64")
    kind, machine, version, entry, start = struct.unpack_from("<HHIQQ", data, 16)
    stride, count = struct.unpack_from("<HH", data, 54)
    if (kind, machine, version) != (2, 62, 1) or stride != 56 or start + count * stride > len(data):
        raise ValueError(f"{name}: unexpected ELF header")
    executable = False
    intervals = []
    for i in range(count):
        segment, flags, offset, addr, _, size, mem, align = struct.unpack_from(
            "<IIQQQQQQ", data, start + i * stride)
        if segment in (2, 3) or (segment == 0x6474e551 and flags & 1):
            raise ValueError(f"{name}: dynamic linking or executable stack")
        if segment != 1 or not (size or mem):
            continue
        if (flags not in (4, 5, 6) or addr < 1 << 32 or addr + mem > USER_BRK_LIMIT
                or size > mem or offset + size > len(data)
                or (align > 1 and (align & (align - 1) or (addr - offset) % align))):
            raise ValueError(f"{name}: invalid load range or permissions")
        first, end = addr // 4096, (addr + mem + 4095) // 4096
        if any(first < stop and end > begin for begin, stop in intervals):
            raise ValueError(f"{name}: segments share a page")
        intervals.append((first, end))
        executable |= flags == 5 and addr <= entry < addr + size
    if not executable:
        raise ValueError(f"{name}: entry outside executable file data")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("programs", nargs="+", type=Path)
    parser.add_argument("--locked", action="store_true")
    args = parser.parse_args()
    root = directory(args.image, "/")
    for name in (".", "home", "etc", "bin", "var"):
        require(root, name, 0o40755)
    require(root, "root", 0o40700)
    require(root, "message.txt", 0o100644)
    require(root, "shell.elf", 0o100755)
    require(directory(args.image, "/var"), "log", 0o40700)
    etc = directory(args.image, "/etc")
    require(etc, "firewall.conf", 0o100600)
    for name in ("passwd", "groups", "services.conf"):
        require(etc, name, 0o100644)
    require(etc, "shadow", 0o100600)
    if (etc["shadow"][3] == 0) != args.locked:
        raise ValueError("unexpected shadow provisioning state")
    if not args.locked:
        password = args.image.parent / "root-password.txt"
        if password.stat().st_mode & 0o077:
            raise ValueError("initial password file must be private")

    binaries = directory(args.image, "/bin")
    names = {p.name for p in args.programs}
    if (len(names) != len(args.programs) or names != binaries.keys() - {".", ".."}
            or not {"shell.elf", "login.elf", "su.elf", "passwd.elf"} <= names):
        raise ValueError("unexpected /bin contents")
    with tempfile.TemporaryDirectory() as workdir:
        for path in args.programs:
            privileged = path.name in ("su.elf", "passwd.elf")
            require(binaries, path.name, 0o104755 if privileged else 0o100755)
            installed = Path(workdir) / path.name
            subprocess.run(["e2cp", f"{args.image}:/bin/{path.name}", installed], check=True)
            data = installed.read_bytes()
            if data != path.read_bytes():
                raise ValueError(f"{path.name}: installed binary differs from build")
            check_elf64(data, path.name)
    print(f"IMAGE_CHECK_OK x86_64 {len(names)} programs")


if __name__ == "__main__":
    main()
