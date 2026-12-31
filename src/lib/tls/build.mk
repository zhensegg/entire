MBED := vendor/mbedtls
PSA := $(MBED)/tf-psa-crypto
TLS_DIRS := $(MBED)/library $(addprefix $(PSA)/,core drivers/builtin/src dispatch extras platform utilities)
TLS_FLAGS := -Isrc/lib/tls/compat -I$(MBED)/include -I$(PSA)/include -I$(PSA)/drivers/builtin/include \
             $(addprefix -I,$(TLS_DIRS)) -DMBEDTLS_CONFIG_FILE='"lib/tls/config.h"' \
             -DTF_PSA_CRYPTO_CONFIG_FILE='"lib/tls/crypto_config.h"' -ffunction-sections -fdata-sections
TLS_SOURCES := $(foreach d,$(TLS_DIRS),$(wildcard $(d)/*.c))
TLS_OBJECTS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(TLS_SOURCES))
TLS_LIB := $(BUILD_DIR)/user/libtls.a
TLS_ADAPTER := $(BUILD_DIR)/user/lib/tls/platform.o $(BUILD_DIR)/user/lib/tls/tls.o

$(BUILD_DIR)/vendor/%.o: vendor/%.c Makefile src/lib/tls/build.mk
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(ARCH_CFLAGS) -mcmodel=large -fstack-clash-protection -O2 $(TLS_FLAGS) -MMD -MP -c -o $@ $<

$(TLS_ADAPTER): override CFLAGS += $(TLS_FLAGS)
$(TLS_ADAPTER): src/lib/tls/build.mk
$(TLS_LIB): $(TLS_ADAPTER) $(TLS_OBJECTS)
	@mkdir -p $(@D)
	$(CROSS_COMPILE)ar rcs $@ $^
-include $(TLS_OBJECTS:.o=.d) $(TLS_ADAPTER:.o=.d)
.PHONY: tls-objects
tls-objects: $(TLS_OBJECTS)
