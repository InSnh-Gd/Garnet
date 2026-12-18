/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_sparse_prt.h - Pure-native GFX12 (RDNA 4) Sparse PRT & MTLHeap
 * Page-Table Manager:
 *  - MTLSparsePageSize (16 KiB / 64 KiB) + GFX12 SW_64KB_2D / SW_64KB_3D tile
 *    geometry & mip-tail boundary calculator (firstMipInTail, tailSizeInBytes,
 *    per-level tile counts & virtual byte layout).
 *  - Atomic virtual-to-physical tile mapping/unmapping batch planner generating
 *    native AMDGPU_VA_OP_MAP / AMDGPU_VA_OP_REPLACE / AMDGPU_VA_OP_CLEAR +
 *    AMDGPU_VM_PAGE_PRT operations, tracking mapped tile state and MTLHeap
 *    physical pages, failing closed on OOB / mip-tail / unaligned / heap-overflow
 *    updates, and emitting GL2 / UTCL2 VM-invalidate hazard flags.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_SPARSE_PRT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_SPARSE_PRT_H

#include "gm_native_compute_pure.h"
#include "gm_native_gfx_pure.h"
#include "gm_native_hazard.h"
#include "gm_native_mem.h"
#include "gm_native_surface.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native {

/* ---- Native AMDGPU DRM VA & PRT Flag Mirrors (zero DRM header requirement) ---- */

inline constexpr uint32_t kAmdgpuVaOpMap           = 1u; /* AMDGPU_VA_OP_MAP */
inline constexpr uint32_t kAmdgpuVaOpUnmap         = 2u; /* AMDGPU_VA_OP_UNMAP */
inline constexpr uint32_t kAmdgpuVaOpClear         = 3u; /* AMDGPU_VA_OP_CLEAR */
inline constexpr uint32_t kAmdgpuVaOpReplace       = 4u; /* AMDGPU_VA_OP_REPLACE */

inline constexpr uint64_t kVmFlagPrt               = (1ull << 3); /* AMDGPU_VM_PAGE_PRT */

/* IB submit flag mirroring RDNA4N_IB_FLAG_EMIT_MEM_SYNC for kernel VM/UTCL2 flush. */
inline constexpr uint32_t kSparseIbFlagEmitMemSync = (1u << 6);

inline constexpr uint32_t kSparsePageSize16KiB     = 16384u;
inline constexpr uint32_t kSparsePageSize64KiB     = 65536u;
inline constexpr uint32_t kSparseMaxMipLevels      = 16u;
inline constexpr uint32_t kSparseMaxTextureDim     = 16384u;
inline constexpr uint32_t kSparseMaxArrayLayers    = 2048u;
inline constexpr uint64_t kSparseMaxTrackedTiles   = 4194304ull; /* 4M tiles cap */
inline constexpr uint64_t kSparseMaxHeapPages      = 1048576ull; /* 1M physical pages cap */

/* ---- Enums & Status Codes ---- */

enum class SparsePageSize : uint32_t {
    Invalid   = 0u,
    Size16KiB = 101u, /* MTLSparsePageSize16 */
    Size64KiB = 102u, /* MTLSparsePageSize64 (native GFX12 SW_64KB_2D PRT) */
};

enum class SparseMapMode : uint8_t {
    Map   = 0u, /* MTLSparseTextureMappingModeMap */
    Unmap = 1u, /* MTLSparseTextureMappingModeUnmap */
};

enum class SparsePrtStatus : uint8_t {
    Ok                  = 0u,
    InvalidArg          = 1u,
    UnsupportedFormat   = 2u,
    UnsupportedPageSize = 3u,
    UnsupportedTexture  = 4u,
    MisalignedAddress   = 5u,
    NonCanonicalAddress = 6u,
    OutOfBounds         = 7u,
    MipInTail           = 8u,
    HeapOverflow        = 9u,
    OutOfHeapPages      = 10u,
    PhysicalPageConflict= 11u,
    NotInitialized      = 12u,
    IbOverflow          = 13u,
};

const char *sparse_prt_status_name(SparsePrtStatus status);

/* ---- Tile Geometry & Mip-Tail Layout Structures ---- */

struct SparseTextureDesc {
    TextureType    texture_type   = TextureType::Tex2D;
    PixelFormat    pixel_format   = PixelFormat::RGBA8Unorm;
    SparsePageSize page_size      = SparsePageSize::Size64KiB;
    uint32_t       width          = 1u;
    uint32_t       height         = 1u;
    uint32_t       depth          = 1u;
    uint32_t       mipmap_levels  = 1u;
    uint32_t       array_length   = 1u;
    uint32_t       sample_count   = 1u;
};

