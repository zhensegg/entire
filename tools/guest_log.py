"""Read and validate persistent Entire log segments on a stopped guest image."""

import re
import subprocess


def debugfs(image, command, write=False):
    return subprocess.check_output(["debugfs", *(["-w"] if write else []), "-R", command,
                                    image], cwd=image.parent, stderr=subprocess.PIPE)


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
