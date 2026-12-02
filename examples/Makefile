# Decoupled Garnet RDNA 5-style forward-looking examples.
# Supports Linux offline testing (ASan/UBSan + spirv-val) and native macOS CLT builds
# with zero Homebrew or GLFW dependencies.

CC        ?= clang
GLSLANG   ?= glslangValidator
SPIRV_VAL ?= spirv-val
BUILD     ?= build

CFLAGS    := -std=c11 -O2 -Wall -Wextra -Werror
ASANFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS   := -lm

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Linux)
  LDFLAGS += -ldl
endif

# Enable Vulkan 1.4 host backend whenever vulkan/vulkan.h is available (loaded via dlopen at runtime).
VULKAN_INC ?= $(if $(VULKAN_SDK),-I$(VULKAN_SDK)/include,)
ENABLE_VULKAN ?= $(shell printf '#include <vulkan/vulkan.h>\nint main(void){return 0;}\n' | $(CC) $(VULKAN_INC) -x c -fsyntax-only - >/dev/null 2>&1 && echo 1 || echo 0)
ifeq ($(ENABLE_VULKAN),1)
  VK_FLAGS := -DGARNET_DEMO_ENABLE_VULKAN $(VULKAN_INC)
else
  VK_FLAGS :=
endif

MACOS_OBJCFLAGS := -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=14.0
MACOS_FRAMEWORKS := -framework Foundation -framework Cocoa -framework QuartzCore -framework Metal

SPV_DIR := $(BUILD)/shaders
SPV_OUT := \
	$(SPV_DIR)/dgf_task.spv \
	$(SPV_DIR)/dgf_mesh.spv \
	$(SPV_DIR)/dgf_frag.spv \
	$(SPV_DIR)/ntbc_decode_fp8.spv \
	$(SPV_DIR)/ntbc_decode_fp16.spv \
	$(SPV_DIR)/gi_hash_update.spv \
	$(SPV_DIR)/gi_hash_query.spv \
	$(SPV_DIR)/nrc_infer_wmma.spv \
	$(SPV_DIR)/nrc_train_online.spv

.PHONY: all linux macos shaders test smoke clean

all: linux

$(BUILD) $(SPV_DIR):
	@mkdir -p $@

# ---------------------------------------------------------------------------
# Vulkan 1.4 SPIR-V compilation + spirv-val verification
# ---------------------------------------------------------------------------
$(SPV_DIR)/dgf_task.spv: dgf-mesh/shaders/dgf_task.glsl | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -S task -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/dgf_mesh.spv: dgf-mesh/shaders/dgf_mesh.glsl | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -S mesh -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/dgf_frag.spv: dgf-mesh/shaders/dgf_frag.glsl | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -S frag -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/ntbc_decode_fp8.spv: ntbc-decode/shaders/ntbc_decode_fp8.comp | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/ntbc_decode_fp16.spv: ntbc-decode/shaders/ntbc_decode_fp16.comp | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/gi_hash_update.spv: gi-nrc-shootout/shaders/gi_hash_update.comp | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/gi_hash_query.spv: gi-nrc-shootout/shaders/gi_hash_query.comp | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/nrc_infer_wmma.spv: gi-nrc-shootout/shaders/nrc_infer_wmma.comp | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

$(SPV_DIR)/nrc_train_online.spv: gi-nrc-shootout/shaders/nrc_train_online.comp | $(SPV_DIR)
	$(GLSLANG) --target-env vulkan1.4 -V $< -o $@
	$(SPIRV_VAL) --target-env vulkan1.4 $@

shaders: $(SPV_OUT)
	@echo "PASS: all 9 Vulkan 1.4 SPIR-V shaders validated with spirv-val"

# ---------------------------------------------------------------------------
# Linux / portable headless + Vulkan binaries
# ---------------------------------------------------------------------------
$(BUILD)/dgf-mesh: dgf-mesh/main.c dgf-mesh/dgf_block_pure.h dgf-mesh/dgf_vulkan.h common/garnet_demo_common.h | $(BUILD)
	$(CC) $(CFLAGS) $(VK_FLAGS) $< $(LDFLAGS) -o $@

$(BUILD)/ntbc-decode: ntbc-decode/main.c ntbc-decode/ntbc_codec_pure.h ntbc-decode/ntbc_vulkan.h common/garnet_demo_common.h | $(BUILD)
	$(CC) $(CFLAGS) $(VK_FLAGS) $< $(LDFLAGS) -o $@

