# Makefile for Entire
.DEFAULT_GOAL := all

ARCH ?= x86_64

ifneq ($(ARCH),x86_64)
$(error Unsupported ARCH '$(ARCH)'. Entire requires x86_64)
endif

ARCH_CFLAGS := -m64 -mno-red-zone -fno-pie -fno-stack-protector
ARCH_ASFLAGS := --64
ELF_EMULATION := elf_x86_64

ifeq ($(shell uname -s),Darwin)
CROSS_COMPILE ?= x86_64-elf-
else
CROSS_COMPILE ?= x86_64-linux-gnu-
endif

# GNU Make already supplies host tool names as defaults.
ifneq ($(filter default undefined,$(origin CC)),)
CC = $(CROSS_COMPILE)gcc
endif
ifneq ($(filter default undefined,$(origin AS)),)
AS = $(CROSS_COMPILE)as
endif
ifneq ($(filter default undefined,$(origin LD)),)
LD = $(CROSS_COMPILE)ld
endif

MKFS_FAT ?= mkfs.vfat
PYTHON ?= python3
HOST_CC ?= cc

CFLAGS = -ffreestanding -nostdlib -Wall -Wextra -Werror -Isrc -std=gnu99 -g
ASFLAGS = --fatal-warnings
BUILD_DIR ?= build-x86_64
KERNEL = $(BUILD_DIR)/kernel.bin
CPUS ?= 1
CPU_COUNTS := 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32
ifneq ($(words $(CPUS)),1)
$(error CPUS must be a single number from 1 to 32)
endif
ifeq ($(filter $(CPU_COUNTS),$(CPUS)),)
$(error Unsupported CPUS '$(CPUS)'. Choose 1 through 32)
endif
DISK ?= ata
ifeq ($(DISK),ata)
QEMU_DISK = -hda $(IMAGE)
else ifeq ($(DISK),nvme)
QEMU_DISK = -drive file=$(IMAGE),if=none,id=entire_disk,format=raw \
            -device nvme,drive=entire_disk,serial=Entire,logical_block_size=512
QEMU_BOOT_DISK = -append disk=nvme
else
$(error Unsupported DISK '$(DISK)'. Choose ata or nvme)
endif

QEMU_FLAGS ?=
comma := ,
QEMU_CPU = $(if $(filter -cpu,$(QEMU_FLAGS)),,-cpu max)
# An explicit override also allows testing against the unmodified host QEMU.
LOCAL_QEMU := $(CURDIR)/build-qemu-xm/bin/qemu-system-x86_64
export ENTIRE_QEMU ?= $(if $(wildcard build-qemu-xm/bin/qemu-system-x86_64),$(LOCAL_QEMU),qemu-system-x86_64)

.PHONY: qemu-xm audit64
qemu-xm:
	tools/qemu/build-xm.sh

audit64:
	$(PYTHON) tools/audit64.py --disk $(DISK) --cpus $(CPUS)

.PHONY: blocktests storage-check
storage-check: blocktests nvmeprobe nvmeraw
	$(MAKE) DISK=ata smoketest filetests diskfaults
	$(MAKE) DISK=nvme smoketest filetests diskfaults

blocktests:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Isrc tests/block.c src/drivers/block/block.c -o "$(BUILD_DIR)/tests/block"
	"$(BUILD_DIR)/tests/block"

QEMU_TESTS = preempttests scopetests springio mntests springtests threadtests nvmeprobe smoketest xmtests alltests nettests netstress filetests vfstests diskfaults slowdisk diskoutage identitytests ttytests
.PHONY: all clean run check debug toolchain-check $(QEMU_TESTS)

# Link without a host runtime to check the selected compiler, assembler and linker together.
toolchain-check:
	@mkdir -p "$(BUILD_DIR)/toolchain"
	printf '%s\n' 'void probe_main(void) {}' | \
		$(CC) $(CFLAGS) $(ARCH_CFLAGS) -x c -c -o "$(BUILD_DIR)/toolchain/probe-c.o" -
	printf '%s\n' '.text' '.globl probe_start' 'probe_start:' 'jmp probe_main' | \
		$(AS) $(ASFLAGS) $(ARCH_ASFLAGS) -o "$(BUILD_DIR)/toolchain/probe-asm.o" -
	$(LD) -m $(ELF_EMULATION) -z noexecstack -e probe_start -o "$(BUILD_DIR)/toolchain/probe.elf" \
		"$(BUILD_DIR)/toolchain/probe-asm.o" "$(BUILD_DIR)/toolchain/probe-c.o"

