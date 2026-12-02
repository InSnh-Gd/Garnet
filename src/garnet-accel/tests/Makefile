# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Host ASan/UBSan test suite for GarnetAccel pure policy, latebind, layout gates, and verify.sh.

BUILD  ?= $(if $(TMPDIR),$(TMPDIR)/garnet-accel-tests,/tmp/garnet-accel-tests)
CXX    ?= clang++
PYTHON ?= python3

BRING_ROOT := $(abspath ../../..)
ACCEL_ROOT := $(abspath ..)

CXXFLAGS := -std=c++17 -O1 -g -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I../src \
	-DBRING_ROOT=\"$(BRING_ROOT)\" \
	-DACCEL_ROOT=\"$(ACCEL_ROOT)\"

HOST_BIN     := $(BUILD)/host_test
LATEBIND_BIN := $(BUILD)/accel_latebind_test

.PHONY: all test layout-paths host latebind verify plants gate-plants clean

all: layout-paths host latebind

test: all verify

layout-paths:
	$(PYTHON) ./layout_paths_test.py

$(HOST_BIN): host_test.cpp ../src/garnetaccel_pure.h ../src/GarnetMetalOps.h ../src/GarnetDisplayOps.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $< -o $@

host: $(HOST_BIN)
	$(HOST_BIN)

$(LATEBIND_BIN): accel_latebind_test.cpp ../src/accel_latebind_pure.h ../src/garnetaccel_pure.h ../src/GarnetMetalOps.h ../src/GarnetDisplayOps.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $< -o $@

latebind: $(LATEBIND_BIN)
	$(LATEBIND_BIN)

verify:
	bash ./verify-test.sh

plants:
	bash ./plant.sh

gate-plants:
	bash ./gate_plants.sh

clean:
	rm -rf $(BUILD)
