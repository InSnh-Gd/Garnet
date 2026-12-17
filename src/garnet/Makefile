# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Standalone macOS x86_64 IOKit kernel extension build for Garnet.kext.
# Supports both macOS native and Linux cross-compilation (MacKernelSDK + cctools ld64).

MAKEFLAGS += --no-builtin-rules
.SUFFIXES:

UNAME_S := $(shell uname -s)

CC       ?= clang
CXX      ?= clang++
BUILD    ?= build
CHIPS    ?= navi48 navi44
GARNET_EMBED_FW        ?= 1
GARNET_BOOTKC_LATEBIND ?= 0
GARNET_BUILD_UUID      ?= 00000000000000000000000000000000
RDNA4_RELEASE          ?= 0

ifeq ($(UNAME_S),Darwin)
SIGN     ?= 1
OBJDUMP  ?= $(shell xcrun -f objdump 2>/dev/null || command -v llvm-objdump || echo objdump)
NM       ?= $(shell xcrun -f nm 2>/dev/null || command -v llvm-nm || echo nm)
KEXT_LD  ?= $(shell xcrun -f ld 2>/dev/null || echo ld)
else
SIGN     ?= 0
OBJDUMP  ?= $(shell command -v llvm-objdump || echo objdump)
NM       ?= $(shell command -v llvm-nm || echo nm)
KEXT_LD  ?= $(shell command -v x86_64-apple-darwin-ld || echo x86_64-apple-darwin-ld)
endif

MKSDK    ?= ../../build-toolchain/sdk
FW_DIR   ?= firmware

VALID_CHIPS := navi48 navi44
BAD_CHIPS   := $(filter-out $(VALID_CHIPS),$(CHIPS))
ifneq ($(BAD_CHIPS),)
$(error CHIPS contains unknown target(s): $(BAD_CHIPS) (allowed: $(VALID_CHIPS)))
endif
ifeq ($(strip $(CHIPS)),)
$(error CHIPS must not be empty (allowed: $(VALID_CHIPS)))
endif

KEXT_NAME   := Garnet
BUNDLE      := $(BUILD)/$(KEXT_NAME).kext
CONTENTS    := $(BUNDLE)/Contents
MACOS_DIR   := $(CONTENTS)/MacOS
EXEC        := $(MACOS_DIR)/$(KEXT_NAME)
PLIST_OUT   := $(CONTENTS)/Info.plist
OBJ_DIR     := $(BUILD)/obj
FW_GEN      := $(BUILD)/firmware
EMBED_STAMP := $(FW_GEN)/.embed_mode_$(GARNET_EMBED_FW)

DCN41_DIR     := ../dcn41
DML21_DIR     := src/dcn/dml21
SOFTFLOAT_DIR := src/dcn/softfloat
include $(DML21_DIR)/sources.mk
include $(SOFTFLOAT_DIR)/sources.mk

# ---- Firmware blob tables ----
NAVI48_REQ_FW := psp_14_0_3_sos psp_14_0_3_ta gc_12_0_1_imu gc_12_0_1_pfp \
                 gc_12_0_1_me gc_12_0_1_mec gc_12_0_1_uni_mes gc_12_0_1_rlc \
                 smu_14_0_3 sdma_7_0_1
NAVI44_REQ_FW := psp_14_0_2_sos psp_14_0_2_ta gc_12_0_0_imu gc_12_0_0_pfp \
                 gc_12_0_0_me gc_12_0_0_mec gc_12_0_0_uni_mes gc_12_0_0_rlc \
                 smu_14_0_2 sdma_7_0_0
SHARED_REQ_FW := dcn_4_0_1_dmcub
SHARED_OPT_FW := vcn_5_0_0

ALL_EMBED_FW := $(NAVI48_REQ_FW) $(NAVI44_REQ_FW) $(SHARED_REQ_FW) $(SHARED_OPT_FW)

ACTIVE_REQ_FW := $(SHARED_REQ_FW)
ifneq ($(filter navi48,$(CHIPS)),)
ACTIVE_REQ_FW += $(NAVI48_REQ_FW)
endif
ifneq ($(filter navi44,$(CHIPS)),)
ACTIVE_REQ_FW += $(NAVI44_REQ_FW)
endif

