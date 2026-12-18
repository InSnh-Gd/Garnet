/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * ASan+UBSan regression test for NativeComputeRunner and NativeGfxRunner
 * partial-init teardown, dangling ac_drm_device_initialize failure pointer
 * (Mesa ac_linux_drm.c:142/177), glsl_type_singleton refcount balance, and
 * repeated/double shutdown() safety.
 *
 * Compiled with -DHAVE_AMDGPU_DARWIN=1 against the REAL production
 * gm_native_compute_runner.cpp and gm_native_gfx_runner.cpp using minimal
 * deterministic DRM/Mesa fault-injection stubs.
 */
#include "runner_shutdown_stubs/stubs_core.h"

#include "native/gm_native_compute_runner.h"
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_mem.h"
#include "native/gm_native_surface.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *label) {
    if (cond) {
        ++g_pass;
        std::printf("[PASS] %s\n", label);
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", label);
    }
}

struct FaultState {
    int fail_dev_init_rc = 0;
    bool dev_init_leave_dangling = false;
    bool dev_init_return_null = false;
    bool fail_query_gpu_info = false;
    enum amd_gfx_level gfx_level = GFX12;
    int fail_ctx_create_rc = 0;
    int fail_bo_alloc_at = -1; /* 0-based index */
    int fail_bo_map_at = -1;

    int glsl_refs = 0;
    int live_devs = 0;
    int deinit_calls = 0;
    int live_ctxs = 0;
    int bo_alloc_seq = 0;
    int live_bos = 0;
    int live_vas = 0;
    int live_maps = 0;
    int live_cpu_maps = 0;
    int bad_deinit_dangling = 0;

    void reset_scenario() {
        fail_dev_init_rc = 0;
        dev_init_leave_dangling = false;
        dev_init_return_null = false;
        fail_query_gpu_info = false;
        gfx_level = GFX12;
        fail_ctx_create_rc = 0;
        fail_bo_alloc_at = -1;
        fail_bo_map_at = -1;
        bo_alloc_seq = 0;
    }

    bool all_balanced() const {
        return glsl_refs == 0 && live_devs == 0 && live_ctxs == 0 &&
               live_bos == 0 && live_vas == 0 && live_maps == 0 &&
               live_cpu_maps == 0 && bad_deinit_dangling == 0;
    }
} g_fault;

struct FakeBo {
    uint64_t size = 0;
    void *cpu = nullptr;
    uint32_t kms = 0;
};

struct FakeVa {
    uint64_t va = 0;
};

uint64_t g_next_va = 0x10000000ull;
uint32_t g_next_kms = 100u;

bool fake_mem_alloc(void *, uint64_t size, uint64_t, gm::native::MemDomain, uint64_t,
                    bool cpu_map, gm::native::NativeBo *out_bo, std::string *out_error) {
    const int idx = g_fault.bo_alloc_seq++;
    if (g_fault.fail_bo_alloc_at == idx) {
        if (out_error) *out_error = "injected pool bo alloc failure";
        return false;
    }
    auto *fb = new FakeBo{};
    fb->size = size ? size : 4096ull;
    fb->kms = g_next_kms++;
    ++g_fault.live_bos;
    ++g_fault.live_vas;
    ++g_fault.live_maps;
    if (cpu_map) {
        fb->cpu = std::calloc(1, static_cast<size_t>(fb->size));
        ++g_fault.live_cpu_maps;
    }
    *out_bo = {};
    out_bo->gpu_va = g_next_va;
    g_next_va += (fb->size + 0xFFFFull) & ~0xFFFFull;
    out_bo->size = fb->size;
    out_bo->cpu = fb->cpu;
    out_bo->kms_handle = fb->kms;
    out_bo->bo_opaque = fb;
    out_bo->va_opaque = fb;
    return true;
}

void fake_mem_free(void *, gm::native::NativeBo *bo) {
    auto *fb = static_cast<FakeBo *>(bo->bo_opaque);
    if (!fb) {
        *bo = {};
        return;
    }
    if (fb->cpu) {
        std::free(fb->cpu);
        --g_fault.live_cpu_maps;
    }
    --g_fault.live_maps;
    --g_fault.live_vas;
    --g_fault.live_bos;
    delete fb;
    *bo = {};
}

} // namespace

extern "C" {

void glsl_type_singleton_init_or_ref(void) {
    ++g_fault.glsl_refs;
}

void glsl_type_singleton_decref(void) {
    if (g_fault.glsl_refs <= 0) {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] glsl_type_singleton_decref underflow!\n");
        return;
    }
    --g_fault.glsl_refs;
}

