/*
 * garnet_argument_limit_snapshot_impl.h - Clean-room pure-C implementation of
 * the immutable pre-open RADV argument-limit snapshot contract declared in
 * garnet_argument_limit_snapshot.h.
 */
#ifndef GARNET_ARGUMENT_LIMIT_SNAPSHOT_IMPL_H
#define GARNET_ARGUMENT_LIMIT_SNAPSHOT_IMPL_H

#include "garnet_argument_limit_snapshot.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int gm_als_record_stat(rdna4_argument_limit_snapshot *s, const char *path) {
    if (!path || !path[0]) return 0;
    snprintf(s->source_path, sizeof(s->source_path), "%s", path);
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    s->source_stat_valid = 1u;
    s->source_device = (uint64_t)st.st_dev;
    s->source_inode = (uint64_t)st.st_ino;
    s->source_size = (uint64_t)st.st_size;
#if defined(__APPLE__)
    s->source_mtime_seconds = (uint64_t)st.st_mtimespec.tv_sec;
    s->source_mtime_nanoseconds = (uint64_t)st.st_mtimespec.tv_nsec;
#else
    s->source_mtime_seconds = (uint64_t)st.st_mtim.tv_sec;
    s->source_mtime_nanoseconds = (uint64_t)st.st_mtim.tv_nsec;
#endif
    return 1;
}

static uint32_t gm_als_min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static int gm_als_build_id_valid(const char id[64]) {
    if (!id || id[0] == '\0') return 0;
    size_t len = strnlen(id, 64u);
    if (len == 64u) return 0; /* Missing NUL terminator */
    if (strncmp(id, "rdal-v1 ", 8u) == 0 && len <= 8u) return 0;
    return 1;
}

static uint64_t gm_als_descriptor_capacity(const rdna4_radv_darwin_argument_limits_v1 *r) {
    uint32_t cap = r->max_descriptor_set_size;
    cap = gm_als_min_u32(cap, r->max_per_set_descriptors);
    cap = gm_als_min_u32(cap, r->max_per_stage_descriptor_update_after_bind_samplers);
    cap = gm_als_min_u32(cap, r->max_descriptor_set_update_after_bind_samplers);
    return (uint64_t)cap;
}

rdna4_argument_limit_policy rdna4_argument_limit_default_policy(void) {
    return (rdna4_argument_limit_policy){
        .comparison_samplers = 1u,
        .reserve_sampler_objects = RDNA4_ARGUMENT_LIMIT_DEFAULT_DUMMY_OBJECTS,
        .objects_per_configuration = RDNA4_ARGUMENT_LIMIT_DEFAULT_OBJECTS_PER_CONFIG,
    };
}

static rdna4_argument_limit_result gm_als_freeze_fail(rdna4_argument_limit_snapshot *s,
                                                      rdna4_argument_limit_result res) {
    s->struct_size = sizeof(*s);
    s->state = RDNA4_ARGUMENT_LIMIT_STATE_UNAVAILABLE;
    s->init_result = res;
    s->initialized = 1u;
    s->public_sampler_limit_available = 0u;
    return res;
}

