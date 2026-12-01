CC := clang
CXX := clang++
SHELL := $(shell command -v bash)
BUILD ?= ../build/host-tests
CFLAGS := -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
ifeq ($(shell uname -s),Darwin)
SHARED := -dynamiclib
else
SHARED := -shared
LDLIBS := -ldl
endif

FIXTURES := valid legacy-v1 wrong-version wrong-size incomplete no-symbol
LIBRARIES := $(addprefix $(BUILD)/,$(addsuffix .provider,$(FIXTURES))) $(BUILD)/invalid.provider $(BUILD)/symlink.provider
SOURCES := ../garnet_fx_loader.c ../garnet_fx_loader.h ../garnet_fx_provider.h
MATRICES := e4m3 e5m2 bf16 f16 host-f16
MATRIX_SHADERS := $(addprefix $(BUILD)/wmma-,$(addsuffix .spv,$(MATRICES)))
PEAK_MATRICES := i8 e4m3 e5m2 f16 f16_f16 bf16
PEAK_SHADERS := $(addprefix $(BUILD)/wmma-peak-,$(addsuffix .spv,$(PEAK_MATRICES)))
FSR41_SHADERS := $(BUILD)/fsr41-mock-fp8.spv
F16_FILTER := -e 's/8BitAccess/16BitAccess/' -e 's/Float8CooperativeMatrixEXT/CooperativeMatrixKHR/' \
	-e '/SPV_EXT_float8/d' -e 's/OpTypeFloat 8 Float8E4M3EXT/OpTypeFloat 16/' -e 's/ArrayStride 1$$/ArrayStride 2/'

test: $(BUILD)/test-provider $(LIBRARIES) $(BUILD)/test-image-plan $(BUILD)/test-fsr3-shaders $(BUILD)/test-frame-pacing
	"$(BUILD)/test-provider" "$(abspath $(BUILD))"
	"$(BUILD)/test-image-plan"
	"$(BUILD)/test-fsr3-shaders"
	"$(BUILD)/test-frame-pacing"

$(BUILD)/test-frame-pacing: test-frame-pacing.c ../garnet_fx_pacing.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) "$<" -o "$@"

shaders: $(MATRIX_SHADERS) $(PEAK_SHADERS) $(FSR41_SHADERS)
	@set -e; for shader in $^; do spirv-val --target-env vulkan1.3 "$$shader"; done

wmma: shaders $(BUILD)/test-wmma $(BUILD)/wmma.provider

fsr41-provider: $(FSR41_SHADERS) $(BUILD)/test-fsr41-provider $(BUILD)/fsr41-mock.provider
	spirv-val --target-env vulkan1.3 "$(BUILD)/fsr41-mock-fp8.spv"

wmma-perf: shaders $(BUILD)/test-wmma-perf

hlsl-check: $(BUILD)/test-fsr3-shaders
	@test -n "$(HLSL_SHADERS)" || { printf '%s\n' 'Set HLSL_SHADERS to the cooked HLSL directory' >&2; exit 1; }
	bash check-hlsl-formats.sh "$(HLSL_SHADERS)"
	"$(BUILD)/test-fsr3-shaders" "$(HLSL_SHADERS)"

FFX_PIN = ../../../third-party/fidelityfx-fsr3
FFX_REFLECT = $(FFX_SDK)/tools/ffx_shader_compiler/libs/SPIRV-Reflect
FFX_STAGED = $(BUILD)/ffx-reflect
FSR3_OBJECTS = $(addprefix $(BUILD)/,garnet_fsr3_dispatch.o garnet_fsr3_reflect.o spirv_reflect.o)
FSR3_RUNTIME = $(BUILD)/libgarnet-fsr3-dispatch.a

