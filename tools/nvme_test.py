"""Raw NVMe tests use a dedicated kernel and disposable disks only."""

import subprocess
import tempfile
from pathlib import Path


def raw_tests(command, boot, timeout):
    with tempfile.TemporaryDirectory(prefix="entire-nvme-") as root:
        work = Path(root)
        # Keep the host file tiny even on filesystems without sparse files.
        disk = work / "high.qcow2"
        first = ((1 << 32) - 8) * 512
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", disk,
                        str(first + 17 * 512)], check=True)

        def disk_io(*commands):
            args = ["qemu-io", "-f", "qcow2"]
            for cmd in commands:
                args.extend(["-c", cmd])
            subprocess.run([*args, disk], check=True)

        disk_io(f"write -q -P 0xa5 {first} {17 * 512}")
        # A two-entry queue forces repeated phase wraps even during setup.
        devices = ["-device", "nvme,id=n,serial=Test,mqes=1,mdts=1",
                   "-device", "nvme-ns,drive=test,nsid=7,logical_block_size=512"]
        path = str(disk).replace(",", ",,")
        boot(command, "disk=nvme", "NVME_HIGH_LBA_OK",
             ["-drive", f"file={path},if=none,id=test,format=qcow2", *devices],
             timeout, ["entire: block=nvme"])
        disk_io("read -q -P 0 0 4608", f"read -q -P 0x31 {first} 4096",
                f"read -q -P 0x32 {first + 4096} 4096", f"read -q -P 0x33 {first + 8192} 512")

        small = work / "flush.img"
        small.write_bytes(bytes(32 * 512) + bytes([0xa5]) * (17 * 512))
        config = work / "flush.conf"
        config.write_text(
            '[inject-error]\nevent = "flush_to_disk"\niotype = "flush"\n'
            'errno = "5"\nonce = "on"\nimmediately = "on"\n'
        )
        path = f"blkdebug:{config}:{small}".replace(",", ",,")
        boot(command, "disk=nvme", "NVME_FLUSH_ERROR_OK",
             ["-drive", f"file={path},if=none,id=test,format=raw,werror=report", *devices],
             timeout, ["entire: block=nvme"])
        expected = bytes(32 * 512) + bytes([0x31]) * 1024 + bytes([0xa5]) * (15 * 512)
        if small.read_bytes() != expected:
            raise RuntimeError("expected both writes to reach the disk despite the failed flush")
