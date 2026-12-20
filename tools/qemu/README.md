# Optional QEMU TCG build for SIMD exceptions

On Apple silicon the stock QEMU 11.0.2 TCG backend sets MXCSR status bits
and continues past unmasked SSE division faults. The kernel cannot handle
an exception that the emulator never delivers. The default tests still
require an actual fault.

## Build and run

Run these commands from the Entire source root. The build downloads the
[QEMU 11.0.2 source archive](https://download.qemu.org/qemu-11.0.2.tar.xz),
checks the pinned SHA-256 digest, applies the patch, and builds only the
x86-64 system emulator. QEMU configure may fetch additional build dependencies.
Use a trusted build machine with a C compiler, Python 3, Git, curl, tar,
shasum, patch, Ninja, pkg-config, GLib, pixman, zlib and libslirp.
Linux also needs SDL2 development headers. On macOS with Homebrew use

```sh
brew install ninja pkgconf glib pixman libslirp
make qemu-xm
./build_macos.sh audit64
```

On Linux run `make qemu-xm` and `make audit64`. The Makefile selects
`build-qemu-xm/bin/qemu-system-x86_64` after this optional build. Set
`ENTIRE_QEMU` to an executable name or absolute path to override it.
For example, `make ENTIRE_QEMU=qemu-system-x86_64 xmtests` uses the
executable on PATH. Direct Python invocations and unpacked distributions
also use PATH unless you set `ENTIRE_QEMU`. The local emulator and its
firmware are excluded from Git and the Entire release archive.

## Scope

The patch changes the TCG helpers for scalar and packed single and double
precision add, subtract, multiply, divide, minimum and maximum. It isolates
the flags raised by one instruction, merges them with sticky flags, and
checks the masks before writing any destination lane. An unmasked exception
uses the faulting instruction address and raises vector 19 when CR4.OSXMMEXCPT
is set. Otherwise the CPU raises invalid opcode.

This is a local development patch against the pinned source version. Other
operations, including conversions and square roots, are outside its scope.
The [guest tests](../../src/user/bin/xmtests.c) exercise DIVSS and DIVPS.
Compare the same guest on Bochs and QEMU using the
[validation guide](../../docs/x86_64-validation.md#simd-exception-delivery-across-emulators).
