/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_rt_ift.h - Pure-native Metal Intersection Function Table (IFT) &
 * Visible Function Table (VFT) planner for GFX12 (RDNA 4).
 *
 * Replaces retired Vulkan SBT (GARNET_RT_PIPELINE / garnet_rt_triangle_spv.h)
 * with a dual-strategy pure-native dispatcher:
 *   - Small tables (<= inline threshold): direct NIR inline switch dispatch.
 *   - Large tables (> inline threshold or dynamic/recursive): ACO native
 *     indirect call lowering (aco_select_nir call ABI: ACO_NIR_CALL_ABI_AHIT_ISEC
 *     for IFT, ACO_NIR_CALL_ABI_RT_RECURSIVE for VFT, s_swappc_b64).
 *
 * Security & fail-closed invariants:
 *   - Every function pointer VA must be 256-byte aligned, canonical 48-bit,
 *     valid GFX12 ELF mach, and explicitly registered in the pipeline whitelist.
 *   - Out-of-bounds slots, IFT/VFT kind mismatches, missing table capabilities,
 *     wave-size mismatches, unaligned table/arg VAs, and scratch overflows fail
 *     closed with explicit status codes.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_RT_IFT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_RT_IFT_H

#include "gm_native_compute_pure.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace gm::native {

/* ---- ACO NIR indirect call ABI constants (mirrors Mesa aco_nir_call_attribs.h) ---- */
inline constexpr uint32_t kNativeRtAcoCallAbiRtRecursive     = 0u; /* ACO_NIR_CALL_ABI_RT_RECURSIVE */
inline constexpr uint32_t kNativeRtAcoCallAbiTraversal       = 1u; /* ACO_NIR_CALL_ABI_TRAVERSAL */
inline constexpr uint32_t kNativeRtAcoCallAbiAhitIsec        = 2u; /* ACO_NIR_CALL_ABI_AHIT_ISEC */
inline constexpr uint32_t kNativeRtAcoFnAttribAbiMask        = 0x7Fu;
inline constexpr uint32_t kNativeRtAcoFnAttribDivergentCall  = (1u << 7);
inline constexpr uint32_t kNativeRtAcoFnAttribNoReturn       = (2u << 7);

/* ---- Table sizing & alignment constants ---- */
inline constexpr uint32_t kNativeRtFnTableEntryBytes         = 64u;
inline constexpr uint32_t kNativeRtFnTableAlignBytes         = 64u;
inline constexpr uint32_t kNativeRtFnArgBufferAlignBytes     = 16u;
inline constexpr uint32_t kNativeRtFnMaxTableSlots           = 65536u;
inline constexpr uint32_t kNativeRtIftDefaultInlineThreshold = 4u;
inline constexpr uint32_t kNativeRtIftMinInlineThreshold     = 1u;
inline constexpr uint32_t kNativeRtIftMaxInlineThreshold     = 8u;
inline constexpr uint32_t kNativeRtAcoCallFrameOverheadBytes = 64u; /* return PC + saved regs */

/* ---- Status codes ---- */
enum class NativeRtIftStatus : uint8_t {
    Ok                        = 0u,
    InvalidArg                = 1u,
    InvalidGpuProfile         = 2u,
    InvalidThreshold          = 3u,
    SlotOutOfBounds           = 4u,
    TableCountInvalid         = 5u,
    MisalignedTableVa         = 6u,
    MisalignedCodeVa          = 7u,
    MisalignedArgBufferVa     = 8u,
    NonCanonicalVa            = 9u,
    BufferTooSmall            = 10u,
    InvalidElfMach            = 11u,
    UnwhitelistedFunctionVa   = 12u,
    DuplicateWhitelistVa      = 13u,
    FunctionKindMismatch      = 14u,
    CapabilityMismatch        = 15u,
    WaveSizeMismatch          = 16u,
    SignatureMismatch         = 17u,
    ScratchBudgetExceeded     = 18u,
    LegacySbtRetired          = 19u,
};

const char *native_rt_ift_status_name(NativeRtIftStatus status);

/* Confirms Vulkan SBT (GARNET_RT_PIPELINE) is retired on the pure-native path. */
constexpr bool native_rt_is_legacy_sbt_retired() { return true; }

