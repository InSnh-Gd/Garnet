# Host ASan+UBSan and freestanding compile checks for Garnet v0.3.0 pure foundations.
CXX      := clang++
BUILD    ?= build-host-v030
HEADERS  := garnet_ip_dispatch_pure.h garnet_vram_slab_pure.h garnet_webkit_prologue_pure.h
CXXFLAGS := -std=c++20 -Wall -Wextra -Werror -O1 -g \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer

HOST_ARCH := $(shell uname -m)
FREESTANDING_FLAGS := -std=c++20 -ffreestanding -fno-exceptions -fno-rtti \
  -Wall -Wextra -Werror -O2
ifneq ($(filter x86_64 amd64,$(HOST_ARCH)),)
FREESTANDING_FLAGS += -msoft-float -mno-sse -mno-mmx -mno-80387 -mno-avx -mno-red-zone
endif

TEST_BIN := $(BUILD)/test_v030_foundations
FREESTANDING_OBJ := $(BUILD)/freestanding_check.o

.PHONY: all test clean

all: $(TEST_BIN) $(FREESTANDING_OBJ)

$(BUILD):
	mkdir -p $@

$(TEST_BIN): test_v030_foundations.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) test_v030_foundations.cpp -o $@

# Proves all three headers instantiate cleanly under kernel freestanding constraints.
$(FREESTANDING_OBJ): $(HEADERS) Makefile | $(BUILD)
	printf '%s\n' \
	  '#include "garnet_ip_dispatch_pure.h"' \
	  '#include "garnet_vram_slab_pure.h"' \
	  '#include "garnet_webkit_prologue_pure.h"' \
	  'static garnet::v030::GarnetEngineRegistry gReg;' \
	  'static garnet::v030::IpDispatchTable gDisp;' \
	  'static garnet::v030::VramSlabPoolT<4u, 20u> gSlab;' \
	  'static garnet::v030::LowVaAllocatorT<64u> gLowVa;' \
	  'static garnet::v030::AdaptiveWebKitHookMachine gHook;' \
	  'extern "C" int garnet_v030_freestanding_anchor(const uint8_t *code, size_t len) {' \
	  '  garnet::v030::InstanceHandle h {};' \
	  '  garnet::v030::InstanceRegisterParams rp {};' \
	  '  (void)gReg.registerInstance(rp, gDisp, h);' \
	  '  garnet::v030::SlabAllocation sa {};' \
	  '  (void)gSlab.alloc(4096u, 4096u, sa);' \
	  '  (void)gSlab.free(sa);' \
	  '  garnet::v030::LowVaAllocation la {};' \
	  '  (void)gLowVa.alloc(4096u, 4096u, la);' \
	  '  (void)gLowVa.free(la);' \
	  '  gHook.configure({25u, 0u, 0u}, {});' \
	  '  (void)gHook.commitProloguePatch(code, len, true);' \
	  '  return static_cast<int>(gReg.activeCount() + gSlab.telemetry().liveAllocations + gLowVa.telemetry().liveAllocations);' \
	  '}' \
	  | $(CXX) $(FREESTANDING_FLAGS) -I. -x c++ -c - -o $@

test: $(TEST_BIN) $(FREESTANDING_OBJ)
	$(TEST_BIN)

clean:
	rm -rf $(BUILD)
