# Host unit tests for GarnetVADriver.bundle ABI and fail-closed bridge (Linux/macOS).
CC := clang
BUILD ?= ../build-host-va-gva-tests
CFLAGS := -std=c11 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror -O1 -g \
	-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
	-I.. -I../../garnet-media-ext -I../../garnet-metal -I../../garnet-vt -I../../garnet/src
LIBS := -lm
ifeq ($(shell uname -s),Darwin)
LIBS += -framework IOKit -framework CoreFoundation
endif

.PHONY: all test clean

all: test

$(BUILD):
	mkdir -p "$(BUILD)"

$(BUILD)/test-va-gva: test-va-gva.c ../garnet_va_gva_parameters.c ../garnet_va_gva_parameters.h ../../garnet-vt/garnet_vt_rbsp_writer.h ../garnet_va_gva_bridge.c ../garnet_va_gva_bridge.h \
		../garnet_va_gva_abi.h ../../garnet-media-ext/garnet_gva_guard_pure.h \
		../../garnet-vt/garnet_vt_gate.h ../../garnet-vt/garnet_vcn5_native.h \
		../../garnet-vt/garnet_vcn5_abi.h ../../garnet-vt/garnet_vcn5_av1_cdf.h \
		../../garnet-vt/garnet_vcn5_codecs.c ../../garnet-vt/garnet_vcn5_native.c \
		../../garnet-vt/garnet_vt_h264.c ../../garnet-vt/garnet_vt_h265.c \
		../../garnet-vt/garnet_vt_av1.c ../../garnet-vt/garnet_vt_av1_decode.c \
		../../garnet-vt/garnet_vt_session.c ../../garnet-vt/garnet_vt_images.c \
		../../garnet-vt/garnet_vt_import.c \
		../../garnet/src/amd/garnet_vcn_queue_pure.h \
		../../garnet-metal/core/gm_gate_policy.h ../../garnet/src/GarnetNativeABI.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) test-va-gva.c ../garnet_va_gva_parameters.c ../garnet_va_gva_bridge.c \
		../../garnet-vt/garnet_vcn5_codecs.c ../../garnet-vt/garnet_vcn5_native.c \
		../../garnet-vt/garnet_vt_h264.c ../../garnet-vt/garnet_vt_h265.c \
		../../garnet-vt/garnet_vt_av1.c ../../garnet-vt/garnet_vt_av1_decode.c \
		../../garnet-vt/garnet_vt_session.c ../../garnet-vt/garnet_vt_images.c \
		../../garnet-vt/garnet_vt_import.c $(LIBS) -o $@

test: $(BUILD)/test-va-gva
	"$(BUILD)/test-va-gva"

clean:
	rm -rf "$(BUILD)"