rdna4_argument_limit_result rdna4_argument_limit_snapshot_init_from_export(
    rdna4_argument_limit_snapshot *snapshot,
    rdna4_argument_limit_export_fn export_fn,
    const rdna4_radv_darwin_host_facts_v1 *facts,
    const rdna4_argument_limit_policy *policy) {
    if (!snapshot) return RDNA4_ARGUMENT_LIMIT_RESULT_INVALID_ARGUMENT;
    if (snapshot->initialized) return RDNA4_ARGUMENT_LIMIT_RESULT_ALREADY_FIXED;

    rdna4_argument_limit_policy pol = policy ? *policy : rdna4_argument_limit_default_policy();
    if ((pol.comparison_samplers != 0u && pol.comparison_samplers != 1u) ||
        pol.objects_per_configuration == 0u ||
        pol.objects_per_configuration > RDNA4_ARGUMENT_LIMIT_DEFAULT_OBJECTS_PER_CONFIG) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_POLICY_INVALID);
    }
    if (!export_fn) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_MISSING);
    }

    snapshot->struct_size = sizeof(*snapshot);
    snapshot->policy = pol;
    snapshot->export_present = 1u;
    if (facts) {
        snapshot->facts_present = 1u;
        snapshot->input_facts = *facts;
    }

    rdna4_radv_darwin_argument_limits_v1 raw;
    memset(&raw, 0, sizeof(raw));
    int rc = export_fn(facts, &raw);
    snapshot->export_result = rc;
    snapshot->raw = raw;
    snapshot->result_struct_size = raw.struct_size;
    snapshot->result_abi_version = raw.abi_version;
    snapshot->result_flags = raw.flags;
    snapshot->result_valid_flags = raw.valid_flags;
    if (rc != 0) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_CALL_FAILED);
    }
    if (raw.abi_version != RDNA4_ARGUMENT_LIMIT_SOURCE_ABI) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_ABI_MISMATCH);
    }
    const uint32_t req_flags = RDNA4_RADV_DARWIN_LIMITS_READ_ONLY |
                               RDNA4_RADV_DARWIN_LIMITS_NO_VULKAN_OBJECT |
                               RDNA4_RADV_DARWIN_LIMITS_NO_PIPELINE_UUID;
    if (raw.struct_size != sizeof(raw) ||
        (raw.flags & req_flags) != req_flags ||
        (raw.valid_flags & RDNA4_RADV_DARWIN_LIMITS_VALID_STABLE_CORE) == 0u ||
        !gm_als_build_id_valid(raw.build_identity)) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_MALFORMED);
    }
    int has_vram_fact = (facts && (facts->valid_flags & RDNA4_RADV_DARWIN_FACT_VRAM_BYTES) != 0u);
    int has_valid_mem = (raw.valid_flags & RDNA4_RADV_DARWIN_LIMITS_VALID_MEMORY) != 0u;
    if (has_vram_fact != has_valid_mem) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_MALFORMED);
    }
    if (has_valid_mem && (raw.max_memory_allocation_size == 0ull || raw.max_buffer_size == 0ull)) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_MALFORMED);
    }

    uint64_t desc_cap = gm_als_descriptor_capacity(&raw);
    rdna4_argument_public_sampler_plan plan;
    if (rdna4_argument_public_sampler_limit((int)pol.comparison_samplers, desc_cap,
                                            raw.max_sampler_allocations,
                                            pol.reserve_sampler_objects,
                                            pol.objects_per_configuration, &plan) !=
        RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_CAPACITY_UNAVAILABLE);
    }

    snapshot->source_abi_version = raw.abi_version;
    memcpy(snapshot->build_identity, raw.build_identity, sizeof(snapshot->build_identity));
    snapshot->descriptor_capacity = desc_cap;
    snapshot->sampler_plan = plan;
    snapshot->public_sampler_limit = plan.public_limit;
    snapshot->public_sampler_limit_available = 1u;
    snapshot->state = RDNA4_ARGUMENT_LIMIT_STATE_READY;
    snapshot->init_result = RDNA4_ARGUMENT_LIMIT_RESULT_OK;
    snapshot->initialized = 1u;
    return RDNA4_ARGUMENT_LIMIT_RESULT_OK;
}

rdna4_argument_limit_result rdna4_argument_limit_snapshot_init_from_loader(
    rdna4_argument_limit_snapshot *snapshot,
    const rdna4_argument_limit_loader *loader, const char *path,
    const rdna4_radv_darwin_host_facts_v1 *facts,
    const rdna4_argument_limit_policy *policy) {
    if (!snapshot) return RDNA4_ARGUMENT_LIMIT_RESULT_INVALID_ARGUMENT;
    if (snapshot->initialized) return RDNA4_ARGUMENT_LIMIT_RESULT_ALREADY_FIXED;
    if (!loader || !loader->open_library || !loader->resolve_symbol || !path || !path[0]) {
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_INVALID_ARGUMENT);
    }
    gm_als_record_stat(snapshot, path);
    void *h = loader->open_library(loader->context, path);
    if (!h) return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_LIBRARY_OPEN_FAILED);
    void *sym = loader->resolve_symbol(loader->context, h, RDNA4_ARGUMENT_LIMIT_EXPORT_NAME);
    if (!sym) {
        if (loader->close_library) loader->close_library(loader->context, h);
        return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_MISSING);
    }
    rdna4_argument_limit_export_fn fn = NULL;
    memcpy(&fn, &sym, sizeof(fn));
    rdna4_argument_limit_result r =
        rdna4_argument_limit_snapshot_init_from_export(snapshot, fn, facts, policy);
    if (loader->close_library) loader->close_library(loader->context, h);
    return r;
}

static void *gm_dl_open(void *ctx, const char *path) {
    (void)ctx;
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}
static void gm_dl_close(void *ctx, void *h) {
    (void)ctx;
    if (h) dlclose(h);
}
static void *gm_dl_sym(void *ctx, void *h, const char *name) {
    (void)ctx;
    return dlsym(h, name);
}

