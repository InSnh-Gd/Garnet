# Host unit tests for Garnet MediaExtension and AppleGVA guard logic (offline on Linux/macOS).
CC := clang
BUILD ?= ../build-host-media-ext-tests
CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g \
	-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
	-I.. -I../../garnet-metal

.PHONY: all test clean

all: test

$(BUILD):
	mkdir -p "$(BUILD)"

$(BUILD)/test-media-ext: test-media-ext.c ../garnet_me_pure.h ../garnet_gva_guard_pure.h \
		../../garnet-vt/garnet_vt_gate.h ../../garnet-metal/core/gm_gate_policy.h \
		../../garnet/src/GarnetNativeABI.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

test: $(BUILD)/test-media-ext
	"$(BUILD)/test-media-ext"

clean:
	rm -rf "$(BUILD)"
