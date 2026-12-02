#include "garnet_fsr3_reflect.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t *read_module(const char *path, size_t *bytes) {
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long length = ftell(file);
    assert(length > 0 && !fseek(file, 0, SEEK_SET));
    *bytes = (size_t)length;
    uint32_t *code = malloc(*bytes);
    assert(code && fread(code, 1, *bytes, file) == *bytes && !fclose(file));
    return code;
}

static const garnet_fsr3_binding *find_binding(const garnet_fsr3_shader_layout *layout, uint32_t slot) {
    for (uint32_t index = 0; index < layout->binding_count; ++index)
        if (layout->bindings[index].slot == slot) return &layout->bindings[index];
    return NULL;
}

static void test_depth_and_counter_bindings(const char *path) {
    size_t bytes;
    uint32_t *code = read_module(path, &bytes);
    garnet_fsr3_shader_layout layout;
    assert(garnet_fsr3_reflect(code, bytes, &layout));
    assert(layout.local_size[0] == 8 && layout.local_size[1] == 8 && layout.local_size[2] == 1);
    assert(layout.binding_count == 4);
    const garnet_fsr3_binding *disocclusion = find_binding(&layout, 68), *counter = find_binding(&layout, 69);
    assert(disocclusion && disocclusion->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
           disocclusion->storage_format == VK_FORMAT_R8G8_UNORM);
    assert(counter && counter->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && !strcmp(counter->name, "rw_counters"));
    const garnet_fsr3_binding *fi_constants = find_binding(&layout, 128);
    assert(fi_constants && fi_constants->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && fi_constants->constant_bytes == 192);
    assert(!garnet_fsr3_reflect(code, bytes - 1, &layout));
    free(code);
}

static void test_missing_cs_entry(const char *path) {
    size_t bytes;
    uint32_t *code = read_module(path, &bytes);
    for (size_t word = 5; word < bytes / sizeof(*code); word += code[word] >> 16) {
        if ((code[word] & 0xffffu) != 15) continue;
        assert(code[word + 3] == UINT32_C(0x5343));
        code[word + 3] = UINT32_C(0x5358);
        garnet_fsr3_shader_layout layout;
        assert(!garnet_fsr3_reflect(code, bytes, &layout));
        free(code);
        return;
    }
    assert(!"expected a compute entry point");
}

int main(int argc, char **argv) {
    assert(argc > 2);
    test_depth_and_counter_bindings(argv[1]);
    test_missing_cs_entry(argv[1]);
    size_t bytes;
    uint32_t *code = read_module(argv[2], &bytes);
    garnet_fsr3_shader_layout layout;
    assert(garnet_fsr3_reflect(code, bytes, &layout));
    const garnet_fsr3_binding *depth_bits = find_binding(&layout, 66);
    assert(depth_bits && depth_bits->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && depth_bits->storage_format == VK_FORMAT_R32_UINT);
    const garnet_fsr3_binding *upscale_constants = find_binding(&layout, 128);
    assert(upscale_constants && upscale_constants->constant_bytes == 148);
    free(code);
    for (int index = 3; index < argc; ++index) {
        size_t bytes;
        uint32_t *code = read_module(argv[index], &bytes);
        garnet_fsr3_shader_layout layout;
        if (!garnet_fsr3_reflect(code, bytes, &layout)) {
            fprintf(stderr, "HLSL layout rejected: %s\n", argv[index]);
            free(code);
            return 1;
        }
        free(code);
    }
    printf("Reflected %d HLSL modules with typed storage views and checked CS entry\n", argc - 3);
    return 0;
}