/* ---- Function table & function kinds ---- */
enum class NativeRtFnTableKind : uint8_t {
    IntersectionFunctionTable = 0u, /* MTLIntersectionFunctionTable */
    VisibleFunctionTable      = 1u, /* MTLVisibleFunctionTable */
};

enum class NativeRtFnKind : uint8_t {
    None                    = 0u,
    TriangleIntersection    = 1u, /* Metal [[intersection(triangle)]] */
    BoundingBoxIntersection = 2u, /* Metal [[intersection(bounding_box)]] */
    CurveIntersection       = 3u, /* Metal [[intersection(curve)]] */
    MotionIntersection      = 4u, /* Metal [[intersection(triangle/bbox/curve, motion)]] */
    AnyHit                  = 5u, /* Any-hit / candidate filter */
    VisibleCallable         = 6u, /* Metal [[visible]] function (VFT only) */
};

enum NativeRtIftCapFlags : uint32_t {
    NATIVE_RT_IFT_CAP_NONE            = 0u,
    NATIVE_RT_IFT_CAP_TRIANGLE        = 1u << 0,
    NATIVE_RT_IFT_CAP_BOUNDING_BOX    = 1u << 1,
    NATIVE_RT_IFT_CAP_CURVE           = 1u << 2,
    NATIVE_RT_IFT_CAP_MOTION          = 1u << 3,
    NATIVE_RT_IFT_CAP_ANY_HIT         = 1u << 4,
    NATIVE_RT_IFT_CAP_MULTI_LEVEL     = 1u << 5,
    NATIVE_RT_IFT_CAP_VISIBLE_CALL    = 1u << 6,
    NATIVE_RT_IFT_CAP_KNOWN_MASK      = (1u << 7) - 1u,
};

enum NativeRtFnSlotFlags : uint32_t {
    NATIVE_RT_SLOT_FLAG_NONE          = 0u,
    NATIVE_RT_SLOT_FLAG_VALID         = 1u << 0,
    NATIVE_RT_SLOT_FLAG_OPAQUE        = 1u << 1,
    NATIVE_RT_SLOT_FLAG_HAS_ARG_BUF   = 1u << 2,
    NATIVE_RT_SLOT_FLAG_DIVERGENT     = 1u << 3,
};

enum class NativeRtFnDispatchStrategy : uint8_t {
    InlineSwitch    = 0u, /* Small table: inline switch in caller NIR (zero indirect call) */
    AcoIndirectCall = 1u, /* Large/dynamic table: ACO s_swappc_b64 indirect call ABI */
};

/* ---- Compiled native GFX12 function descriptor (whitelisted entry) ---- */
struct NativeRtCompiledFunction {
    uint64_t       code_va = 0ull;            /* 256B aligned, canonical 48-bit VA */
    uint32_t       code_size_bytes = 0u;
    uint32_t       rsrc1 = 0u;
    uint32_t       rsrc2 = 0u;
    uint32_t       rsrc3 = 0u;
    uint32_t       wave_size = 64u;           /* 32 or 64 */
    uint32_t       elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    uint32_t       scratch_bytes_per_lane = 0u;
    uint32_t       max_vgprs = 32u;
    uint32_t       max_sgprs = 32u;
    uint32_t       signature_hash = 0u;       /* ABI parameter signature hash */
    NativeRtFnKind kind = NativeRtFnKind::None;
    bool           uses_recursion = false;
    bool           is_dynamic_library = false;
};

/* ---- Whitelist registry preventing arbitrary GPU PC indirect-call targets ---- */
class NativeRtFnWhitelist {
public:
    NativeRtIftStatus register_function(const gm_native_gpu_profile_t &gpu_profile,
                                        const NativeRtCompiledFunction &fn);
    const NativeRtCompiledFunction *lookup(uint64_t code_va) const;
    size_t size() const { return by_va_.size(); }
    void clear() { by_va_.clear(); }

private:
    std::unordered_map<uint64_t, NativeRtCompiledFunction> by_va_;
};

/* ---- Host-side slot binding input ---- */
struct NativeRtFnTableSlotBinding {
    uint32_t       slot_index = 0u;
    uint64_t       code_va = 0ull;            /* 0 = explicitly unbound / null slot */
    NativeRtFnKind expected_kind = NativeRtFnKind::None;
    uint64_t       arg_buffer_va = 0ull;
    uint32_t       arg_buffer_bytes = 0u;
    bool           opaque_hint = false;
};