struct SparseMipLevelInfo {
    uint32_t mip_width          = 0u;
    uint32_t mip_height         = 0u;
    uint32_t mip_depth          = 0u;
    uint32_t tiles_x            = 0u; /* 0 if level is in mip tail */
    uint32_t tiles_y            = 0u;
    uint32_t tiles_z            = 0u;
    uint32_t tile_count         = 0u; /* tiles_x * tiles_y * tiles_z (0 if in tail) */
    uint64_t first_tile_index   = 0ull; /* Within slice */
    uint64_t byte_offset        = 0ull; /* Within slice (for non-tail levels) */
    uint64_t byte_size          = 0ull;
    bool     in_mip_tail        = false;
};

struct SparseTextureLayout {
    bool               valid                   = false;
    SparseTextureDesc  desc                    = {};
    uint32_t           page_size_bytes         = 0u; /* 16384 or 65536 */
    uint8_t            swizzle_mode            = 0u; /* kAddr3_64KB_2D or kAddr3_64KB_3D */
    uint32_t           tile_width_px           = 0u;
    uint32_t           tile_height_px          = 0u;
    uint32_t           tile_depth_px           = 0u;
    uint8_t            bpe                     = 0u;
    uint8_t            block_w                 = 1u;
    uint8_t            block_h                 = 1u;

    uint32_t           first_mip_in_tail       = 0u; /* firstMipInTail (== mipmap_levels if no tail) */
    uint64_t           tail_size_in_bytes      = 0ull; /* Per-slice mip tail bytes (aligned to page_size) */
    uint32_t           tail_pages_per_slice    = 0u;
    uint64_t           tail_offset_in_slice    = 0ull;
    uint64_t           tiles_per_slice         = 0ull; /* Addressable non-tail tiles per slice */
    uint64_t           total_addressable_tiles = 0ull; /* tiles_per_slice * array_length */
    uint64_t           slice_virtual_bytes     = 0ull; /* Non-tail + tail per slice */
    uint64_t           total_virtual_bytes     = 0ull; /* Aligned up to 64 KiB */

    SparseMipLevelInfo levels[kSparseMaxMipLevels] = {};
};

/* Compute GFX12 SW_64KB_2D / SW_64KB_3D tile dimensions, per-level counts, and mip-tail bounds. */
SparsePrtStatus compute_sparse_texture_layout(const SparseTextureDesc &desc,
                                              SparseTextureLayout &out_layout,
                                              std::string *out_error = nullptr);

/* ---- Native AMDGPU VA Operation & GL2/UTCL2 Invalidation Hazard Structs ---- */

struct NativeVmVaOp {
    uint32_t operation    = 0u;   /* kAmdgpuVaOpMap / Replace / Clear / Unmap */
    uint32_t bo_handle    = 0u;   /* 0 for PRT / Clear; heap BO KMS handle for Replace/Map */
    uint64_t va_address   = 0ull; /* Page-aligned canonical 48-bit GPU VA */
    uint64_t offset_in_bo = 0ull; /* Page-aligned physical byte offset inside heap BO */
    uint64_t map_size     = 0ull; /* Non-zero multiple of page_size_bytes */
    uint64_t vm_flags     = 0ull; /* kVmFlagPrt or kVmFlagReadable|Writeable|MtypeNc */
};

struct SparseVmHazardFlags {
    bool     vm_invalidation_required    = false;
    bool     utcl2_invalidate_required   = false;
    bool     gl2_invalidate_required     = false;
    uint32_t gcr_cntl                    = 0u; /* GM_NATIVE_GCR_CNTL_HOST_VISIBLE when active */
    uint32_t ib_submit_flags             = 0u; /* kSparseIbFlagEmitMemSync when active */
};

struct SparseTileUpdateRequest {
    SparseMapMode mode                   = SparseMapMode::Map;
    uint32_t      mip_level              = 0u;
    uint32_t      slice                  = 0u;
    uint32_t      origin_x               = 0u; /* In tile coordinates */
    uint32_t      origin_y               = 0u;
    uint32_t      origin_z               = 0u;
    uint32_t      width                  = 0u; /* In tiles */
    uint32_t      height                 = 0u;
    uint32_t      depth                  = 1u;
    bool          use_explicit_heap_offset = false;
    uint64_t      explicit_heap_offset   = 0ull; /* Must be page_size aligned & in heap bounds */
};

struct SparseBatchPlanResult {
    bool                      valid        = false;
    SparsePrtStatus           status       = SparsePrtStatus::Ok;
    std::vector<NativeVmVaOp> va_ops;
    SparseVmHazardFlags       hazard_flags = {};
    uint64_t                  tiles_mapped   = 0ull;
    uint64_t                  tiles_unmapped = 0ull;
    std::string               error;
};