USER_LIB_SRCS = src/lib/format.c src/lib/thread.c src/lib/string.c src/lib/malloc.c src/lib/syscalls.c src/lib/crt0.c src/lib/crypto.c src/lib/pwd.c src/lib/grp.c src/lib/auth.c
USER_BIN_C_SRCS = $(wildcard src/user/bin/*.c) src/user/echo_args.c src/user/hello.c

FS ?= ext4
ifeq ($(FS),ext4)
IMAGE_DIR = $(BUILD_DIR)/ext4
# The older fault fixture addresses specific 1 KiB Ext2 sectors. Run
# it on an isolated control disk after the journal recovery suite.
QEMU_TESTS := $(filter-out diskfaults,$(QEMU_TESTS))
diskfaults: ext4-check
	$(MAKE) FS=ext2 IMAGE_DIR=$(BUILD_DIR)/tests/ext2 diskfaults

format_root = mke2fs -t ext4 -b 4096 -I 256 -O none,extent,filetype,has_journal,sparse_super,large_file -E lazy_itable_init=0 $(IMAGE)
image_mkdir = debugfs -w -R "mkdir $(1)" $(IMAGE)
image_write = debugfs -w -R "write $(1) $(2)" $(IMAGE)
else ifeq ($(FS),ext2)
IMAGE_DIR = $(BUILD_DIR)
format_root = mke2fs -t ext2 -b 1024 $(IMAGE)
image_mkdir = e2mkdir $(IMAGE):$(1)
image_write = e2cp $(1) $(IMAGE):$(2)
else
$(error Unsupported FS '$(FS)'. Choose ext2 or ext4)
endif
ifeq ($(LOCK_ROOT),1)
IMAGE = $(IMAGE_DIR)/entire-locked.img
CREDENTIAL_FLAGS = --locked
else
IMAGE = $(IMAGE_DIR)/entire.img
endif
SHELL_ELF = $(BUILD_DIR)/shell.elf

OBJCOPY ?= $(CROSS_COMPILE)objcopy
KERNEL_C_SRCS = $(wildcard src/arch/x86_64/*.c) src/memory/heap.c src/lib/string.c \
                $(wildcard src/fs/*.c src/fs/*/*.c src/kernel/net/*.c src/kernel/gfx/*.c src/drivers/*/*.c) src/kernel/uring.c src/kernel/log.c src/kernel/log_store.c src/kernel/services.c src/kernel/service_config.c src/kernel/startup.c src/lib/stdio.c
KERNEL_OBJS = $(patsubst src/%.c,$(BUILD_DIR)/src/%.o,$(KERNEL_C_SRCS))
$(KERNEL_OBJS): override CFLAGS += -O2
ASM_OBJ = $(BUILD_DIR)/src/arch/x86_64/boot.o $(BUILD_DIR)/src/arch/x86_64/interrupts.o
KERNEL_ELF = $(BUILD_DIR)/kernel.elf

$(BUILD_DIR)/src/arch/x86_64/interrupts.o: src/arch/x86_64/interrupts.S Makefile
	@mkdir -p $(dir $@)
	$(CC) $(ARCH_CFLAGS) -Wa,--fatal-warnings -MMD -MP -c -o $@ $<

-include $(BUILD_DIR)/src/arch/x86_64/interrupts.d

USER_BIN_C_SRCS += src/user/networktests.c src/user/fwtests.c src/user/logtests.c src/user/servicetests.c src/user/quotatests.c src/user/servertests.c src/user/process_tests.c src/user/preempttests.c src/user/scopetests.c src/user/springio.c src/user/mntests.c src/user/springtests.c src/user/threadtests.c src/user/stress64.c
USER_LIB_OBJS = $(patsubst src/%.c,$(BUILD_DIR)/user/%.o,$(USER_LIB_SRCS))
USER_BIN_OBJS = $(patsubst src/%.c,$(BUILD_DIR)/user/%.o,$(USER_BIN_C_SRCS)) $(BUILD_DIR)/user/user/shell.o
USER_BIN_ELFS = $(patsubst src/%.c,$(BUILD_DIR)/bin/%.elf,$(USER_BIN_C_SRCS))