hlsl-reflect: $(BUILD)/test-fsr3-reflect
	@test -n "$(HLSL_SHADERS)" || { printf '%s\n' 'Set HLSL_SHADERS to the cooked HLSL directory' >&2; exit 1; }
	"$(BUILD)/test-fsr3-reflect" \
	  "$(HLSL_SHADERS)/frameinterpolation/ffx_frameinterpolation_setup_pass.half0.000.spv" \
	  "$(HLSL_SHADERS)/fsr3upscaler/ffx_fsr3upscaler_prepare_inputs_pass.half0.000000.spv" \
	  "$(HLSL_SHADERS)"/*/*.spv

$(FFX_STAGED)/ready: $(FFX_PIN)/spirv-reflect-derivatives.patch $(FFX_PIN)/REFLECT-SHA256SUMS | $(BUILD)
	@test -n "$(FFX_SDK)" || { printf '%s\n' 'Set FFX_SDK to the pinned FidelityFX SDK sdk directory' >&2; exit 1; }
	@set -eu; staged=$$(mktemp -d "$(BUILD)/ffx-reflect.XXXXXXXX"); \
	trap 'rm -rf -- "$${staged}"' EXIT; \
	while read -r digest relative; do \
		mkdir -p -- "$${staged}/$$(dirname -- "$${relative}")"; \
		cp -- "$(FFX_REFLECT)/$${relative}" "$${staged}/$${relative}"; \
	done < "$(FFX_PIN)/REFLECT-SHA256SUMS"; \
	(cd "$${staged}" && shasum -a 256 -c "$(abspath $(FFX_PIN)/REFLECT-SHA256SUMS)"); \
	patch -s -F 0 -o "$${staged}/spirv_reflect.patched.c" "$${staged}/spirv_reflect.c" < "$<"; \
	touch "$${staged}/ready"; \
	rm -rf -- "$(FFX_STAGED)"; \
	mv -- "$${staged}" "$(FFX_STAGED)"

.DELETE_ON_ERROR:

$(BUILD)/garnet_fsr3_reflect.o: ../garnet_fsr3_reflect.c ../garnet_fsr3_reflect.h $(FFX_STAGED)/ready
	$(CC) $(CPPFLAGS) $(CFLAGS) -I"$(FFX_STAGED)" -c "$<" -o "$@"

$(BUILD)/spirv_reflect.o: $(FFX_STAGED)/ready
	$(CC) $(CPPFLAGS) $(CFLAGS) -c "$(FFX_STAGED)/spirv_reflect.patched.c" -o "$@"

$(BUILD)/garnet_fsr3_dispatch.o: ../garnet_fsr3_dispatch.c ../garnet_fsr3_dispatch.h ../garnet_fsr3_reflect.h ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c "$<" -o "$@"

$(FSR3_RUNTIME): $(FSR3_OBJECTS)
	$(AR) rcs "$@" $^

hlsl-runtime: $(FSR3_RUNTIME)

hlsl-sdk-bindings: $(BUILD)/test-fsr3-pipeline
	@test -n "$(HLSL_SHADERS)" || { printf '%s\n' 'Set HLSL_SHADERS to the cooked HLSL directory' >&2; exit 1; }
	"$(BUILD)/test-fsr3-pipeline" \
	  "$(HLSL_SHADERS)/frameinterpolation/ffx_frameinterpolation_setup_pass.half0.000.spv" \
	  "$(HLSL_SHADERS)/fsr3upscaler/ffx_fsr3upscaler_prepare_inputs_pass.half0.000000.spv" \
	  "$(HLSL_SHADERS)"/*/*.spv

$(BUILD)/test-fsr3-pipeline: test-fsr3-pipeline.cpp $(FSR3_RUNTIME) ../garnet_fsr3_pipeline.h ../garnet_fsr3_jobs.h ../garnet_fsr3_shaders.h
	@test -f "$(FFX_HOST_DIR)/libgarnet-fsr3-host.a" || { printf '%s\n' 'Set FFX_HOST_DIR to the output of build-host.sh' >&2; exit 1; }
	$(CXX) $(CPPFLAGS) $(filter-out -std=c11,$(CFLAGS)) -std=c++17 -Wno-unknown-pragmas -I.. \
	  -isystem "$(FFX_HOST_DIR)/include" "$<" "$(FSR3_RUNTIME)" -o "$@"

$(BUILD)/test-fsr3-reflect: test-fsr3-reflect.c ../garnet_fsr3_reflect.h $(FSR3_RUNTIME)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. "$<" "$(FSR3_RUNTIME)" -o "$@"

hlsl-dispatch: $(BUILD)/test-fsr3-dispatch
	@test -n "$(HLSL_SHADERS)" || { printf '%s\n' 'Set HLSL_SHADERS to the cooked HLSL directory' >&2; exit 1; }
	"$(BUILD)/test-fsr3-dispatch" "$(HLSL_SHADERS)/fsr3upscaler/ffx_fsr3upscaler_autogen_reactive_pass.half0.000000.spv"

$(BUILD)/test-fsr3-dispatch: test-fsr3-dispatch.c ../garnet_fsr3_dispatch.h $(FSR3_RUNTIME)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. "$<" "$(FSR3_RUNTIME)" $(LDFLAGS) -lvulkan -lm -o "$@"

FSR3_EFFECT_SOURCES := ../garnet_fsr3_backend.cpp ../garnet_fsr3_upscaler.cpp ../garnet_fsr3_framegen.cpp
FSR3_EFFECT_MODE ?= upscale

hlsl-effects: $(BUILD)/test-fsr3-effects
	@test -n "$(HLSL_SHADERS)" || { printf '%s\n' 'Set HLSL_SHADERS to the cooked HLSL directory' >&2; exit 1; }
	@set -euo pipefail; cd "$(HLSL_SHADERS)"; \
	  shasum -a 256 --status -c SHA256SUMS; \
	  cat NOTICE BUILD-TOOLS.txt; \
	  "$(abspath $(BUILD))/test-fsr3-effects" . "$(FSR3_EFFECT_MODE)" | tee "$(abspath $(BUILD))/fsr3-$(FSR3_EFFECT_MODE).txt"; \
	  sed -n 's/^Executed //p' "$(abspath $(BUILD))/fsr3-$(FSR3_EFFECT_MODE).txt" | while IFS= read -r module; do \
	    shasum -a 256 "$$module"; \
	  done