struct SparseTileState {
    bool     mapped          = false;
    uint64_t virtual_va      = 0ull;
    uint64_t heap_offset     = 0ull;
    uint32_t heap_page_index = UINT32_MAX;
};

/* ---- Pure-Native Sparse PRT & MTLHeap Page-Table Manager ---- */

class NativeSparsePageTableManager {
public:
    NativeSparsePageTableManager() = default;
    ~NativeSparsePageTableManager() = default;

    /*
     * Initialize sparse texture VA reservation and backing MTLHeap physical pool.
     * Emits initial AMDGPU_VA_OP_MAP(AMDGPU_VM_PAGE_PRT) covering the entire
     * virtual reservation in out_init_op so unmapped reads return 0 cleanly.
     */
    SparsePrtStatus init(const SparseTextureDesc &desc,
                         uint64_t virtual_va_base,
                         uint32_t heap_bo_handle,
                         uint64_t heap_size_bytes,
                         NativeVmVaOp &out_init_prt_op,
                         SparseVmHazardFlags &out_init_hazard,
                         std::string *out_error = nullptr);

    void reset();

    /* Atomic two-phase tile mapping/unmapping batch planner (zero mutation on failure). */
    SparseBatchPlanResult plan_and_apply_batch(const SparseTileUpdateRequest *requests,
                                               size_t request_count);

    /* Explicit whole-mip-tail map / unmap for a given array slice. */
    SparseBatchPlanResult map_mip_tail(uint32_t slice,
                                       bool use_explicit_heap_offset = false,
                                       uint64_t explicit_heap_offset = 0ull);
    SparseBatchPlanResult unmap_mip_tail(uint32_t slice);

    /* Query tracked tile state (returns false if OOB or in mip tail). */
    bool query_tile_state(uint32_t mip_level,
                          uint32_t slice,
                          uint32_t tx,
                          uint32_t ty,
                          uint32_t tz,
                          SparseTileState &out_state) const;

    bool is_mip_tail_mapped(uint32_t slice) const;

    bool is_initialized() const { return initialized_; }
    const SparseTextureLayout &layout() const { return layout_; }
    uint64_t virtual_va_base() const { return virtual_va_base_; }
    uint32_t heap_bo_handle() const { return heap_bo_handle_; }
    uint64_t heap_size_bytes() const { return heap_size_bytes_; }
    uint32_t heap_total_pages() const { return heap_total_pages_; }
    uint32_t heap_allocated_pages() const { return heap_allocated_pages_; }
    uint32_t heap_free_pages() const { return heap_total_pages_ - heap_allocated_pages_; }
    uint64_t mapped_tile_count() const { return mapped_tile_count_; }

private:
    bool tile_linear_index(uint32_t mip_level,
                           uint32_t slice,
                           uint32_t tx,
                           uint32_t ty,
                           uint32_t tz,
                           uint64_t &out_idx,
                           uint64_t &out_va) const;

    bool                initialized_          = false;
    SparseTextureLayout layout_               = {};
    uint64_t            virtual_va_base_      = 0ull;
    uint32_t            heap_bo_handle_       = 0u;
    uint64_t            heap_size_bytes_      = 0ull;
    uint32_t            heap_total_pages_     = 0u;
    uint32_t            heap_allocated_pages_ = 0u;
    uint64_t            mapped_tile_count_    = 0ull;

    /* Per-tile physical page index (UINT32_MAX == unmapped / PRT). */
    std::vector<uint32_t> tile_to_page_;
    /* Per-physical-page owner flag (0 == free, 1 == allocated to tile or mip tail). */
    std::vector<uint8_t>  page_in_use_;
    /* Per-slice mip-tail first physical page index (UINT32_MAX == unmapped / PRT). */
    std::vector<uint32_t> tail_slice_first_page_;
    std::vector<std::vector<uint32_t>> tail_slice_pages_;
};

/*
 * Emit GL2/UTCL2 VM-invalidation barrier into GFX IB chain or Compute IB when
 * hazard_flags.vm_invalidation_required is set, and synchronize hazard tracker.
 */
SparsePrtStatus emit_sparse_vm_invalidate_gfx(gm_native_gfx_ib_chain_t *chain,
                                              gm_native_hazard_tracker_t *hazard,
                                              const SparseVmHazardFlags &flags,
                                              std::string *out_error = nullptr);

SparsePrtStatus emit_sparse_vm_invalidate_compute(gm_native_compute_ib_t *ib,
                                                  gm_native_hazard_tracker_t *hazard,
                                                  const SparseVmHazardFlags &flags,
                                                  std::string *out_error = nullptr);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_SPARSE_PRT_H */
