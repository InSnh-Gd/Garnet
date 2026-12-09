# Builds GarnetVADriver.bundle (AppleGVA -> VCN5 Vulkan Video bridge) using Apple CLT.
CC := clang
TARGET ?= x86_64-apple-macos14.0
BUILD ?= $(or $(TMPDIR),/tmp)/garnet-va-gva-$(TARGET)
VK_INCLUDE ?=
RADV_LIB ?=
EMBED_RADV ?= 0
SIGN ?= 1
SIGN_ID ?= -
GARNET_OPT_BASELINE ?= 0

ifeq ($(GARNET_OPT_BASELINE),1)
OPT_CFLAGS :=
OPT_LDFLAGS :=
else
OPT_CFLAGS := -march=x86-64-v3 -flto=thin
OPT_LDFLAGS := -flto=thin -Wl,-cache_path_lto,$(BUILD)/.lto-cache
endif

VT_DIR := ../garnet-vt
VT_SRCS := $(wildcard $(VT_DIR)/*.c)

HEADERS := \
	garnet_va_gva_parameters.h ../garnet-vt/garnet_vt_rbsp_writer.h \
	garnet_va_gva_abi.h \
	garnet_va_gva_bridge.h \
	../garnet-media-ext/garnet_gva_guard_pure.h \
	../garnet-vt/garnet_vt_gate.h \
	../garnet-metal/core/gm_gate_policy.h \
	../garnet/src/GarnetNativeABI.h

BUNDLE := $(BUILD)/GarnetVADriver.bundle
EXEC := $(BUNDLE)/Contents/MacOS/GarnetVADriver

BASE_FLAGS := -target $(TARGET) $(CPPFLAGS) -I. -I../garnet-media-ext -I../garnet-metal -I../garnet/src $(CFLAGS) \
	-std=c11 -O2 $(OPT_CFLAGS) -Wall -Wextra -Werror -fvisibility=hidden

ifneq ($(strip $(VK_INCLUDE)),)
BUILD_SRCS := garnet_va_gva_bridge.c garnet_va_gva_vt.c garnet_va_gva_parameters.c $(VT_SRCS)
EXTRA_FLAGS := -DGARNET_VA_GVA_WITH_VT=1 -I$(VT_DIR) -I"$(VK_INCLUDE)"
EXTRA_FRAMEWORKS := -framework CoreMedia -framework CoreVideo -framework IOSurface -framework VideoToolbox
else
BUILD_SRCS := garnet_va_gva_bridge.c garnet_va_gva_vt.c
EXTRA_FLAGS :=
EXTRA_FRAMEWORKS :=
endif

.PHONY: all bundle test clean

all: bundle

bundle: $(BUNDLE)

$(BUNDLE): $(BUILD_SRCS) $(HEADERS) Info.plist Makefile
	rm -rf "$(BUNDLE)"
	mkdir -p "$(BUNDLE)/Contents/MacOS" "$(BUNDLE)/Contents/Resources" "$(BUILD)/.lto-cache"
	cp Info.plist "$(BUNDLE)/Contents/Info.plist"
	$(CC) $(BASE_FLAGS) $(EXTRA_FLAGS) $(OPT_LDFLAGS) $(LDFLAGS) -bundle -Wl,-dead_strip \
		$(BUILD_SRCS) \
		-framework CoreFoundation -framework IOKit $(EXTRA_FRAMEWORKS) \
		-o "$(EXEC)"
	chmod 755 "$(EXEC)"
	if [ "$(EMBED_RADV)" = "1" ] && [ -n "$(RADV_LIB)" ]; then \
		[ -f "$(RADV_LIB)" ] || { printf 'RADV_LIB not found: %s\n' "$(RADV_LIB)" >&2; exit 1; }; \
		install -m 755 "$(RADV_LIB)" "$(BUNDLE)/Contents/Resources/libvulkan_radeon.dylib"; \
		if [ "$(SIGN)" != "0" ]; then \
			codesign --force --sign "$(SIGN_ID)" "$(BUNDLE)/Contents/Resources/libvulkan_radeon.dylib"; \
		fi; \
	fi
	xattr -cr "$(BUNDLE)" 2>/dev/null || true
	if [ "$(SIGN)" != "0" ]; then \
		codesign --force --sign "$(SIGN_ID)" "$(BUNDLE)"; \
		codesign --verify --deep --strict "$(BUNDLE)"; \
	fi

test:
	$(MAKE) -C tests BUILD="$(BUILD)/tests" test

clean:
	rm -rf "$(BUILD)"
