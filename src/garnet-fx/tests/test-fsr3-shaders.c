#include <stdio.h>
#include <string.h>
#include "garnet_fsr3_shaders.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(int argc, char **argv) {
    garnet_fsr3_shader_selection shader;
    CHECK(garnet_fsr3_select_shader(GARNET_FSR3_UPSCALER, 7, 0xec, &shader));
    CHECK(!strcmp(shader.path, "fsr3upscaler/ffx_fsr3upscaler_accumulate_pass.half1.001101.spv") &&
          shader.required_subgroup_size == 64);
    CHECK(garnet_fsr3_select_shader(GARNET_FSR3_OPTICAL_FLOW, 4, 5, &shader));
    CHECK(!strcmp(shader.path, "opticalflow/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.half0.1.spv") &&
          shader.required_subgroup_size == 64);
    CHECK(garnet_fsr3_select_shader(GARNET_FSR3_INTERPOLATION, 6, 0x15, &shader));
    CHECK(!strcmp(shader.path, "frameinterpolation/ffx_frameinterpolation_pass.half1.101.spv") &&
          shader.required_subgroup_size == 0);
    CHECK(!garnet_fsr3_select_shader(GARNET_FSR3_INTERPOLATION, 6, 2, &shader));
    CHECK(!garnet_fsr3_select_shader(GARNET_FSR3_UPSCALER, 11, 0, &shader));
    CHECK(!garnet_fsr3_select_shader(GARNET_FSR3_OPTICAL_FLOW, 4, 8, &shader));

    if (argc == 2) {
        const struct {
            garnet_fsr3_effect effect;
            unsigned passes, options;
        } effects[] = {
            {GARNET_FSR3_UPSCALER, 11, 256},
            {GARNET_FSR3_OPTICAL_FLOW, 7, 8},
            {GARNET_FSR3_INTERPOLATION, 11, 32},
        };
        unsigned found = 0;
        for (size_t index = 0; index < sizeof effects / sizeof effects[0]; ++index) {
            for (unsigned pass = 0; pass < effects[index].passes; ++pass) {
                for (unsigned options = 0; options < effects[index].options; ++options) {
                    if (effects[index].effect == GARNET_FSR3_INTERPOLATION && (options & 2)) continue;
                    CHECK(garnet_fsr3_select_shader(effects[index].effect, pass, options, &shader));
                    char path[4096];
                    int length = snprintf(path, sizeof path, "%s/%s", argv[1], shader.path);
                    CHECK(length > 0 && (size_t)length < sizeof path);
                    FILE *module = fopen(path, "rb");
                    if (!module) fprintf(stderr, "missing cooked module: %s\n", shader.path);
                    CHECK(module);
                    unsigned char magic[4];
                    size_t bytes = fread(magic, 1, sizeof magic, module);
                    CHECK(fclose(module) == 0);
                    CHECK(bytes == sizeof magic && !memcmp(magic, "\x03\x02\x23\x07", sizeof magic));
                    ++found;
                }
            }
        }
        printf("Resolved %u HLSL SDK requests to cooked SPIR-V modules\n", found);
    }
    puts("FSR 3.1 HLSL shader selection passed");
    return 0;
}
