# Zhensegg Entire v1.0.0 for QEMU

Entire is an experimental 32-bit x86 operating system. This package is intended
for QEMU on macOS and Linux.

Install Python 3, QEMU with `qemu-system-i386`, and e2fsprogs with `debugfs`.
On macOS with Homebrew, run:

```sh
brew install python qemu e2fsprogs
export PATH="$(brew --prefix e2fsprogs)/sbin:$PATH"
```

Extract the archive into a writable directory and run:

```sh
python3 run-qemu.py
```

The first run creates a private writable disk in `vm/`. At the QEMU login
prompt, use `root` and the initial password stored in `vm/root-password.txt`.
Keep this file private. The launcher reuses your VM on subsequent runs.
Use `--state-dir` to keep a separate VM or `--setup-only` to initialize it
without opening QEMU.

Try `fetch`, `sleep 10000 &` followed by `ps`, and `ping 10.0.2.2` inside the
guest. Use `passwd` to change your password and `exit` to return to the login
screen.

Verify the downloaded archive against the `SHA256SUMS` asset with
`shasum -a 256 -c SHA256SUMS` on macOS or `sha256sum -c SHA256SUMS` on Linux.
