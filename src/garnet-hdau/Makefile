# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Standalone macOS x86_64 IOKit kernel extension build for GarnetHDAU.kext.

.DEFAULT_GOAL := all

TARGET_NAME := GarnetHDAU
HOST_SYS    := $(shell uname -s)

BUILD    ?= build
MKSDK    ?= ../../build-toolchain/sdk
GARNET_BOOTKC_LATEBIND ?= 0

ifeq ($(filter $(origin CXX),command line),)
ifeq ($(filter g++,$(notdir $(CXX))),g++)
CXX := clang++
endif
endif
ifeq ($(filter $(origin CC),command line),)
ifeq ($(filter gcc cc,$(notdir $(CC))),$(notdir $(CC)))
CC := clang
endif
endif
ifeq ($(origin CXX),default)
CXX := clang++
endif
ifeq ($(origin CC),default)
CC := clang
endif
CXX ?= clang++
CC  ?= clang

ifeq ($(HOST_SYS),Darwin)
ifeq ($(filter $(origin NM),command line),)
NM      := $(shell xcrun -f nm 2>/dev/null || command -v llvm-nm || echo nm)
endif
KEXT_LD ?=
SIGN    ?= 1
else
ifeq ($(filter $(origin NM),command line),)
NM      := $(shell command -v llvm-nm || echo nm)
endif
KEXT_LD ?= $(shell command -v x86_64-apple-darwin-ld || true)
SIGN    ?= 0
endif

ifeq ($(filter $(SIGN),0 1),)
$(error SIGN must be 0 or 1, got: $(SIGN))
endif

ifeq ($(filter $(GARNET_BOOTKC_LATEBIND),0 1),)
$(error GARNET_BOOTKC_LATEBIND must be 0 or 1, got: $(GARNET_BOOTKC_LATEBIND))
endif

KEXT_DIR    := $(BUILD)/$(TARGET_NAME).kext
KEXT_EXEC   := $(KEXT_DIR)/Contents/MacOS/$(TARGET_NAME)
KEXT_PLST   := $(KEXT_DIR)/Contents/Info.plist
OBJ_DIR     := $(BUILD)/obj
MODE_STAMP  := $(BUILD)/.latebind_mode_$(GARNET_BOOTKC_LATEBIND)

OBJS := \
	$(OBJ_DIR)/kmod_info.o \
	$(OBJ_DIR)/GarnetHDAU.o \
	$(OBJ_DIR)/GarnetHDAUUserClient.o \
	$(OBJ_DIR)/amdgpu_asic.o \
	$(OBJ_DIR)/garnet_pci_util.o
DEPS := $(OBJS:.o=.d)

DARWIN_TRIPLE := -target x86_64-apple-macos11.0

KERNEL_DEFS := \
	-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE \
	-DAPPLE -DNeXT -D_FORTIFY_SOURCE=0 \
	-DGARNET_BOOTKC_LATEBIND=$(GARNET_BOOTKC_LATEBIND)

KERNEL_COMMON_FLAGS := \
	$(DARWIN_TRIPLE) \
	-mkernel -nostdinc -fno-builtin -fno-common -fno-stack-protector -fno-jump-tables \
	-mno-sse -mno-sse2 -mno-mmx -mno-80387 -mno-3dnow -mno-avx -mno-red-zone -msoft-float \
	-Wframe-larger-than=3072 -Werror=frame-larger-than \
	-Wall -Os -g -MMD -MP \
	$(KERNEL_DEFS) \
	-isystem $(MKSDK)/Headers -Isrc -I../garnet/src

KERNEL_CXX_FLAGS := \
	$(KERNEL_COMMON_FLAGS) \
	-std=c++17 -fapple-kext -fno-exceptions -fno-rtti \
	-fno-c++-static-destructors -fcheck-new \
	-include ../garnet/src/GarnetBootArgs.h

KERNEL_C_FLAGS := -std=c11 $(KERNEL_COMMON_FLAGS)

