#!/usr/bin/env bash
# Helper script to build and run the Entire OS on macOS (M1/M2/M3/M4 Apple Silicon)

export PATH="/opt/homebrew/opt/e2fsprogs/bin:/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$PATH"

if [[ -x /opt/homebrew/opt/openssl@3/bin/openssl ]]; then
    export OPENSSL="${OPENSSL:-/opt/homebrew/opt/openssl@3/bin/openssl}"
fi

export QEMU_FLAGS="-display cocoa,zoom-to-fit=on"

case "$1" in
    run)
        make run
        ;;
    check)
        make check
        ;;
    test)
        make smoketest
        ;;
    server-recovery-check|ssh-check|queue-check|webby-check|dhcp|networktests|network-check|network-unit|https|tlstests|tls-check|fwtests|firewall-check|firewall-unit|logtests|logs-check|services|servicetests|services-check|server|servertests|server-check|qemu-xm|blocktests|nvmeprobe|nvmeraw|storage-check|ext4-check|springio|springio-check|preempttests|preempt-check|scopetests|scope-check|mntests|mn-check|springtests|spring-check|threadtests|thread-check|smp-check|smp-topology|audit64|release|release-check|stress64|longmode|xmtests|alltests|nettests|netstress|filetests|vfstests|diskfaults|slowdisk|diskoutage|identitytests|ttytests|toolchain-check)
        make "$1"
        ;;
    clean)
        make clean
        ;;
    *)
        make all
        ;;
esac
