/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_runner.h - Pure-native macOS GFX12 compute and blit runtime
 * directly over Mesa 27 ac_darwin_* (Garnet.kext MES 12.1 UMQ) and
 * NativeMetal-AMD (AIR -> NIR -> ACO).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H

#include "gm_native_blit_pure.h"
#include "gm_native_compute_pure.h"
#include "gm_native_hazard.h"
#include "gm_native_sync.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct radeon_info;

namespace gm::native {

struct NativeBuffer {
    uint64_t gpu_va = 0;
    uint64_t size = 0;
    void    *cpu = nullptr;
    uint32_t kms_handle = 0;
    void    *bo_opaque = nullptr;
    void    *va_opaque = nullptr;
    bool     is_vram = false;
};

struct NativeFuncConstBinding {
    uint32_t index = 0u;
    uint32_t type  = 0u;
    uint32_t size  = 0u;
    uint8_t  data[32] = {};
};

struct NativeMlxWmmaCompileDesc {
    uint8_t     dtype_tag       = 0u; /* 0=f16, 1=bf16, 2=i8, 3=u8, 4=fp8_e4m3, 5=fp8_e5m2 */
    bool        trans_a         = false;
    bool        trans_b         = false;
    bool        aligned_64x64x32 = false;
    bool        tile_128x128    = false;
    bool        output_fp32     = false;
    bool        has_bias        = false;
    bool        apply_relu      = false;
    bool        accum_fp16      = false;
    std::string name;
};

struct NativeCompiledKernel {
    std::string name;
    uint64_t    code_va = 0;
    uint32_t    code_size = 0;
    uint32_t    wave_size = 0;
    uint32_t    num_vgprs = 0;
    uint32_t    num_sgprs = 0;
    uint32_t    spilled_vgprs = 0;
    uint32_t    spilled_sgprs = 0;
    uint32_t    scratch_bytes_per_wave = 0;
    uint32_t    lds_bytes = 0;
    uint32_t    rsrc1 = 0;
    uint32_t    rsrc2 = 0;
    uint32_t    rsrc3 = 0;
    uint32_t    num_user_sgprs = 0;
    uint32_t    inline_buffer_mask = 0;
    bool        uses_simdgroup_32 = false;
    bool        uses_grid_tiles = false;
    bool        is_partial_variant = false;
    std::string disasm;
};

struct NativeDispatchSpec {
    const NativeCompiledKernel *kernel = nullptr;
    const NativeCompiledKernel *partial_kernel = nullptr; /* Optional ragged variant */
    uint32_t threads[3] = {64u, 1u, 1u};
    uint32_t groups[3] = {1u, 1u, 1u};
    uint32_t grid_size[3] = {0u, 0u, 0u};        /* 0 => threads[i] * groups[i] */
    bool     use_dispatch_threads = false;       /* Use ragged dispatchThreads planning */
    uint32_t dispatch_threads[3] = {0u, 0u, 0u}; /* Caller thread dimensions when enabled */
    bool     uses_grid_tiles = false;
    bool     is_indirect = false;
    uint64_t indirect_args_va = 0;
    uint64_t indirect_args_bo_id = 0;
    uint64_t indirect_args_offset = 0;
    uint64_t tier2_heap_va = 0;
    uint64_t custom_stage_table_va = 0;          /* Optional caller-populated Stage Table VA (e.g. 8 KiB FSR3 T#/S#) */
    std::vector<uint64_t> buffer_vas;            /* [[buffer(0..N-1)]]; 0 => zero-page BO */
    std::vector<uint32_t> buffer_access_flags;   /* Empty => conservative READ|WRITE */
};

struct NativeShaderUploadDesc {
    std::string    name;
    const uint32_t *code = nullptr;
    size_t         code_dwords = 0u;
    uint32_t       exec_size_bytes = 0u;
    uint32_t       wave_size = 64u;
    uint32_t       num_vgprs = 1u;
    uint32_t       num_sgprs = 0u;
    uint32_t       num_shared_vgprs = 0u;
    uint32_t       spilled_vgprs = 0u;
    uint32_t       spilled_sgprs = 0u;
    uint32_t       float_mode = 0u;
    uint32_t       lds_bytes = 0u;
    uint32_t       scratch_bytes_per_wave = 0u;
    bool           wgp_mode = false;
    uint32_t       num_user_sgprs = 4u;
    uint32_t       inline_buffer_mask = 0u;
    bool           uses_tg_size_sgpr = false;
    bool           uses_simdgroup_32 = false;
    bool           uses_grid_tiles = false;
    std::string    disasm;
};

struct NativeSubmitOptions {
    uint64_t timeout_ns = 5000000000ull;
    int      hazard_track_override = -1; /* -1 => GARNET_HAZARD_TRACK env, 0 => off, 1 => on */
    int      partial_tg_override = -1;   /* -1 => GARNET_PARTIAL_TG env, 0 => decomp, 1 => variant */
    bool     skip_start_barrier = false; /* Skip initial host->GPU rinse for GPU-private loops */
    bool     skip_end_host_barrier = false; /* Use L0/CS flush instead of GL2_INV when no CPU readback */
    bool     force_sync_wait = false;    /* Force synchronous wait (overrides async default) */
    std::vector<NativeTimelineSubmitWait>   waits;
    std::vector<NativeTimelineSubmitSignal> signals;
};

struct NativeSubmitResult {
    bool     ok = false;
    bool     used_umq = false;
    bool     is_sdma = false;
    uint64_t seqno = 0;
    uint32_t ib_ring_slot = 0u;
    uint32_t ib_dwords = 0;
    uint32_t dispatches_emitted = 0;
    uint32_t l0_barriers = 0;
    uint32_t indirect_barriers = 0;
    uint32_t host_barriers = 0;
    uint32_t barriers_elided = 0;
    uint32_t set_sh_elisions = 0;
    uint32_t user_sgpr_elisions = 0;
    uint32_t stage_table_reuses = 0;
    uint32_t scratch_tmpring_size = 0;
    uint64_t scratch_va = 0;
    std::string error;
};

class NativeComputeRunner {
public:
    NativeComputeRunner();
    ~NativeComputeRunner();

