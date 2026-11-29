CC := clang
BUILD ?= ../build/host-tests
CFLAGS := -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all

RT_SBT_SHADERS := $(addprefix $(BUILD)/rt-sbt-smoke.,rgen.spv rcall.spv rmiss.spv rint.spv rahit.spv rchit.spv)

rt-sbt: $(BUILD)/test-rt-sbt-vulkan $(RT_SBT_SHADERS)
	"$(BUILD)/test-rt-sbt-vulkan" $(foreach shader,$(RT_SBT_SHADERS),"$(shader)")

rt-air-raygen: $(BUILD)/test-rt-sbt-vulkan $(wordlist 2,6,$(RT_SBT_SHADERS))
	"$(BUILD)/test-rt-sbt-vulkan" "$(AIR_RAYGEN)" $(foreach shader,$(wordlist 2,6,$(RT_SBT_SHADERS)),"$(shader)") --air

rt-air-triangle: $(BUILD)/test-rt-sbt-vulkan $(BUILD)/rt-sbt-smoke.triangle.rmiss.spv $(BUILD)/rt-sbt-smoke.triangle.rchit.spv
	"$(BUILD)/test-rt-sbt-vulkan" "$(AIR_RAYGEN)" "$(BUILD)/rt-sbt-smoke.triangle.rmiss.spv" "$(BUILD)/rt-sbt-smoke.triangle.rchit.spv" --triangle

metal4-pool: $(BUILD)/test-metal4-pool-vulkan
	"$(BUILD)/test-metal4-pool-vulkan"

metal4-tensor: $(BUILD)/test-mtl4-tensor
	"$(BUILD)/test-mtl4-tensor"

$(BUILD)/test-mtl4-tensor: ../test-mtl4-tensor.c ../garnet_tensor_pure.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) "$<" -o "$@"

$(BUILD)/test-metal4-pool-vulkan: test-metal4-pool-vulkan.c ../garnet_mtl4_pool.h ../garnet_mtl4_pure.h ../garnet_mtl4_counter.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) "$<" $(LDFLAGS) -lvulkan -o "$@"

$(BUILD)/test-rt-sbt-vulkan: test-rt-sbt-vulkan.c ../garnet_rt_sbt.h ../garnet_rt_triangle_pipeline.h ../garnet_rt_triangle_spv.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) "$<" $(LDFLAGS) -lvulkan -o "$@"

$(BUILD)/rt-sbt-smoke.%.spv: rt-sbt-smoke.% | $(BUILD)
	glslangValidator -V --target-env vulkan1.2 "$<" -o "$@"
	spirv-val --target-env vulkan1.2 "$@"

$(BUILD):
	mkdir -p "$@"

.DELETE_ON_ERROR:
.PHONY: rt-sbt rt-air-raygen rt-air-triangle metal4-pool metal4-tensor
