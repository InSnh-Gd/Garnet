#include "garnet_fsr3_reflect.h"

#include <string.h>
#include "spirv_reflect.h"

static VkFormat storage_format(SpvImageFormat format) {
    switch (format) {
    case SpvImageFormatR16f: return VK_FORMAT_R16_SFLOAT;
    case SpvImageFormatR32f: return VK_FORMAT_R32_SFLOAT;
    case SpvImageFormatR32ui: return VK_FORMAT_R32_UINT;
    case SpvImageFormatR8: return VK_FORMAT_R8_UNORM;
    case SpvImageFormatR8ui: return VK_FORMAT_R8_UINT;
    case SpvImageFormatRg16f: return VK_FORMAT_R16G16_SFLOAT;
    case SpvImageFormatRg16i: return VK_FORMAT_R16G16_SINT;
    case SpvImageFormatRg8: return VK_FORMAT_R8G8_UNORM;
    case SpvImageFormatRgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case SpvImageFormatRgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case SpvImageFormatRgba8: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static bool reflect_binding(const SpvReflectDescriptorBinding *binding, garnet_fsr3_binding *output) {
    if (binding->set || binding->count != 1 || binding->array.dims_count || !binding->name)
        return false;
    const size_t name_size = strlen(binding->name);
    if (!name_size || name_size >= sizeof(output->name)) return false;

    const uint32_t slot = binding->binding, bank = slot / 64;
    const VkDescriptorType type = (VkDescriptorType)binding->descriptor_type;
    const bool image = type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (image && (binding->image.dim != SpvDim2D || binding->image.arrayed || binding->image.ms)) return false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t constant_bytes = 0;
    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        if (bank != 0) return false;
        break;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        format = storage_format(binding->image.image_format);
        if (bank != 1 || format == VK_FORMAT_UNDEFINED) return false;
        break;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        if (bank > 1) return false;
        break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
        if (bank != 2 || !binding->block.member_count) return false;
        const SpvReflectBlockVariable *last = &binding->block.members[binding->block.member_count - 1];
        if (!last->size || last->offset > binding->block.size || last->size > binding->block.size - last->offset)
            return false;
        constant_bytes = last->offset + last->size;
        break;
    }
    case VK_DESCRIPTOR_TYPE_SAMPLER:
        if (slot != 192 && slot != 193) return false;
        break;
    default:
        return false;
    }
    *output = (garnet_fsr3_binding){.slot = slot, .type = type, .storage_format = format, .constant_bytes = constant_bytes};
    memcpy(output->name, binding->name, name_size + 1);
    return true;
}

bool garnet_fsr3_reflect(const uint32_t *code, size_t bytes, garnet_fsr3_shader_layout *layout) {
    if (!code || !layout || bytes < 5 * sizeof(*code) || bytes > GARNET_FSR3_MAX_MODULE_BYTES || bytes % sizeof(*code) ||
        code[0] != SpvMagicNumber || code[3] == 0 || code[3] > GARNET_FSR3_MAX_MODULE_BYTES / sizeof(*code))
        return false;

    SpvReflectShaderModule module;
    if (spvReflectCreateShaderModule(bytes, code, &module) != SPV_REFLECT_RESULT_SUCCESS) return false;
    const SpvReflectEntryPoint *entry = spvReflectGetEntryPoint(&module, "CS");
    bool ok = false;
    uint32_t count = 0;
    SpvReflectDescriptorBinding *bindings[GARNET_FSR3_MAX_BINDINGS];
    if (module.entry_point_count != 1 || !entry || entry->shader_stage != SPV_REFLECT_SHADER_STAGE_COMPUTE_BIT ||
        !entry->local_size.x || !entry->local_size.y || !entry->local_size.z || entry->used_push_constant_count ||
        spvReflectEnumerateEntryPointDescriptorBindings(&module, "CS", &count, NULL) != SPV_REFLECT_RESULT_SUCCESS ||
        !count || count > GARNET_FSR3_MAX_BINDINGS ||
        spvReflectEnumerateEntryPointDescriptorBindings(&module, "CS", &count, bindings) != SPV_REFLECT_RESULT_SUCCESS)
        goto done;

    bool occupied[194] = {0};
    layout->binding_count = 0;
    for (uint32_t index = 0; index < count; ++index) {
        garnet_fsr3_binding *output = &layout->bindings[index];
        if (!reflect_binding(bindings[index], output) || occupied[output->slot]) goto done;
        occupied[output->slot] = true;
    }
    layout->local_size[0] = entry->local_size.x;
    layout->local_size[1] = entry->local_size.y;
    layout->local_size[2] = entry->local_size.z;
    layout->binding_count = count;
    ok = true;
done:
    spvReflectDestroyShaderModule(&module);
    return ok;
}