void ralloc_free(void *ptr) {
    std::free(ptr);
}

int ac_drm_device_initialize(int, bool, uint32_t *maj, uint32_t *min,
                             struct ac_drm_device **dev) {
    if (maj) *maj = 3u;
    if (min) *min = 60u;
    if (g_fault.fail_dev_init_rc != 0) {
        if (g_fault.dev_init_leave_dangling) {
            /* Reproduce exact Mesa ac_linux_drm.c:142/177 bug: free(*dev) without *dev = NULL. */
            auto *d = static_cast<struct ac_drm_device *>(std::malloc(sizeof(struct ac_drm_device)));
            d->tag = 0xDEAD;
            d->freed_sentinel = 1;
            *dev = d;
            std::free(d);
        } else {
            *dev = nullptr;
        }
        return g_fault.fail_dev_init_rc;
    }
    if (g_fault.dev_init_return_null) {
        *dev = nullptr;
        return 0;
    }
    auto *d = new ac_drm_device{};
    d->tag = 0x474D;
    d->freed_sentinel = 0;
    *dev = d;
    ++g_fault.live_devs;
    return 0;
}

void ac_drm_device_deinitialize(struct ac_drm_device *dev) {
    if (!dev)
        return;
    ++g_fault.deinit_calls;
    /* ASan catches real use-after-free if dev was freed by ac_drm_device_initialize(). */
    if (dev->tag != 0x474D || dev->freed_sentinel != 0) {
        ++g_fault.bad_deinit_dangling;
        return;
    }
    dev->tag = 0;
    dev->freed_sentinel = 1;
    --g_fault.live_devs;
    delete dev;
}

bool ac_query_gpu_info(int, void *dev_p, struct radeon_info *info, bool, bool) {
    if (!dev_p || g_fault.fail_query_gpu_info)
        return false;
    std::memset(info, 0, sizeof(*info));
    info->gfx_level = g_fault.gfx_level;
    info->family = (g_fault.gfx_level == GFX12) ? CHIP_GFX1200 : CHIP_NAVI21;
    info->num_se = 2u;
    info->max_se = 2u;
    info->max_sa_per_se = 2u;
    info->max_good_cu_per_sa = 8u;
    info->max_good_cu_per_se = 16u;
    info->num_cu = 32u;
    info->max_render_backends = 8u;
    info->pfp_fw_version = 2680u;
    info->max_scratch_waves = 1024u;
    info->scratch_wavesize_granularity_shift = 8u;
    std::snprintf(info->marketing_name, sizeof(info->marketing_name), "Mock RX 9060 XT");
    return true;
}

void ac_nir_set_options(const struct ac_compiler_info *, bool,
                        struct nir_shader_compiler_options *options) {
    if (options) options->dummy = 1;
}

void ac_get_scratch_tmpring_size(const struct radeon_info *, uint32_t, uint32_t, uint32_t *out) {
    if (out) *out = 0u;
}

void ac_build_attr_ring_descriptor(enum amd_gfx_level, bool, uint64_t va, uint32_t size,
                                   uint32_t, uint32_t desc[4]) {
    desc[0] = static_cast<uint32_t>(va & 0xFFFFFFFFull);
    desc[1] = static_cast<uint32_t>(va >> 32);
    desc[2] = size;
    desc[3] = 0u;
}

int ac_drm_cs_ctx_create2(struct ac_drm_device *dev, uint32_t, uint32_t *ctx_id) {
    if (!dev || g_fault.fail_ctx_create_rc != 0)
        return g_fault.fail_ctx_create_rc ? g_fault.fail_ctx_create_rc : -22;
    *ctx_id = 7u;
    ++g_fault.live_ctxs;
    return 0;
}

int ac_drm_cs_ctx_free(struct ac_drm_device *dev, uint32_t ctx_id) {
    if (dev && ctx_id == 7u && g_fault.live_ctxs > 0)
        --g_fault.live_ctxs;
    return 0;
}

int ac_drm_bo_alloc(struct ac_drm_device *, struct amdgpu_bo_alloc_request *req,
                    struct ac_drm_bo *buf_handle) {
    const int idx = g_fault.bo_alloc_seq++;
    if (g_fault.fail_bo_alloc_at == idx)
        return -12;
    auto *fb = new FakeBo{};
    fb->size = req->alloc_size;
    fb->kms = g_next_kms++;
    buf_handle->abo = fb;
    ++g_fault.live_bos;
    return 0;
}