SPRING_LIB = $(BUILD_DIR)/user/libspringtrap.a
SPRING_OBJS = $(BUILD_DIR)/user/lib/springtrap/runtime.o $(BUILD_DIR)/user/lib/springtrap/context.o

$(BUILD_DIR)/user/lib/springtrap/context.o: src/lib/springtrap/context.S src/abi/stack.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(ARCH_CFLAGS) -Isrc -Wa,--fatal-warnings -c -o $@ $<

$(BUILD_DIR)/user/lib/springtrap/runtime.o: override CFLAGS += -mgeneral-regs-only
$(SPRING_LIB): $(SPRING_OBJS)
	$(CROSS_COMPILE)ar rcs $@ $^

-include $(BUILD_DIR)/user/lib/springtrap/runtime.d

$(BUILD_DIR)/user/%.o: src/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) -mcmodel=large -fstack-clash-protection -O2 -MMD -MP -c -o $@ $<

-include $(USER_LIB_OBJS:.o=.d) $(USER_BIN_OBJS:.o=.d)

$(SHELL_ELF): $(BUILD_DIR)/user/user/shell.o $(USER_LIB_OBJS) $(SPRING_LIB) src/arch/x86_64/user.ld
$(USER_BIN_ELFS): $(BUILD_DIR)/bin/%.elf: $(BUILD_DIR)/user/%.o $(USER_LIB_OBJS) $(SPRING_LIB) src/arch/x86_64/user.ld
DNS_PROGRAMS := $(addprefix $(BUILD_DIR)/bin/user/bin/,dns.elf dhcp.elf ping.elf nc.elf tlsget.elf) $(BUILD_DIR)/bin/user/networktests.elf
DNS_OBJS := $(BUILD_DIR)/user/lib/dns.o $(BUILD_DIR)/user/lib/dns_wire.o
$(DNS_PROGRAMS): $(DNS_OBJS)
$(DNS_PROGRAMS): DNS_LINK = $(DNS_OBJS)
-include $(DNS_OBJS:.o=.d)
WEBBY_PROGRAMS := $(addprefix $(BUILD_DIR)/bin/user/bin/,webby.elf queued.elf)
WEBBY_OBJ := $(BUILD_DIR)/user/vendor/webby.o
WEBBY_FLAGS := -DENTIRE_WEBBY -Ivendor/webby
$(addprefix $(BUILD_DIR)/user/user/bin/,webby.o queued.o): override CFLAGS += $(WEBBY_FLAGS)
$(WEBBY_OBJ): vendor/webby/webby.c vendor/webby/webby.h src/lib/webby/entire.h Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) $(WEBBY_FLAGS) -mcmodel=large -O2 -MMD -MP -c -o $@ $<
$(WEBBY_PROGRAMS): $(WEBBY_OBJ)
$(WEBBY_PROGRAMS): WEBBY_LINK = $(WEBBY_OBJ)
-include $(WEBBY_OBJ:.o=.d)
TLS_PROGRAMS := $(addprefix $(BUILD_DIR)/bin/user/bin/,httpsd.elf tlsget.elf)
$(TLS_PROGRAMS): $(BUILD_DIR)/user/libtls.a
$(TLS_PROGRAMS): TLS_LINK = --gc-sections $(BUILD_DIR)/user/libtls.a $(shell $(CC) -print-libgcc-file-name)
include src/lib/ssh/build.mk

$(SHELL_ELF) $(USER_BIN_ELFS):
	@mkdir -p $(dir $@)
	$(LD) -m $(ELF_EMULATION) -z noexecstack -T src/arch/x86_64/user.ld -o $@ $< $(WEBBY_LINK) $(DNS_LINK) $(TLS_LINK) $(SSH_LINK) $(USER_LIB_OBJS) $(SPRING_LIB)

