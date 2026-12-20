#!/usr/bin/env bash
# Helper script to build and run the Entire OS on macOS (M1/M2/M3/M4 Apple Silicon)

export PATH="/opt/homebrew/opt/e2fsprogs/bin:/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$PATH"

export QEMU_FLAGS="-display cocoa,zoom-to-fit=on"

case "$1" in
    audit64)
        python3 tools/audit64.py
        ;;
    run)
        make run
        ;;
    check)
        make check
        ;;
    test)
        make smoketest
        ;;
    release|release-check|stress64|longmode|xmtests|alltests|nettests|netstress|filetests|diskfaults|identitytests|ttytests|toolchain-check)
        make "$1"
        ;;
    clean)
        make clean
        ;;
    *)
        make all
        ;;
esac
