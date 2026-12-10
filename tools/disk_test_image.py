"""Add a FAT32 test partition to a temporary copy of the Ext2 boot image."""

import shutil
import struct
import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path


@contextmanager
def disk_test_image(image):
    with tempfile.TemporaryDirectory(prefix="entire-disks-") as work:
        boot = Path(work) / "entire.img"
        fat = Path(work) / "fat32.img"
        shutil.copyfile(image, boot)
        with fat.open("wb") as disk:
            disk.truncate(64 * 1024 * 1024)
        subprocess.run(["mformat", "-i", str(fat), "-F", "::"], check=True)
        with boot.open("r+b") as disk, fat.open("rb") as partition:
            offset = disk.seek(0, 2)
            shutil.copyfileobj(partition, disk)
            disk.seek(446)
            disk.write(struct.pack("<B3sB3sII", 0, bytes(3), 0x0C, bytes(3),
                                   offset // 512, fat.stat().st_size // 512))
            disk.seek(510)
            disk.write(b"\x55\xaa")
        yield str(boot)
