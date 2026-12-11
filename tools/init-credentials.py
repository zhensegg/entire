"""Generate a unique initial root credential for a newly built image."""

import hashlib
import os
from pathlib import Path
import secrets
import sys
import tempfile


def write_private(path, value):
    with tempfile.NamedTemporaryFile(mode="w", encoding="ascii", dir=path.parent,
                                     prefix=f".{path.name}-", delete=False) as output:
        temporary = Path(output.name)
        try:
            output.write(value)
            output.flush()
            os.replace(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)


directory = Path(sys.argv[1])
password = secrets.token_hex(12)
salt = secrets.token_bytes(16)
digest = hashlib.pbkdf2_hmac("sha256", password.encode("ascii"), salt, 600_000)
write_private(directory / "root-password.txt", password + "\n")
write_private(directory / "shadow", f"root:p1${salt.hex()}${digest.hex()}\n")
print(f"Initial root password saved in {directory / 'root-password.txt'}", flush=True)
