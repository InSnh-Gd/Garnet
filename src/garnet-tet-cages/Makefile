# Build libgarnet_tet_cages (.a, plus .dylib on macOS) and run ASan+UBSan host unit tests.
.DEFAULT_GOAL := all

ifeq ($(origin CC),default)
CC := clang
endif
CC ?= clang
AR ?= ar
BUILD ?= build
HOST_OS := $(shell uname -s)

CFLAGS := -std=c11 -Wall -Wextra -Werror -O2 -g
TEST_CFLAGS := -std=c11 -Wall -Wextra -Werror -O1 -g \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
LDFLAGS := -lm

LIB_STATIC := $(BUILD)/libgarnet_tet_cages.a
LIB_OBJ := $(BUILD)/garnet_tet_cages.o
TEST_BIN := $(BUILD)/test-tet-cages

ifeq ($(HOST_OS),Darwin)
LIB_SHARED := $(BUILD)/libgarnet_tet_cages.dylib
SHARED_FLAGS := -dynamiclib -install_name @rpath/libgarnet_tet_cages.dylib
ALL_TARGETS := $(LIB_STATIC) $(LIB_SHARED)
else
ALL_TARGETS := $(LIB_STATIC)
endif

all: $(ALL_TARGETS)

$(BUILD):
	mkdir -p $@

$(LIB_OBJ): garnet_tet_cages.c garnet_tet_cages.h | $(BUILD)
	$(CC) $(CFLAGS) -fPIC -c $< -o $@

$(LIB_STATIC): $(LIB_OBJ)
	$(AR) rcs $@ $<

ifeq ($(HOST_OS),Darwin)
$(LIB_SHARED): $(LIB_OBJ)
	$(CC) $(CFLAGS) $(SHARED_FLAGS) $< $(LDFLAGS) -o $@
endif

$(TEST_BIN): tests/test-tet-cages.c garnet_tet_cages.c garnet_tet_cages.h | $(BUILD)
	$(CC) $(TEST_CFLAGS) -I. tests/test-tet-cages.c garnet_tet_cages.c $(LDFLAGS) -o $@

test: $(ALL_TARGETS) $(TEST_BIN)
	$(TEST_BIN)

clean:
	rm -rf $(BUILD)

.DELETE_ON_ERROR:
.PHONY: all test clean
