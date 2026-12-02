#include "garnet_afmf_shaders.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static void dump_spv(const char *dir, const char *name, const uint32_t *words, size_t size_bytes) {
    assert(words != NULL);
    assert(size_bytes >= 20u && (size_bytes % 4u) == 0u);
    assert(words[0] == 0x07230203u);

    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s.embedded.spv", dir, name);
    assert(n > 0 && (size_t)n < sizeof(path));

    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(words, 1u, size_bytes, fp) == size_bytes);
    assert(fclose(fp) == 0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    assert(sizeof(garnet_afmf_gpu_stats_t) == 20u);
    assert(sizeof(garnet_afmf_downscale_pc_t) == 16u);
    assert(sizeof(garnet_afmf_confidence_pc_t) == 24u);
    assert(sizeof(garnet_afmf_interp_pc_t) == 24u);

    dump_spv(argv[1], "afmf_downscale", garnet_afmf_downscale_spv, garnet_afmf_downscale_spv_size);
    dump_spv(argv[1], "afmf_confidence_sad", garnet_afmf_confidence_sad_spv, garnet_afmf_confidence_sad_spv_size);
    dump_spv(argv[1], "afmf_interpolate", garnet_afmf_interpolate_spv, garnet_afmf_interpolate_spv_size);
    puts("PASS: AFMF embedded SPIR-V headers verified and exported for spirv-val");
    return 0;
}