rdna4_argument_limit_result rdna4_argument_limit_snapshot_init_from_path(
    rdna4_argument_limit_snapshot *snapshot, const char *path,
    const rdna4_radv_darwin_host_facts_v1 *facts,
    const rdna4_argument_limit_policy *policy) {
    rdna4_argument_limit_loader ldr = {
        .open_library = gm_dl_open,
        .close_library = gm_dl_close,
        .resolve_symbol = gm_dl_sym,
    };
    return rdna4_argument_limit_snapshot_init_from_loader(snapshot, &ldr, path, facts, policy);
}

rdna4_argument_limit_result rdna4_argument_limit_snapshot_init_from_handle(
    rdna4_argument_limit_snapshot *snapshot, void *handle, const char *path,
    const rdna4_radv_darwin_host_facts_v1 *facts,
    const rdna4_argument_limit_policy *policy) {
    if (!snapshot) return RDNA4_ARGUMENT_LIMIT_RESULT_INVALID_ARGUMENT;
    if (snapshot->initialized) return RDNA4_ARGUMENT_LIMIT_RESULT_ALREADY_FIXED;
    if (!handle) return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_LIBRARY_OPEN_FAILED);
    gm_als_record_stat(snapshot, path);
    void *sym = dlsym(handle, RDNA4_ARGUMENT_LIMIT_EXPORT_NAME);
    if (!sym) return gm_als_freeze_fail(snapshot, RDNA4_ARGUMENT_LIMIT_RESULT_EXPORT_MISSING);
    rdna4_argument_limit_export_fn fn = NULL;
    memcpy(&fn, &sym, sizeof(fn));
    return rdna4_argument_limit_snapshot_init_from_export(snapshot, fn, facts, policy);
}

rdna4_argument_limit_result rdna4_argument_limit_snapshot_public_limit(
    const rdna4_argument_limit_snapshot *snapshot, uint32_t *out_limit) {
    if (!snapshot || !out_limit) return RDNA4_ARGUMENT_LIMIT_RESULT_INVALID_ARGUMENT;
    if (snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY || !snapshot->public_sampler_limit_available)
        return RDNA4_ARGUMENT_LIMIT_RESULT_CAPACITY_UNAVAILABLE;
    *out_limit = snapshot->public_sampler_limit;
    return RDNA4_ARGUMENT_LIMIT_RESULT_OK;
}

rdna4_argument_public_sampler_status rdna4_argument_limit_snapshot_admit(
    const rdna4_argument_limit_snapshot *snapshot,
    uint32_t live_unique_configurations, int new_unique_configuration,
    uint64_t live_sampler_objects, uint64_t requested_objects, int *admitted) {
    if (!snapshot || snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY) {
        if (admitted) *admitted = 0;
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_LIMIT_UNAVAILABLE;
    }
    return rdna4_argument_public_sampler_admit(snapshot->public_sampler_limit,
                                               live_unique_configurations,
                                               new_unique_configuration,
                                               live_sampler_objects,
                                               requested_objects,
                                               snapshot->raw.max_sampler_allocations,
                                               admitted);
}

rdna4_argument_public_sampler_status rdna4_argument_limit_snapshot_budget_committed(
    const rdna4_argument_sampler_budget *budget,
    uint64_t live_actual_objects, uint64_t *committed) {
    if (!budget || !committed || budget->reserved_actual_objects > budget->reserved_objects)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    uint64_t unused = budget->reserved_objects - budget->reserved_actual_objects;
    if (live_actual_objects > UINT64_MAX - unused)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_OVERFLOW;
    *committed = live_actual_objects + unused;
    return RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK;
}