KMOD_LIBDIR := $(MKSDK)/Library/x86_64
LIBKMOD     := $(KMOD_LIBDIR)/libkmod.a
LIBKMOD_CPP := $(wildcard $(KMOD_LIBDIR)/libkmodc++.a)

FORBIDDEN_UNDEF_RE := Garnet|garnet|RDNA4|rdna4|amdgpu|Lilu|IOFramebuffer|IOGraphics|IOAccel|___chkstk_darwin|___cxa_pure_virtual|___udivti3|___divti3

.PHONY: all bootkc test check-mksdk check-version check-kext-kpi clean

all: check-mksdk check-version $(KEXT_DIR) check-kext-kpi

bootkc:
	$(MAKE) all GARNET_BOOTKC_LATEBIND=1

check-mksdk:
	@test -d "$(MKSDK)/Headers/IOKit" || { echo "FAIL: MacKernelSDK headers not found at $(MKSDK)/Headers/IOKit" >&2; exit 1; }
	@test -f "$(LIBKMOD)" || { echo "FAIL: libkmod.a not found at $(LIBKMOD)" >&2; exit 1; }

check-version:
	@python3 -c 'import plistlib, re; from pathlib import Path; \
		v = Path("../garnet/VERSION").read_text().strip(); \
		sv = re.match(r"^(\d+\.\d+\.\d+)", v); \
		assert sv, f"invalid kext version in ../garnet/VERSION: {v}"; \
		short_v = sv.group(1); \
		p = plistlib.loads(Path("Info.plist").read_bytes()); \
		cs, cv = p.get("CFBundleShortVersionString"), p.get("CFBundleVersion"); \
		assert cs == short_v and cv == v, f"GarnetHDAU Info.plist version mismatch: {cs}/{cv} != {short_v}/{v}"; \
		pers = p.get("IOKitPersonalities", {}).get("GarnetHDAU", {}); \
		assert "IOMatchCategory" not in pers, "GarnetHDAU personality must not declare IOMatchCategory"; \
		libs = set(p.get("OSBundleLibraries", {}).keys()); \
		assert not any("Lilu" in k or "IOGraphics" in k or k.startswith("org.garnet.") for k in libs), f"forbidden OSBundleLibraries in GarnetHDAU: {sorted(libs)}"; \
		print(f"check-version: OK ({v})")'

$(BUILD) $(OBJ_DIR):
	@mkdir -p $@

$(MODE_STAMP): | $(BUILD)
	@rm -f $(BUILD)/.latebind_mode_*
	@touch $@

$(OBJ_DIR)/kmod_info.o: src/kmod_info.c ../garnet/src/garnet_version.h | $(OBJ_DIR)
	$(CC) $(KERNEL_C_FLAGS) -c $< -o $@

$(OBJ_DIR)/GarnetHDAU.o: src/GarnetHDAU.cpp src/GarnetHDAU.h src/hdau_gate_pure.h src/hda_controller_pure.h src/GarnetHDAUUserClient.h ../garnet/src/dcn/GarnetHDAUABI.h ../garnet/src/dcn/GarnetAudioRate.h ../garnet/src/amd/amdgpu_asic.h ../garnet/src/amd/garnet_pci_util.hpp | $(OBJ_DIR)
	$(CXX) $(KERNEL_CXX_FLAGS) -c $< -o $@

$(OBJ_DIR)/GarnetHDAUUserClient.o: src/GarnetHDAUUserClient.cpp src/GarnetHDAUUserClient.h src/GarnetHDAU.h ../garnet/src/dcn/GarnetHDAUABI.h | $(OBJ_DIR)
	$(CXX) $(KERNEL_CXX_FLAGS) -c $< -o $@

$(OBJ_DIR)/amdgpu_asic.o: ../garnet/src/amd/amdgpu_asic.cpp ../garnet/src/amd/amdgpu_asic.h | $(OBJ_DIR)
	$(CXX) $(KERNEL_CXX_FLAGS) -c $< -o $@

