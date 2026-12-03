/*
 * Garnet User-Directory .garnetfx Plugin Host, Process-Wide FG Mutual Exclusion,
 * and Zero-Hot-Path-Overhead MetalFX / AFMF Adapters.
 */
#ifndef GARNET_PLUGIN_HOST_H
#define GARNET_PLUGIN_HOST_H

#include "../../sdk/include/garnet_plugin_v1.h"
#include "../../sdk/include/garnet_framegen_v1.h"
#include "garnet_fx_config_pure.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(VK_VERSION_1_0) || __has_include(<vulkan/vulkan_core.h>)
#include "garnet_fx_provider.h"
#include "garnet_mlfg.h"
#define GARNET_PLUGIN_HOST_HAS_VULKAN 1
#else
#define GARNET_PLUGIN_HOST_HAS_VULKAN 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Process-wide frame interpolation owner preventing MetalFX + AFMF double interpolation. */
typedef enum garnet_fg_owner_kind {
    GARNET_FG_OWNER_NONE    = 0u,
    GARNET_FG_OWNER_METALFX = 1u,
    GARNET_FG_OWNER_AFMF    = 2u,
} garnet_fg_owner_kind_t;

bool garnet_fg_owner_acquire(garnet_fg_owner_kind_t owner);
void garnet_fg_owner_release(garnet_fg_owner_kind_t owner);
garnet_fg_owner_kind_t garnet_fg_owner_current(void);
void garnet_fg_owner_reset_for_test(void);

typedef enum garnet_plugin_load_status {
    GARNET_PLUGIN_LOAD_OK                =  0,
    GARNET_PLUGIN_LOAD_ERR_INVALID_ARG   = -1,
    GARNET_PLUGIN_LOAD_ERR_PRIVILEGE     = -2,
    GARNET_PLUGIN_LOAD_ERR_SANDBOX       = -3,
    GARNET_PLUGIN_LOAD_ERR_SYMLINK       = -4,
    GARNET_PLUGIN_LOAD_ERR_MANIFEST      = -5,
    GARNET_PLUGIN_LOAD_ERR_QUARANTINE    = -6,
    GARNET_PLUGIN_LOAD_ERR_SHA256        = -7,
    GARNET_PLUGIN_LOAD_ERR_DLOPEN        = -8,
    GARNET_PLUGIN_LOAD_ERR_ABI           = -9,
    GARNET_PLUGIN_LOAD_ERR_HOST_FEATURES = -10,
    GARNET_PLUGIN_LOAD_ERR_CAPABILITIES  = -11,
} garnet_plugin_load_status_t;

typedef bool (*garnet_plugin_quarantine_check_fn)(void *ctx, const char *path);

typedef struct garnet_plugin_load_opts {
    const char *plugins_dir;                     /* NULL => ~/Library/Application Support/Garnet/Plugins */
    uint64_t host_features;                      /* Enabled GARNET_FG_HOST_FEAT_* bitmask */
    uint32_t required_capabilities;              /* Required GARNET_FG_CAP_* bits (e.g. ENGINE_ASSISTED or COLOR_ONLY) */
    garnet_fx_sb_check_fn sb_can_read;           /* Optional override for rdna4_sb_can_read */
    garnet_fx_sb_check_fn sb_can_map_exec;       /* Optional override for rdna4_sb_can_map_executable */
    garnet_plugin_quarantine_check_fn has_quarantine; /* Optional override for xattr quarantine check */
    void *hook_ctx;
} garnet_plugin_load_opts_t;

typedef struct garnet_loaded_fg_plugin {
    void *dl_handle;
    const garnet_plugin_entry_v1_t *entry;
    const garnet_framegen_v1_t *vtable;
    garnet_plugin_descriptor_v1_t descriptor;
    char plugin_id[GARNET_FX_PLUGIN_ID_MAX];
    char library_path[1024];
    char resource_dir[1024];
    char sha256_hex[65];
    char last_error[256];
} garnet_loaded_fg_plugin_t;

/* Compute lowercase hex SHA-256 of a memory buffer (65 bytes including NUL). */
void garnet_plugin_sha256_hex(const void *data, size_t len, char out_hex[65]);

/* Load and verify <plugins_dir>/<plugin_id>.garnetfx once (O_NOFOLLOW, quarantine, SHA-256, ABI, features). */
garnet_plugin_load_status_t garnet_plugin_fg_load(
    const char *plugin_id,
    const garnet_plugin_load_opts_t *opts,
    garnet_loaded_fg_plugin_t *out_loaded
);

void garnet_plugin_fg_unload(garnet_loaded_fg_plugin_t *loaded);

/* Direct hot-path encode helper (pure stack POD, zero allocations, zero locks). */
static inline int32_t garnet_plugin_fg_encode_direct(
    const garnet_framegen_v1_t *vtable,
    void *instance,
    void *native_cmd_buf,
    const garnet_fg_frame_v1_t *frame,
    garnet_fg_submission_v1_t *submission
) {
    return vtable->encode(instance, native_cmd_buf, frame, submission);
}

#if GARNET_PLUGIN_HOST_HAS_VULKAN
/* Thin adapter bridging a loaded garnet.framegen.v1 plugin to GarnetMetal's garnet_fx_provider_t. */
bool garnet_plugin_fg_init_provider(
    const garnet_loaded_fg_plugin_t *loaded,
    garnet_fx_provider_t *out_provider
);

/* Thin adapter bridging a loaded COLOR_ONLY garnet.framegen.v1 plugin to VK_LAYER_GARNET_afmf. */
bool garnet_plugin_fg_init_afmf_backend(
    const garnet_loaded_fg_plugin_t *loaded,
    garnet_afmf_ml_backend_t *out_backend
);

/* Refcounted process-safe AFMF plugin handle safe across concurrent swapchain resizes. */
typedef struct garnet_afmf_plugin_slot garnet_afmf_plugin_slot_t;

garnet_plugin_load_status_t garnet_plugin_afmf_acquire_backend(
    const char *plugin_id,
    const garnet_plugin_load_opts_t *opts,
    garnet_afmf_ml_backend_t *out_backend,
    garnet_afmf_plugin_slot_t **out_slot
);

void garnet_plugin_afmf_release_slot(garnet_afmf_plugin_slot_t *slot);
#endif

#ifdef __cplusplus
}
#endif

#endif /* GARNET_PLUGIN_HOST_H */
