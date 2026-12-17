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

FIXTURES := valid denoised legacy-v1 wrong-version wrong-size incomplete no-symbol fake-denoised-cap
LIBRARIES := $(addprefix $(BUILD)/,$(addsuffix .provider,$(FIXTURES))) $(BUILD)/invalid.provider $(BUILD)/symlink.provider $(BUILD)/afmf-ext-mock.provider
SOURCES := ../garnet_fx_loader.c ../garnet_fx_loader.h ../garnet_fx_provider.h
MLFG_SOURCES := ../garnet_mlfg.cpp ../garnet_mlfg_weights.cpp ../garnet_fx_loader.c
MLFG_HEADERS := ../garnet_mlfg.h ../garnet_mlfg_weights.h ../garnet_mlfg_spv.h ../garnet_fx_provider.h ../garnet_fx_loader.h
MLFG_SHADERS := mlfg_extract mlfg_wmma_block_f16 mlfg_wmma_block_fp8 mlfg_fuse
MLFG_SPV_OUTS := $(addprefix $(BUILD)/mlfg-spv/,$(addsuffix .spv,$(MLFG_SHADERS)))
MATRICES := e4m3 e5m2 bf16 f16 host-f16
MATRIX_SHADERS := $(addprefix $(BUILD)/wmma-,$(addsuffix .spv,$(MATRICES)))
PEAK_MATRICES := i8 e4m3 e5m2 f16 f16_f16 bf16
PEAK_SHADERS := $(addprefix $(BUILD)/wmma-peak-,$(addsuffix .spv,$(PEAK_MATRICES)))
FSR41_SHADERS := $(BUILD)/fsr41-mock-fp8.spv
F16_FILTER := -e 's/8BitAccess/16BitAccess/' -e 's/Float8CooperativeMatrixEXT/CooperativeMatrixKHR/' \
	-e '/SPV_EXT_float8/d' -e 's/OpTypeFloat 8 Float8E4M3EXT/OpTypeFloat 16/' -e 's/ArrayStride 1$$/ArrayStride 2/'

test: $(BUILD)/test-provider $(LIBRARIES) $(BUILD)/test-image-plan $(BUILD)/test-fsr3-shaders $(BUILD)/test-frame-pacing $(BUILD)/test-mlfg $(BUILD)/test-denoised plugin-system
	"$(BUILD)/test-provider" "$(abspath $(BUILD))"
	"$(BUILD)/test-image-plan"
	"$(BUILD)/test-fsr3-shaders"
	"$(BUILD)/test-frame-pacing"
	"$(BUILD)/test-mlfg" "$(abspath $(BUILD))"
	"$(BUILD)/test-denoised" "$(abspath $(BUILD))" "$(BUILD)/garnet_temporal_denoise.embedded.spv" "$(BUILD)/garnet_spatial_denoise.embedded.spv"
	@if command -v spirv-val >/dev/null 2>&1; then \
		spirv-val --target-env vulkan1.3 "$(BUILD)/garnet_temporal_denoise.embedded.spv"; \
		spirv-val --target-env vulkan1.3 "$(BUILD)/garnet_spatial_denoise.embedded.spv"; \
	fi

PLUGIN_TEMPLATE_DIR := ../../../examples/fx-plugin-template
PLUGIN_HOST_SOURCES := ../garnet_plugin_host.c ../garnet_plugin_host.h ../garnet_fx_config_pure.h ../../../sdk/include/garnet_plugin_v1.h ../../../sdk/include/garnet_framegen_v1.h

$(BUILD)/plugin-template-bundle: $(PLUGIN_TEMPLATE_DIR)/template_fg_plugin.c $(PLUGIN_TEMPLATE_DIR)/Makefile ../../../sdk/include/garnet_plugin_v1.h ../../../sdk/include/garnet_framegen_v1.h | $(BUILD)
	$(MAKE) -C "$(PLUGIN_TEMPLATE_DIR)" BUILD="$(abspath $(BUILD))/plugins" CC="$(CC)" bundle
	touch "$@"

$(BUILD)/test-plugin-system: test-plugin-system.c $(PLUGIN_HOST_SOURCES) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. -I../../../sdk/include "$<" ../garnet_plugin_host.c $(LDLIBS) -lpthread -o "$@"

$(BUILD)/bench-plugin-hotpath: test-plugin-system.c $(PLUGIN_HOST_SOURCES) | $(BUILD)
	$(CC) $(CPPFLAGS) -std=c11 -Wall -Wextra -Werror -O2 -I.. -I../../../sdk/include \
		$(if $(filter Linux,$(shell uname -s)),-DGARNET_PLUGIN_WRAP_MALLOC -Wl$(comma)--wrap=malloc -Wl$(comma)--wrap=calloc -Wl$(comma)--wrap=realloc,) \
		"$<" ../garnet_plugin_host.c $(LDLIBS) -lpthread -o "$@"

