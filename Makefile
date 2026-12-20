# Makefile for Entire
.DEFAULT_GOAL := all

ARCH ?= x86_64

ifeq ($(ARCH),i386)
TARGET_CPU := i686
DEFAULT_BUILD_DIR := build
ARCH_CFLAGS := -m32
ARCH_ASFLAGS := --32
ELF_EMULATION := elf_i386
else ifeq ($(ARCH),x86_64)
TARGET_CPU := x86_64
DEFAULT_BUILD_DIR := build-x86_64
ARCH_CFLAGS := -m64 -mno-red-zone -fno-pie -fno-stack-protector
ARCH_ASFLAGS := --64
ELF_EMULATION := elf_x86_64
else
$(error Unsupported ARCH '$(ARCH)'. Use i386 or x86_64)
endif

ifeq ($(shell uname -s),Darwin)
CROSS_COMPILE ?= $(TARGET_CPU)-elf-
else
CROSS_COMPILE ?= $(TARGET_CPU)-linux-gnu-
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

CFLAGS = -ffreestanding -nostdlib -Wall -Wextra -Werror -Isrc -std=gnu99 -g
ASFLAGS = --fatal-warnings
BUILD_DIR ?= $(DEFAULT_BUILD_DIR)
KERNEL = $(BUILD_DIR)/kernel.bin
QEMU_FLAGS ?=

QEMU_TESTS = smoketest xmtests alltests nettests netstress filetests diskfaults identitytests ttytests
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

USER_LIB_SRCS = src/lib/string.c src/lib/malloc.c src/lib/syscalls.c src/lib/crt0.c src/lib/crypto.c src/lib/pwd.c src/lib/grp.c src/lib/auth.c
USER_BIN_C_SRCS = $(wildcard src/user/bin/*.c) src/user/echo_args.c src/user/hello.c

ifeq ($(LOCK_ROOT),1)
IMAGE = $(BUILD_DIR)/entire-locked.img
CREDENTIAL_FLAGS = --locked
else
IMAGE = $(BUILD_DIR)/entire.img
endif
SHELL_ELF = $(BUILD_DIR)/shell.elf

ifeq ($(ARCH),i386)
LDFLAGS = -T src/kernel/link.ld -Map=$(BUILD_DIR)/kernel.map

# Source files
KERNEL_C_SRCS = $(filter-out src/lib/syscalls.c src/lib/crt0.c src/lib/crypto.c src/lib/pwd.c src/lib/grp.c src/lib/auth.c, $(wildcard src/kernel/*.c src/kernel/gfx/*.c src/kernel/net/*.c src/drivers/*/*.c src/memory/*.c src/fs/*.c src/fs/*/*.c src/shell/*.c src/lib/*.c))
# Object files (in build/)
KERNEL_OBJS = $(patsubst src/%.c, $(BUILD_DIR)/src/%.o, $(KERNEL_C_SRCS))
USER_LIB_OBJS = $(patsubst src/%.c, $(BUILD_DIR)/src/%.o, $(USER_LIB_SRCS))
USER_BIN_OBJS = $(patsubst src/%.c, $(BUILD_DIR)/src/%.o, $(USER_BIN_C_SRCS))

ASM_OBJ = $(BUILD_DIR)/src/boot/boot.o
# Output ELFs
USER_BIN_ELFS = $(patsubst src/%.c, $(BUILD_DIR)/bin/%.elf, $(USER_BIN_C_SRCS))

$(KERNEL): $(KERNEL_OBJS) $(ASM_OBJ) src/kernel/link.ld
	$(LD) -m $(ELF_EMULATION) $(LDFLAGS) -o $@ $(KERNEL_OBJS) $(ASM_OBJ)

$(SHELL_ELF): $(BUILD_DIR)/src/user/shell.o $(USER_LIB_OBJS) src/user/user_link.ld
	$(LD) -m $(ELF_EMULATION) -T src/user/user_link.ld -o $@ $< $(USER_LIB_OBJS)

$(BUILD_DIR)/bin/%.elf: $(BUILD_DIR)/src/%.o $(USER_LIB_OBJS) src/user/user_link.ld
	@mkdir -p $(dir $@)
	$(LD) -m $(ELF_EMULATION) -T src/user/user_link.ld -o $@ $< $(USER_LIB_OBJS)

$(BUILD_DIR)/src/lib/crypto.o: override CFLAGS += -O2

-include $(USER_LIB_OBJS:.o=.d) $(USER_BIN_OBJS:.o=.d) $(BUILD_DIR)/src/user/shell.d

run: $(IMAGE)
	qemu-system-i386 $(QEMU_FLAGS) \
		-device e1000,netdev=u0 -netdev user,id=u0,hostfwd=tcp:127.0.0.1:5555-:80 \
		-kernel $(KERNEL) -hda $(IMAGE)

# Boot checks run against snapshots so they cannot modify the disk image.
$(QEMU_TESTS): $(IMAGE)
	$(PYTHON) tools/qemu-test.py $@ "$(KERNEL)" "$(IMAGE)" --arch i386

debug: $(IMAGE)
	qemu-system-i386 -s -S $(QEMU_FLAGS) -kernel $(KERNEL) -hda $(IMAGE)

check:
	@echo "Checking compilation and linkage (-Werror)..."
	@$(MAKE) clean && $(MAKE) all
	@echo "Checking for undefined symbols in ELF files..."
	@for f in $(KERNEL) $(SHELL_ELF) $(USER_BIN_ELFS); do \
		if nm $$f | grep -q " U "; then echo "Undefined symbol in $$f"; nm $$f | grep " U "; exit 1; fi; \
	done
	@echo "Running Sparse on all C files..."
	@for file in $(sort $(KERNEL_C_SRCS) $(USER_LIB_SRCS) $(USER_BIN_C_SRCS) src/user/shell.c); do \
		echo "Checking $$file"; \
		sparse -m32 -Wbitwise -Wcontext -Wdecl -Werror -Isrc -I$$($(CC) -print-file-name=include) $$file || exit 1; \
	done
	@echo "All static checks passed perfectly."

else
OBJCOPY ?= $(CROSS_COMPILE)objcopy
KERNEL_C_SRCS = $(wildcard src/arch/x86_64/*.c) src/memory/heap.c src/lib/string.c \
                $(wildcard src/fs/*.c src/fs/*/*.c src/kernel/net/*.c src/kernel/gfx/*.c src/drivers/*/*.c) src/kernel/uring.c src/kernel/startup.c src/lib/stdio.c