$(BUILD)/gi-nrc-shootout: gi-nrc-shootout/main.c gi-nrc-shootout/gi_nrc_common_pure.h gi-nrc-shootout/gi_nrc_vulkan.h common/garnet_demo_common.h | $(BUILD)
	$(CC) $(CFLAGS) $(VK_FLAGS) $< $(LDFLAGS) -o $@

linux: $(BUILD)/dgf-mesh $(BUILD)/ntbc-decode $(BUILD)/gi-nrc-shootout shaders

# ---------------------------------------------------------------------------
# Native macOS binaries (Xcode CLT + Cocoa/Metal/Vulkan, zero Homebrew/GLFW)
# ---------------------------------------------------------------------------
macos: | $(BUILD)
	$(CC) $(CFLAGS) $(VK_FLAGS) -c dgf-mesh/main.c -o $(BUILD)/dgf_main.o
	$(CC) $(MACOS_OBJCFLAGS) -c dgf-mesh/dgf_metal.m -o $(BUILD)/dgf_metal.o
	$(CC) $(BUILD)/dgf_main.o $(BUILD)/dgf_metal.o $(LDFLAGS) $(MACOS_FRAMEWORKS) -o $(BUILD)/dgf-mesh
	$(CC) $(CFLAGS) $(VK_FLAGS) -c ntbc-decode/main.c -o $(BUILD)/ntbc_main.o
	$(CC) $(MACOS_OBJCFLAGS) -c ntbc-decode/ntbc_metal.m -o $(BUILD)/ntbc_metal.o
	$(CC) $(BUILD)/ntbc_main.o $(BUILD)/ntbc_metal.o $(LDFLAGS) $(MACOS_FRAMEWORKS) -o $(BUILD)/ntbc-decode
	$(CC) $(CFLAGS) $(VK_FLAGS) -c gi-nrc-shootout/main.c -o $(BUILD)/ginrc_main.o
	$(CC) $(MACOS_OBJCFLAGS) -c gi-nrc-shootout/gi_nrc_window.m -o $(BUILD)/ginrc_win.o
	$(CC) $(BUILD)/ginrc_main.o $(BUILD)/ginrc_win.o $(LDFLAGS) $(MACOS_FRAMEWORKS) -o $(BUILD)/gi-nrc-shootout
	@if command -v $(GLSLANG) >/dev/null 2>&1 && command -v $(SPIRV_VAL) >/dev/null 2>&1; then \
		$(MAKE) BUILD="$(BUILD)" shaders; \
	else \
		echo "NOTE: glslangValidator/spirv-val not on PATH; Metal paths ready, build SPIR-V shaders to enable Vulkan GPU paths."; \
	fi

# ---------------------------------------------------------------------------
# Offline unit tests (ASan + UBSan) + SPIR-V validation + headless CLI smoke
# ---------------------------------------------------------------------------
$(BUILD)/test_dgf_block: dgf-mesh/tests/test_dgf_block.c dgf-mesh/dgf_block_pure.h common/garnet_demo_common.h | $(BUILD)
	$(CC) $(ASANFLAGS) $< -lm -o $@

$(BUILD)/test_ntbc_codec: ntbc-decode/tests/test_ntbc_codec.c ntbc-decode/ntbc_codec_pure.h common/garnet_demo_common.h | $(BUILD)
	$(CC) $(ASANFLAGS) $< -lm -o $@

$(BUILD)/test_gi_nrc: gi-nrc-shootout/tests/test_gi_nrc.c gi-nrc-shootout/gi_nrc_common_pure.h common/garnet_demo_common.h | $(BUILD)
	$(CC) $(ASANFLAGS) $< -lm -o $@

test: $(BUILD)/test_dgf_block $(BUILD)/test_ntbc_codec $(BUILD)/test_gi_nrc linux smoke
	$(BUILD)/test_dgf_block
	$(BUILD)/test_ntbc_codec
	$(BUILD)/test_gi_nrc
	@echo "PASS: all offline codec/math tests (ASan+UBSan), SPIR-V validation, and CLI smoke checks succeeded"

smoke: $(BUILD)/dgf-mesh $(BUILD)/ntbc-decode $(BUILD)/gi-nrc-shootout shaders
	$(BUILD)/dgf-mesh --headless --tris 60000 --clusters --shader-dir $(SPV_DIR) --dump-ppm $(BUILD)/dgf.ppm
	$(BUILD)/ntbc-decode --headless --res 128 --steps 360 --shader-dir $(SPV_DIR) --dump-ppm $(BUILD)/ntbc.ppm
	$(BUILD)/gi-nrc-shootout --headless --width 64 --height 64 --frames 24 --light-jump 12 --shader-dir $(SPV_DIR) --dump-ppm $(BUILD)/gi_nrc.ppm

clean:
	rm -rf $(BUILD)
