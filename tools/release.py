"""Build the x86-64 QEMU distribution from a fresh, locked Ext4 image."""

import hashlib
from pathlib import Path
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DIST = ROOT / "dist"
PACKAGE = "zhensegg-entire-x86_64-qemu"
ARCHIVE = PACKAGE + ".tar.gz"
FILES = {
    "kernel.bin": "kernel.bin",
    "entire.img": "ext4/entire-locked.img",
    "run-qemu.py": ROOT / "tools/run-qemu.py",
    "init-credentials.py": ROOT / "tools/init-credentials.py",
    "queue_backup.py": ROOT / "tools/queue_backup.py",
    "README.md": ROOT / "docs/qemu-release.md",
    "LICENSE": ROOT / "LICENSE",
    "LICENSING-wolfSSH": ROOT / "vendor/wolfssh/LICENSING",
    "LICENSE-wolfSSL": ROOT / "vendor/wolfssl/COPYING",
    "LICENSE-Webby": ROOT / "vendor/webby/LICENSE",
    "LICENSE-MbedTLS": ROOT / "vendor/mbedtls/LICENSE",
    "LICENSE-TF-PSA-Crypto": ROOT / "vendor/mbedtls/tf-psa-crypto/LICENSE",
}


def checksum(path):
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    return f"{digest}  {path.name}\n"


def main():
    DIST.mkdir(exist_ok=True)
    # Never package a development disk, even if it has the expected file name.
    with tempfile.TemporaryDirectory(dir=DIST) as directory:
        work = Path(directory)
        subprocess.run(["make", "-s", "FS=ext4", "LOCK_ROOT=1",
                        f"BUILD_DIR={work.relative_to(ROOT)}", "all"], cwd=ROOT, check=True)
        archive = work / ARCHIVE
        with tarfile.open(archive, "w:gz") as tar:
            for name, source in FILES.items():
                path = work / source
                info = tarfile.TarInfo(f"{PACKAGE}/{name}")
                info.size = path.stat().st_size
                with path.open("rb") as stream:
                    tar.addfile(info, stream)
        sums = work / "SHA256SUMS"
        sums.write_text(checksum(archive), encoding="ascii")
        archive.replace(DIST / ARCHIVE)
        sums.replace(DIST / sums.name)
    print(f"Built {DIST / ARCHIVE} and SHA256SUMS")


if __name__ == "__main__":
    main()
