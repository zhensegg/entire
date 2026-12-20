# Zhensegg Entire v2.0.0 for QEMU · x86-64

This package boots the 64-bit kernel and ELF64 user space on macOS and Linux.
It requires Python 3, QEMU with `qemu-system-x86_64` and e2fsprogs with
`debugfs`. On macOS with Homebrew, install them with

```sh
brew install python qemu e2fsprogs
export PATH="$(brew --prefix e2fsprogs)/sbin:$PATH"
```

## Verify and launch

Put the archive and its matching `SHA256SUMS` in the same directory.
Run `shasum -a 256 -c SHA256SUMS` on macOS or `sha256sum -c SHA256SUMS`
on Linux. After verification, extract the package in a writable directory.

```sh
tar -xzf zhensegg-entire-x86_64-qemu.tar.gz
cd zhensegg-entire-x86_64-qemu
python3 run-qemu.py
```

The first run creates a private writable disk in `vm-x86_64/`. Log in as
`root` with the initial password stored in `vm-x86_64/root-password.txt`.
Keep it private. Run `passwd` in the guest to change the password. Subsequent
launches reuse your disk. The packaged `entire.img` stays locked.

Try `fetch`, `sleep 10000 &` followed by `ps`, and `ping 10.0.2.2`.
Use `exit` to return to the login screen.

## VM options

- `--state-dir PATH` chooses a separate VM directory.
- `--setup-only` initializes the VM without launching QEMU.
- `--headless` opens the QEMU monitor in the terminal and logs COM1 to
  `console.log` in the VM directory. Type `quit` at the monitor to stop QEMU.
  Use the default graphical launch for interactive login.

## Upgrading from i386

Keep the old `vm/` directory and its matching 32-bit package together.
Back up that VM and transfer user files into a fresh x86-64 installation.
The new launcher rejects existing VM directories without an x86-64 marker.
The 32-bit system binaries cannot run under the ELF64 loader.
