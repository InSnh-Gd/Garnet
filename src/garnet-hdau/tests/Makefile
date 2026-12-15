# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Host ASan+UBSan regressions for GarnetHDAU.kext pure logic.

CC  ?= clang
CXX ?= clang++
BUILD ?= ../build-host-hdau
SRC := ../src
GARNET_SRC := ../../garnet/src

CPPFLAGS := -I$(SRC) -I$(GARNET_SRC)
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -O1 -g \
	-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer

TESTS := $(BUILD)/hda_controller_test $(BUILD)/hdau_gate_test $(BUILD)/hdau_iommu_test

.PHONY: all test clean

all: $(TESTS)
	@set -e; for t in $(TESTS); do "$$t"; done

test: all

$(BUILD):
	mkdir -p $@

$(BUILD)/hda_controller_test: hda_controller_test.cpp $(SRC)/hda_controller_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) hda_controller_test.cpp -o $@

$(BUILD)/hdau_gate_test: hdau_gate_test.cpp $(SRC)/hdau_gate_pure.h $(GARNET_SRC)/amd/amdgpu_asic.cpp $(GARNET_SRC)/amd/amdgpu_asic.h $(GARNET_SRC)/amd/garnet_boot_watchdog_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) hdau_gate_test.cpp $(GARNET_SRC)/amd/amdgpu_asic.cpp -o $@

$(BUILD)/hdau_iommu_test: hdau_iommu_test.cpp $(GARNET_SRC)/amd/garnet_dma_mapper_pure.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) hdau_iommu_test.cpp -o $@

clean:
	rm -rf $(BUILD)
