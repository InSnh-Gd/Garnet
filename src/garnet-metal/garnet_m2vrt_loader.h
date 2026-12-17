/*
 * garnet_m2vrt_loader.h - Dynamic dlopen + optional static-link loader for
 * libgarnet_m2vrt (C11 ABI over the deep-forked metal2vulkan-runtime).
 *
 * Replaces the retired ABI v4/v5 libgarnetxlate dynamic loaders.
 */
#ifndef GARNET_M2VRT_LOADER_H
#define GARNET_M2VRT_LOADER_H

#include "garnet_m2vrt.h"

#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __APPLE__
#define GM2VRT_LIB_NAME "libgarnet_m2vrt.dylib"
#else
#define GM2VRT_LIB_NAME "libgarnet_m2vrt.so"
#endif

/* Complete function-pointer table for libgarnet_m2vrt (GM2VRT_ABI_VERSION == 1). */
typedef struct gm2vrt_api {
    void *dl;
    bool  loaded;
    bool  is_static;

    /* ABI & Error Propagation */
    uint32_t (*abi_version)(void);
    void (*last_error)(gm2vrt_error_info_t *out_info);
    void (*clear_last_error)(void);
    void (*bytes_free)(uint8_t *ptr, size_t len);

    /* Instance & Device Lifecycle */
    int32_t (*instance_create)(const char *const *extensions, size_t extension_count,
                               gm2vrt_instance_t **out_instance);
    void (*instance_destroy)(gm2vrt_instance_t *instance);
    int32_t (*device_create)(gm2vrt_instance_t *instance, const gm2vrt_device_options_t *options,
                             gm2vrt_device_t **out_device);
    int32_t (*device_query_caps)(const gm2vrt_device_t *device, gm2vrt_device_caps_t *out_caps);
    int32_t (*device_quiesce)(const gm2vrt_device_t *device, uint64_t timeout_ms);
    void (*device_destroy)(gm2vrt_device_t *device);

    /* Blocks, Buffers, Events, SharedEvents, Fences, Queues, Command Buffers */
    int32_t (*block_take)(const gm2vrt_device_t *device, uint32_t memory_class, uint64_t length,
                          gm2vrt_block_t **out_block);
    void (*block_release)(gm2vrt_block_t *block);
    int32_t (*buffer_create)(const gm2vrt_device_t *device, const gm2vrt_block_t *block,
                             uint64_t offset, uint64_t length, uint8_t zeroed,
                             gm2vrt_buffer_t **out_buffer);
    uint64_t (*buffer_gpu_address)(const gm2vrt_buffer_t *buffer);
    uint64_t (*buffer_length)(const gm2vrt_buffer_t *buffer);
    void *(*buffer_contents)(const gm2vrt_buffer_t *buffer);
    int32_t (*buffer_did_modify_range)(const gm2vrt_buffer_t *buffer, uint64_t start,
                                       uint64_t length);
    void (*buffer_destroy)(gm2vrt_buffer_t *buffer);
    int32_t (*event_create)(const gm2vrt_device_t *device, gm2vrt_event_t **out_event);
    void (*event_destroy)(gm2vrt_event_t *event);
    int32_t (*shared_event_create)(const gm2vrt_device_t *device,
                                   gm2vrt_shared_event_t **out_event);
    uint64_t (*shared_event_signaled_value)(const gm2vrt_shared_event_t *event);
    void (*shared_event_set_signaled_value)(const gm2vrt_shared_event_t *event, uint64_t value);
    int32_t (*shared_event_wait)(const gm2vrt_shared_event_t *event, uint64_t value,
                                 uint64_t timeout_ms, uint8_t *out_reached);
    void (*shared_event_destroy)(gm2vrt_shared_event_t *event);
    int32_t (*fence_create)(const gm2vrt_device_t *device, gm2vrt_fence_t **out_fence);
    void (*fence_destroy)(gm2vrt_fence_t *fence);
    int32_t (*queue_create)(const gm2vrt_device_t *device, uint32_t max_command_buffers,
                            gm2vrt_queue_t **out_queue);
    void (*queue_destroy)(gm2vrt_queue_t *queue);
    int32_t (*cb_create)(const gm2vrt_queue_t *queue, gm2vrt_command_buffer_t **out_cb);
    int32_t (*cb_commit)(const gm2vrt_command_buffer_t *cb);
    int32_t (*cb_wait_until_scheduled)(const gm2vrt_command_buffer_t *cb);
    int32_t (*cb_wait_until_completed)(const gm2vrt_command_buffer_t *cb);
    uint32_t (*cb_status)(const gm2vrt_command_buffer_t *cb);
    int32_t (*cb_encode_signal_event)(const gm2vrt_command_buffer_t *cb,
                                      const gm2vrt_event_t *event, uint64_t value);
    int32_t (*cb_encode_wait_event)(const gm2vrt_command_buffer_t *cb,
                                    const gm2vrt_event_t *event, uint64_t value);
    void (*cb_destroy)(gm2vrt_command_buffer_t *cb);

    /* Libraries & Compute Partial-TG / Grid-Tile Planning */
    int32_t (*library_parse)(const uint8_t *bytes, size_t len, gm2vrt_library_t **out_library);
    size_t (*library_function_count)(const gm2vrt_library_t *library);
    void (*library_destroy)(gm2vrt_library_t *library);
    int32_t (*compute_plan_threads)(const uint32_t threads_per_grid[3],
                                    const uint32_t threads_per_group[3],
                                    uint8_t observes_partition,
                                    gm2vrt_compute_dispatch_plan_t *out_plan);

    /* Ray Tracing */
    uint32_t (*rt_clamp_indirect_count)(uint32_t raw_count, uint32_t declared_max,
                                        uint64_t device_max);
    int32_t (*rt_compute_sbt_layout)(const gm2vrt_device_caps_t *caps, uint32_t miss_count,
                                     uint32_t hit_count, uint32_t callable_count,
                                     uint32_t record_payload_bytes,
                                     gm2vrt_sbt_layout_t *out_layout);
    int32_t (*rt_as_create)(const gm2vrt_device_t *device, uint64_t size, uint8_t is_top_level,
                            gm2vrt_accel_struct_t **out_as);
    uint64_t (*rt_as_gpu_address)(const gm2vrt_accel_struct_t *accel);
    uint64_t (*rt_as_size)(const gm2vrt_accel_struct_t *accel);
    void (*rt_as_destroy)(gm2vrt_accel_struct_t *accel);
    int32_t (*rt_ift_create)(const gm2vrt_device_t *device, uint64_t function_count,
                             gm2vrt_ift_t **out_ift);
    uint64_t (*rt_ift_gpu_resource_id)(const gm2vrt_ift_t *ift);
    int32_t (*rt_ift_set_opaque_triangle)(const gm2vrt_ift_t *ift, uint32_t index);
    void (*rt_ift_destroy)(gm2vrt_ift_t *ift);
    int32_t (*rt_retire_bda)(const gm2vrt_device_t *device, uint64_t device_address,
                             uint64_t size, uint64_t retire_after_progress);
    int32_t (*rt_reclaim_bda)(const gm2vrt_device_t *device, uint64_t completed_progress,
                              uint32_t *out_reclaimed_count);

    /* Mesh / Object Shaders */
    int32_t (*mesh_clamp_threadgroups)(const gm2vrt_device_caps_t *caps,
                                       const uint32_t groups[3], uint8_t has_object_stage,
                                       gm2vrt_mesh_dispatch_plan_t *out_plan);
    int32_t (*mesh_clamp_threads)(const gm2vrt_device_caps_t *caps,
                                  const uint32_t threads_per_grid[3],
                                  const uint32_t threads_per_group[3], uint8_t has_object_stage,
                                  gm2vrt_mesh_dispatch_plan_t *out_plan);

    /* Metal 4: Pass Chains, Queue/Allocator/Compiler+GPL, GRBA v2, MTLTensor */
    int32_t (*mtl4_lower_pass_chain)(const uint32_t *flags, size_t count,
                                     uint32_t *out_vk_rendering_flags);
    int32_t (*mtl4_queue_create)(const gm2vrt_device_t *device, uint32_t max_command_buffers,
                                 gm2vrt_mtl4_queue_t **out_queue);
    int32_t (*mtl4_queue_command_buffer)(const gm2vrt_mtl4_queue_t *queue,
                                         gm2vrt_command_buffer_t **out_cb);
    void (*mtl4_queue_destroy)(gm2vrt_mtl4_queue_t *queue);
    int32_t (*mtl4_allocator_create)(const gm2vrt_device_t *device,
                                     gm2vrt_mtl4_allocator_t **out_allocator);
    uint64_t (*mtl4_allocator_allocated_size)(const gm2vrt_mtl4_allocator_t *allocator);
    void (*mtl4_allocator_reset)(const gm2vrt_mtl4_allocator_t *allocator);
    void (*mtl4_allocator_destroy)(gm2vrt_mtl4_allocator_t *allocator);
    int32_t (*mtl4_compiler_create)(const gm2vrt_device_t *device, const char *label,
                                    gm2vrt_mtl4_compiler_t **out_compiler);
    uint8_t (*mtl4_compiler_supports_gpl)(const gm2vrt_mtl4_compiler_t *compiler);
    void (*mtl4_compiler_destroy)(gm2vrt_mtl4_compiler_t *compiler);

    gm2vrt_grba_archive_t *(*grba_create)(void);
    int32_t (*grba_insert)(gm2vrt_grba_archive_t *archive, uint32_t kind, const uint8_t key[32],
                           const uint8_t *payload, size_t payload_len);
    int32_t (*grba_get)(const gm2vrt_grba_archive_t *archive, uint32_t kind,
                        const uint8_t key[32], uint8_t **out_payload, size_t *out_len);
    int32_t (*grba_merge)(gm2vrt_grba_archive_t *dst, const gm2vrt_grba_archive_t *src);
    int32_t (*grba_encode)(const gm2vrt_grba_archive_t *archive, uint8_t **out_bytes,
                           size_t *out_len);
    int32_t (*grba_decode)(const uint8_t *bytes, size_t len,
                           gm2vrt_grba_archive_t **out_archive);
    size_t (*grba_entry_count)(const gm2vrt_grba_archive_t *archive);
    void (*grba_destroy)(gm2vrt_grba_archive_t *archive);

    gm2vrt_mtl4_serializer_t *(*mtl4_serializer_create)(void);
    int32_t (*mtl4_serializer_record)(const gm2vrt_mtl4_serializer_t *serializer, uint32_t kind,
                                      const uint8_t key[32], const uint8_t *payload,
                                      size_t payload_len);
    int32_t (*mtl4_serializer_encode)(const gm2vrt_mtl4_serializer_t *serializer,
                                      uint8_t **out_bytes, size_t *out_len);
    size_t (*mtl4_serializer_entry_count)(const gm2vrt_mtl4_serializer_t *serializer);
    void (*mtl4_serializer_destroy)(gm2vrt_mtl4_serializer_t *serializer);

    int32_t (*tensor_validate_layout)(const gm2vrt_tensor_desc_t *desc,
                                      gm2vrt_tensor_layout_t *out_layout);
    int32_t (*tensor_plan_copy)(const gm2vrt_tensor_desc_t *src_desc,
                                const gm2vrt_tensor_desc_t *dst_desc,
                                gm2vrt_tensor_copy_span_t *out_spans, size_t spans_cap,
                                size_t *out_span_count);
    int32_t (*tensor_create)(const gm2vrt_buffer_t *buffer, uint64_t offset,
                             const gm2vrt_tensor_desc_t *desc, gm2vrt_tensor_t **out_tensor);
    uint64_t (*tensor_gpu_address)(const gm2vrt_tensor_t *tensor);
    uint64_t (*tensor_byte_size)(const gm2vrt_tensor_t *tensor);
    void (*tensor_destroy)(gm2vrt_tensor_t *tensor);

    /* External Import & DisplayPipe PUBLISH_WRITE Sync */
    int32_t (*ext_import_drm_image)(const gm2vrt_device_t *device, int32_t fd,
                                    const gm2vrt_drm_image_spec_t *spec,
                                    gm2vrt_drm_image_t **out_image);
    uint64_t (*ext_drm_image_vk_image)(const gm2vrt_drm_image_t *image);
    void (*ext_drm_image_destroy)(gm2vrt_drm_image_t *image);
    int32_t (*ext_import_timeline_semaphore)(const gm2vrt_device_t *device, int32_t fd,
                                             uint64_t initial_value,
                                             gm2vrt_ext_semaphore_t **out_sem);
    int32_t (*ext_semaphore_counter_value)(const gm2vrt_ext_semaphore_t *sem,
                                           uint64_t *out_value);
    int32_t (*ext_semaphore_signal_host)(const gm2vrt_ext_semaphore_t *sem, uint64_t value);
    int32_t (*ext_semaphore_wait_host)(const gm2vrt_ext_semaphore_t *sem, uint64_t value,
                                       uint64_t timeout_ns, uint8_t *out_reached);
    int32_t (*ext_semaphore_publish_write)(const gm2vrt_ext_semaphore_t *sem, uint64_t value);
    void (*ext_semaphore_destroy)(gm2vrt_ext_semaphore_t *sem);
} gm2vrt_api_t;