KERNEL_OBJS = $(patsubst src/%.c,$(BUILD_DIR)/src/%.o,$(KERNEL_C_SRCS))
$(KERNEL_OBJS): override CFLAGS += -O2
ASM_OBJ = $(BUILD_DIR)/src/arch/x86_64/boot.o $(BUILD_DIR)/src/arch/x86_64/interrupts.o
KERNEL_ELF = $(BUILD_DIR)/kernel.elf

$(BUILD_DIR)/src/arch/x86_64/interrupts.o: src/arch/x86_64/interrupts.S Makefile
	@mkdir -p $(dir $@)
	$(CC) $(ARCH_CFLAGS) -Wa,--fatal-warnings -MMD -MP -c -o $@ $<

-include $(BUILD_DIR)/src/arch/x86_64/interrupts.d

USER_BIN_C_SRCS += src/user/process_tests.c src/user/stress64.c
USER_LIB_OBJS = $(patsubst src/%.c,$(BUILD_DIR)/user/%.o,$(USER_LIB_SRCS))
USER_BIN_OBJS = $(patsubst src/%.c,$(BUILD_DIR)/user/%.o,$(USER_BIN_C_SRCS)) $(BUILD_DIR)/user/user/shell.o
USER_BIN_ELFS = $(patsubst src/%.c,$(BUILD_DIR)/bin/%.elf,$(USER_BIN_C_SRCS))

$(BUILD_DIR)/user/%.o: src/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) -mcmodel=large -O2 -MMD -MP -c -o $@ $<

-include $(USER_LIB_OBJS:.o=.d) $(USER_BIN_OBJS:.o=.d)

$(SHELL_ELF): $(BUILD_DIR)/user/user/shell.o $(USER_LIB_OBJS) src/arch/x86_64/user.ld
$(USER_BIN_ELFS): $(BUILD_DIR)/bin/%.elf: $(BUILD_DIR)/user/%.o $(USER_LIB_OBJS) src/arch/x86_64/user.ld
$(SHELL_ELF) $(USER_BIN_ELFS):
	@mkdir -p $(dir $@)
	$(LD) -m $(ELF_EMULATION) -z noexecstack -T src/arch/x86_64/user.ld -o $@ $< $(USER_LIB_OBJS)

$(KERNEL_ELF): $(ASM_OBJ) $(KERNEL_OBJS) src/arch/x86_64/link.ld
	$(LD) -m $(ELF_EMULATION) -z noexecstack -T src/arch/x86_64/link.ld \
		-Map=$(BUILD_DIR)/kernel.map -o $@ $(ASM_OBJ) $(KERNEL_OBJS)