    NativeComputeRunner(const NativeComputeRunner &) = delete;
    NativeComputeRunner &operator=(const NativeComputeRunner &) = delete;

    /* Initialize ac_darwin_* connection to Garnet.kext, query live ac_gpu_info,
     * and allocate code heap, IB, stage table, and global zero-page BOs. */
    bool init(std::string &out_error);
    void shutdown();

    const gm_native_gpu_profile_t &gpu_profile() const { return gpu_profile_; }
    const struct radeon_info *radeon_info() const;
    const std::string &marketing_name() const { return marketing_name_; }
    uint64_t zero_page_va() const { return zero_page_bo_.gpu_va; }
    bool is_initialized() const { return initialized_; }

    /* Allocate a CPU-accessible GPU buffer (VRAM visible or GTT) with normal cached MTYPE_NC. */
    bool alloc_buffer(uint64_t size_bytes, bool prefer_vram, NativeBuffer &out_buf, std::string &out_error);
    bool alloc_buffer_aligned(uint64_t size_bytes, bool prefer_vram, uint64_t alignment,
                              NativeBuffer &out_buf, std::string &out_error);
    /* Allocate a CPU-accessible EXECUTABLE GPU buffer (MTYPE_UC) for GPU-written PM4 IBs (e.g. ICB). */
    bool alloc_exec_buffer(uint64_t size_bytes, bool prefer_vram, NativeBuffer &out_buf, std::string &out_error);
    /* Allocate a GPU-private VRAM buffer (no CPU mapping) matching MTLResourceStorageModePrivate. */
    bool alloc_private_buffer(uint64_t size_bytes, NativeBuffer &out_buf, std::string &out_error);
    bool alloc_private_buffer_aligned(uint64_t size_bytes, uint64_t alignment,
                                      NativeBuffer &out_buf, std::string &out_error);
    void free_buffer(NativeBuffer &buf);

