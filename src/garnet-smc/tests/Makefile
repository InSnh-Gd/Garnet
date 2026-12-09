# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors

.DEFAULT_GOAL := test

CXX   ?= clang++
BUILD ?= build
SAN   ?= -fsanitize=address,undefined

CXXFLAGS := -std=c++17 -O1 -g -Wall -Wextra -Werror $(SAN) \
	-I../src -I../../garnet/src -I.

BINS := $(BUILD)/smc_keys_test $(BUILD)/smc_bind_test

.PHONY: all test clean

all: $(BINS)

$(BUILD):
	@mkdir -p $@

$(BUILD)/smc_keys_test: smc_keys_test.cpp ../src/smc_keys_pure.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $< -o $@

$(BUILD)/smc_bind_test: smc_bind_test.cpp ../src/smc_keys_pure.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $< -o $@

test: $(BINS)
	$(BUILD)/smc_keys_test
	$(BUILD)/smc_bind_test

clean:
	rm -rf $(BUILD)
