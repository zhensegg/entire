SSH_FLAGS := -DWOLFSSL_USER_SETTINGS -Isrc/lib/ssh -Isrc/lib/ssh/compat -Ivendor/wolfssl -Ivendor/wolfssh
SSH_SOURCES := $(filter-out %/asn_tsp.c %/misc.c,$(wildcard vendor/wolfssh/src/*.c vendor/wolfssl/wolfcrypt/src/*.c))
SSH_OBJECTS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(SSH_SOURCES))
$(SSH_OBJECTS): $(BUILD_DIR)/%.o: %.c Makefile src/lib/ssh/build.mk
	@mkdir -p $(@D)
	$(CC) $(filter-out -Werror,$(CFLAGS)) $(ARCH_CFLAGS) $(SSH_FLAGS) -mcmodel=large -fstack-clash-protection -O2 -ffunction-sections -fdata-sections -MMD -MP -c -o $@ $<
-include $(SSH_OBJECTS:.o=.d)
.PHONY: ssh-objects
ssh-objects: $(SSH_OBJECTS)

SSH_PROGRAM := $(BUILD_DIR)/bin/user/bin/sshd.elf
SSH_PLATFORM := $(BUILD_DIR)/user/lib/ssh/platform.o
$(BUILD_DIR)/user/user/bin/sshd.o: override CFLAGS += $(SSH_FLAGS)
$(SSH_PROGRAM): $(SSH_OBJECTS) $(SSH_PLATFORM)
$(SSH_PROGRAM): SSH_LINK = --gc-sections $(SSH_PLATFORM) $(SSH_OBJECTS) $(shell $(CC) -print-libgcc-file-name)
