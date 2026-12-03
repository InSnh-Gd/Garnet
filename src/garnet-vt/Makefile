CC := clang
TARGET ?= x86_64-apple-macos12.0
BUILD ?= $(or $(TMPDIR),/tmp)/garnet-vt-$(TARGET)
VK_INCLUDE ?=

SOURCES := $(wildcard *.c)
HEADERS := $(wildcard *.h spi/*.h) ../garnet-metal/core/gm_gate_policy.h ../garnet-metal/garnet_video_device.h \
  ../garnet-metal/garnet_video_plan.h ../garnet/src/GarnetNativeABI.h ../garnet/src/amd/garnet_vcn_queue_pure.h

all: $(BUILD)/libgarnetvt.dylib

$(BUILD)/libgarnetvt.dylib: $(SOURCES) $(HEADERS) Makefile
	@test -n "$(VK_INCLUDE)" || { printf '%s\n' 'Set VK_INCLUDE to the locked Mesa include directory' >&2; exit 2; }
	mkdir -p "$(BUILD)"
	$(CC) -target $(TARGET) $(CPPFLAGS) -I../garnet-metal -I../garnet/src -I"$(VK_INCLUDE)" $(CFLAGS) \
	  -std=c11 -O2 -Wall -Wextra -Werror -fvisibility=hidden -dynamiclib $(LDFLAGS) \
	  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOKit -framework IOSurface -framework VideoToolbox \
	  -install_name @rpath/libgarnetvt.dylib $(SOURCES) -o "$@"

.PHONY: all
