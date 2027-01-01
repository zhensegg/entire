"""Export a queue snapshot from a stopped VM, or restore it to a new Ext4 image."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

STATE = "/var/queue/state"
MAGIC = b"ENTIRE-QUEUE-1\n"
MAX_SIZE = len(MAGIC) + 65 + 64 * 49


def validate(data):
    digest, sep, body = data[len(MAGIC):].partition(b"\n")
    if (len(data) > MAX_SIZE or not data.startswith(MAGIC) or not sep
            or digest != hashlib.sha256(body).hexdigest().encode("ascii")):
        raise ValueError("invalid queue snapshot")
    tasks = body.split(b"\n")
    if (tasks.pop() != b"" or len(tasks) > 64 or len(set(tasks)) != len(tasks)
            or any(not re.fullmatch(rb"[A-Za-z0-9_-]{1,48}", item) for item in tasks)):
        raise ValueError("invalid task list")


def debugfs(image, work, command, write=False):
    return subprocess.run(
        ["debugfs", *(["-w"] if write else []), "-R", command, image],
        cwd=work, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )


def clean_image(image):
    with image.open("rb") as disk:
        disk.seek(1024)
        superblock = disk.read(1024)
    if (len(superblock) != 1024 or superblock[56:58] != b"\x53\xef"
            or int.from_bytes(superblock[96:100], "little") & 4
            or not int.from_bytes(superblock[92:96], "little") & 4):
        raise ValueError("requires a clean Ext4 disk. Boot to recover a dirty journal, then stop the VM")
    subprocess.run(["e2fsck", "-fn", image], check=True, capture_output=True)


def extract(image, work):
    debugfs(image, work, f"dump {STATE} extracted")
    data = read_snapshot(work / "extracted")
    (work / "extracted").unlink()
    return data


def read_snapshot(path):
    with path.open("rb") as source:
        data = source.read(MAX_SIZE + 1)
    validate(data)
    return data


def export(image, output):
    image = image.resolve(strict=True)
    clean_image(image)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        work = Path(tmp).resolve()
        data = extract(image, work)
        ready = work / "backup"
        ready.write_bytes(data)
        ready.chmod(0o600)
        os.link(ready, output)


def restore(backup, template, output):
    data = read_snapshot(backup)
    template = template.resolve(strict=True)
    clean_image(template)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        work = Path(tmp).resolve()
        disk = work / "restored.img"
        shutil.copyfile(template, disk)
        disk.chmod(0o600)
        extract(disk, work)  # Require a template with the queue layout.
        (work / "snapshot").write_bytes(data)
        for command in (f"rm {STATE}", f"write snapshot {STATE}", f"sif {STATE} uid 65531",
                        f"sif {STATE} gid 65531", f"sif {STATE} mode 0100600"):
            debugfs(disk, work, command, write=True)
        if extract(disk, work) != data:
            raise RuntimeError("restored snapshot did not match backup")
        clean_image(disk)
        os.link(disk, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="action", required=True)
    save = modes.add_parser("export")
    save.add_argument("image", type=Path)
    save.add_argument("backup", type=Path)
    load = modes.add_parser("restore")
    load.add_argument("backup", type=Path)
    load.add_argument("template", type=Path)
    load.add_argument("new_image", type=Path)
    args = parser.parse_args()
    if args.action == "export":
        export(args.image, args.backup)
    else:
        restore(args.backup, args.template, args.new_image)


if __name__ == "__main__":
    main()
