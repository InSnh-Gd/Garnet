# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors

CC := clang
TARGET ?= x86_64-apple-macos14.0
BUILD ?= $(or $(TMPDIR),/tmp)/garnet-display-audio
SIGN_ID ?= -
GARNET_SIGN_CA_DIR ?=
GARNET_OPT_BASELINE ?= 0

ifeq ($(GARNET_OPT_BASELINE),1)
OPT_CFLAGS :=
OPT_LDFLAGS :=
else
OPT_CFLAGS := -march=x86-64-v3 -flto=thin
OPT_LDFLAGS := -flto=thin -Wl,-cache_path_lto,$(BUILD)/.lto-cache
endif

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -O1 -g -fno-omit-frame-pointer -I. -I../garnet/src/dcn
ASAN_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=all

MACOS_CFLAGS := -target $(TARGET) $(CPPFLAGS) -I. $(CFLAGS) \
	-std=c11 -O2 $(OPT_CFLAGS) -Wall -Wextra -Werror -fvisibility=hidden \
	-I../garnet/src/dcn

CORE_SRCS := garnet_display_audio_core.c
CORE_HDRS := garnet_display_audio_core.h garnet_display_audio_eld_pure.h
PLUGIN_SRCS := GarnetDisplayAudioPlugIn.c $(CORE_SRCS)
HDA_HDRS := garnet_display_audio_hda_pure.h ../garnet/src/dcn/GarnetHDAUABI.h

DRIVER := $(BUILD)/GarnetDisplayAudio.driver
EXEC := $(DRIVER)/Contents/MacOS/GarnetDisplayAudio

UNAME_S := $(shell uname -s)

.PHONY: all host-test test bundle driver clean

all: host-test

$(BUILD):
	mkdir -p "$(BUILD)"

$(BUILD)/test_display_audio_core: tests/test_display_audio_core.c $(CORE_SRCS) $(CORE_HDRS) | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(ASAN_FLAGS) tests/test_display_audio_core.c $(CORE_SRCS) -lm -o "$@"

$(BUILD)/test_display_audio_zero_alloc: tests/test_display_audio_core.c $(CORE_SRCS) $(CORE_HDRS) | $(BUILD)
	$(CC) $(HOST_CFLAGS) -DGARNET_TEST_WRAP_ALLOC \
		-Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free \
		tests/test_display_audio_core.c $(CORE_SRCS) -lm -o "$@"

$(BUILD)/test_display_audio_hda: tests/test_display_audio_hda.c garnet_display_audio_hda_pure.h ../garnet/src/dcn/GarnetHDAUABI.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(ASAN_FLAGS) tests/test_display_audio_hda.c -o "$@"

ifeq ($(UNAME_S),Linux)
host-test: $(BUILD)/test_display_audio_core $(BUILD)/test_display_audio_zero_alloc $(BUILD)/test_display_audio_hda
	"$(BUILD)/test_display_audio_core"
	"$(BUILD)/test_display_audio_zero_alloc"
	"$(BUILD)/test_display_audio_hda"
else
host-test: $(BUILD)/test_display_audio_core $(BUILD)/test_display_audio_hda
	"$(BUILD)/test_display_audio_core"
	"$(BUILD)/test_display_audio_hda"
endif

test: host-test

driver: bundle

bundle: $(DRIVER)

$(DRIVER): $(PLUGIN_SRCS) $(CORE_HDRS) $(HDA_HDRS) Info.plist Makefile
	rm -rf "$(DRIVER)"
	mkdir -p "$(DRIVER)/Contents/MacOS" "$(DRIVER)/Contents/Resources" "$(BUILD)/.lto-cache"
	cp Info.plist "$(DRIVER)/Contents/Info.plist"
	$(CC) $(MACOS_CFLAGS) $(OPT_LDFLAGS) $(LDFLAGS) -bundle -Wl,-dead_strip \
		$(PLUGIN_SRCS) \
		-framework CoreFoundation -framework CoreAudio -framework IOKit -lm \
		-o "$(EXEC)"
	chmod 755 "$(EXEC)"
	xattr -cr "$(DRIVER)" 2>/dev/null || true
	if [ -n "$(GARNET_SIGN_CA_DIR)" ]; then \
		bash ../../tools/rdna4/sign-with-anchor.sh "$(GARNET_SIGN_CA_DIR)" "$(DRIVER)"; \
	else \
		codesign --force --sign "$(SIGN_ID)" "$(DRIVER)"; \
	fi
	codesign --verify --deep --strict "$(DRIVER)"

clean:
	rm -rf "$(BUILD)"