# ---- Kernel C/C++ translation units ----
CORE_CPP_SRCS := \
	src/GarnetDriverCore.cpp \
	src/GarnetDriverBarRebar.cpp \
	src/GarnetDriverStages.cpp \
	src/GarnetDriverIrq.cpp \
	src/GarnetDriverPmS3.cpp \
	src/GarnetDriverDiag.cpp \
	src/GarnetBootSequencer.cpp \
	src/GarnetDisplayGate.cpp \
	src/GarnetDisplayNub.cpp \
	src/GarnetAccelLink.cpp \
	src/GarnetUserClient.cpp \
	src/GarnetNativeClient.cpp \
	src/ipdiscovery.cpp \
	src/psp.cpp \
	src/syskc_latebind.cpp \
	src/webkit_mmap_hook.cpp

FB_CPP_SRCS := \
	src/GarnetPrimaryFbCore.cpp \
	src/GarnetPrimaryFbEdidAux.cpp \
	src/GarnetPrimaryFbModeset.cpp \
	src/GarnetPrimaryFbFams2Pm.cpp \
	src/GarnetPrimaryFbVblHpd.cpp \
	src/GarnetPrimaryFbCursor.cpp

AMD_CPP_SRCS := $(sort $(wildcard src/amd/*.cpp))
VCN_CPP_SRCS := $(sort $(wildcard src/vcn/*.cpp))

DCN_CPP_SRCS := \
	src/dcn/agdc_service.cpp \
	src/dcn/dcn.cpp \
	src/dcn/dcn_display_pipe.cpp \
	src/dcn/dcn_dmub_handoff.cpp \
	src/dcn/dcn_dmub_telemetry.cpp \
	src/dcn/dcn_multihead.cpp \
	src/dcn/dcn41_multihead_dml.cpp \
	src/dcn/dcn_hdmi_modeset.cpp \
	src/dcn/dcn_secondary_plane.cpp \
	src/dcn/dcn41_hdmi_auto.cpp \
	src/dcn/dcn_audio.cpp \
	src/dcn/dcn_vrr.cpp \
	src/dcn/dcn41_dml21_bridge.cpp \
	src/dcn/dcn41_dml21_soc.cpp \
	src/dcn/dcn41_fams2_runtime.cpp \
	src/dcn/garnet_display_lease.cpp \
	src/dcn/dcn41_i2c_aux_xfer.cpp \
	src/dcn/GarnetDisplayDdc.cpp \
	src/dcn/dcn41_gamma_hw.cpp \
	src/dcn/dcn41_hdcp_hw.cpp \
	src/dcn/dcn_hdr_refwhite.cpp

KERNEL_CPP_SRCS := $(CORE_CPP_SRCS) $(FB_CPP_SRCS) $(AMD_CPP_SRCS) $(VCN_CPP_SRCS) $(DCN_CPP_SRCS)

DCN41_C_SRCS := \
	$(DCN41_DIR)/dcn41_allow.c \
	$(DCN41_DIR)/dcn41_core.c \
	$(DCN41_DIR)/dcn41_dmub.c \
	$(DCN41_DIR)/dcn41_hdmi_frl.c \
	$(DCN41_DIR)/dcn41_hubp.c \
	$(DCN41_DIR)/dcn41_irq.c \
	$(DCN41_DIR)/dcn41_otg.c \
	$(DCN41_DIR)/dcn41_otg_timing.c

KMOD_C_SRC := src/kmod_info.c

SHADER_FW_SRCS := $(FW_GEN)/fw_shader_store_magic.c $(FW_GEN)/fw_shader_store_magic_hsa.c

ifeq ($(GARNET_EMBED_FW),1)
FW_C_SRCS := $(patsubst %,$(FW_GEN)/fw_%.c,$(ALL_EMBED_FW))
else
FW_C_SRCS := $(FW_GEN)/fw_manifest.c
endif

# ---- Object mappings ----
KERNEL_CPP_OBJS := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(KERNEL_CPP_SRCS))
DCN41_C_OBJS    := $(patsubst $(DCN41_DIR)/%.c,$(OBJ_DIR)/dcn41/%.o,$(DCN41_C_SRCS))
KMOD_OBJ        := $(OBJ_DIR)/kmod_info.o
FW_OBJS         := $(patsubst $(FW_GEN)/%.c,$(OBJ_DIR)/fw/%.o,$(FW_C_SRCS) $(SHADER_FW_SRCS))

DML21_OBJS      := $(patsubst $(DML21_DIR)/src/%.c,$(OBJ_DIR)/dml21/%.o,$(DML21_C_SRCS))
DML21_ADAPT_OBJ := $(OBJ_DIR)/dml21_adapter/dcn41_dml21_adapter.o
SOFTFLOAT_OBJS  := $(patsubst $(SOFTFLOAT_DIR)/%.c,$(OBJ_DIR)/softfloat/%.o,$(SOFTFLOAT_C_SRCS))

DML_ALL_OBJS    := $(DML21_OBJS) $(DML21_ADAPT_OBJ) $(SOFTFLOAT_OBJS)
OBJS            := $(KMOD_OBJ) $(KERNEL_CPP_OBJS) $(DCN41_C_OBJS) $(FW_OBJS) $(DML_ALL_OBJS)
DEPS            := $(OBJS:.o=.d)

# ---- Compiler & Linker Flags ----
COMMON_DEFS := \
	-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
	-D_FORTIFY_SOURCE=0 \
	-DGARNET_EMBED_FW=$(GARNET_EMBED_FW) \
	-DGARNET_BOOTKC_LATEBIND=$(GARNET_BOOTKC_LATEBIND) \
	-DGARNET_BUILD_UUID_STR=\"$(GARNET_BUILD_UUID)\"

SDK_INCLUDES := \
	-isystem $(MKSDK)/Headers \
	-Isrc -Isrc/amd -Isrc/dcn -Isrc/vcn -I$(DCN41_DIR)

BASE_FLAGS := \
	-target x86_64-apple-macos11.0 \
	-Wall -Os -g -MMD -MP \
	-nostdinc -fno-builtin -fno-common -fno-stack-protector -fno-jump-tables \
	-mkernel -mno-sse -mno-mmx -mno-80387 -mno-red-zone \
	-Wframe-larger-than=1536 -Werror=frame-larger-than \
	$(COMMON_DEFS) $(SDK_INCLUDES)

CFLAGS   := -std=c11 $(BASE_FLAGS)
CXXFLAGS := -std=c++17 $(BASE_FLAGS) \
	-fapple-kext -fno-exceptions -fno-rtti -fno-c++-static-destructors \
	-fcheck-new -include src/GarnetBootArgs.h

DML_ISO_FLAGS := \
	-msoft-float -mno-sse -mno-mmx -mno-80387 -mno-avx -mno-red-zone \
	-fno-jump-tables -ffp-contract=off -fvisibility=hidden \
	-Wframe-larger-than=1536 -Werror=frame-larger-than

DML_C_FLAGS := \
	-target x86_64-apple-macos11.0 -std=c11 -Os -g -MMD -MP \
	-nostdinc -fno-builtin -fno-common -fno-stack-protector -mkernel \
	$(COMMON_DEFS) -isystem $(MKSDK)/Headers $(DML21_CPPFLAGS) $(DML_ISO_FLAGS)

DML_ADAPT_FLAGS := \
	-target x86_64-apple-macos11.0 -std=c++17 -Os -g -MMD -MP \
	-nostdinc -fno-builtin -fno-common -fno-stack-protector -mkernel \
	-fapple-kext -fno-exceptions -fno-rtti -fno-c++-static-destructors -fcheck-new \
	-Wno-missing-field-initializers \
	$(COMMON_DEFS) -isystem $(MKSDK)/Headers -Isrc/dcn $(DML21_CPPFLAGS) $(DML_ISO_FLAGS)

SOFTFLOAT_C_FLAGS := \
	-target x86_64-apple-macos11.0 -std=c11 -Os -g -MMD -MP \
	-nostdinc -fno-builtin -fno-common -fno-stack-protector -mkernel \
	$(COMMON_DEFS) -isystem $(MKSDK)/Headers $(SOFTFLOAT_CPPFLAGS) $(DML_ISO_FLAGS)

LIBKMOD := $(MKSDK)/Library/x86_64/libkmod.a
LIBKMOD_CPP := $(wildcard $(MKSDK)/Library/x86_64/libkmodc++.a)

# ---- Primary Targets ----
.PHONY: all check-mksdk check-version check-firmware check-embed-dual check-no-hdau-class check-kext-kpi check-kernel-fp check-dml21-kernel clean

ALL_DEPS := check-mksdk check-version check-firmware $(EXEC) check-no-hdau-class check-kext-kpi $(PLIST_OUT)
ifeq ($(GARNET_BOOTKC_LATEBIND),1)
ALL_DEPS += check-embed-dual
endif

all: $(ALL_DEPS)
ifeq ($(SIGN),1)
	@xattr -d com.apple.FinderInfo "$(BUNDLE)" 2>/dev/null || true
	@xattr -cr "$(BUNDLE)"
	codesign --force --sign - "$(BUNDLE)"
	@test -f "$(CONTENTS)/_CodeSignature/CodeResources" || { echo "FAIL: missing CodeResources after codesign" >&2; exit 1; }
endif
	@echo "Built $(BUNDLE) (CHIPS=$(CHIPS), EMBED_FW=$(GARNET_EMBED_FW), LATEBIND=$(GARNET_BOOTKC_LATEBIND), SIGN=$(SIGN))"

check-mksdk:
	@test -d "$(MKSDK)/Headers/IOKit" || { echo "FAIL: MacKernelSDK headers not found at $(MKSDK)/Headers/IOKit" >&2; exit 1; }
	@test -f "$(LIBKMOD)" || { echo "FAIL: libkmod.a not found at $(LIBKMOD)" >&2; exit 1; }

check-version:
	@python3 -c 'import plistlib, re, sys; from pathlib import Path; \
		v = Path("VERSION").read_text().strip(); \
		sv = re.match(r"^(\d+\.\d+\.\d+)", v); \
		assert sv, f"invalid kext version in VERSION: {v}"; \
		short_v = sv.group(1); \
		h = Path("src/garnet_version.h").read_text(); \
		m = re.search(r"GARNET_KEXT_VERSION_STR\s+\"([^\"]+)\"", h); \
		p = plistlib.loads(Path("Info.plist").read_bytes()); \
		cs, cv = p.get("CFBundleShortVersionString"), p.get("CFBundleVersion"); \
		assert m and m.group(1) == v, f"version header mismatch: {m.group(1) if m else None} != {v}"; \
		assert cs == short_v and cv == v, f"Info.plist version mismatch: {cs}/{cv} != {short_v}/{v}"; \
		u, rel = sys.argv[1], int(sys.argv[2]); \
		assert re.fullmatch(r"[0-9a-f]{32}", u), f"GARNET_BUILD_UUID must be 32 lowercase hex chars: {u!r}"; \
		assert not (rel == 1 and u == "0" * 32), "RDNA4_RELEASE=1 forbids all-zero GARNET_BUILD_UUID"; \
		print(f"check-version: OK ({v}, uuid={u[:8]}...)")' "$(GARNET_BUILD_UUID)" "$(RDNA4_RELEASE)"

check-firmware:
	@missing=""; \
	for fw in $(ACTIVE_REQ_FW); do \
		if [ ! -f "$(FW_DIR)/$$fw.bin" ]; then missing="$$missing $$fw.bin"; fi; \
	done; \
	if [ -n "$$missing" ]; then \
		echo "FAIL: missing required firmware in $(FW_DIR):$$missing" >&2; \
		exit 1; \
	fi; \
	echo "check-firmware: OK ($(words $(ACTIVE_REQ_FW)) required blobs present for CHIPS=$(CHIPS))"

$(EMBED_STAMP): | $(FW_GEN)
	@rm -f $(FW_GEN)/.embed_mode_*
	@touch $@

$(FW_GEN) $(OBJ_DIR) $(MACOS_DIR):
	@mkdir -p $@

# ---- Firmware generation rules ----
$(SHADER_FW_SRCS): $(FW_GEN)/fw_shader_%.c: shaders/%.bin tools/embed-firmware.py | $(FW_GEN)
	python3 tools/embed-firmware.py "$<" "$@" "fw_shader_$*"
	python3 tools/embed-firmware.py --verify "$<" "$@"

ifeq ($(GARNET_EMBED_FW),1)
$(FW_C_SRCS): $(FW_GEN)/fw_%.c: $(EMBED_STAMP) tools/embed-firmware.py | $(FW_GEN)
	@base="$*"; \
	want=0; \
	case " $(ACTIVE_REQ_FW) $(SHARED_OPT_FW) " in *" $$base "*) want=1 ;; esac; \
	if [ "$$want" -eq 1 ] && [ -f "$(FW_DIR)/$$base.bin" ]; then \
		python3 tools/embed-firmware.py "$(FW_DIR)/$$base.bin" "$@" "fw_$$base"; \
		python3 tools/embed-firmware.py --verify "$(FW_DIR)/$$base.bin" "$@"; \
	else \
		python3 tools/embed-firmware.py --empty "$@" "fw_$$base"; \
	fi
else
$(FW_GEN)/fw_manifest.c: $(EMBED_STAMP) tools/gen-fw-manifest.py | $(FW_GEN)
	python3 tools/gen-fw-manifest.py --firmware-dir "$(FW_DIR)" --chips "$(CHIPS)" \
		--out-c "$@" --sha256-out "$(FW_GEN)/manifest.sha256"
	python3 tools/gen-fw-manifest.py --verify --firmware-dir "$(FW_DIR)" --chips "$(CHIPS)" \
		--out-c "$@" --sha256-out "$(FW_GEN)/manifest.sha256"
endif

# Force rebuild of firmware-mode-sensitive units when GARNET_EMBED_FW toggles.
$(OBJ_DIR)/amd/fw_table.o $(OBJ_DIR)/amd/fw_vfs_loader.o: $(EMBED_STAMP)

# ---- Compile rules ----
$(KMOD_OBJ): $(KMOD_C_SRC) | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJ_DIR)/dcn41/%.o: $(DCN41_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/fw/%.o: $(FW_GEN)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/dml21/%.o: $(DML21_DIR)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(DML_C_FLAGS) -c $< -o $@

$(DML21_ADAPT_OBJ): src/dcn/dml21_adapter/dcn41_dml21_adapter.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(DML_ADAPT_FLAGS) -c $< -o $@

$(OBJ_DIR)/softfloat/%.o: $(SOFTFLOAT_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SOFTFLOAT_C_FLAGS) -c $< -o $@

# ---- Link & post-link symbol audits ----
$(EXEC): $(OBJS) | $(MACOS_DIR)
	$(KEXT_LD) -arch x86_64 -kext -macosx_version_min 11.0 \
		-o $@ $(OBJS) $(LIBKMOD) $(LIBKMOD_CPP)
	@python3 -c 'import re, subprocess, sys; \
		nm, binary, latebind = sys.argv[1], sys.argv[2], int(sys.argv[3]); \
		proc = subprocess.run([nm, "-u", binary], capture_output=True, text=True, check=True); \
		undefs = [l.strip().split()[-1] for l in proc.stdout.splitlines() if l.strip()]; \
		ire = re.compile(r"(Garnet|garnet|RDNA4|rdna4|amdgpu|dcn41_|dml2_|___(add|sub|mul|div|cmp|eq|ne|lt|le|gt|ge|unord|extend|trunc|fix|float)[sd]f)"); \
		bad = [s for s in undefs if ire.search(s)]; \
		(sys.stderr.write("FAIL: unresolved internal/softfloat:\n" + "\n".join("  " + s for s in bad[:40]) + "\n"), sys.exit(1)) if bad else None; \
		sre = re.compile(r"(IOFramebuffer|IOGraphicsDevice|IOGraphicsAccelerator2|IOAccel|IOI2CInterface|IODisplay)"); \
		bs = [s for s in undefs if sre.search(s)] if latebind == 1 else []; \
		(sys.stderr.write("FAIL: GARNET_BOOTKC_LATEBIND=1 static SysKC undefs:\n" + "\n".join("  " + s for s in bs[:40]) + "\n"), sys.exit(1)) if bs else None; \
		syms = {p[-1]: p[-2] for l in subprocess.run([nm, binary], capture_output=True, text=True, check=True).stdout.splitlines() for p in (l.split(),) if len(p) >= 3}; \
		kbad = [(k, syms.get(k)) for k in ("_kmod_info", "__realmain", "__antimain") if syms.get(k, "") not in set("DdBbSs")] + [(k, syms.get(k)) for k in ("__start", "__stop") if syms.get(k, "") not in set("Tt")]; \
		(sys.stderr.write(f"FAIL: invalid kmod ABI symbol(s): {kbad}\n"), sys.exit(1)) if kbad else None; \
		fbad = [s for s in undefs if s in ("___chkstk_darwin", "___cxa_pure_virtual", "___udivti3", "___divti3")]; \
		(sys.stderr.write(f"FAIL: forbidden kernel runtime import(s): {fbad}\n"), sys.exit(1)) if fbad else None; \
		pbad = [s for s in undefs if s in ("_proc_uniqueid", "_pmap_find_phys", "_kernel_pmap", "_proc_best_name", "_fg_get_vnode", "_mac_file_check_mmap")]; \
		(sys.stderr.write(f"FAIL: forbidden private/non-KPI import(s): {pbad}\n"), sys.exit(1)) if pbad else None; \
		print(f"post-link symbol audit: OK ({len(undefs)} kernel KPI imports, 0 unresolved internals)")' \
		"$(NM)" "$@" "$(GARNET_BOOTKC_LATEBIND)"

$(PLIST_OUT): Info.plist $(EMBED_STAMP) | $(MACOS_DIR)
ifeq ($(GARNET_BOOTKC_LATEBIND),1)
	@python3 -c 'import plistlib, sys; from pathlib import Path; \
		embed_fw, uuid_str = int(sys.argv[1]), sys.argv[2]; \
		p = plistlib.loads(Path("Info.plist").read_bytes()); \
		pers = p.get("IOKitPersonalities", {}); \
		fb = pers.pop("AMDGarnetPrimaryFramebuffer", None); \
		pers.__setitem__("GarnetBootFramebufferHold", {**fb, "IOClass": "GarnetBootFramebufferHold", "IOProbeScore": 100000}) if isinstance(fb, dict) else None; \
		p.get("OSBundleLibraries", {}).pop("com.apple.iokit.IOGraphicsFamily", None); \
		p["GarnetBootKCLateBind"] = True; \
		p["GarnetExternalFirmware"] = (embed_fw == 0); \
		p["GarnetBuildUUID"] = uuid_str; \
		Path("$@").write_bytes(plistlib.dumps(p))' "$(GARNET_EMBED_FW)" "$(GARNET_BUILD_UUID)"
else
	@python3 -c 'import plistlib, sys; from pathlib import Path; \
		p = plistlib.loads(Path("Info.plist").read_bytes()); \
		p["GarnetBuildUUID"] = sys.argv[1]; \
		Path("$@").write_bytes(plistlib.dumps(p))' "$(GARNET_BUILD_UUID)"
endif

check-embed-dual: $(EXEC)
	@printf '%s\n' \
		'import struct, subprocess, sys' \
		'from pathlib import Path' \
		'nm, exe, chips_str, embed_fw = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])' \
		'chips = set(chips_str.split())' \
		'if embed_fw != 1 or not ({"navi48", "navi44"} <= chips):' \
		'    print(f"check-embed-dual: skipped (CHIPS={chips_str}, GARNET_EMBED_FW={embed_fw})")' \
		'    sys.exit(0)' \
		'req = ["fw_psp_14_0_2_sos", "fw_psp_14_0_3_sos", "fw_psp_14_0_2_ta", "fw_psp_14_0_3_ta", "fw_smu_14_0_2", "fw_smu_14_0_3", "fw_dcn_4_0_1_dmcub", "fw_vcn_5_0_0"]' \
		'raw = Path(exe).read_bytes()' \
		'magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack_from("<IIIIIIII", raw, 0)' \
		'assert magic == 0xFEEDFACF, f"unexpected Mach-O magic: {magic:#x}"' \
		'segs = []' \
		'off, end = 32, 32 + sizeofcmds' \
		'while off < end:' \
		'    cmd, cmdsize = struct.unpack_from("<II", raw, off)' \
		'    if cmd == 0x19 and cmdsize >= 72:' \
		'        _, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<16sQQQQ", raw, off + 8)' \
		'        segs.append((vmaddr, vmsize, fileoff, filesize))' \
		'    off += cmdsize' \
		'syms = {}' \
		'for line in subprocess.run([nm, "-n", exe], capture_output=True, text=True, check=True).stdout.splitlines():' \
		'    parts = line.split()' \
		'    if len(parts) >= 3 and parts[1] in "DdSsRrGgTt":' \
		'        syms[parts[2]] = int(parts[0], 16)' \
		'bad = []' \
		'for base in req:' \
		'    sname = "_" + base + "_size"' \
		'    if sname not in syms:' \
		'        bad.append(f"{sname}:missing"); continue' \
		'    addr = syms[sname]' \
		'    foff = None' \
		'    for vmaddr, vmsize, fileoff, filesize in segs:' \
		'        if vmaddr <= addr and addr + 8 <= vmaddr + filesize:' \
		'            foff = fileoff + (addr - vmaddr); break' \
		'    if foff is None or foff + 8 > len(raw):' \
		'        bad.append(f"{sname}:unmapped"); continue' \
		'    val = struct.unpack_from("<Q", raw, foff)[0]' \
		'    if val == 0:' \
		'        bad.append(f"{sname}:zero")' \
		'if bad:' \
		'    sys.stderr.write("FAIL: check-embed-dual failed: " + ", ".join(bad) + "\n")' \
		'    sys.exit(1)' \
		'print(f"check-embed-dual: PASS ({len(req)} dual-chip embedded firmware symbols non-zero)")' \
		| python3 - "$(NM)" "$(EXEC)" "$(CHIPS)" "$(GARNET_EMBED_FW)"

# ---- Mandatory binary hygiene audits ----
check-no-hdau-class: $(EXEC)
	@bad="$$($(NM) "$(EXEC)" | grep -E '(__ZN10GarnetHDAU|__ZN20GarnetHDAUUserClient)' || true)"; \
	if [ -n "$$bad" ]; then \
		echo "FAIL: check-no-hdau-class found HDAU class symbols in $(EXEC):" >&2; \
		printf '%s\n' "$$bad" >&2; \
		exit 1; \
	fi; \
	echo "check-no-hdau-class: PASS (0 GarnetHDAU/GarnetHDAUUserClient symbols)"

check-kext-kpi: $(EXEC)
	@python3 ../../tools/ci/verify-kext-kpi.py --allow-local-text-relocs=0 --require-kmod-entry "$(EXEC)"

check-kernel-fp: $(EXEC)
	@fp=$$(python3 ../../tools/dcn41/fpu_count.py --fail-redzone "$(OBJDUMP)" "$(EXEC)"); \
	if [ "$$fp" != "0" ]; then \
		echo "FAIL: check-kernel-fp found $$fp FP/SIMD instructions" >&2; \
		exit 1; \
	fi
	@python3 -c 'import re, subprocess, sys; \
		nm, exe = sys.argv[1:3]; \
		sf_re = re.compile(r"\s___(add|sub|mul|div|cmp|eq|ne|lt|le|gt|ge|unord|extend|trunc|fix|float)[sd]f"); \
		exp = [l.strip() for l in subprocess.run([nm, "-g", "-U", exe], capture_output=True, text=True, check=True).stdout.splitlines() if sf_re.search(l)]; \
		(sys.stderr.write("FAIL: exported soft-float symbols:\n" + "\n".join("  " + b for b in exp[:20]) + "\n"), sys.exit(1)) if exp else None; \
		print("check-kernel-fp: PASS (0 FP/SIMD, 0 red-zone, 0 exported soft-float)")' \
		"$(NM)" "$(EXEC)"

check-dml21-kernel: $(DML_ALL_OBJS)
	@python3 -c 'import subprocess, sys; \
		nm, *objs = sys.argv[1:]; \
		allowed = {"___bzero", "_memcmp", "_memcpy", "_memset", "___stack_chk_fail", "___stack_chk_guard"}; \
		defined, undefs = set(), set(); \
		[(undefs.add(parts[1]) if (len(parts) == 2 and parts[0] == "U") else (defined.add(parts[2]) if (len(parts) >= 3 and parts[1] in "TtDdSsRrBbC") else None)) for o in objs for parts in (l.split() for l in subprocess.run([nm, o], capture_output=True, text=True, check=True).stdout.splitlines())]; \
		bad = sorted(u for u in undefs if u not in defined and u not in allowed); \
		(sys.stderr.write(f"FAIL: check-dml21-kernel unresolved symbols: {bad[:25]}\n"), sys.exit(1)) if bad else None; \
		print("check-dml21-kernel: PASS (0 bad unresolved symbols)")' \
		"$(NM)" $(DML_ALL_OBJS)

clean:
	rm -rf $(BUILD)

-include $(DEPS)