$(OBJ_DIR)/garnet_pci_util.o: ../garnet/src/amd/garnet_pci_util.cpp ../garnet/src/amd/garnet_pci_util.hpp ../garnet/src/amd/garnet_s3_driver_pure.h | $(OBJ_DIR)
	$(CXX) $(KERNEL_CXX_FLAGS) -c $< -o $@

$(KEXT_EXEC): $(OBJS)
	@mkdir -p $(dir $@)
ifeq ($(strip $(KEXT_LD)),)
	$(CXX) $(DARWIN_TRIPLE) -arch x86_64 -mmacosx-version-min=11.0 \
		-nostdlib -Xlinker -kext -Wl,-no_deduplicate $(OBJS) $(LIBKMOD) $(LIBKMOD_CPP) -o $@
else
	$(KEXT_LD) -arch x86_64 -kext -macosx_version_min 11.0 \
		-o $@ $(OBJS) $(LIBKMOD) $(LIBKMOD_CPP)
endif
	@bad="$$($(NM) -u $@ | grep -E '$(FORBIDDEN_UNDEF_RE)' || true)"; \
	if [ -n "$$bad" ]; then \
		echo "FAIL: forbidden undefined symbols in $@:" >&2; \
		printf '%s\n' "$$bad" >&2; \
		rm -f $@; \
		exit 1; \
	fi
	@python3 -c 'import subprocess, sys; \
		syms = {p[-1]: p[-2] for l in subprocess.run([sys.argv[1], sys.argv[2]], capture_output=True, text=True, check=True).stdout.splitlines() for p in (l.split(),) if len(p) >= 3}; \
		kbad = [(k, syms.get(k)) for k in ("_kmod_info", "__realmain", "__antimain") if syms.get(k, "") not in set("DdBbSs")] + [(k, syms.get(k)) for k in ("__start", "__stop") if syms.get(k, "") not in set("Tt")]; \
		(sys.stderr.write(f"FAIL: invalid kmod ABI symbol(s) in {sys.argv[2]}: {kbad}\n"), sys.exit(1)) if kbad else None; \
		print(f"post-link symbol audit: OK ({sys.argv[2]})")' "$(NM)" "$@" || { rm -f $@; exit 1; }

$(KEXT_PLST): Info.plist $(MODE_STAMP)
	@mkdir -p $(dir $@)
ifeq ($(GARNET_BOOTKC_LATEBIND),1)
	@python3 -c 'import plistlib; from pathlib import Path; \
		p = plistlib.loads(Path("Info.plist").read_bytes()); \
		p["GarnetBootKCLateBind"] = True; \
		assert "GarnetHDAU" in p.get("IOKitPersonalities", {}), "GarnetHDAU personality missing"; \
		Path("$@").write_bytes(plistlib.dumps(p))'
else
	cp Info.plist $@
endif

$(KEXT_DIR): $(KEXT_EXEC) $(KEXT_PLST)
	@find $@ \( -name '.DS_Store' -o -name '._*' \) -delete
ifeq ($(SIGN),1)
	@xattr -d com.apple.FinderInfo "$@" 2>/dev/null || true
	@xattr -cr "$@"
	codesign --force --sign - "$@"
	@test -f "$@/Contents/_CodeSignature/CodeResources" || { echo "FAIL: missing CodeResources after codesign" >&2; exit 1; }
endif
	@echo "Built $@ (LATEBIND=$(GARNET_BOOTKC_LATEBIND), SIGN=$(SIGN))"

check-kext-kpi: $(KEXT_EXEC)
	@python3 ../../tools/ci/verify-kext-kpi.py --allow-local-text-relocs=0 --require-kmod-entry "$(KEXT_EXEC)"

test:
	$(MAKE) -C tests test

clean:
	rm -rf $(BUILD)

-include $(DEPS)
