/*
 * Garnet Plugin SDK - Core ABI v1 (MIT License)
 *
 * API-agnostic plugin entry point shared by all Garnet effect interfaces.
 * Plugins export a single C symbol: garnet_plugin_get_entry_v1().
 */
#ifndef GARNET_PLUGIN_V1_H
#define GARNET_PLUGIN_V1_H

#include <stddef.h>
#include <stdint.h>

#define GARNET_PLUGIN_ABI_V1 1u

#if defined(__GNUC__) || defined(__clang__)
#define GARNET_PLUGIN_EXPORT __attribute__((visibility("default")))
#elif defined(_WIN32)
#define GARNET_PLUGIN_EXPORT __declspec(dllexport)
#else
#define GARNET_PLUGIN_EXPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum garnet_plugin_status {
    GARNET_PLUGIN_OK                  =  0,
    GARNET_PLUGIN_ERR_INVALID_ARG     = -1,
    GARNET_PLUGIN_ERR_UNSUPPORTED     = -2,
    GARNET_PLUGIN_ERR_INIT_FAILED     = -3,
    GARNET_PLUGIN_ERR_OUT_OF_MEMORY   = -4,
    GARNET_PLUGIN_ERR_DEVICE_LOST     = -5,
    GARNET_PLUGIN_ERR_NOT_READY       = -6,
} garnet_plugin_status_t;

typedef struct garnet_plugin_descriptor_v1 {
    uint32_t struct_size;
    uint32_t abi_version;            /* Must be GARNET_PLUGIN_ABI_V1 */
    const char *plugin_id;           /* Matches manifest.json plugin_id (e.g. "org.example.my-fg") */
    const char *display_name;
    const char *version_string;
    const char *vendor;
    uint32_t interface_count;
    uint32_t reserved_u32;
    const char *const *interface_ids;/* Static array of supported interface IDs (e.g. "garnet.framegen.v1") */
} garnet_plugin_descriptor_v1_t;

typedef struct garnet_plugin_entry_v1 {
    uint32_t struct_size;
    uint32_t abi_version;            /* Must be GARNET_PLUGIN_ABI_V1 */
    /* Stateless metadata query; must never touch GPU, Vulkan, or network state. */
    int32_t (*describe)(garnet_plugin_descriptor_v1_t *out);
    /* Returns an immutable interface vtable for interface_id within [min_version, max_version], or NULL. */
    const void *(*query_interface)(const char *interface_id, uint32_t min_version, uint32_t max_version);
} garnet_plugin_entry_v1_t;

typedef const garnet_plugin_entry_v1_t *(*garnet_plugin_get_entry_v1_fn)(void);

/* Single required exported symbol for every Garnet v1 plugin binary. */
GARNET_PLUGIN_EXPORT const garnet_plugin_entry_v1_t *garnet_plugin_get_entry_v1(void);

#if defined(__LP64__) || defined(_WIN64)
#if defined(__cplusplus)
#define GARNET_PLUGIN_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define GARNET_PLUGIN_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
#ifdef GARNET_PLUGIN_STATIC_ASSERT
GARNET_PLUGIN_STATIC_ASSERT(sizeof(garnet_plugin_descriptor_v1_t) == 56u,
                            "garnet_plugin_descriptor_v1_t ABI layout drifted");
GARNET_PLUGIN_STATIC_ASSERT(sizeof(garnet_plugin_entry_v1_t) == 24u,
                            "garnet_plugin_entry_v1_t ABI layout drifted");
#undef GARNET_PLUGIN_STATIC_ASSERT
#endif
#endif

#ifdef __cplusplus
}
#endif

#endif /* GARNET_PLUGIN_V1_H */