$(KERNEL_ELF): $(ASM_OBJ) $(KERNEL_OBJS) src/arch/x86_64/link.ld
	$(LD) -m $(ELF_EMULATION) -z noexecstack -T src/arch/x86_64/link.ld \
		-Map=$(BUILD_DIR)/kernel.map -o $@ $(ASM_OBJ) $(KERNEL_OBJS)

$(KERNEL): $(KERNEL_ELF)
	$(OBJCOPY) -O binary $< $@

debug: QEMU_FLAGS += -s -S
run debug: $(IMAGE)
	"$(ENTIRE_QEMU)" $(QEMU_FLAGS) $(QEMU_CPU) -smp $(CPUS) -no-reboot -serial stdio -monitor none -kernel $(KERNEL) $(QEMU_DISK) $(QEMU_BOOT_DISK) \
		-device e1000,netdev=u0 -netdev user,id=u0,hostfwd=tcp:127.0.0.1:5555-:80

$(QEMU_TESTS) longmode stress64: $(IMAGE)
	$(PYTHON) tools/qemu-test.py $@ "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS)

LOG_TEST = $(BUILD_DIR)/tests/log-fault.bin
$(LOG_TEST): tests/log-fault.c $(ASM_OBJ) $(KERNEL_OBJS) src/arch/x86_64/link.ld
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) -mgeneral-regs-only -O2 -c -o $@.o $<
	$(LD) -m $(ELF_EMULATION) -z noexecstack -T src/arch/x86_64/link.ld \
		--wrap=fs_replace_file --wrap=start_userspace --wrap=block_write_sectors -o $@.elf $(ASM_OBJ) $(KERNEL_OBJS) $@.o
	$(OBJCOPY) -O binary $@.elf $@

.PHONY: dhcp networktests network-check network-unit
dhcp: $(IMAGE)
	"$(ENTIRE_QEMU)" $(QEMU_FLAGS) $(QEMU_CPU) -smp $(CPUS) -no-reboot -serial stdio -monitor none -kernel $(KERNEL) $(QEMU_DISK) \
		-append "disk=$(DISK) ip=dhcp" -nic user,model=e1000

network-unit:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Isrc tests/network.c src/lib/dns_wire.c src/kernel/net/dhcp_wire.c -o "$(BUILD_DIR)/tests/network"
	"$(BUILD_DIR)/tests/network"

networktests network-check: $(IMAGE) network-unit
	$(PYTHON) tools/network-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) \
		--cpus $(if $(filter network-check,$@),1 2 4 8 16 32,$(CPUS))

.PHONY: tlstests tls-check https
tlstests tls-check https: $(IMAGE)
	$(PYTHON) tools/tls-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) \
		--cpus $(if $(filter tls-check,$@),$(CPU_COUNTS),$(CPUS)) $(if $(filter https,$@),--serve)

.PHONY: fwtests firewall-check firewall-unit
firewall-unit:
	@mkdir -p "$(BUILD_DIR)/tests"
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Isrc tests/firewall.c src/kernel/net/policy.c -o "$(BUILD_DIR)/tests/firewall"
	"$(BUILD_DIR)/tests/firewall"

fwtests firewall-check: $(IMAGE) firewall-unit
	$(PYTHON) tools/firewall-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) \
		--cpus $(if $(filter firewall-check,$@),$(CPU_COUNTS),$(CPUS))

.PHONY: logtests logs-check
logtests logs-check: $(IMAGE) $(LOG_TEST)
	$(PYTHON) tools/log-test.py "$(KERNEL)" "$(IMAGE)" --fault-kernel "$(LOG_TEST)" --disk $(DISK) \
		$(if $(filter ext4,$(FS)),--ext4) --cpus $(if $(filter logs-check,$@),$(CPU_COUNTS),$(CPUS))

