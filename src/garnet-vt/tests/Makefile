CC ?= clang
BUILD ?= $(or $(TMPDIR),/tmp)/garnet-vt-tests
CFLAGS ?= -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
INCLUDES := -I.. -I../../garnet-metal -I../../garnet/src
LIBS := -lm -ldl -lpthread
ifeq ($(shell uname -s),Darwin)
LIBS += -framework IOKit -framework CoreFoundation
endif

VT_SOURCES := \
	../garnet_vcn5_codecs.c \
	../garnet_vcn5_native.c \
	../garnet_vt_import.c \
	../garnet_vt_device.c \
	../garnet_vt_session.c \
	../garnet_vt_pipeline.c \
	../garnet_vt_engine.c \
	../garnet_vt_nal.c \
	../garnet_vt_h264.c \
	../garnet_vt_h265.c \
	../garnet_vt_h264_encode.c \
	../garnet_vt_h265_encode.c \
	../garnet_vt_av1_encode.c \
	../garnet_vt_reorder.c \
	../garnet_vt_vp9.c \
	../garnet_vt_images.c \
	../garnet_vt_av1.c \
	../garnet_vt_av1_decode.c \
	../garnet_vt_jpeg.c

all: test

$(BUILD)/test-vt-codecs: test-vt-codecs.c $(VT_SOURCES) Makefile
	mkdir -p "$(BUILD)"
	$(CC) $(CFLAGS) $(INCLUDES) test-vt-codecs.c $(VT_SOURCES) $(LIBS) -o "$@"

$(BUILD)/test-vt-hardening: test-vt-hardening.c $(VT_SOURCES) Makefile
	mkdir -p "$(BUILD)"
	$(CC) $(CFLAGS) $(INCLUDES) test-vt-hardening.c $(VT_SOURCES) $(LIBS) -o "$@"

$(BUILD)/test-vcn5-native: test-vcn5-native.c $(VT_SOURCES) Makefile
	mkdir -p "$(BUILD)"
	$(CC) $(CFLAGS) $(INCLUDES) test-vcn5-native.c $(VT_SOURCES) $(LIBS) -o "$@"

test: $(BUILD)/test-vt-codecs $(BUILD)/test-vt-hardening $(BUILD)/test-vcn5-native
	"$(BUILD)/test-vt-codecs"
	"$(BUILD)/test-vt-hardening"
	"$(BUILD)/test-vcn5-native"

.PHONY: all test
