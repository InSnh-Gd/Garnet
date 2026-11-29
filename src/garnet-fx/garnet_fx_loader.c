#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "garnet_fx_loader.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static bool garnet_fx_ops_valid(const garnet_fx_provider_t *ops) {
    return ops->abi_version == GARNET_FX_PROVIDER_ABI_VERSION && ops->struct_size == sizeof(*ops) &&
           ops->destroy &&
           (ops->create_temporal_upscaler || ops->create_denoised_upscaler || ops->create_frame_interpolator) &&
           (!!ops->create_temporal_upscaler == !!ops->encode_temporal_upscaler) &&
           (!!ops->create_denoised_upscaler == !!ops->encode_denoised_upscaler) &&
           (!!ops->create_frame_interpolator == !!ops->encode_frame_interpolator);
}

bool garnet_fx_provider_load(const garnet_fx_vk_host_t *host, garnet_fx_loaded_provider_t *loaded) {
    if (!loaded || loaded->handle || !host || host->abi_version != GARNET_FX_PROVIDER_ABI_VERSION ||
        host->struct_size != sizeof(*host) || !host->instance || !host->physical_device || !host->device ||
        !host->queue || !host->get_device_proc_addr || (host->matrix_count && !host->matrix_rows) ||
        !geteuid() || getuid() != geteuid() || getgid() != getegid())
        return false;
#ifdef __APPLE__
    if (issetugid()) return false;
#endif

    const char *path = getenv("GARNET_FSR4_PROVIDER_PATH");
    struct stat file;
    if (!path || path[0] != '/' || lstat(path, &file) != 0 || !S_ISREG(file.st_mode)) return false;
    int flags = RTLD_NOW | RTLD_LOCAL;
#ifdef RTLD_FIRST
    flags |= RTLD_FIRST;
#endif
    void *handle = dlopen(path, flags);
    if (!handle) return false;

    garnet_fx_provider_init_fn init = (garnet_fx_provider_init_fn)dlsym(handle, "garnet_fx_provider_init");
    garnet_fx_provider_t ops = {
        .abi_version = GARNET_FX_PROVIDER_ABI_VERSION,
        .struct_size = sizeof(ops),
    };
    if (!init || init(host, &ops) != VK_SUCCESS || !garnet_fx_ops_valid(&ops)) {
        dlclose(handle);
        return false;
    }
    *loaded = (garnet_fx_loaded_provider_t){.handle = handle, .ops = ops};
    return true;
}

void garnet_fx_provider_unload(garnet_fx_loaded_provider_t *loaded) {
    if (loaded->handle) dlclose(loaded->handle);
    *loaded = (garnet_fx_loaded_provider_t){0};
}
