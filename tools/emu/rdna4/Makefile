# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Modular Virtual RDNA 4 Hardware Test Platform & Heterogeneous Multi-Display
# Stress CI Makefile (ASan + UBSan, strict -Wall -Wextra -Werror).

CC      ?= clang
CXX     := $(if $(findstring clang,$(CC)),clang++,g++)
AR      ?= ar

BUILD_DIR ?= build

SANITIZERS ?= -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS   := -std=c11 -O2 -g -Wall -Wextra -Werror -Wshadow $(SANITIZERS) -I. -I../qemu -I../../../src/dcn41
CXXFLAGS := -std=c++17 -O2 -g -Wall -Wextra -Werror $(SANITIZERS) \
            -I. -I../../../src/garnet/src -I../../../src/garnet/src/dcn -I../../../src/dcn41
LDFLAGS  := $(SANITIZERS)

CORE_SRCS := \
	rdna4_pci_rom.c \
	rdna4_psp_smu.c \
	rdna4_gmc_iommu.c \
	rdna4_mes_ring.c \
	rdna4_dcn4.c \
	rdna4_vcn5_hdau.c \
	rdna4_emu_device.c

CORE_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(CORE_SRCS))
QEMU_MOCK_OBJ := $(BUILD_DIR)/garnet_rdna4_qemu_mock.o
DCN41_FRL_OBJ := $(BUILD_DIR)/dcn41_hdmi_frl.o
ASIC_OBJ := $(BUILD_DIR)/amdgpu_asic.o
LIB_EMU := $(BUILD_DIR)/librdna4_emu.a

TEST_CORE := $(BUILD_DIR)/test_emu_core
TEST_DISP := $(BUILD_DIR)/test_multidisplay_stress
TEST_MATRIX := $(BUILD_DIR)/test_topology_matrix

.PHONY: all lib test clean qemu-check

all: $(LIB_EMU) $(QEMU_MOCK_OBJ) $(TEST_CORE) $(TEST_DISP) $(TEST_MATRIX)

lib: $(LIB_EMU)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: %.c rdna4_emu_types.h rdna4_dcn4.h rdna4_gmc_iommu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(QEMU_MOCK_OBJ): ../qemu/garnet_rdna4_qemu.c ../qemu/qemu_ci_mock.h ../qemu/garnet_qemu_mock_api.h rdna4_emu_device.h rdna4_dcn4.h rdna4_gmc_iommu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DGARNET_QEMU_CI_MOCK -c $< -o $@

$(LIB_EMU): $(CORE_OBJS)
	$(AR) rcs $@ $^

$(TEST_CORE): tests/test_emu_core.c $(LIB_EMU) $(QEMU_MOCK_OBJ) $(DCN41_FRL_OBJ) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I../../../src/garnet/src/dcn $< $(QEMU_MOCK_OBJ) $(DCN41_FRL_OBJ) $(LIB_EMU) $(LDFLAGS) -o $@

$(DCN41_FRL_OBJ): ../../../src/dcn41/dcn41_hdmi_frl.c ../../../src/dcn41/dcn41_hdmi_frl.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(ASIC_OBJ): ../../../src/garnet/src/amd/amdgpu_asic.cpp ../../../src/garnet/src/amd/amdgpu_asic.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TEST_DISP): tests/test_multidisplay_stress.cpp $(LIB_EMU) $(DCN41_FRL_OBJ) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $< $(DCN41_FRL_OBJ) $(LIB_EMU) $(LDFLAGS) -o $@

$(TEST_MATRIX): tests/test_topology_matrix.cpp $(LIB_EMU) $(DCN41_FRL_OBJ) $(ASIC_OBJ) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $< $(DCN41_FRL_OBJ) $(ASIC_OBJ) $(LIB_EMU) $(LDFLAGS) -o $@

qemu-check: $(QEMU_MOCK_OBJ)
	@echo "PASS: QEMU wrapper syntax & type check clean (garnet_rdna4_qemu.c)"

test: all
	@echo "=== Running Virtual RDNA 4 Core Hardware CI (ASan+UBSan) ==="
	$(if $(filter /%,$(TEST_CORE)),$(TEST_CORE),./$(TEST_CORE))
	@echo "=== Running Heterogeneous Multi-Display Stress Matrix CI (ASan+UBSan) ==="
	$(if $(filter /%,$(TEST_DISP)),$(TEST_DISP),./$(TEST_DISP))
	@echo "=== Running 3-Display & 140+ Heterogeneous Topology Matrix CI (ASan+UBSan) ==="
	$(if $(filter /%,$(TEST_MATRIX)),$(TEST_MATRIX),./$(TEST_MATRIX))

clean:
	rm -rf $(BUILD_DIR)