/* Live runtime handle owned by GarnetMetal's RDNA4R facade. */
typedef struct gm2vrt_runtime_handle {
    gm2vrt_api_t            api;
    gm2vrt_instance_t      *instance;
    gm2vrt_device_t        *device;
    gm2vrt_mtl4_compiler_t *mtl4_compiler;
    gm2vrt_mtl4_queue_t    *mtl4_queue;
    gm2vrt_device_caps_t    caps;
    bool                    active;
} gm2vrt_runtime_handle_t;

#define GM2VRT_LOAD_SYM(h, dst, sym, err, err_cap)                             \
    do {                                                                        \
        *(void **)&(dst) = dlsym((h), (sym));                                   \
        if (!(dst)) {                                                           \
            if ((err) && (err_cap)) {                                           \
                snprintf((err), (err_cap), "libgarnet_m2vrt missing %s", (sym));\
            }                                                                   \
            dlclose((h));                                                       \
            memset(api, 0, sizeof(*api));                                       \
            return -1;                                                          \
        }                                                                       \
    } while (0)

static inline void gm2vrt_api_unload(gm2vrt_api_t *api) {
    if (!api) return;
    if (api->dl && !api->is_static) {
        dlclose(api->dl);
    }
    memset(api, 0, sizeof(*api));
}

