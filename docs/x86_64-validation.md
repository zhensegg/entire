# x86-64 validation and security review

## Reproduce the checks

On macOS run `./build_macos.sh audit64`. On other hosts put the cross toolchain,
QEMU, e2fsprogs, e2tools, mtools and dosfstools on PATH and run
`python3 tools/audit64.py` from the repository. Network tests use TCP and UDP
port 15555 on loopback. The largest guest is configured with 5 GiB of RAM.

The runner builds both a locked template and a provisioned image in a private
temporary directory. Interactive input goes to a new QEMU instance via its
monitor. Only the newly generated password is used. Guests run against snapshots
or temporary copies. Each suite must return its expected status and print its
own completion markers. A failed suite leaves the final status nonzero.

## Review scope

The checks cover the guest boundary between Ring 3 and the kernel, process and
descriptor ownership, access to Ext2 objects under real and effective IDs,
and error handling during asynchronous operations. The trusted base includes
the build host, boot configuration, kernel and original disk image. The test
operator controls QEMU boot arguments, including modes that start privileged
test programs. Only use those modes on disposable images.

| Area | Evidence required |
| --- | --- |
| Image | Both builds have root-owned system files, a private shadow database and the expected modes for login, shell, su and passwd. Each installed program matches its build output. ELF64 load ranges must be page-disjoint with an executable entry and no writable executable segment. |
| Console | Keyboard login as root, identity, file redirection, pipeline and return to login. TTY tests check background isolation, Ctrl+C and pipeline recovery. |
| Memory and interrupts | Kernel text, constants, writable data, guard pages, direct-map exclusions, user mapping flags, copy-on-write, low-memory rollback, high frames, all 256 IDT descriptors, TSS and emergency stacks. |
| Processes | Preemption, x87/SSE state, fork and exec, exit status, orphan and zombie cleanup, signal permissions, denied waits and interruption during pipe reads or a timed queue wait. |
| Accounts | Input boundaries, clearing incomplete input, account creation, password changes, real and effective IDs, protected files and disk worker credentials. |
| Ext2 access | Directory search and enumeration have separate checks. Changing entries requires write and search. Ownership must fit the on-disk fields. Unprivileged writes clear set-ID bits. |
| Storage | Byte equality after multi-megabyte queued transfers on Ext2 and FAT32, overwrites around sector/page/indirect boundaries, shared offsets across fork, injected disk errors, remount and read-only filesystem checks. |
| Descriptors and queues | 4096 open files, sparse descriptors, short reads, atomic pipe writes, pending reads after close, timeout followed by completion, partial CQE collection and cleanup across exec. |
| Network | ICMP, TCP and UDP round trips, socket aliases after fork and dup2, concurrent streams, queue pressure, packet loss and reordering in the QEMU test setup. |

## Results for the working tree based on 51b3393

Test environment on 2026-12-20 (Moscow time) used QEMU 11.0.2 with TCG on
Apple silicon and x86_64-elf GCC 16.2.0. The installed QEMU binary listed
only TCG for x86-64.

| Check | Guest RAM in MiB | Result |
| --- | --- | --- |
| Locked and provisioned images | Host checks | 39 installed ELF64 programs checked per image |
| Console, smoke boot and TTY | 128 | Passed |
| Long mode and process tests | 16, 128, 5120 | Passed |
| General tests | 16, 128, 384 | 108, 108 and 109 passed respectively |
| File and network transfers | 128, 5120 | Passed |
| Disk faults and remount | 128 | Passed, including both filesystem checks |
| Network stress | 128 | Passed |
| Account and disk worker identity | 128 | Passed, including line input cleanup and denied reads and writes |
| SIMD exception delivery | 128 | Masked operation passed. Both unmasked operations failed. |

The final runner reported **16 passed, 1 failed**. The image checks run before
the 17 guest scenarios and are counted separately. The shared i386 paths
also passed the general tests, identity, TTY, storage, disk faults and
network exchanges in separate 128 MiB runs.

The initial directory-access regression and the image ownership discrepancy
were corrected in the working tree. A separate copy with a mismatched shell
owner was rejected by the image checker. Previously generated images are
unchanged. Back up user data before replacing an older image.

### Open check for SIMD exceptions

Run `ARCH=x86_64 ./build_macos.sh xmtests` on macOS, or
`make ARCH=x86_64 xmtests` with the toolchain on PATH. The test expects
the child to terminate with status 136 and the parent's SIMD state to survive.
In these runs, division by zero and invalid arithmetic set the MXCSR status
bits and returned to the child. Traces with the qemu64 and max CPU models
recorded no vector 19 entry. IDT configuration, CR4 and the kernel's exception
classification passed separate checks. Hardware delivery through the complete
handler remains unverified. Repeat on an independent x86-64 execution backend
before marking this case as passed.

## Remaining hardening work

1. Confirm real SIMD trap delivery on another backend. Keep the unmasked
   cases mandatory even where the installed emulator returns without trapping.
2. The x86-64 build uses fixed-address static programs and disables the
   compiler stack protector. Page guards and non-executable mappings cover
   different properties. Plan stack canaries and a position-independent
   loader separately and validate both in the guest.
3. Review the separate i386 linker layout before drawing conclusions about
   that build. The i386 linker reported writable executable LOAD segments
   during the compatibility run. The ELF64 checks do not cover ELF32.

## Limits

This is a regression and defensive configuration review. It does not certify
isolation against arbitrary hostile programs or disk images. The runs used a
single virtual CPU, a trusted boot path, QEMU's emulated devices and local
test peers. Real hardware, SMP, physical power loss and external networks
remain outside this matrix. FAT32 is tested for data integrity and recovery.
The Unix ownership checks apply to Ext2. ELF64 permission results apply only
to the 64-bit build.