    /* Upload a precompiled GFX12 ACO shader binary directly into the executable VRAM code heap. */
    bool upload_compiled_shader(const NativeShaderUploadDesc &desc,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error);

    /* Compile a Metal kernel directly from raw LLVM/AIR bitcode (wrapped or raw BC)
     * through NativeMetal-AMD (AIR -> NIR -> ACO) and upload ISA to the VRAM code heap. */
    bool compile_air_bitcode(const uint8_t *bc_data,
                             size_t bc_size,
                             const std::string &entry_name,
                             const uint32_t local_size[3],
                             NativeCompiledKernel &out_kernel,
                             std::string &out_error);

    bool compile_air_bitcode_ex(const uint8_t *bc_data,
                                size_t bc_size,
                                const std::string &entry_name,
                                const uint32_t local_size[3],
                                bool partial_threadgroups,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error);

    /* Compile a Metal kernel from LLVM/AIR bitcode with real specialized
     * MTLFunctionConstantValues forwarded into GmAirLoweringOptions::func_constants. */
    bool compile_air_bitcode_fc(const uint8_t *bc_data,
                                size_t bc_size,
                                const std::string &entry_name,
                                const uint32_t local_size[3],
                                bool partial_threadgroups,
                                const std::vector<NativeFuncConstBinding> &func_constants,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error);

    /* Compile a pure-native GFX12 Wave32 16x16x16 WMMA GEMM kernel directly from
     * NativeMetal-AMD gm_meta_build_mlx_gemm_wmma_nir (zero SPIR-V, zero m2v). */
    bool compile_mlx_gemm_wmma_kernel(const NativeMlxWmmaCompileDesc &desc,
                                      NativeCompiledKernel &out_kernel,
                                      std::string &out_error);

    /* Compile a Metal kernel directly from a .metallib (MTLB or universal FAT32) buffer. */
    bool compile_metallib(const uint8_t *mtlb_data,
                          size_t mtlb_size,
                          const std::string &entry_name,
                          const uint32_t local_size[3],
                          NativeCompiledKernel &out_kernel,
                          std::string &out_error);

    /* Deserialize a build-time-baked GMNIRB1 NIR payload via Mesa nir_deserialize,
     * compile through ACO for GFX12, and upload ISA to the VRAM code heap (zero SPIR-V). */
    bool compile_serialized_nir(const uint8_t *nir_bytes,
                                size_t nir_size,
                                const std::string &name,
                                bool require_wave32,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error);

    /* Deserialize a baked FSR 3.1.6 GMNIRB1 payload, lower its descriptors through
     * gm_mesa_lower_fsr3_nir_for_gfx12(), compile through ACO for GFX12, and upload. */
    bool compile_fsr3_nir(const uint8_t *nir_bytes,
                          size_t nir_size,
                          const std::string &name,
                          uint32_t required_subgroup_size,
                          NativeCompiledKernel &out_kernel,
                          std::string &out_error);

    /* Execute a sequence of compute dispatches in a single IB using per-CB hazard
     * tracking, dirty-state elision, and Stage Binding Table slot reuse.
     * `run_dispatches` / `run_dispatches_ex` wait for completion (sync compat).
     * `submit_async` / `run_dispatches_async` return immediately with a hardware
     * timeline ticket unless GARNET_NATIVE_SYNC_SUBMIT=1 or opts.force_sync_wait. */
    NativeSubmitResult run_dispatches(const std::vector<NativeDispatchSpec> &dispatches,
                                      uint64_t timeout_ns = 5000000000ull);

    NativeSubmitResult run_dispatches_ex(const std::vector<NativeDispatchSpec> &dispatches,
                                         const NativeSubmitOptions &opts);

    NativeSubmitResult run_dispatches_async(const std::vector<NativeDispatchSpec> &dispatches,
                                            const NativeSubmitOptions &opts,
                                            uint64_t &out_seq);

    NativeSubmitResult submit_async(const std::vector<NativeDispatchSpec> &dispatches,
                                    const NativeSubmitOptions &opts,
                                    uint64_t &out_seq) {
        return run_dispatches_async(dispatches, opts, out_seq);
    }