static inline int gm2vrt_api_load(gm2vrt_api_t *api, const char *path,
                                  char *err, size_t err_cap) {
    if (!api || !path || !path[0]) {
        if (err && err_cap) snprintf(err, err_cap, "invalid gm2vrt_api_load argument");
        return -1;
    }
    memset(api, 0, sizeof(*api));
    void *h = dlopen(path, RTLD_LOCAL | RTLD_NOW);
    if (!h) {
        if (err && err_cap) snprintf(err, err_cap, "dlopen(%s) failed: %s", path, dlerror());
        return -1;
    }
    api->dl = h;

    GM2VRT_LOAD_SYM(h, api->abi_version, "gm2vrt_abi_version", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->last_error, "gm2vrt_last_error", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->clear_last_error, "gm2vrt_clear_last_error", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->bytes_free, "gm2vrt_bytes_free", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->instance_create, "gm2vrt_instance_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->instance_destroy, "gm2vrt_instance_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->device_create, "gm2vrt_device_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->device_query_caps, "gm2vrt_device_query_caps", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->device_quiesce, "gm2vrt_device_quiesce", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->device_destroy, "gm2vrt_device_destroy", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->block_take, "gm2vrt_block_take", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->block_release, "gm2vrt_block_release", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->buffer_create, "gm2vrt_buffer_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->buffer_gpu_address, "gm2vrt_buffer_gpu_address", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->buffer_length, "gm2vrt_buffer_length", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->buffer_contents, "gm2vrt_buffer_contents", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->buffer_did_modify_range, "gm2vrt_buffer_did_modify_range", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->buffer_destroy, "gm2vrt_buffer_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->event_create, "gm2vrt_event_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->event_destroy, "gm2vrt_event_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->shared_event_create, "gm2vrt_shared_event_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->shared_event_signaled_value, "gm2vrt_shared_event_signaled_value", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->shared_event_set_signaled_value, "gm2vrt_shared_event_set_signaled_value", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->shared_event_wait, "gm2vrt_shared_event_wait", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->shared_event_destroy, "gm2vrt_shared_event_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->fence_create, "gm2vrt_fence_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->fence_destroy, "gm2vrt_fence_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->queue_create, "gm2vrt_queue_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->queue_destroy, "gm2vrt_queue_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_create, "gm2vrt_cb_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_commit, "gm2vrt_cb_commit", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_wait_until_scheduled, "gm2vrt_cb_wait_until_scheduled", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_wait_until_completed, "gm2vrt_cb_wait_until_completed", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_status, "gm2vrt_cb_status", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_encode_signal_event, "gm2vrt_cb_encode_signal_event", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_encode_wait_event, "gm2vrt_cb_encode_wait_event", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->cb_destroy, "gm2vrt_cb_destroy", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->library_parse, "gm2vrt_library_parse", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->library_function_count, "gm2vrt_library_function_count", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->library_destroy, "gm2vrt_library_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->compute_plan_threads, "gm2vrt_compute_plan_threads", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->rt_clamp_indirect_count, "gm2vrt_rt_clamp_indirect_count", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_compute_sbt_layout, "gm2vrt_rt_compute_sbt_layout", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_as_create, "gm2vrt_rt_as_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_as_gpu_address, "gm2vrt_rt_as_gpu_address", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_as_size, "gm2vrt_rt_as_size", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_as_destroy, "gm2vrt_rt_as_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_ift_create, "gm2vrt_rt_ift_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_ift_gpu_resource_id, "gm2vrt_rt_ift_gpu_resource_id", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_ift_set_opaque_triangle, "gm2vrt_rt_ift_set_opaque_triangle", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_ift_destroy, "gm2vrt_rt_ift_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_retire_bda, "gm2vrt_rt_retire_bda", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->rt_reclaim_bda, "gm2vrt_rt_reclaim_bda", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->mesh_clamp_threadgroups, "gm2vrt_mesh_clamp_threadgroups", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mesh_clamp_threads, "gm2vrt_mesh_clamp_threads", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->mtl4_lower_pass_chain, "gm2vrt_mtl4_lower_pass_chain", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_queue_create, "gm2vrt_mtl4_queue_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_queue_command_buffer, "gm2vrt_mtl4_queue_command_buffer", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_queue_destroy, "gm2vrt_mtl4_queue_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_allocator_create, "gm2vrt_mtl4_allocator_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_allocator_allocated_size, "gm2vrt_mtl4_allocator_allocated_size", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_allocator_reset, "gm2vrt_mtl4_allocator_reset", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_allocator_destroy, "gm2vrt_mtl4_allocator_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_compiler_create, "gm2vrt_mtl4_compiler_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_compiler_supports_gpl, "gm2vrt_mtl4_compiler_supports_gpl", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_compiler_destroy, "gm2vrt_mtl4_compiler_destroy", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->grba_create, "gm2vrt_grba_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->grba_insert, "gm2vrt_grba_insert", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->grba_get, "gm2vrt_grba_get", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->grba_merge, "gm2vrt_grba_merge", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->grba_encode, "gm2vrt_grba_encode", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->grba_decode, "gm2vrt_grba_decode", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->grba_entry_count, "gm2vrt_grba_entry_count", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->grba_destroy, "gm2vrt_grba_destroy", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->mtl4_serializer_create, "gm2vrt_mtl4_serializer_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_serializer_record, "gm2vrt_mtl4_serializer_record", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_serializer_encode, "gm2vrt_mtl4_serializer_encode", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_serializer_entry_count, "gm2vrt_mtl4_serializer_entry_count", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->mtl4_serializer_destroy, "gm2vrt_mtl4_serializer_destroy", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->tensor_validate_layout, "gm2vrt_tensor_validate_layout", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->tensor_plan_copy, "gm2vrt_tensor_plan_copy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->tensor_create, "gm2vrt_tensor_create", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->tensor_gpu_address, "gm2vrt_tensor_gpu_address", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->tensor_byte_size, "gm2vrt_tensor_byte_size", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->tensor_destroy, "gm2vrt_tensor_destroy", err, err_cap);

    GM2VRT_LOAD_SYM(h, api->ext_import_drm_image, "gm2vrt_ext_import_drm_image", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_drm_image_vk_image, "gm2vrt_ext_drm_image_vk_image", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_drm_image_destroy, "gm2vrt_ext_drm_image_destroy", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_import_timeline_semaphore, "gm2vrt_ext_import_timeline_semaphore", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_semaphore_counter_value, "gm2vrt_ext_semaphore_counter_value", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_semaphore_signal_host, "gm2vrt_ext_semaphore_signal_host", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_semaphore_wait_host, "gm2vrt_ext_semaphore_wait_host", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_semaphore_publish_write, "gm2vrt_ext_semaphore_publish_write", err, err_cap);
    GM2VRT_LOAD_SYM(h, api->ext_semaphore_destroy, "gm2vrt_ext_semaphore_destroy", err, err_cap);

    uint32_t ver = api->abi_version();
    if (ver != GM2VRT_ABI_VERSION) {
        if (err && err_cap) {
            snprintf(err, err_cap, "libgarnet_m2vrt ABI mismatch: expected %u got %u",
                     GM2VRT_ABI_VERSION, ver);
        }
        gm2vrt_api_unload(api);
        return -1;
    }

    api->loaded = true;
    api->is_static = false;
    return 0;
}

#ifdef GM2VRT_STATIC_LINK
static inline int gm2vrt_api_bind_static(gm2vrt_api_t *api) {
    if (!api) return -1;
    memset(api, 0, sizeof(*api));
    api->abi_version = gm2vrt_abi_version;
    api->last_error = gm2vrt_last_error;
    api->clear_last_error = gm2vrt_clear_last_error;
    api->bytes_free = gm2vrt_bytes_free;
    api->instance_create = gm2vrt_instance_create;
    api->instance_destroy = gm2vrt_instance_destroy;
    api->device_create = gm2vrt_device_create;
    api->device_query_caps = gm2vrt_device_query_caps;
    api->device_quiesce = gm2vrt_device_quiesce;
    api->device_destroy = gm2vrt_device_destroy;
    api->block_take = gm2vrt_block_take;
    api->block_release = gm2vrt_block_release;
    api->buffer_create = gm2vrt_buffer_create;
    api->buffer_gpu_address = gm2vrt_buffer_gpu_address;
    api->buffer_length = gm2vrt_buffer_length;
    api->buffer_contents = gm2vrt_buffer_contents;
    api->buffer_did_modify_range = gm2vrt_buffer_did_modify_range;
    api->buffer_destroy = gm2vrt_buffer_destroy;
    api->event_create = gm2vrt_event_create;
    api->event_destroy = gm2vrt_event_destroy;
    api->shared_event_create = gm2vrt_shared_event_create;
    api->shared_event_signaled_value = gm2vrt_shared_event_signaled_value;
    api->shared_event_set_signaled_value = gm2vrt_shared_event_set_signaled_value;
    api->shared_event_wait = gm2vrt_shared_event_wait;
    api->shared_event_destroy = gm2vrt_shared_event_destroy;
    api->fence_create = gm2vrt_fence_create;
    api->fence_destroy = gm2vrt_fence_destroy;
    api->queue_create = gm2vrt_queue_create;
    api->queue_destroy = gm2vrt_queue_destroy;
    api->cb_create = gm2vrt_cb_create;
    api->cb_commit = gm2vrt_cb_commit;
    api->cb_wait_until_scheduled = gm2vrt_cb_wait_until_scheduled;
    api->cb_wait_until_completed = gm2vrt_cb_wait_until_completed;
    api->cb_status = gm2vrt_cb_status;
    api->cb_encode_signal_event = gm2vrt_cb_encode_signal_event;
    api->cb_encode_wait_event = gm2vrt_cb_encode_wait_event;
    api->cb_destroy = gm2vrt_cb_destroy;
    api->library_parse = gm2vrt_library_parse;
    api->library_function_count = gm2vrt_library_function_count;
    api->library_destroy = gm2vrt_library_destroy;
    api->compute_plan_threads = gm2vrt_compute_plan_threads;
    api->rt_clamp_indirect_count = gm2vrt_rt_clamp_indirect_count;
    api->rt_compute_sbt_layout = gm2vrt_rt_compute_sbt_layout;
    api->rt_as_create = gm2vrt_rt_as_create;
    api->rt_as_gpu_address = gm2vrt_rt_as_gpu_address;
    api->rt_as_size = gm2vrt_rt_as_size;
    api->rt_as_destroy = gm2vrt_rt_as_destroy;
    api->rt_ift_create = gm2vrt_rt_ift_create;
    api->rt_ift_gpu_resource_id = gm2vrt_rt_ift_gpu_resource_id;
    api->rt_ift_set_opaque_triangle = gm2vrt_rt_ift_set_opaque_triangle;
    api->rt_ift_destroy = gm2vrt_rt_ift_destroy;
    api->rt_retire_bda = gm2vrt_rt_retire_bda;
    api->rt_reclaim_bda = gm2vrt_rt_reclaim_bda;
    api->mesh_clamp_threadgroups = gm2vrt_mesh_clamp_threadgroups;
    api->mesh_clamp_threads = gm2vrt_mesh_clamp_threads;
    api->mtl4_lower_pass_chain = gm2vrt_mtl4_lower_pass_chain;
    api->mtl4_queue_create = gm2vrt_mtl4_queue_create;
    api->mtl4_queue_command_buffer = gm2vrt_mtl4_queue_command_buffer;
    api->mtl4_queue_destroy = gm2vrt_mtl4_queue_destroy;
    api->mtl4_allocator_create = gm2vrt_mtl4_allocator_create;
    api->mtl4_allocator_allocated_size = gm2vrt_mtl4_allocator_allocated_size;
    api->mtl4_allocator_reset = gm2vrt_mtl4_allocator_reset;
    api->mtl4_allocator_destroy = gm2vrt_mtl4_allocator_destroy;
    api->mtl4_compiler_create = gm2vrt_mtl4_compiler_create;
    api->mtl4_compiler_supports_gpl = gm2vrt_mtl4_compiler_supports_gpl;
    api->mtl4_compiler_destroy = gm2vrt_mtl4_compiler_destroy;
    api->grba_create = gm2vrt_grba_create;
    api->grba_insert = gm2vrt_grba_insert;
    api->grba_get = gm2vrt_grba_get;
    api->grba_merge = gm2vrt_grba_merge;
    api->grba_encode = gm2vrt_grba_encode;
    api->grba_decode = gm2vrt_grba_decode;
    api->grba_entry_count = gm2vrt_grba_entry_count;
    api->grba_destroy = gm2vrt_grba_destroy;
    api->mtl4_serializer_create = gm2vrt_mtl4_serializer_create;
    api->mtl4_serializer_record = gm2vrt_mtl4_serializer_record;
    api->mtl4_serializer_encode = gm2vrt_mtl4_serializer_encode;
    api->mtl4_serializer_entry_count = gm2vrt_mtl4_serializer_entry_count;
    api->mtl4_serializer_destroy = gm2vrt_mtl4_serializer_destroy;
    api->tensor_validate_layout = gm2vrt_tensor_validate_layout;
    api->tensor_plan_copy = gm2vrt_tensor_plan_copy;
    api->tensor_create = gm2vrt_tensor_create;
    api->tensor_gpu_address = gm2vrt_tensor_gpu_address;
    api->tensor_byte_size = gm2vrt_tensor_byte_size;
    api->tensor_destroy = gm2vrt_tensor_destroy;
    api->ext_import_drm_image = gm2vrt_ext_import_drm_image;
    api->ext_drm_image_vk_image = gm2vrt_ext_drm_image_vk_image;
    api->ext_drm_image_destroy = gm2vrt_ext_drm_image_destroy;
    api->ext_import_timeline_semaphore = gm2vrt_ext_import_timeline_semaphore;
    api->ext_semaphore_counter_value = gm2vrt_ext_semaphore_counter_value;
    api->ext_semaphore_signal_host = gm2vrt_ext_semaphore_signal_host;
    api->ext_semaphore_wait_host = gm2vrt_ext_semaphore_wait_host;
    api->ext_semaphore_publish_write = gm2vrt_ext_semaphore_publish_write;
    api->ext_semaphore_destroy = gm2vrt_ext_semaphore_destroy;
    api->loaded = (api->abi_version() == GM2VRT_ABI_VERSION);
    api->is_static = true;
    return api->loaded ? 0 : -1;
}
#endif

static inline void gm2vrt_format_last_error(const gm2vrt_api_t *api, char *buf, size_t cap) {
    if (!buf || cap == 0u) return;
    if (!api || !api->loaded || !api->last_error) {
        snprintf(buf, cap, "gm2vrt runtime not loaded");
        return;
    }
    gm2vrt_error_info_t info;
    memset(&info, 0, sizeof(info));
    api->last_error(&info);
    if (info.message[0]) {
        snprintf(buf, cap, "%s (status=%d basis=%u vk=%d)",
                 info.message, info.status, info.basis, info.vk_result);
    } else {
        snprintf(buf, cap, "gm2vrt error status=%d basis=%u vk=%d",
                 info.status, info.basis, info.vk_result);
    }
}

static inline void gm2vrt_runtime_close(gm2vrt_runtime_handle_t *rt) {
    if (!rt) return;
    if (rt->api.loaded) {
        if (rt->mtl4_queue && rt->api.mtl4_queue_destroy) {
            rt->api.mtl4_queue_destroy(rt->mtl4_queue);
        }
        if (rt->mtl4_compiler && rt->api.mtl4_compiler_destroy) {
            rt->api.mtl4_compiler_destroy(rt->mtl4_compiler);
        }
        if (rt->device) {
            if (rt->api.device_quiesce) (void)rt->api.device_quiesce(rt->device, 2000u);
            if (rt->api.device_destroy) rt->api.device_destroy(rt->device);
        }
        if (rt->instance && rt->api.instance_destroy) {
            rt->api.instance_destroy(rt->instance);
        }
        gm2vrt_api_unload(&rt->api);
    }
    memset(rt, 0, sizeof(*rt));
}

static inline int gm2vrt_runtime_open_device(gm2vrt_runtime_handle_t *rt,
                                             const char *lib_path,
                                             const char *cache_dir,
                                             char *err, size_t err_cap) {
    if (!rt || !lib_path || !lib_path[0]) return -1;
    memset(rt, 0, sizeof(*rt));
    if (gm2vrt_api_load(&rt->api, lib_path, err, err_cap) != 0) {
        return -1;
    }
    if (rt->api.instance_create(NULL, 0u, &rt->instance) != GM2VRT_OK || !rt->instance) {
        gm2vrt_format_last_error(&rt->api, err, err_cap);
        gm2vrt_runtime_close(rt);
        return -1;
    }
    gm2vrt_device_options_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.pipeline_cache_dir = cache_dir;
    if (rt->api.device_create(rt->instance, &opts, &rt->device) != GM2VRT_OK || !rt->device) {
        gm2vrt_format_last_error(&rt->api, err, err_cap);
        gm2vrt_runtime_close(rt);
        return -1;
    }
    rt->caps.struct_size = (uint32_t)sizeof(rt->caps);
    if (rt->api.device_query_caps(rt->device, &rt->caps) != GM2VRT_OK) {
        gm2vrt_format_last_error(&rt->api, err, err_cap);
        gm2vrt_runtime_close(rt);
        return -1;
    }
    (void)rt->api.mtl4_compiler_create(rt->device, "GarnetMetal4Compiler", &rt->mtl4_compiler);
    (void)rt->api.mtl4_queue_create(rt->device, 64u, &rt->mtl4_queue);
    rt->active = true;
    return 0;
}

/* Pure-C fallback for partial-TG / grid-tile compute dispatch planning when libgarnet_m2vrt
 * is unloaded (mirrors metal2vulkan::pipeline::grid_tile so zero 8-region decomposition exists). */
static inline int gm2vrt_plan_compute_threads(const gm2vrt_api_t *api,
                                              const uint32_t threads_per_grid[3],
                                              const uint32_t threads_per_group[3],
                                              uint8_t observes_partition,
                                              gm2vrt_compute_dispatch_plan_t *out_plan) {
    if (!threads_per_grid || !threads_per_group || !out_plan) return GM2VRT_ERR_INVALID_ARG;
    if (api && api->loaded && api->compute_plan_threads) {
        return api->compute_plan_threads(threads_per_grid, threads_per_group,
                                         observes_partition, out_plan);
    }
    if (threads_per_group[0] == 0u || threads_per_group[1] == 0u || threads_per_group[2] == 0u) {
        return GM2VRT_ERR_INVALID_ARG;
    }
    memset(out_plan, 0, sizeof(*out_plan));
    if (threads_per_grid[0] == 0u || threads_per_grid[1] == 0u || threads_per_grid[2] == 0u) {
        return GM2VRT_OK;
    }
    const uint8_t is_ragged =
        ((threads_per_grid[0] % threads_per_group[0]) != 0u ||
         (threads_per_grid[1] % threads_per_group[1]) != 0u ||
         (threads_per_grid[2] % threads_per_group[2]) != 0u) ? 1u : 0u;
    uint32_t tile[3] = { 256u, 1u, 1u };
    if (threads_per_grid[1] > 1u && threads_per_grid[2] > 1u) {
        tile[0] = 8u; tile[1] = 8u; tile[2] = 4u;
    } else if (threads_per_grid[1] > 1u) {
        tile[0] = 16u; tile[1] = 16u; tile[2] = 1u;
    } else if (threads_per_grid[2] > 1u) {
        tile[0] = 16u; tile[1] = 1u; tile[2] = 16u;
    }
    const uint8_t uses_grid_tile = (observes_partition == 0u) ? 1u : 0u;
    const uint32_t *step = uses_grid_tile ? tile : threads_per_group;
    out_plan->workgroup_size[0] = uses_grid_tile ? 256u : threads_per_group[0];
    out_plan->workgroup_size[1] = uses_grid_tile ? 1u : threads_per_group[1];
    out_plan->workgroup_size[2] = uses_grid_tile ? 1u : threads_per_group[2];
    out_plan->grid_tile[0] = tile[0];
    out_plan->grid_tile[1] = tile[1];
    out_plan->grid_tile[2] = tile[2];
    out_plan->group_count[0] = 1u + (threads_per_grid[0] - 1u) / (step[0] ? step[0] : 1u);
    out_plan->group_count[1] = 1u + (threads_per_grid[1] - 1u) / (step[1] ? step[1] : 1u);
    out_plan->group_count[2] = 1u + (threads_per_grid[2] - 1u) / (step[2] ? step[2] : 1u);
    out_plan->is_ragged = is_ragged;
    out_plan->uses_grid_tile = uses_grid_tile;
    return GM2VRT_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_M2VRT_LOADER_H */