int ac_drm_bo_free(struct ac_drm_device *, struct ac_drm_bo buf_handle) {
    auto *fb = static_cast<FakeBo *>(buf_handle.abo);
    if (!fb) return 0;
    --g_fault.live_bos;
    delete fb;
    return 0;
}

int ac_drm_bo_export(struct ac_drm_device *, struct ac_drm_bo buf_handle,
                     enum amdgpu_bo_handle_type, uint32_t *shared_handle) {
    auto *fb = static_cast<FakeBo *>(buf_handle.abo);
    *shared_handle = fb ? fb->kms : 0u;
    return fb ? 0 : -22;
}

int ac_drm_va_range_alloc(struct ac_drm_device *, enum amdgpu_gpu_va_range,
                          uint64_t size, uint64_t, uint64_t,
                          uint64_t *va_base_allocated, amdgpu_va_handle *va_range_handle, uint64_t) {
    auto *fv = new FakeVa{};
    fv->va = g_next_va;
    g_next_va += (size + 0xFFFFull) & ~0xFFFFull;
    *va_base_allocated = fv->va;
    *va_range_handle = fv;
    ++g_fault.live_vas;
    return 0;
}

int ac_drm_va_range_free(amdgpu_va_handle va_range_handle) {
    auto *fv = static_cast<FakeVa *>(va_range_handle);
    if (!fv) return 0;
    --g_fault.live_vas;
    delete fv;
    return 0;
}

int ac_drm_bo_va_op_raw(struct ac_drm_device *, uint32_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint32_t ops) {
    if (ops == AMDGPU_VA_OP_MAP) ++g_fault.live_maps;
    else if (ops == AMDGPU_VA_OP_UNMAP) --g_fault.live_maps;
    return 0;
}

int ac_drm_bo_cpu_map(struct ac_drm_device *, struct ac_drm_bo bo, void **cpu) {
    auto *fb = static_cast<FakeBo *>(bo.abo);
    if (!fb) return -22;
    fb->cpu = std::calloc(1, static_cast<size_t>(fb->size));
    *cpu = fb->cpu;
    ++g_fault.live_cpu_maps;
    return 0;
}

int ac_drm_bo_cpu_unmap(struct ac_drm_device *, struct ac_drm_bo bo) {
    auto *fb = static_cast<FakeBo *>(bo.abo);
    if (!fb || !fb->cpu) return 0;
    std::free(fb->cpu);
    fb->cpu = nullptr;
    --g_fault.live_cpu_maps;
    return 0;
}

int ac_drm_darwin_submit_pm4_timeline(struct ac_drm_device *, const struct acd_cs_plan *,
                                      const struct rdna4n_timeline_dep *, uint32_t,
                                      const struct rdna4n_timeline_dep *, uint32_t,
                                      uint64_t, struct rdna4n_cs_timeline_out *) {
    return -38;
}

int ac_drm_darwin_wait_seqno(struct ac_drm_device *, uint64_t, uint64_t, bool *) {
    return -38;
}

uint32_t ac_get_compute_resource_limits(const struct radeon_info *, uint32_t, uint32_t) {
    return 0u;
}

int ac_drm_cs_submit_raw2(struct ac_drm_device *, uint32_t, uint32_t, int,
                          struct drm_amdgpu_cs_chunk *, uint64_t *) {
    return -38;
}

int ac_drm_cs_query_fence_status(struct ac_drm_device *, uint32_t, uint32_t, uint32_t,
                                 uint32_t, uint64_t, uint64_t, uint64_t, uint32_t *) {
    return -38;
}

void nir_lower_vars_to_scratch(struct nir_shader *, int, int (*)(void *), int (*)(void *)) {}
void ac_nir_lower_indirect_derefs(struct nir_shader *) {}
void nir_lower_vars_to_ssa(struct nir_shader *) {}
void nir_lower_idiv(struct nir_shader *, const struct nir_lower_idiv_options *) {}
void nir_opt_dce(struct nir_shader *) {}
int glsl_get_natural_size_align_bytes(void *) { return 4; }

} // extern "C"

void gm_mesa_cleanup_air_nir(nir_shader *) {}
gm_aco_compiled_shader gm_mesa_compile_compute_nir_gfx12(
    nir_shader *, const struct radeon_info *, const gm_aco_compute_compile_options &) {
    gm_aco_compiled_shader s;
    s.error = "stub";
    return s;
}
nir_shader *gm_mesa_deserialize_nir(const uint8_t *, size_t,
                                    const nir_shader_compiler_options *, std::string &e) {
    e = "stub";
    return nullptr;
}
gm_aco_compiled_shader gm_meta_compile_buffer_copy(enum radeon_family,
                                                   const gm_meta_compile_options &) {
    gm_aco_compiled_shader s;
    s.error = "stub";
    return s;
}
nir_shader *gm_nir_build_meta_buffer_copy(const nir_shader_compiler_options *) {
    return nullptr;
}

