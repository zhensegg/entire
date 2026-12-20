#!/bin/sh
# Build the optional TCG test backend without replacing the host's QEMU.
set -eu
umask 077
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
prefix="$(cd "$here/../.." && pwd)/build-qemu-xm"
version=11.0.2
sha256=3745f6ea88e2e87fe0dc838b2b1d4e0a770bf48e01a1d5a186842a1fff76ccf5
work=$(mktemp -d "${TMPDIR:-/tmp}/entire-qemu.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
cd "$work"
work=$(pwd)
curl --fail --location --proto-redir '=https' --proto '=https' --output qemu.tar.xz \
    "https://download.qemu.org/qemu-$version.tar.xz"
printf '%s  qemu.tar.xz\n' "$sha256" | shasum -a 256 -c -
tar -xf qemu.tar.xz
src="$work/qemu-$version"
patch -d "$src" -p1 < "$here/qemu-$version-xm.patch"
mkdir out
cd out
set -- --target-list=x86_64-softmmu --without-default-features \
    --enable-tcg --enable-slirp --enable-pixman --disable-docs --disable-werror \
    --prefix="$prefix" --with-pkgversion=Entire-XM
if [ "$(uname -s)" = Darwin ]; then
    set -- "$@" --enable-cocoa
else
    set -- "$@" --enable-sdl
fi
"$src/configure" "$@"
ninja -j "${JOBS:-4}" qemu-system-x86_64

# Keep only the emulator and the PC firmware used by Entire.
mkdir -p "$prefix/bin" "$prefix/share/qemu"
for file in kvmvapic.bin bios.bin bios-256k.bin vgabios-stdvga.bin vgabios.bin \
            efi-e1000.rom pxe-e1000.rom multiboot_dma.bin linuxboot_dma.bin; do
    cp "$src/pc-bios/$file" "$prefix/share/qemu/"
done
install -m 755 qemu-system-x86_64 "$prefix/bin/qemu-system-x86_64"
"$prefix/bin/qemu-system-x86_64" --version