$(BUILD)/test-fsr3-effects: test-fsr3-effects.cpp $(FSR3_EFFECT_SOURCES) $(wildcard ../garnet_fsr3*.h) ../garnet_fx_pacing.h $(FSR3_RUNTIME)
	@test -f "$(FFX_HOST_DIR)/libgarnet-fsr3-host.a" || { printf '%s\n' 'Set FFX_HOST_DIR to the output of build-host.sh' >&2; exit 1; }
	$(CXX) $(CPPFLAGS) $(filter-out -std=c11,$(CFLAGS)) -std=c++17 -Wno-unknown-pragmas -I.. \
	  -include "$(FFX_PIN)/host-compat.h" -isystem "$(FFX_HOST_DIR)/include" -isystem "$(FFX_HOST_DIR)/src/shared" \
	  "$<" $(FSR3_EFFECT_SOURCES) "$(FSR3_RUNTIME)" "$(FFX_HOST_DIR)/libgarnet-fsr3-host.a" $(LDFLAGS) -lvulkan -o "$@"

$(BUILD)/test-wmma: test-wmma.c wmma-provider.h $(SOURCES) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< ../garnet_fx_loader.c $(LDFLAGS) $(LDLIBS) -lm -o "$@"

$(BUILD)/test-wmma-perf: test-wmma-perf.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) $(LDLIBS) -lm -o "$@"

$(BUILD)/wmma.provider: wmma-provider.c wmma-provider.h ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $(SHARED) -fPIC $< -o "$@"

$(BUILD)/test-fsr41-provider: test-fsr41-provider.c fsr41-mock-provider.h $(SOURCES) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< ../garnet_fx_loader.c $(LDFLAGS) $(LDLIBS) -lm -o "$@"

$(BUILD)/fsr41-mock.provider: fsr41-mock-provider.c fsr41-mock-provider.h ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $(SHARED) -fPIC $< -o "$@"

$(BUILD)/fsr41-mock-fp8.spv: fsr41-mock-fp8.spvasm | $(BUILD)
	spirv-as --target-env vulkan1.3 "$<" -o "$@"

$(BUILD)/wmma-peak-%.spv: wmma-peak-%.spvasm | $(BUILD)
	spirv-as --target-env vulkan1.3 "$<" -o "$@"

$(BUILD)/wmma-e4m3.spv: wmma-fp8.spvasm | $(BUILD)
	spirv-as --target-env vulkan1.3 "$<" -o "$@"

$(BUILD)/wmma-e5m2.spv: wmma-fp8.spvasm | $(BUILD)
	sed 's/Float8E4M3EXT/Float8E5M2EXT/' "$<" | spirv-as --target-env vulkan1.3 - -o "$@"

$(BUILD)/wmma-bf16.spv: wmma-fp8.spvasm | $(BUILD)
	sed -e 's/8BitAccess/16BitAccess/' -e 's/Float8CooperativeMatrixEXT/BFloat16CooperativeMatrixKHR/' \
	    -e 's/SPV_EXT_float8/SPV_KHR_bfloat16/' -e 's/OpTypeFloat 8 Float8E4M3EXT/OpTypeFloat 16 BFloat16KHR/' \
	    -e 's/ArrayStride 1$$/ArrayStride 2/' "$<" | spirv-as --target-env vulkan1.3 - -o "$@"

$(BUILD)/wmma-f16.spv: wmma-fp8.spvasm | $(BUILD)
	{ printf '%s\n' 'OpCapability Float16'; sed $(F16_FILTER) "$<"; } | spirv-as --target-env vulkan1.3 - -o "$@"

$(BUILD)/wmma-host-f16.spv: wmma-fp8.spvasm | $(BUILD)
	{ printf '%s\n' 'OpCapability Float16'; sed $(F16_FILTER) \
	    -e '/^%tile =/s/ 16$$/ 8/' -e '/^%elements =/s/ 256$$/ 64/' "$<"; } | spirv-as --target-env vulkan1.3 - -o "$@"

$(BUILD):
	mkdir -p "$@"

$(BUILD)/test-provider: test-provider.c $(SOURCES) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< ../garnet_fx_loader.c $(LDLIBS) -o "$@"

$(BUILD)/test-image-plan: test-image-plan.c ../garnet_fx_image_plan.h ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< -o "$@"

$(BUILD)/test-fsr3-shaders: test-fsr3-shaders.c ../garnet_fsr3_shaders.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< -o "$@"

$(BUILD)/%.provider: fixture.c ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $(SHARED) -fPIC -DFIXTURE_$(subst -,_,$*) $< -o "$@"

$(BUILD)/invalid.provider: fixture.c | $(BUILD)
	cp "$<" "$@"

$(BUILD)/symlink.provider: $(BUILD)/valid.provider
	ln -sf valid.provider "$@"

.PHONY: test shaders wmma wmma-perf fsr41-provider hlsl-check hlsl-reflect hlsl-runtime hlsl-sdk-bindings hlsl-dispatch hlsl-effects
