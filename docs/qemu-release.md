# Zhensegg Entire for QEMU · x86-64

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

The first run creates a private writable Ext4 disk in `vm-x86_64/`. Log in as
`root` with the initial password stored in `vm-x86_64/root-password.txt`.
Keep it private. Run `passwd` in the guest to change the password. Subsequent
launches reuse your disk. The packaged `entire.img` stays locked.

The kernel replays the journal at startup if a write was interrupted.
Existing compatible VM directories retain their original filesystem and
password. Use a fresh `--state-dir` to try Ext4 alongside an older Ext2 VM.
Keep a backup before replacing your existing VM.

Use `python3 run-qemu.py --dhcp` for dynamic IPv4 settings. In the guest
run `dhcp status` and `dns server` to inspect the configuration. The default
launcher retains QEMU's fixed network profile.

Try `fetch`, `sleep 10000 &` followed by `ps`, and `ping 10.0.2.2`.
Use `exit` to return to the login screen.

## VM options

- `--state-dir PATH` chooses a separate VM directory.
- `--setup-only` initializes the VM without launching QEMU.
- `--headless` opens the QEMU monitor in the terminal and logs COM1 to
  `console.log` in the VM directory. Type `quit` at the monitor to stop QEMU.
  Use the default graphical launch for interactive login.

## Moving from v1.0.0 or v2.0.0

Keep your old VM with its original package and back up your files.
The native syscall ABI requires a matching kernel and user space.
The launcher rejects older VM directories before opening the disk for
writing. Choose a fresh directory with `--state-dir` and transfer your data.
Rebuild programs that depend on the old syscall interface.
