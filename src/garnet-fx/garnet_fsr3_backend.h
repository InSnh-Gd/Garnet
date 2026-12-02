#ifndef GARNET_FSR3_BACKEND_H
#define GARNET_FSR3_BACKEND_H

#include "garnet_fsr3_effect.h"
#include "garnet_fsr3_pipeline.h"

#include <api/internal/ffx_interface.h>
#include <vector>

struct garnet_fsr3_backend;

garnet_fsr3_backend *garnet_fsr3_backend_create(const garnet_fx_vk_host_t &, garnet_fsr3_shader_source,
                                               uint32_t optical_search_wave);
void garnet_fsr3_backend_destroy(garnet_fsr3_backend *);
FfxInterface garnet_fsr3_backend_interface(garnet_fsr3_backend *);
FfxApiResource garnet_fsr3_import(const garnet_fx_image_t &, bool writable);
VkResult garnet_fsr3_create_shared(garnet_fsr3_backend *, const FfxCreateResourceDescription &, FfxApiResource &);
void garnet_fsr3_begin_encode(garnet_fsr3_backend *, const garnet_fsr3_encode_info &);
VkResult garnet_fsr3_finish_encode(garnet_fsr3_backend *, FfxErrorCode);

#endif
