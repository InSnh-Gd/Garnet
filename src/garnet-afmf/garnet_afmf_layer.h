#ifndef GARNET_AFMF_LAYER_H
#define GARNET_AFMF_LAYER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_AFMF_LAYER_NAME "VK_LAYER_GARNET_afmf"

typedef uint64_t (*garnet_afmf_clock_fn)(void *ctx);

struct garnet_afmf_ml_backend;

/* Optional runtime test overrides (all NULL in production; never exported as Vulkan symbols). */
typedef struct {
    const char *env_afmf;
    const char *env_afmf_strict;
    const char *profiles_path;
    const char *bundle_id;
    const char *exec_path;
    garnet_afmf_clock_fn clock_fn;
    void *clock_ctx;
    uint32_t recover_stable_frames_override; /* 0 = use default */
    const struct garnet_afmf_ml_backend *ml_backend;
    const char *fx_config_path;
    const char *plugins_dir;
} garnet_afmf_runtime_overrides_t;

void garnet_afmf_set_runtime_overrides(const garnet_afmf_runtime_overrides_t *overrides);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_AFMF_LAYER_H */