namespace gm::air {
bool unwrap_bitcode(const uint8_t *, size_t, const uint8_t *&, size_t &, std::string &e) {
    e = "stub"; return false;
}
bool parse_air_bitcode(const uint8_t *, size_t, AirModule &, std::string &e) {
    e = "stub"; return false;
}
bool parse_air_metadata(AirModule &, std::string &e) {
    e = "stub"; return false;
}
std::string extract_itanium_base_name(const std::string &s) { return s; }
GmAirNirOutput lower_air_to_nir(const GmAirCompilerOptions &, const AirModule &,
                                const AirEntryPointMeta &, const GmAirLoweringOptions &) {
    return {};
}
bool parse_mtlb(const uint8_t *, size_t, bool, MtlbArchive &, std::string &e) {
    e = "stub"; return false;
}
} // namespace gm::air

namespace gm::native {

BarClassification classify_bar_from_radeon_info(const struct radeon_info *) {
    BarClassification b{};
    b.bar_class = BarClass::FullBar;
    return b;
}

PlacementDecision choose_memory_placement(BarClass, StorageMode, CpuCacheMode, bool) {
    PlacementDecision p{};
    p.valid = true;
    p.domain = MemDomain::Gtt;
    p.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeUc;
    p.cpu_mapped = true;
    return p;
}

NativeMemBackendOps make_darwin_mem_backend(void *) {
    NativeMemBackendOps ops{};
    ops.alloc_bo = fake_mem_alloc;
    ops.free_bo = fake_mem_free;
    return ops;
}

PureVramRecyclePool::PureVramRecyclePool(NativeMemBackendOps ops,
                                         uint64_t vram_cap_bytes,
                                         uint64_t gtt_cap_bytes)
    : ops_(ops), vram_cap_bytes_(vram_cap_bytes), gtt_cap_bytes_(gtt_cap_bytes) {}

PureVramRecyclePool::~PureVramRecyclePool() {
    flush_all();
}

bool PureVramRecyclePool::acquire(uint64_t size, uint64_t align, MemDomain dom,
                                  uint64_t vm_flags, bool cpu_map, uint64_t,
                                  bool, NativeBo &out_bo, bool *out_reused,
                                  std::string &out_error) {
    if (out_reused) *out_reused = false;
    return ops_.alloc_bo(ops_.ctx, size, align, dom, vm_flags, cpu_map, &out_bo, &out_error);
}

void PureVramRecyclePool::recycle(NativeBo &bo) {
    if (bo.bo_opaque)
        ops_.free_bo(ops_.ctx, &bo);
    bo = {};
}

void PureVramRecyclePool::flush_all() {}

NativeCodeHeap::~NativeCodeHeap() { shutdown(); }

bool NativeCodeHeap::init(NativeMemBackendOps ops, uint64_t size, std::string &out_error) {
    ops_ = ops;
    return ops_.alloc_bo(ops_.ctx, size, 4096ull, MemDomain::Vram,
                         kVmFlagReadable | kVmFlagExecutable, true, &bo_, &out_error);
}

void NativeCodeHeap::shutdown() {
    if (bo_.bo_opaque && ops_.free_bo)
        ops_.free_bo(ops_.ctx, &bo_);
    bo_ = {};
}

bool NativeCodeHeap::upload_isa(const uint32_t *, size_t, uint64_t &, std::string &e) {
    e = "stub"; return false;
}

struct NativeSurfaceContext::Impl {
    bool initialized = false;
};

NativeSurfaceContext::NativeSurfaceContext() : impl_(new Impl()) {}
NativeSurfaceContext::~NativeSurfaceContext() {
    shutdown();
}
bool NativeSurfaceContext::init_from_radeon_info(const struct radeon_info *, std::string &) {
    if (impl_) impl_->initialized = true;
    return true;
}
void NativeSurfaceContext::shutdown() {
    if (impl_) impl_->initialized = false;
}
bool NativeSurfaceContext::compute_layout(const NativeTextureDesc &, NativeSurfaceLayout &,
                                          std::string &e) const {
    e = "stub"; return false;
}
const PixelFormatInfo *lookup_pixel_format(PixelFormat) { return nullptr; }

bool submit_with_timelines(const NativeTimelineBackendOps &, uint32_t, const NativeSubmitIb *,
                           uint32_t, const std::vector<NativeTimelineSubmitWait> &,
                           const std::vector<NativeTimelineSubmitSignal> &, uint64_t,
                           NativeTimelineSubmitOut &, uint32_t *, std::string &e) {
    e = "stub"; return false;
}

} // namespace gm::native