comma := ,

plugin-system: $(BUILD)/plugin-template-bundle $(BUILD)/test-plugin-system $(BUILD)/bench-plugin-hotpath
	mkdir -p "$(BUILD)/plugin-tmp"
	"$(BUILD)/test-plugin-system" "$(abspath $(BUILD))/plugins" "$(abspath $(BUILD))/plugin-tmp"
	"$(BUILD)/bench-plugin-hotpath" "$(abspath $(BUILD))/plugins" "$(abspath $(BUILD))/plugin-tmp" --bench

mlfg-shaders: $(MLFG_SPV_OUTS) $(BUILD)/test-mlfg $(LIBRARIES)
	"$(BUILD)/test-mlfg" "$(abspath $(BUILD))" "$(abspath $(BUILD)/mlfg-spv)"

$(BUILD)/mlfg-spv:
	mkdir -p "$@"

$(BUILD)/mlfg-spv/%.spv: ../shaders/%.comp | $(BUILD)/mlfg-spv
	glslangValidator -V --target-env vulkan1.4 "$<" -o "$@.raw"
	spirv-opt -O --strip-debug "$@.raw" -o "$@"
	rm -f "$@.raw"
	spirv-val --target-env vulkan1.4 "$@"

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
FSR3_OBJECTS = $(addprefix $(BUILD)/,garnet_fsr3_dispatch.o garnet_fsr3_reflect.o)
FSR3_RUNTIME = $(BUILD)/libgarnet-fsr3-dispatch.a

hlsl-reflect: $(BUILD)/test-fsr3-reflect
	@test -n "$(HLSL_SHADERS)" || { printf '%s\n' 'Set HLSL_SHADERS to the cooked HLSL directory' >&2; exit 1; }
	"$(BUILD)/test-fsr3-reflect" \
	  "$(HLSL_SHADERS)/frameinterpolation/ffx_frameinterpolation_setup_pass.half0.000.spv" \
	  "$(HLSL_SHADERS)/fsr3upscaler/ffx_fsr3upscaler_prepare_inputs_pass.half0.000000.spv" \
	  "$(HLSL_SHADERS)"/*/*.spv

.DELETE_ON_ERROR:

$(BUILD)/garnet_fsr3_reflect.o: ../garnet_fsr3_reflect.c ../garnet_fsr3_reflect.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c "$<" -o "$@"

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
	  -include "$(FFX_PIN)/host-compat.h" -isystem "$(FFX_HOST_DIR)" "$<" "$(FSR3_RUNTIME)" -o "$@"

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
	  -include "$(FFX_PIN)/host-compat.h" -isystem "$(FFX_HOST_DIR)" \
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

$(BUILD)/test-denoised: test-denoised.c $(SOURCES) ../garnet_fx_denoised.h ../garnet_temporal_denoise_spv.h ../garnet_spatial_denoise_spv.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< ../garnet_fx_loader.c $(LDLIBS) -lm -o "$@"

$(BUILD)/test-image-plan: test-image-plan.c ../garnet_fx_image_plan.h ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< -o "$@"

$(BUILD)/test-fsr3-shaders: test-fsr3-shaders.c ../garnet_fsr3_shaders.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $< -o "$@"

$(BUILD)/test-mlfg: test-mlfg.cpp $(MLFG_SOURCES) $(MLFG_HEADERS) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. -c ../garnet_fx_loader.c -o "$(BUILD)/mlfg_loader.o"
	$(CXX) $(CPPFLAGS) $(filter-out -std=c11,$(CFLAGS)) -std=c++17 -I.. \
	  "$<" ../garnet_mlfg.cpp ../garnet_mlfg_weights.cpp "$(BUILD)/mlfg_loader.o" $(LDLIBS) -lm -o "$@"

$(BUILD)/afmf-ext-mock.provider: afmf-ext-mock-provider.c ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $(SHARED) -fPIC "$<" -lm -o "$@"

$(BUILD)/%.provider: fixture.c ../garnet_fx_provider.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I.. $(SHARED) -fPIC -DFIXTURE_$(subst -,_,$*) $< -o "$@"

$(BUILD)/invalid.provider: fixture.c | $(BUILD)
	cp "$<" "$@"

$(BUILD)/symlink.provider: $(BUILD)/valid.provider
	ln -sf valid.provider "$@"

.PHONY: test plugin-system mlfg-shaders shaders wmma wmma-perf fsr41-provider hlsl-check hlsl-reflect hlsl-runtime hlsl-sdk-bindings hlsl-dispatch hlsl-effects
