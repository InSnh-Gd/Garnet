#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "garnet_fx_loader.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool garnet_fx_ops_valid(const garnet_fx_provider_t *ops, uint32_t max_abi) {
    bool header_ok = false;
    if (ops->abi_version == GARNET_FX_PROVIDER_ABI_VERSION_1) {
        header_ok = ops->struct_size == GARNET_FX_PROVIDER_V1_SIZE;
    } else if (ops->abi_version == GARNET_FX_PROVIDER_ABI_VERSION_2 &&
               max_abi >= GARNET_FX_PROVIDER_ABI_VERSION_2) {
        header_ok = ops->struct_size == sizeof(*ops);
    }
    const bool denoised_cap_ok =
        ops->abi_version < GARNET_FX_PROVIDER_ABI_VERSION_2 ||
        !(ops->provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) ||
        (ops->create_denoised_upscaler != NULL && ops->encode_denoised_upscaler != NULL);
    return header_ok &&
           denoised_cap_ok &&
           ops->destroy &&
           (ops->create_temporal_upscaler || ops->create_denoised_upscaler || ops->create_frame_interpolator) &&
           (!!ops->create_temporal_upscaler == !!ops->encode_temporal_upscaler) &&
           (!!ops->create_denoised_upscaler == !!ops->encode_denoised_upscaler) &&
           (!!ops->create_frame_interpolator == !!ops->encode_frame_interpolator);
}

static bool garnet_fx_host_valid(const garnet_fx_vk_host_t *host) {
    if (!host) return false;
    bool header_ok = false;
    if (host->abi_version == GARNET_FX_PROVIDER_ABI_VERSION_1) {
        header_ok = host->struct_size == GARNET_FX_VK_HOST_V1_SIZE;
    } else if (host->abi_version == GARNET_FX_PROVIDER_ABI_VERSION_2) {
        header_ok = host->struct_size == sizeof(*host);
    }
    return header_ok && host->instance && host->physical_device && host->device &&
           host->queue && host->get_instance_proc_addr && host->get_device_proc_addr &&
           (!host->matrix_count || host->matrix_rows);
}

bool garnet_fx_provider_load_path(const garnet_fx_vk_host_t *host, const char *path,
                                  garnet_fx_loaded_provider_t *loaded) {
    if (!loaded || loaded->handle || !garnet_fx_host_valid(host) ||
        !geteuid() || getuid() != geteuid() || getgid() != getegid())
        return false;
#ifdef __APPLE__
    if (issetugid()) return false;
#endif

    struct stat file;
    if (!path || path[0] != '/' || lstat(path, &file) != 0 || !S_ISREG(file.st_mode)) return false;
    int flags = RTLD_NOW | RTLD_LOCAL;
#ifdef RTLD_FIRST
    flags |= RTLD_FIRST;
#endif
    void *handle = dlopen(path, flags);
    if (!handle) return false;

    garnet_fx_provider_init_fn init = (garnet_fx_provider_init_fn)dlsym(handle, "garnet_fx_provider_init");
    if (!init) {
        dlclose(handle);
        return false;
    }

    const uint32_t requested_abi = host->abi_version;
    garnet_fx_provider_t ops = {
        .abi_version = requested_abi,
        .struct_size = requested_abi == GARNET_FX_PROVIDER_ABI_VERSION_1
            ? GARNET_FX_PROVIDER_V1_SIZE : (uint32_t)sizeof(ops),
    };
    VkResult result = init(host, &ops);

    /* Backwards-compatible v2 -> v1 fallback negotiation for legacy ABI v1 providers. */
    if (result != VK_SUCCESS && requested_abi >= GARNET_FX_PROVIDER_ABI_VERSION_2 &&
        (result == VK_ERROR_INCOMPATIBLE_DRIVER || result == VK_ERROR_INITIALIZATION_FAILED)) {
        garnet_fx_vk_host_t host_v1 = {0};
        memcpy(&host_v1, host, GARNET_FX_VK_HOST_V1_SIZE);
        host_v1.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_1;
        host_v1.struct_size = GARNET_FX_VK_HOST_V1_SIZE;
        ops = (garnet_fx_provider_t){
            .abi_version = GARNET_FX_PROVIDER_ABI_VERSION_1,
            .struct_size = GARNET_FX_PROVIDER_V1_SIZE,
        };
        result = init(&host_v1, &ops);
        if (result == VK_SUCCESS && ops.abi_version != GARNET_FX_PROVIDER_ABI_VERSION_1)
            result = VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    if (result != VK_SUCCESS || !garnet_fx_ops_valid(&ops, requested_abi)) {
        dlclose(handle);
        return false;
    }

    /* Guarantee v2 tail fields are zeroed when negotiated at ABI v1. */
    if (ops.abi_version == GARNET_FX_PROVIDER_ABI_VERSION_1) {
        ops.provider_capabilities = 0u;
        ops.provider_version_id = 0u;
        ops.provider_name = NULL;
        ops.configure = NULL;
    }
    *loaded = (garnet_fx_loaded_provider_t){.handle = handle, .ops = ops};
    return true;
}

bool garnet_fx_provider_load(const garnet_fx_vk_host_t *host, garnet_fx_loaded_provider_t *loaded) {
    return garnet_fx_provider_load_path(host, getenv("GARNET_FSR4_PROVIDER_PATH"), loaded);
}

bool garnet_fx_provider_has_denoised(const garnet_fx_provider_t *ops) {
    return ops && ops->destroy && ops->create_denoised_upscaler && ops->encode_denoised_upscaler;
}

void garnet_fx_provider_unload(garnet_fx_loaded_provider_t *loaded) {
    if (loaded->handle) dlclose(loaded->handle);
    *loaded = (garnet_fx_loaded_provider_t){0};
}
