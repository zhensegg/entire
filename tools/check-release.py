"""Verify the archive, provision an isolated VM and log in through the shipped launcher."""

import hashlib
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

from audit64 import console_test
from release import ARCHIVE, DIST, FILES, PACKAGE, ROOT, checksum


def unpack(work):
    archive = DIST / ARCHIVE
    if checksum(archive) != (DIST / "SHA256SUMS").read_text(encoding="ascii"):
        raise RuntimeError("archive checksum mismatch")
    package = work / PACKAGE
    package.mkdir()
    with tarfile.open(archive, "r:gz") as tar:
        if sorted(tar.getnames()) != sorted(f"{PACKAGE}/{name}" for name in FILES):
            raise RuntimeError("unexpected distribution contents")
        for name in FILES:
            member = tar.getmember(f"{PACKAGE}/{name}")
            if not member.isfile():
                raise RuntimeError(f"expected a regular file for {name}")
            with tar.extractfile(member) as source, (package / name).open("wb") as target:
                shutil.copyfileobj(source, target)
    return package


def main():
    header = (ROOT / "src/abi/system.h").read_text(encoding="ascii")
    match = re.search(r'^#define ENTIRE_VERSION "([^"]+)"$', header, re.MULTILINE)
    if match is None:
        raise RuntimeError("missing ENTIRE_VERSION in src/abi/system.h")
    version = match[1]
    with tempfile.TemporaryDirectory(prefix="entire-release-") as directory:
        package = unpack(Path(directory))
        template = package / "entire.img"
        subprocess.run(["e2fsck", "-fn", template], check=True)
        original = hashlib.sha256(template.read_bytes()).digest()
        launch = [sys.executable, package / "run-qemu.py"]
        legacy = package / "vm"
        legacy.mkdir()
        (legacy / "entire.img").write_bytes(b"legacy")
        for marker in (None, b"x86_64\n"):
            if marker:
                (legacy / "architecture").write_bytes(marker)
            result = subprocess.run(launch + ["--setup-only", "--state-dir", legacy],
                                    stderr=subprocess.PIPE, check=False)
            if result.returncode == 0 or b"incompatible VM" not in result.stderr:
                raise RuntimeError(f"launcher accepted incompatible disk with marker {marker!r}")

        state = package / "vm-x86_64"
        subprocess.run(launch + ["--setup-only"], check=True)
        for name in ("entire.img", "root-password.txt"):
            if (state / name).stat().st_mode & 0o077:
                raise RuntimeError(f"insecure permissions for {name}")
        password = (state / "root-password.txt").read_bytes()
        console_test(state, launch + ["--headless"], version=version)
        console_test(state, launch + ["--headless"], reuse=True)
        if b"entire: root=ext4 data=journal" not in (state / "console.log").read_bytes().splitlines():
            raise RuntimeError("release did not boot a journaled Ext4 root")
        subprocess.run(["e2fsck", "-fn", state / "entire.img"], check=True)
        if (state / "root-password.txt").read_bytes() != password:
            raise RuntimeError("launch reset initial credentials")
        if (legacy / "entire.img").read_bytes() != b"legacy":
            raise RuntimeError("legacy VM was modified")
        if hashlib.sha256(template.read_bytes()).digest() != original:
            raise RuntimeError("release template was modified")
        print("RELEASE_OK x86_64 Ext4 archive, provisioning, login, fetch, pipe, logout and disk persistence")


if __name__ == "__main__":
    main()
