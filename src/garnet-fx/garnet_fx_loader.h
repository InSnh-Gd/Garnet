#ifndef GARNET_FX_LOADER_H
#define GARNET_FX_LOADER_H

#include <stdbool.h>

#include "garnet_fx_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *handle;
    garnet_fx_provider_t ops;
} garnet_fx_loaded_provider_t;

bool garnet_fx_provider_load_path(const garnet_fx_vk_host_t *host, const char *path,
                                  garnet_fx_loaded_provider_t *loaded);
bool garnet_fx_provider_load(const garnet_fx_vk_host_t *host, garnet_fx_loaded_provider_t *loaded);
bool garnet_fx_provider_has_denoised(const garnet_fx_provider_t *ops);
void garnet_fx_provider_unload(garnet_fx_loaded_provider_t *loaded);

#ifdef __cplusplus
}
#endif
#endif