.PHONY: services servicetests services-check
services: $(IMAGE)
	"$(ENTIRE_QEMU)" $(QEMU_FLAGS) $(QEMU_CPU) -smp $(CPUS) -no-reboot -serial stdio -monitor none -kernel $(KERNEL) $(QEMU_DISK) \
		-append "disk=$(DISK) services$(if $(filter 1,$(DHCP)), ip=dhcp)" -device e1000,netdev=u0 -netdev user,id=u0,restrict=on,hostfwd=tcp:127.0.0.1:8080-:8080$(if $(filter 1,$(WEBBY)),$(comma)hostfwd=tcp:127.0.0.1:8081-:8081)$(if $(filter 1,$(QUEUE)),$(comma)hostfwd=tcp:127.0.0.1:8082-:8082)$(if $(filter 1,$(SSH)),$(comma)hostfwd=tcp:127.0.0.1:8022-:8022)

servicetests: $(IMAGE)
	$(PYTHON) tools/service-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS)

services-check: $(IMAGE)
	$(PYTHON) tools/service-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --invalid --cpus $(CPU_COUNTS)

SSH_TEST_CPUS ?= $(CPU_COUNTS)

.PHONY: ssh-check ssh-check-image
ssh-check:
	$(MAKE) FS=ext4 LOCK_ROOT=1 ssh-check-image

ssh-check-image: $(IMAGE)
	$(PYTHON) tools/ssh-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(SSH_TEST_CPUS)

.PHONY: queue-check queue-check-image
queue-check:
	$(MAKE) FS=ext4 LOCK_ROOT=0 queue-check-image

queue-check-image: $(IMAGE)
	$(PYTHON) tools/queue-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS)

.PHONY: webby-check webby-check-image
webby-check:
	$(MAKE) FS=ext4 LOCK_ROOT=0 webby-check-image

webby-check-image: $(IMAGE)
	$(PYTHON) tools/webby-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS)

SERVER_RECOVERY_CPUS ?= 1 4 32

.PHONY: server-recovery-check server-recovery-image
server-recovery-check:
	$(MAKE) FS=ext4 LOCK_ROOT=1 server-recovery-image

server-recovery-image: $(IMAGE)
	$(PYTHON) tools/server-recovery-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(SERVER_RECOVERY_CPUS)

.PHONY: server servertests server-check
server servertests: $(IMAGE)
	$(PYTHON) tools/server-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS) $(if $(filter server,$@),--run)

server-check: $(IMAGE)
	@set -e; for n in 1 2 7 16 32; do \
		echo "servertests $(DISK) $$n CPU(s)"; \
		$(PYTHON) tools/server-test.py "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $$n; \
	done

.PHONY: springio-check
springio-check: $(IMAGE)
	@set -e; for n in $(CPU_COUNTS); do \
		echo "springio $(DISK) $$n CPU(s)"; \
		$(PYTHON) tools/qemu-test.py springio "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $$n; \
	done

.PHONY: preempt-check
preempt-check: $(IMAGE)
	@set -e; for n in $(CPU_COUNTS); do \
		echo "preempttests $(DISK) $$n CPU(s)"; \
		$(PYTHON) tools/qemu-test.py preempttests "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $$n; \
	done

.PHONY: scope-check
scope-check: $(IMAGE)
	@set -e; for n in $(CPU_COUNTS); do \
		echo "scopetests $(DISK) $$n CPU(s)"; \
		$(PYTHON) tools/qemu-test.py scopetests "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $$n; \
	done

.PHONY: mn-check
mn-check: $(IMAGE)
	@set -e; for n in $(CPU_COUNTS); do \
		echo "mntests $(DISK) $$n CPU(s)"; \
		$(PYTHON) tools/qemu-test.py mntests "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $$n; \
	done

.PHONY: spring-check
spring-check: $(IMAGE)
	@set -e; for pair in 1:16 2:128 7:128 32:128 4:1024; do \
		echo "springtests $(DISK) $$pair (CPUs:MiB)"; \
		$(PYTHON) tools/qemu-test.py springtests "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $${pair%:*} --memory $${pair#*:}; \
	done

.PHONY: thread-check
thread-check: $(IMAGE)
	@set -e; for cpus in 1 2 4 7 8 16 32; do \
		echo "threadtests $(DISK) $$cpus CPU(s)"; \
		$(PYTHON) tools/qemu-test.py threadtests "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $$cpus --memory 16; \
	done