$(KERNEL): $(KERNEL_ELF)
	$(OBJCOPY) -O binary $< $@

debug: QEMU_FLAGS += -s -S
run debug: $(IMAGE)
	qemu-system-x86_64 $(QEMU_FLAGS) -no-reboot -serial stdio -monitor none -kernel $(KERNEL) -hda $(IMAGE) \
		-device e1000,netdev=u0 -netdev user,id=u0,hostfwd=tcp:127.0.0.1:5555-:80

$(QEMU_TESTS) longmode stress64: $(IMAGE)
	$(PYTHON) tools/qemu-test.py $@ "$(KERNEL)" "$(IMAGE)" --arch x86_64

.PHONY: longmode stress64
check: longmode smoketest
	$(PYTHON) tools/qemu-test.py longmode "$(KERNEL)" "$(IMAGE)" --arch x86_64 --memory 16
	$(PYTHON) tools/qemu-test.py longmode "$(KERNEL)" "$(IMAGE)" --arch x86_64 --memory 5120
endif

all: $(IMAGE)

.PHONY: release release-check
ifeq ($(ARCH),x86_64)
release:
	$(PYTHON) tools/release.py

release-check: release
	$(PYTHON) tools/check-release.py
else
release release-check:
	@echo "The QEMU distribution requires ARCH=x86_64." >&2; exit 1
endif

.DELETE_ON_ERROR:
$(IMAGE): $(KERNEL) $(SHELL_ELF) $(USER_BIN_ELFS) src/etc/passwd src/etc/groups tools/init-credentials.py tools/check-image.py Makefile
	@rm -f $(IMAGE)
	@mkdir -p $(dir $@)
	umask 077; dd if=/dev/zero of=$(IMAGE) bs=1M count=64
	mke2fs -t ext2 -b 1024 $(IMAGE)
	e2mkdir $(IMAGE):/bin
	e2mkdir $(IMAGE):/etc
	e2mkdir $(IMAGE):/root
	e2mkdir $(IMAGE):/home
	e2cp src/etc/passwd $(IMAGE):/etc/passwd
	e2cp src/etc/groups $(IMAGE):/etc/groups
	$(PYTHON) tools/init-credentials.py $(BUILD_DIR) $(CREDENTIAL_FLAGS)
	e2cp $(BUILD_DIR)/shadow $(IMAGE):/etc/shadow
	echo "Hello from Ext2 real disk!" > $(BUILD_DIR)/message.txt
	e2cp $(BUILD_DIR)/message.txt $(IMAGE):/message.txt
	e2cp $(SHELL_ELF) $(IMAGE):/shell.elf
	debugfs -w -R 'sif /shell.elf mode 0100755' $(IMAGE)
	e2cp $(SHELL_ELF) $(IMAGE):/bin/shell.elf
	debugfs -w -R 'sif /bin/shell.elf mode 0100755' $(IMAGE)
	set -e; for elf in $(USER_BIN_ELFS); do \
		e2cp $$elf $(IMAGE):/bin/; \
		debugfs -w -R "sif /bin/$$(basename $$elf) mode 0100755" $(IMAGE); \
	done
	@set -e; for path in / /etc /bin /home /root /shell.elf /bin/shell.elf /message.txt /etc/passwd /etc/groups /etc/shadow $$(for elf in $(USER_BIN_ELFS); do echo /bin/$$(basename $$elf); done); do \
		debugfs -w -R "sif $$path uid 0" $(IMAGE); \
		debugfs -w -R "sif $$path gid 0" $(IMAGE); \
	done
	@set -e; for path in / /etc /bin /home; do \
		debugfs -w -R "sif $$path mode 040755" $(IMAGE); \
	done
	debugfs -w -R 'sif /etc/passwd mode 0100644' $(IMAGE)
	debugfs -w -R 'sif /etc/groups mode 0100644' $(IMAGE)
	debugfs -w -R 'sif /etc/shadow mode 0100600' $(IMAGE)
	rm -f $(BUILD_DIR)/shadow
	debugfs -w -R 'sif /bin/su.elf mode 0104755' $(IMAGE)
	debugfs -w -R 'sif /bin/passwd.elf mode 0104755' $(IMAGE)
	debugfs -w -R 'sif /root mode 040700' $(IMAGE)
	debugfs -w -R 'sif /message.txt mode 0100644' $(IMAGE)
	$(PYTHON) tools/check-image.py $(ARCH) $(IMAGE) $(SHELL_ELF) $(USER_BIN_ELFS) $(CREDENTIAL_FLAGS)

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