rdna4_argument_public_sampler_status rdna4_argument_limit_snapshot_budget_reserve_configuration(
    const rdna4_argument_limit_snapshot *snapshot,
    rdna4_argument_sampler_budget *budget,
    uint32_t live_unique_configurations, uint32_t existing_actual_handles,
    uint64_t live_actual_objects, int *admitted) {
    if (admitted) *admitted = 0;
    if (!snapshot || !budget || !admitted || snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    uint32_t k = snapshot->policy.objects_per_configuration;
    if (existing_actual_handles > k) return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    uint64_t committed = 0;
    rdna4_argument_public_sampler_status st =
        rdna4_argument_limit_snapshot_budget_committed(budget, live_actual_objects, &committed);
    if (st != RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK) return st;
    uint64_t need = (uint64_t)(k - existing_actual_handles);
    st = rdna4_argument_limit_snapshot_admit(snapshot, live_unique_configurations, 1,
                                             committed, need, admitted);
    if (st != RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK || !*admitted) return st;
    budget->reserved_objects += k;
    budget->reserved_actual_objects += existing_actual_handles;
    return RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK;
}

rdna4_argument_public_sampler_status rdna4_argument_limit_snapshot_budget_charge_reserved(
    const rdna4_argument_limit_snapshot *snapshot,
    rdna4_argument_sampler_budget *budget, int *charged) {
    if (charged) *charged = 0;
    if (!snapshot || !budget || !charged || snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    if (budget->reserved_actual_objects >= budget->reserved_objects)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_OBJECT_LIMIT;
    budget->reserved_actual_objects++;
    *charged = 1;
    return RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK;
}

rdna4_argument_public_sampler_status rdna4_argument_limit_snapshot_budget_release_reserved(
    const rdna4_argument_limit_snapshot *snapshot,
    rdna4_argument_sampler_budget *budget, int *released) {
    if (released) *released = 0;
    if (!snapshot || !budget || !released || snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    if (budget->reserved_actual_objects == 0u) return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    budget->reserved_actual_objects--;
    *released = 1;
    return RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK;
}

rdna4_argument_public_sampler_status rdna4_argument_limit_snapshot_budget_release_configuration(
    const rdna4_argument_limit_snapshot *snapshot,
    rdna4_argument_sampler_budget *budget, uint32_t actual_handles, int *released) {
    if (released) *released = 0;
    if (!snapshot || !budget || !released || snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    uint32_t k = snapshot->policy.objects_per_configuration;
    if (actual_handles > k || budget->reserved_objects < k ||
        budget->reserved_actual_objects < actual_handles)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    budget->reserved_objects -= k;
    budget->reserved_actual_objects -= actual_handles;
    *released = 1;
    return RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK;
}

rdna4_argument_public_sampler_status rdna4_argument_limit_snapshot_budget_can_charge_direct(
    const rdna4_argument_limit_snapshot *snapshot,
    const rdna4_argument_sampler_budget *budget,
    uint64_t live_actual_objects, uint64_t requested_objects, int *admitted) {
    if (admitted) *admitted = 0;
    if (!snapshot || !budget || !admitted || snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY)
        return RDNA4_ARGUMENT_PUBLIC_SAMPLER_INVALID;
    uint64_t committed = 0;
    rdna4_argument_public_sampler_status st =
        rdna4_argument_limit_snapshot_budget_committed(budget, live_actual_objects, &committed);
    if (st != RDNA4_ARGUMENT_PUBLIC_SAMPLER_OK) return st;
    return rdna4_argument_limit_snapshot_admit(snapshot, 0u, 0, committed, requested_objects, admitted);
}

rdna4_argument_limit_result rdna4_argument_limit_snapshot_crosscheck(
    const rdna4_argument_limit_snapshot *snapshot,
    const rdna4_argument_limit_open_observation *o) {
    if (!snapshot || !o || o->struct_size != sizeof(*o))
        return RDNA4_ARGUMENT_LIMIT_RESULT_INVALID_ARGUMENT;
    if (snapshot->state != RDNA4_ARGUMENT_LIMIT_STATE_READY ||
        (o->observed_flags & RDNA4_ARGUMENT_LIMIT_OBSERVED_CORE_MASK) !=
            RDNA4_ARGUMENT_LIMIT_OBSERVED_CORE_MASK)
        return RDNA4_ARGUMENT_LIMIT_RESULT_CROSSCHECK_UNAVAILABLE;

    const rdna4_radv_darwin_argument_limits_v1 *r = &snapshot->raw;
    if (o->api_version != r->api_version ||
        o->driver_version != r->driver_version ||
        o->driver_id != r->driver_id)
        return RDNA4_ARGUMENT_LIMIT_RESULT_CROSSCHECK_IDENTITY_MISMATCH;

#define GM_CMP_LIM(F) if (o->F != r->F) return RDNA4_ARGUMENT_LIMIT_RESULT_CROSSCHECK_LIMIT_MISMATCH
    GM_CMP_LIM(max_descriptor_set_size);
    GM_CMP_LIM(max_sampler_allocations);
    GM_CMP_LIM(max_bound_descriptor_sets);
    GM_CMP_LIM(max_per_set_descriptors);
    GM_CMP_LIM(max_storage_buffer_range);
    GM_CMP_LIM(max_uab_descriptors_all_pools);
    GM_CMP_LIM(max_per_stage_descriptor_samplers);
    GM_CMP_LIM(max_per_stage_descriptor_uniform_buffers);
    GM_CMP_LIM(max_per_stage_descriptor_storage_buffers);
    GM_CMP_LIM(max_per_stage_descriptor_sampled_images);
    GM_CMP_LIM(max_per_stage_descriptor_storage_images);
    GM_CMP_LIM(max_per_stage_descriptor_input_attachments);
    GM_CMP_LIM(max_per_stage_resources);
    GM_CMP_LIM(max_descriptor_set_samplers);
    GM_CMP_LIM(max_descriptor_set_uniform_buffers);
    GM_CMP_LIM(max_descriptor_set_uniform_buffers_dynamic);
    GM_CMP_LIM(max_descriptor_set_storage_buffers);
    GM_CMP_LIM(max_descriptor_set_storage_buffers_dynamic);
    GM_CMP_LIM(max_descriptor_set_sampled_images);
    GM_CMP_LIM(max_descriptor_set_storage_images);
    GM_CMP_LIM(max_descriptor_set_input_attachments);
    GM_CMP_LIM(max_per_stage_descriptor_update_after_bind_samplers);
    GM_CMP_LIM(max_per_stage_descriptor_update_after_bind_uniform_buffers);
    GM_CMP_LIM(max_per_stage_descriptor_update_after_bind_storage_buffers);
    GM_CMP_LIM(max_per_stage_descriptor_update_after_bind_sampled_images);
    GM_CMP_LIM(max_per_stage_descriptor_update_after_bind_storage_images);
    GM_CMP_LIM(max_per_stage_descriptor_update_after_bind_input_attachments);
    GM_CMP_LIM(max_per_stage_update_after_bind_resources);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_samplers);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_uniform_buffers);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_uniform_buffers_dynamic);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_storage_buffers);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_storage_buffers_dynamic);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_sampled_images);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_storage_images);
    GM_CMP_LIM(max_descriptor_set_update_after_bind_input_attachments);
    GM_CMP_LIM(max_update_after_bind_descriptors_in_all_pools);
    GM_CMP_LIM(max_fragment_combined_output_resources);
    GM_CMP_LIM(max_color_attachments);
    GM_CMP_LIM(max_fragment_output_attachments);
    GM_CMP_LIM(max_fragment_dual_src_attachments);
