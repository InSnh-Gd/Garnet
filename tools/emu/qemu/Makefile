# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Standalone Linux ASan+UBSan build and smoke test suite for the QEMU RDNA 4
# PCIe device wrapper (garnet_rdna4_qemu.c) compiled against qemu_ci_mock.h
# and the virtual RDNA 4 hardware core in ../rdna4/.

CC        ?= clang
AR        ?= ar
BUILD_DIR ?= build

SANITIZERS ?= -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS     := -std=c11 -O2 -g -Wall -Wextra -Werror -Wshadow $(SANITIZERS) \
              -I. -I../rdna4 -I../../../src/dcn41
LDFLAGS    := $(SANITIZERS)

RDNA4_DIR  := ../rdna4
DCN41_DIR  := ../../../src/dcn41
RDNA4_SRCS := \
	rdna4_pci_rom.c \
	rdna4_psp_smu.c \
	rdna4_gmc_iommu.c \
	rdna4_mes_ring.c \
	rdna4_dcn4.c \
	rdna4_vcn5_hdau.c \
	rdna4_emu_device.c

RDNA4_HDRS := \
	$(RDNA4_DIR)/rdna4_emu_types.h \
	$(RDNA4_DIR)/rdna4_pci_rom.h \
	$(RDNA4_DIR)/rdna4_psp_smu.h \
	$(RDNA4_DIR)/rdna4_gmc_iommu.h \
	$(RDNA4_DIR)/rdna4_mes_ring.h \
	$(RDNA4_DIR)/rdna4_dcn4.h \
	$(RDNA4_DIR)/rdna4_vcn5_hdau.h \
	$(RDNA4_DIR)/rdna4_emu_device.h \
	$(DCN41_DIR)/dcn41_hdmi_frl.h

RDNA4_OBJS    := $(patsubst %.c,$(BUILD_DIR)/%.o,$(RDNA4_SRCS))
DCN41_FRL_OBJ := $(BUILD_DIR)/dcn41_hdmi_frl.o
LIB_RDNA4     := $(BUILD_DIR)/librdna4_emu.a
QEMU_MOCK_OBJ := $(BUILD_DIR)/garnet_rdna4_qemu_mock.o
TEST_BIN      := $(BUILD_DIR)/test_qemu_device

RUN_TEST_BIN  := $(if $(filter /%,$(TEST_BIN)),$(TEST_BIN),./$(TEST_BIN))

.PHONY: all test check clean

all: $(TEST_BIN)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: $(RDNA4_DIR)/%.c $(RDNA4_HDRS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(DCN41_FRL_OBJ): $(DCN41_DIR)/dcn41_hdmi_frl.c $(DCN41_DIR)/dcn41_hdmi_frl.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB_RDNA4): $(RDNA4_OBJS) $(DCN41_FRL_OBJ)
	$(AR) rcs $@ $^

$(QEMU_MOCK_OBJ): garnet_rdna4_qemu.c qemu_ci_mock.h garnet_qemu_mock_api.h $(RDNA4_HDRS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DGARNET_QEMU_CI_MOCK -c $< -o $@

$(TEST_BIN): test_qemu_device.c $(QEMU_MOCK_OBJ) $(LIB_RDNA4) qemu_ci_mock.h garnet_qemu_mock_api.h $(RDNA4_HDRS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DGARNET_QEMU_CI_MOCK $< $(QEMU_MOCK_OBJ) $(LIB_RDNA4) $(LDFLAGS) -o $@

check: $(QEMU_MOCK_OBJ)
	@echo "PASS: garnet_rdna4_qemu.c compiles warning-free under -Wall -Wextra -Werror -Wshadow"

test: $(TEST_BIN)
	@echo "=== Running QEMU RDNA 4 PCIe Device & DMAR Smoke Suite (ASan+UBSan) ==="
	$(RUN_TEST_BIN)

clean:
	rm -rf $(BUILD_DIR)