int main() {
    using gm::native::NativeComputeRunner;
    using gm::native::NativeGfxRunner;
    std::string err;

    /* --- NativeComputeRunner tests --- */
    {
        g_fault.reset_scenario();
        g_fault.fail_dev_init_rc = -5;
        g_fault.dev_init_leave_dangling = true;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on dangling ac_drm_device_initialize");
            r.shutdown();
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: zero UAF/leak on dangling dev_init failure");
    }
    {
        g_fault.reset_scenario();
        g_fault.dev_init_return_null = true;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on null dev with rc=0");
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced on null dev");
    }
    {
        g_fault.reset_scenario();
        g_fault.fail_query_gpu_info = true;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails when ac_query_gpu_info fails (hung GPU)");
            r.shutdown();
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after ac_query_gpu_info failure + double shutdown");
    }
    {
        g_fault.reset_scenario();
        g_fault.gfx_level = GFX10;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on non-GFX12 GPU");
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after non-GFX12 failure");
    }
    {
        g_fault.reset_scenario();
        g_fault.fail_ctx_create_rc = -19;
        {
            NativeComputeRunner r;
            check(!r.init(err), "Compute: init fails on ac_drm_cs_ctx_create2 failure");
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after ctx_create failure");
    }
    for (int i = 0; i < 4; ++i) {
        g_fault.reset_scenario();
        g_fault.fail_bo_alloc_at = i;
        {
            NativeComputeRunner r;
            char label[96];
            std::snprintf(label, sizeof(label), "Compute: partial-init BO[%d] alloc failure teardown", i);
            check(!r.init(err), label);
            r.shutdown();
            r.shutdown();
        }
        char bal[96];
        std::snprintf(bal, sizeof(bal), "Compute: zero leak after BO[%d] failure", i);
        check(g_fault.all_balanced(), bal);
    }
    {
        g_fault.reset_scenario();
        {
            NativeComputeRunner r;
            check(r.init(err) && r.is_initialized(), "Compute: full init succeeds");
            r.shutdown();
            check(!r.is_initialized() && r.radeon_info() == nullptr, "Compute: state cleared on shutdown");
            r.shutdown();
            r.shutdown();
        }
        check(g_fault.all_balanced(), "Compute: balanced after full init + triple shutdown");
    }

    /* --- NativeGfxRunner tests --- */
    {
        g_fault.reset_scenario();
        g_fault.fail_dev_init_rc = -5;
        g_fault.dev_init_leave_dangling = true;
        {
            NativeGfxRunner g;
            check(!g.init(err), "Gfx: init fails on dangling ac_drm_device_initialize");
            g.shutdown();
            g.shutdown();
        }
        check(g_fault.all_balanced(), "Gfx: zero UAF/leak on dangling dev_init failure");
    }
    {
        g_fault.reset_scenario();
        g_fault.fail_query_gpu_info = true;
        {
            NativeGfxRunner g;
            check(!g.init(err), "Gfx: init fails when ac_query_gpu_info fails (hung GPU)");
            g.shutdown();
            g.shutdown();
        }
        check(g_fault.all_balanced(), "Gfx: balanced after ac_query_gpu_info failure + double shutdown");
    }
    for (int i = 0; i < 6; ++i) {
        g_fault.reset_scenario();
        g_fault.fail_bo_alloc_at = i;
        {
            NativeGfxRunner g;
            char label[96];
            std::snprintf(label, sizeof(label), "Gfx: partial-init BO[%d] alloc failure teardown", i);
            check(!g.init(err), label);
            g.shutdown();
            g.shutdown();
        }
        char bal[96];
        std::snprintf(bal, sizeof(bal), "Gfx: zero leak after BO[%d] failure", i);
        check(g_fault.all_balanced(), bal);
    }
    {
        g_fault.reset_scenario();
        {
            NativeGfxRunner g;
            check(g.init(err) && g.is_initialized(), "Gfx: full init succeeds");
            g.shutdown();
            check(!g.is_initialized() && g.marketing_name().empty(), "Gfx: state cleared on shutdown");
            g.shutdown();
            g.shutdown();
        }
        check(g_fault.all_balanced(), "Gfx: balanced after full init + triple shutdown");
    }

    std::printf("\n=== Native Runner Shutdown Summary: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