    /* Wait for a previously submitted compute/UMQ or SDMA timeline ticket (thread-safe). */
    bool wait_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error);
    bool wait_sdma_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error);

    /* Lock-free monotonic completed seqno queries ('GRTL' / RO seqno page if mapped). */
    uint64_t completed_seq() const;
    uint64_t completed_sdma_seq() const;
    bool has_timeline_ro_page() const;
    const NativeTimelineRoPage *timeline_ro_page() const;
    const NativeTimelineBackendOps &timeline_backend() const;
    uint32_t in_flight_slots() const;
    uint32_t ib_ring_capacity() const;

    /* Execute a sequence of linear VRAM/GTT buffer copies via GFX12 SDMA v7.0
     * COPY_LINEAR (gm_native_sdma7_build_copy_linear) directly on ACD_RING_SDMA. */
    struct NativeSdmaCopySpec {
        uint64_t src_va = 0;
        uint64_t dst_va = 0;
        uint64_t byte_count = 0;
    };
    NativeSubmitResult run_sdma_copies(const std::vector<NativeSdmaCopySpec> &copies,
                                       uint64_t timeout_ns = 5000000000ull);
    NativeSubmitResult run_sdma_copies_async(const std::vector<NativeSdmaCopySpec> &copies,
                                             uint64_t timeout_ns,
                                             uint64_t &out_seq);

    /* Execute GFX12 SDMA v7.0 CONSTANT_FILL (gm_native_sdma7_build_const_fill)
     * directly on ACD_RING_SDMA (e.g. initializing HiZ surfaces to 0xFFFF0000u). */
    struct NativeSdmaFillSpec {
        uint64_t dst_va = 0;
        uint64_t byte_count = 0;
        uint32_t u32_value = 0;
    };
    NativeSubmitResult run_sdma_const_fills(const std::vector<NativeSdmaFillSpec> &fills,
                                            uint64_t timeout_ns = 5000000000ull);

    /* Compile NativeMetal-AMD Class A zero-SPIR-V nir_builder buffer_copy meta shader
     * (6 user SGPRs: s[0:1]=src_va, s[2:3]=dst_va, s[4:5]=byte_count, ACCESS_NON_TEMPORAL). */
    bool compile_meta_buffer_copy(NativeCompiledKernel &out_kernel, std::string &out_error);
    NativeSubmitResult run_meta_buffer_copies(const NativeCompiledKernel &meta_copy_kernel,
                                              const std::vector<NativeSdmaCopySpec> &copies,
                                              const NativeSubmitOptions &opts);

    /* Submit a caller- or GPU-generated compute PM4 IB (e.g., GPU-expanded ICB chunk)
     * bracketed by HOST_VISIBLE start/end barriers and GFX12 compute preamble on UMQ. */
    NativeSubmitResult run_external_compute_ib(uint64_t child_ib_va,
                                               uint32_t child_ib_dwords,
                                               uint32_t max_scratch_bytes_per_wave = 0u,
                                               uint64_t timeout_ns = 5000000000ull);

private:
    struct Impl;
    Impl *impl_ = nullptr;

    bool initialized_ = false;
    gm_native_gpu_profile_t gpu_profile_ = {};
    std::string marketing_name_;

    NativeBuffer code_heap_bo_ = {};
    uint64_t     code_heap_cursor_ = 0;

    NativeBuffer zero_page_bo_ = {};
    NativeBuffer ib_bo_ = {};
    NativeBuffer stage_table_bo_ = {};

    NativeBuffer scratch_bo_ = {};
    uint32_t     scratch_bytes_per_wave_ = 0;
    uint32_t     scratch_tmpring_size_ = 0;

    bool ensure_scratch_bo(uint32_t required_bytes_per_wave, std::string &out_error);
    bool alloc_internal_bo(uint64_t size_bytes,
                           uint32_t heap_domain,
                           uint64_t vm_flags,
                           uint64_t alignment,
                           bool cpu_map,
                           NativeBuffer &out_buf,
                           std::string &out_error);
    void free_internal_bo(NativeBuffer &buf);
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H */