/* ---- Exact 64-byte cache-line-aligned GPU descriptor table entry ---- */
struct NativeRtFnTableGpuEntry {
    uint64_t code_va;
    uint64_t arg_buffer_va;
    uint32_t arg_buffer_bytes;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t aco_call_abi_flags;     /* ACO_NIR_CALL_ABI_* | ACO_NIR_FUNCTION_ATTRIB_* */
    uint32_t fn_kind;                /* NativeRtFnKind */
    uint32_t wave_size;
    uint32_t scratch_bytes_per_lane;
    uint32_t slot_flags;             /* NativeRtFnSlotFlags */
    uint32_t signature_hash;
    uint64_t reserved;               /* Zero padding to 64B cache line */
};
static_assert(sizeof(NativeRtFnTableGpuEntry) == kNativeRtFnTableEntryBytes,
              "NativeRtFnTableGpuEntry must be exactly 64 bytes (1 cache line)");

/* ---- Table planning request & output ---- */
struct NativeRtFnTablePlanRequest {
    NativeRtFnTableKind                     table_kind = NativeRtFnTableKind::IntersectionFunctionTable;
    uint32_t                                capability_flags = NATIVE_RT_IFT_CAP_TRIANGLE;
    uint32_t                                slot_count = 0u;
    uint32_t                                caller_wave_size = 64u;
    uint32_t                                caller_scratch_bytes_per_lane = 0u;
    uint32_t                                max_scratch_bytes_per_wave = 65536u;
    uint32_t                                inline_threshold = kNativeRtIftDefaultInlineThreshold;
    uint32_t                                expected_signature_hash = 0u; /* 0 = any */
    bool                                    force_indirect = false;
    bool                                    allow_divergent_lanes = true;
    uint64_t                                table_gpu_va = 0ull;
    uint64_t                                table_capacity_bytes = 0ull;
    std::vector<NativeRtFnTableSlotBinding> bindings;
};

struct NativeRtFnTablePlan {
    NativeRtFnTableKind                  table_kind = NativeRtFnTableKind::IntersectionFunctionTable;
    NativeRtFnDispatchStrategy           strategy = NativeRtFnDispatchStrategy::InlineSwitch;
    uint32_t                             aco_driver_attributes = 0u;
    uint32_t                             slot_count = 0u;
    uint32_t                             bound_slot_count = 0u;
    uint32_t                             unique_function_count = 0u;
    uint32_t                             caller_wave_size = 64u;
    uint64_t                             table_gpu_va = 0ull;
    uint64_t                             table_packed_bytes = 0ull;
    uint32_t                             max_callee_scratch_per_lane = 0u;
    uint32_t                             combined_scratch_bytes_per_wave = 0u;
    uint32_t                             combined_tmpring_size = 0u;
    uint64_t                             combined_scratch_pool_bytes = 0ull;
    std::vector<uint64_t>                inline_target_vas; /* Non-empty for InlineSwitch */
    std::vector<NativeRtFnTableGpuEntry> packed_entries;
    std::vector<uint8_t>                 packed_bytes;
};

/* ---- Public API ---- */

/* Validate table request, whitelist every slot VA, pick Inline vs ACO Indirect Call,
 * compute combined GFX12 scratch budget, and pack 64-byte GPU descriptor entries. */
NativeRtIftStatus native_rt_ift_plan_table(const gm_native_gpu_profile_t &gpu_profile,
                                           const NativeRtFnWhitelist &whitelist,
                                           const NativeRtFnTablePlanRequest &req,
                                           NativeRtFnTablePlan &out_plan);

/* Verify a packed GPU descriptor table buffer against the whitelist (fail-closed audit). */
NativeRtIftStatus native_rt_ift_verify_packed_table(const NativeRtFnWhitelist &whitelist,
                                                    NativeRtFnTableKind table_kind,
                                                    uint32_t caller_wave_size,
                                                    const uint8_t *packed_bytes,
                                                    size_t packed_size,
                                                    uint32_t expected_slot_count);

/* Guard rejecting retired GARNET_RT_PIPELINE / Vulkan SBT requests fail-closed. */
NativeRtIftStatus native_rt_reject_legacy_sbt(bool requested_legacy_sbt);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_RT_IFT_H */