# Run sequentially because each stress guest uses the same host ports.
.PHONY: smp-check smp-topology
smp-topology: $(IMAGE)
	$(PYTHON) tools/qemu-test.py smptopology "$(KERNEL)" "$(IMAGE)" --memory 16 --disk $(DISK)

smp-check: smp-topology
	PYTHONPATH=tools $(PYTHON) tests/net_relay.py
	@set -e; for disk in ata nvme; do \
		for cpus in 1 2 7 32; do \
			echo "stress64 $$disk $$cpus CPU(s)"; \
			$(PYTHON) tools/qemu-test.py stress64 "$(KERNEL)" "$(IMAGE)" --disk $$disk --cpus $$cpus; \
		done; \
	done

.PHONY: longmode stress64
check: longmode smoketest
	$(PYTHON) tools/qemu-test.py longmode "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS) --memory 16
	$(PYTHON) tools/qemu-test.py longmode "$(KERNEL)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS) --memory 5120

all: $(IMAGE)

.PHONY: release release-check
release:
	$(PYTHON) tools/release.py

release-check: release
	$(PYTHON) tools/check-release.py

.DELETE_ON_ERROR:
$(IMAGE): $(KERNEL) $(SHELL_ELF) $(USER_BIN_ELFS) src/etc/passwd src/etc/groups src/etc/services.conf src/etc/firewall.conf src/etc/queue.empty tools/init-credentials.py tools/check-image.py Makefile
	@rm -f $(IMAGE)
	@mkdir -p $(dir $@)
	umask 077; dd if=/dev/zero of=$(IMAGE) bs=1M count=64
	$(format_root)
	$(call image_mkdir,/bin)
	$(call image_mkdir,/etc)
	$(call image_mkdir,/root)
	$(call image_mkdir,/home)
	$(call image_mkdir,/var)
	$(call image_mkdir,/var/log)
	$(call image_mkdir,/var/queue)
	$(call image_write,src/etc/queue.empty,/var/queue/state)
	@set -e; for file in /var/queue /var/queue/state; do \
		debugfs -w -R "sif $$file uid 65531" $(IMAGE); \
		debugfs -w -R "sif $$file gid 65531" $(IMAGE); \
	done
	debugfs -w -R 'sif /var/queue mode 040700' $(IMAGE)
	debugfs -w -R 'sif /var/queue/state mode 0100600' $(IMAGE)
	$(call image_write,src/etc/passwd,/etc/passwd)
	$(call image_write,src/etc/groups,/etc/groups)
	$(call image_write,src/etc/services.conf,/etc/services.conf)
	$(call image_write,src/etc/firewall.conf,/etc/firewall.conf)
	$(PYTHON) tools/init-credentials.py $(IMAGE_DIR) $(CREDENTIAL_FLAGS)
	$(call image_write,$(IMAGE_DIR)/shadow,/etc/shadow)
	echo "Hello from $(if $(filter ext4,$(FS)),Ext4,Ext2) real disk!" > $(IMAGE_DIR)/message.txt
	$(call image_write,$(IMAGE_DIR)/message.txt,/message.txt)
	$(call image_write,$(SHELL_ELF),/shell.elf)
	debugfs -w -R 'sif /shell.elf mode 0100755' $(IMAGE)
	$(call image_write,$(SHELL_ELF),/bin/shell.elf)
	debugfs -w -R 'sif /bin/shell.elf mode 0100755' $(IMAGE)
	set -e; for elf in $(USER_BIN_ELFS); do \
		$(call image_write,$$elf,/bin/$$(basename $$elf)); \
		debugfs -w -R "sif /bin/$$(basename $$elf) mode 0100755" $(IMAGE); \
	done
	@set -e; for path in / /etc /bin /home /var /var/log /root /shell.elf /bin/shell.elf /message.txt /etc/passwd /etc/groups /etc/services.conf /etc/firewall.conf /etc/shadow $$(for elf in $(USER_BIN_ELFS); do echo /bin/$$(basename $$elf); done); do \
		debugfs -w -R "sif $$path uid 0" $(IMAGE); \
		debugfs -w -R "sif $$path gid 0" $(IMAGE); \
	done
	@set -e; for path in / /etc /bin /home /var; do \
		debugfs -w -R "sif $$path mode 040755" $(IMAGE); \
	done
	debugfs -w -R 'sif /etc/passwd mode 0100644' $(IMAGE)
	debugfs -w -R 'sif /etc/groups mode 0100644' $(IMAGE)
	debugfs -w -R 'sif /etc/firewall.conf mode 0100600' $(IMAGE)
	debugfs -w -R 'sif /etc/services.conf mode 0100644' $(IMAGE)
	debugfs -w -R 'sif /etc/shadow mode 0100600' $(IMAGE)
	rm -f $(IMAGE_DIR)/shadow
	debugfs -w -R 'sif /bin/su.elf mode 0104755' $(IMAGE)
	debugfs -w -R 'sif /bin/passwd.elf mode 0104755' $(IMAGE)
	debugfs -w -R 'sif /root mode 040700' $(IMAGE)
	debugfs -w -R 'sif /var/log mode 040700' $(IMAGE)
	debugfs -w -R 'sif /message.txt mode 0100644' $(IMAGE)
	$(PYTHON) tools/check-image.py $(IMAGE) $(SHELL_ELF) $(USER_BIN_ELFS) $(CREDENTIAL_FLAGS)

