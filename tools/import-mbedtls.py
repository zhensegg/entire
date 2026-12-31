"""Reproduce the unmodified Mbed TLS and TF-PSA-Crypto source subset."""
from hashlib import sha256
from pathlib import Path
import sys
import tarfile

VERSION = "mbedtls-4.1.2"
SHA256 = "392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126"
ROOT = Path(__file__).resolve().parents[1] / "vendor" / "mbedtls"
DIRECTORIES = ("include", "library", "tf-psa-crypto/include", "tf-psa-crypto/core",
               "tf-psa-crypto/dispatch", "tf-psa-crypto/platform", "tf-psa-crypto/utilities",
               "tf-psa-crypto/extras", "tf-psa-crypto/drivers/builtin")

if __name__ == "__main__":
    archive = Path(sys.argv[1])
    if sha256(archive.read_bytes()).hexdigest() != SHA256:
        sys.exit("Unexpected upstream archive digest")
    if ROOT.exists() and any(ROOT.iterdir()):
        sys.exit("Import into an empty vendor/mbedtls directory")
    with tarfile.open(archive, "r:bz2") as release:
        for member in release:
            if not member.isfile():
                continue
            path = Path(member.name).relative_to(VERSION)
            if path not in (Path("LICENSE"), Path("tf-psa-crypto/LICENSE")):
                if path.suffix not in (".h", ".c") or not any(
                        path.is_relative_to(base) for base in DIRECTORIES):
                    continue
            target = ROOT / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(release.extractfile(member).read())
