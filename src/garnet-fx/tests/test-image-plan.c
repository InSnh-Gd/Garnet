#include "garnet_fx_image_plan.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    garnet_fx_image_t color = {.format = VK_FORMAT_R16G16B16A16_SFLOAT,
                               .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkImageLayout after = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(garnet_fx_image_plan(&color, false, VK_FORMAT_R32G32B32A32_SFLOAT, &after) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(color.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && after == VK_IMAGE_LAYOUT_UNDEFINED);
    assert(garnet_fx_image_plan(&color, false, VK_FORMAT_UNDEFINED, &after) == VK_SUCCESS);
    assert(color.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && after == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    garnet_fx_image_t depth = {.format = VK_FORMAT_D32_SFLOAT, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    assert(garnet_fx_image_plan(&depth, false, VK_FORMAT_UNDEFINED, &after) == VK_SUCCESS);
    assert(depth.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && after == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

    garnet_fx_image_t linear = {.format = VK_FORMAT_R32_SFLOAT, .layout = VK_IMAGE_LAYOUT_GENERAL};
    assert(garnet_fx_image_plan(&linear, true, VK_FORMAT_UNDEFINED, &after) == VK_SUCCESS);
    assert(linear.layout == VK_IMAGE_LAYOUT_GENERAL && after == VK_IMAGE_LAYOUT_GENERAL);

    garnet_fx_image_t output = {.format = VK_FORMAT_R32G32B32A32_SFLOAT, .layout = VK_IMAGE_LAYOUT_UNDEFINED};
    assert(garnet_fx_image_plan(&output, false, VK_FORMAT_UNDEFINED, &after) != VK_SUCCESS);
    assert(output.layout == VK_IMAGE_LAYOUT_UNDEFINED);
    assert(garnet_fx_image_plan(&output, false, VK_FORMAT_R32G32B32A32_SFLOAT, &after) == VK_SUCCESS);
    assert(output.layout == VK_IMAGE_LAYOUT_GENERAL && after == VK_IMAGE_LAYOUT_GENERAL);

    output.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    assert(garnet_fx_image_plan(&output, false, VK_FORMAT_R32G32B32A32_SFLOAT, &after) == VK_SUCCESS);
    assert(output.layout == VK_IMAGE_LAYOUT_GENERAL && after == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    puts("MetalFX typed image and layout planning passed");
}
