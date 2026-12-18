/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_runner.h - Pure-native macOS GFX12 compute runtime directly
 * over Mesa 27 ac_darwin_* (Garnet.kext MES 12.1 UMQ) and NativeMetal-AMD
 * (AIR -> NIR -> ACO). Zero Vulkan, zero SPIR-V, zero external translation layers.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H

#include "gm_native_compute_pure.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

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
    bool        uses_simdgroup_32 = false;
    std::string disasm;
};

struct NativeDispatchSpec {
    const NativeCompiledKernel *kernel = nullptr;
    uint32_t threads[3] = {64u, 1u, 1u};
    uint32_t groups[3] = {1u, 1u, 1u};
    uint32_t grid_size[3] = {0u, 0u, 0u}; /* 0 => threads[i] * groups[i] */
    std::vector<uint64_t> buffer_vas;     /* [[buffer(0..N-1)]]; 0 => zero-page BO */
};

struct NativeSubmitResult {
    bool     ok = false;
    bool     used_umq = false;
    uint64_t seqno = 0;
    uint32_t ib_dwords = 0;
    uint32_t l0_barriers = 0;
    uint32_t host_barriers = 0;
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
    const std::string &marketing_name() const { return marketing_name_; }
    uint64_t zero_page_va() const { return zero_page_bo_.gpu_va; }
    bool is_initialized() const { return initialized_; }

    /* Allocate a CPU-accessible GPU buffer (VRAM visible or GTT) with normal cached MTYPE_NC. */
    bool alloc_buffer(uint64_t size_bytes, bool prefer_vram, NativeBuffer &out_buf, std::string &out_error);
    void free_buffer(NativeBuffer &buf);

    /* Compile a Metal kernel directly from raw LLVM/AIR bitcode (wrapped or raw BC)
     * through NativeMetal-AMD (AIR -> NIR -> ACO) and upload ISA to the VRAM code heap. */
    bool compile_air_bitcode(const uint8_t *bc_data,
                             size_t bc_size,
                             const std::string &entry_name,
                             const uint32_t local_size[3],
                             NativeCompiledKernel &out_kernel,
                             std::string &out_error);

    /* Compile a Metal kernel directly from a .metallib (MTLB or universal FAT32) buffer. */
    bool compile_metallib(const uint8_t *mtlb_data,
                          size_t mtlb_size,
                          const std::string &entry_name,
                          const uint32_t local_size[3],
                          NativeCompiledKernel &out_kernel,
                          std::string &out_error);

    /* Execute a sequence of compute dispatches in a single IB, inserting GFX12 L0-only
     * (0x180 GLV_INV | GLK_INV) intra-CB barriers between consecutive dispatches and
     * a single IB-end host-visibility barrier (0x1C3F1), then wait on UMQ completion. */
    NativeSubmitResult run_dispatches(const std::vector<NativeDispatchSpec> &dispatches,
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