#undef GM_CMP_LIM

    if (r->valid_flags & RDNA4_RADV_DARWIN_LIMITS_VALID_MEMORY) {
        if ((o->observed_flags & RDNA4_ARGUMENT_LIMIT_OBSERVED_MEMORY_LIMITS) == 0u ||
            o->max_memory_allocation_size != r->max_memory_allocation_size ||
            o->max_buffer_size != r->max_buffer_size)
            return RDNA4_ARGUMENT_LIMIT_RESULT_CROSSCHECK_LIMIT_MISMATCH;
    }
    return RDNA4_ARGUMENT_LIMIT_RESULT_OK;
}

rdna4_argument_limit_result rdna4_argument_limit_snapshot_source_matches_path(
    const rdna4_argument_limit_snapshot *snapshot, const char *path) {
    if (!snapshot || !path || !path[0]) return RDNA4_ARGUMENT_LIMIT_RESULT_INVALID_ARGUMENT;
    if (!snapshot->source_stat_valid) return RDNA4_ARGUMENT_LIMIT_RESULT_SOURCE_CHANGED;
    struct stat st;
    if (stat(path, &st) != 0) return RDNA4_ARGUMENT_LIMIT_RESULT_SOURCE_CHANGED;
    if ((uint64_t)st.st_dev != snapshot->source_device ||
        (uint64_t)st.st_ino != snapshot->source_inode ||
        (uint64_t)st.st_size != snapshot->source_size)
        return RDNA4_ARGUMENT_LIMIT_RESULT_SOURCE_CHANGED;
#if defined(__APPLE__)
    uint64_t sec = (uint64_t)st.st_mtimespec.tv_sec;
    uint64_t nsec = (uint64_t)st.st_mtimespec.tv_nsec;
#else
    uint64_t sec = (uint64_t)st.st_mtim.tv_sec;
    uint64_t nsec = (uint64_t)st.st_mtim.tv_nsec;
#endif
    if (sec != snapshot->source_mtime_seconds || nsec != snapshot->source_mtime_nanoseconds)
        return RDNA4_ARGUMENT_LIMIT_RESULT_SOURCE_CHANGED;
    return RDNA4_ARGUMENT_LIMIT_RESULT_OK;
}

#endif /* GARNET_ARGUMENT_LIMIT_SNAPSHOT_IMPL_H */
