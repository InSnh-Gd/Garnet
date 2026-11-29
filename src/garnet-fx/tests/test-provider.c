#define _POSIX_C_SOURCE 200809L
#include "garnet_fx_loader.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_device_proc(VkDevice device, const char *name) {
    (void)device;
    (void)name;
    return NULL;
}

static void select_fixture(const char *directory, const char *name) {
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s.provider", directory, name);
    assert(length > 0 && (size_t)length < sizeof(path));
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", path, 1) == 0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const VkCooperativeMatrixPropertiesKHR matrix = {
        .sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR,
        .MSize = 16, .NSize = 16, .KSize = 16,
        .AType = VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT,
        .BType = VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT,
        .CType = VK_COMPONENT_TYPE_FLOAT32_KHR,
        .ResultType = VK_COMPONENT_TYPE_FLOAT32_KHR,
        .scope = VK_SCOPE_SUBGROUP_KHR,
    };
    garnet_fx_vk_host_t host = {
        .abi_version = GARNET_FX_PROVIDER_ABI_VERSION,
        .struct_size = sizeof(host),
        .instance = (VkInstance)(uintptr_t)1,
        .physical_device = (VkPhysicalDevice)(uintptr_t)2,
        .device = (VkDevice)(uintptr_t)3,
        .queue = (VkQueue)(uintptr_t)4,
        .queue_family = 7,
        .get_device_proc_addr = get_device_proc,
        .matrix_count = 1,
        .matrix_rows = &matrix,
    };
    garnet_fx_loaded_provider_t loaded = {0};
    assert(unsetenv("GARNET_FSR4_PROVIDER_PATH") == 0);
    assert(!garnet_fx_provider_load(&host, &loaded));
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", "valid.provider", 1) == 0);
    assert(!garnet_fx_provider_load(&host, &loaded));
    const char *unusable[] = {"missing", "invalid", "symlink", "no-symbol", "wrong-version", "wrong-size", "incomplete"};
    for (size_t index = 0; index < sizeof(unusable) / sizeof(*unusable); ++index) {
        select_fixture(argv[1], unusable[index]);
        assert(!garnet_fx_provider_load(&host, &loaded));
        assert(!loaded.handle && !loaded.ops.create_temporal_upscaler);
    }
    select_fixture(argv[1], "valid");
    host.matrix_count = 0;
    assert(!garnet_fx_provider_load(&host, &loaded));
    host.matrix_count = 1;
    assert(garnet_fx_provider_load(&host, &loaded));
    assert(!loaded.ops.create_denoised_upscaler && !loaded.ops.create_frame_interpolator);
    assert(!garnet_fx_provider_load(&host, &loaded));
    const garnet_fx_effect_desc_t desc = {.output_extent = {1440, 810}};
    const garnet_fx_frame_t frame = {.output.image = (VkImage)(uintptr_t)1};
    garnet_fx_submission_t submission = {0};
    void *effect = loaded.ops.create_temporal_upscaler(&host, &desc);
    assert(effect);
    assert(loaded.ops.encode_temporal_upscaler(effect, (VkCommandBuffer)(uintptr_t)1, &frame, &submission) == VK_SUCCESS);
    if (submission.release) submission.release(submission.context);
    loaded.ops.destroy(effect);
    garnet_fx_provider_unload(&loaded);
    assert(!loaded.handle && !loaded.ops.create_temporal_upscaler);
    puts("provider load, ABI rejection, Vulkan capability handoff and unload passed");
}
