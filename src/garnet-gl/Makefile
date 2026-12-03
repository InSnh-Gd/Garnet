# Copyright 2026 Garnet Contributors
# SPDX-License-Identifier: MIT

CC ?= clang
UNAME_S := $(shell uname -s)

WARN_FLAGS := -std=c99 -Wall -Wextra -Werror
SAN_FLAGS := -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
PLATFORM_DEFS := $(if $(filter Darwin,$(UNAME_S)),-D_DARWIN_C_SOURCE,)

BUILD_DIR ?= build

.PHONY: all test clean

all: test

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

test: $(BUILD_DIR)
	$(CC) $(WARN_FLAGS) $(SAN_FLAGS) $(PLATFORM_DEFS) -DGARNET_GLZINK_TEST_EXPORTS \
		tests/test_gl_denylist.c garnet_gl_denylist.c libGLzink.c \
		-lm -lpthread $(if $(filter Darwin,$(UNAME_S)),-framework CoreFoundation,-ldl) \
		-o $(BUILD_DIR)/test_gl_denylist
	$(BUILD_DIR)/test_gl_denylist
	$(CC) $(WARN_FLAGS) $(SAN_FLAGS) $(PLATFORM_DEFS) -c garnet_gl_test.c -o $(BUILD_DIR)/garnet_gl_test.o
	$(CC) $(WARN_FLAGS) $(SAN_FLAGS) $(BUILD_DIR)/garnet_gl_test.o \
		$(if $(filter Darwin,$(UNAME_S)),garnet_gl_test_macos.m -framework AppKit -framework QuartzCore,-ldl) \
		-o $(BUILD_DIR)/garnet_gl_test_check
	$(BUILD_DIR)/garnet_gl_test_check --help >/dev/null 2>&1

clean:
	rm -rf $(BUILD_DIR)