$(BUILD_DIR)/src/fs/ext4/%.o: override CFLAGS += -fno-strict-aliasing

# Keep kernel C code independent of the FPU/SSE state.
$(KERNEL_OBJS): override CFLAGS += -mgeneral-regs-only

$(BUILD_DIR)/src/%.o: src/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) -MMD -MP -c -o $@ $<

-include $(KERNEL_OBJS:.o=.d)

$(BUILD_DIR)/src/%.o: src/%.asm Makefile
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $(ARCH_ASFLAGS) -o $@ $<

clean:
	rm -rf $(BUILD_DIR)

# Link the destructive raw block tests only into a separate test kernel.
.PHONY: nvmeraw
nvmeraw: $(BUILD_DIR)/tests/nvme.bin
	$(PYTHON) tools/qemu-test.py nvmeraw "$<" --cpus $(CPUS)

$(BUILD_DIR)/tests/nvme.bin: tests/nvme.c $(ASM_OBJ) $(KERNEL_OBJS) src/arch/x86_64/link.ld
	@mkdir -p "$(BUILD_DIR)/tests"
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) -mgeneral-regs-only -O2 -c -o $(BUILD_DIR)/tests/nvme.o $<
	$(LD) -m $(ELF_EMULATION) -z noexecstack -T src/arch/x86_64/link.ld --wrap=fs_init \
		-o $(BUILD_DIR)/tests/nvme.elf $(ASM_OBJ) $(KERNEL_OBJS) $(BUILD_DIR)/tests/nvme.o
	$(OBJCOPY) -O binary $(BUILD_DIR)/tests/nvme.elf $@

# Fault injection is linked exclusively into this test kernel.
EXT4_TEST = $(BUILD_DIR)/tests/ext4.bin
$(BUILD_DIR)/tests/ext4.o: tests/ext4.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) -mgeneral-regs-only -O2 -MMD -MP -c -o $@ $<

-include $(BUILD_DIR)/tests/ext4.d

$(EXT4_TEST): $(BUILD_DIR)/tests/ext4.o $(ASM_OBJ) $(KERNEL_OBJS) src/arch/x86_64/link.ld
	$(LD) -m $(ELF_EMULATION) -z noexecstack -T src/arch/x86_64/link.ld \
		--wrap=OSmain --wrap=start_userspace --wrap=block_write_sectors \
		-o $@.elf $(ASM_OBJ) $(KERNEL_OBJS) $<
	$(OBJCOPY) -O binary $@.elf $@

.PHONY: ext4-check ext4-recovery
ext4-check:
	$(MAKE) FS=ext4 LOCK_ROOT=1 ext4-recovery

ext4-recovery: $(IMAGE) $(EXT4_TEST)
	$(PYTHON) tools/ext4-recovery.py "$(EXT4_TEST)" "$(IMAGE)" --disk $(DISK) --cpus $(CPUS)

include src/lib/tls/build.mk
