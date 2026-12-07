# Builds GarnetVideoDecoder.appex (macOS MediaExtension AV1/VP9 decoder) using Apple CLT only.
CC := clang
TARGET ?= x86_64-apple-macos14.0
BUILD ?= $(or $(TMPDIR),/tmp)/garnet-media-ext-$(TARGET)
VK_INCLUDE ?=
RADV_LIB ?=
SIGN ?= 1
SIGN_ID ?= -
GARNET_SIGN_CA_DIR ?=

VT_DIR := ../garnet-vt
VT_CORE_SRCS := \
	$(VT_DIR)/garnet_vcn5_codecs.c \
	$(VT_DIR)/garnet_vcn5_native.c \
	$(VT_DIR)/garnet_vt_av1.c \
	$(VT_DIR)/garnet_vt_av1_decode.c \
	$(VT_DIR)/garnet_vt_device.c \
	$(VT_DIR)/garnet_vt_h264.c \
	$(VT_DIR)/garnet_vt_h265.c \
	$(VT_DIR)/garnet_vt_images.c \
	$(VT_DIR)/garnet_vt_import.c \
	$(VT_DIR)/garnet_vt_iosurface.c \
	$(VT_DIR)/garnet_vt_nal.c \
	$(VT_DIR)/garnet_vt_pipeline.c \
	$(VT_DIR)/garnet_vt_sample.c \
	$(VT_DIR)/garnet_vt_session.c \
	$(VT_DIR)/garnet_vt_vp9.c

HEADERS := \
	garnet_me_pure.h \
	garnet_gva_guard_pure.h \
	../garnet-metal/core/gm_gate_policy.h \
	../garnet-metal/garnet_video_device.h \
	../garnet-metal/garnet_video_plan.h \
	../garnet/src/GarnetNativeABI.h \
	$(wildcard $(VT_DIR)/*.h)

APPEX := $(BUILD)/GarnetVideoDecoder.appex
EXEC := $(APPEX)/Contents/MacOS/GarnetVideoDec
OBJ_DIR := $(BUILD)/obj
VT_OBJS := $(patsubst $(VT_DIR)/%.c,$(OBJ_DIR)/%.o,$(VT_CORE_SRCS))

COMMON_FLAGS := -target $(TARGET) $(CPPFLAGS) -I../garnet-metal -I../garnet/src -I$(VT_DIR) -I"$(VK_INCLUDE)" $(CFLAGS) \
	-O2 -Wall -Wextra -Werror -fvisibility=hidden -fapplication-extension

.PHONY: all appex test clean

all: appex

appex: $(APPEX)

$(OBJ_DIR):
	mkdir -p "$(OBJ_DIR)"

$(OBJ_DIR)/%.o: $(VT_DIR)/%.c $(HEADERS) Makefile | $(OBJ_DIR)
	@test -n "$(VK_INCLUDE)" || { printf '%s\n' 'Set VK_INCLUDE to the locked Mesa include directory' >&2; exit 2; }
	$(CC) $(COMMON_FLAGS) -std=c11 -c "$<" -o "$@"

$(OBJ_DIR)/GarnetMediaExtDecoder.o: GarnetMediaExtDecoder.m $(HEADERS) Makefile | $(OBJ_DIR)
	@test -n "$(VK_INCLUDE)" || { printf '%s\n' 'Set VK_INCLUDE to the locked Mesa include directory' >&2; exit 2; }
	$(CC) $(COMMON_FLAGS) -fobjc-arc -c "$<" -o "$@"

$(APPEX): $(VT_OBJS) $(OBJ_DIR)/GarnetMediaExtDecoder.o Info.plist GarnetVideoDecoder.entitlements Makefile
	rm -rf "$(APPEX)"
	mkdir -p "$(APPEX)/Contents/MacOS" "$(APPEX)/Contents/Resources"
	cp Info.plist "$(APPEX)/Contents/Info.plist"
	$(CC) -target $(TARGET) $(LDFLAGS) -fobjc-arc -fapplication-extension -Wl,-dead_strip \
		$(VT_OBJS) $(OBJ_DIR)/GarnetMediaExtDecoder.o \
		-framework Foundation -framework CoreFoundation -framework CoreMedia \
		-framework CoreVideo -framework IOKit -framework IOSurface \
		-framework MediaExtension -framework VideoToolbox \
		-o "$(EXEC)"
	strip -x "$(EXEC)"
	chmod 755 "$(EXEC)"
	if [ -n "$(RADV_LIB)" ]; then \
		[ -f "$(RADV_LIB)" ] || { printf 'RADV_LIB not found: %s\n' "$(RADV_LIB)" >&2; exit 1; }; \
		install -m 755 "$(RADV_LIB)" "$(APPEX)/Contents/Resources/libvulkan_radeon.dylib"; \
		install_name_tool -id @rpath/libvulkan_radeon.dylib "$(APPEX)/Contents/Resources/libvulkan_radeon.dylib"; \
	fi
	xattr -cr "$(APPEX)" 2>/dev/null || true
	if [ "$(SIGN)" != "0" ]; then \
		if [ -n "$(GARNET_SIGN_CA_DIR)" ]; then \
			bash ../../tools/rdna4/sign-with-anchor.sh --entitlements GarnetVideoDecoder.entitlements "$(GARNET_SIGN_CA_DIR)" "$(APPEX)"; \
		else \
			if [ -f "$(APPEX)/Contents/Resources/libvulkan_radeon.dylib" ]; then \
				codesign --force --sign "$(SIGN_ID)" "$(APPEX)/Contents/Resources/libvulkan_radeon.dylib"; \
			fi; \
			codesign --force --sign "$(SIGN_ID)" --entitlements GarnetVideoDecoder.entitlements "$(APPEX)"; \
		fi; \
		codesign --verify --deep --strict "$(APPEX)"; \
	fi

test:
	$(MAKE) -C tests BUILD="$(BUILD)/tests" test

clean:
	rm -rf "$(BUILD)"
