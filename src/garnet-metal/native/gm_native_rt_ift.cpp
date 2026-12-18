/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_rt_ift.cpp - Pure-native Metal IFT & VFT dual-strategy planner
 * (small-table inline switch vs large-table ACO native indirect call via
 * aco_select_nir call ABI), strict 256B VA alignment & whitelist enforcement,
 * 64-byte descriptor packing, and fail-closed OOB/type-mismatch rejection.
 */
#include "gm_native_rt_ift.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace gm::native {

namespace {

bool is_aligned_u64(uint64_t v, uint64_t align) {
    return v != 0ull && align != 0ull && ((v & (align - 1ull)) == 0ull);
}

bool fn_kind_valid_for_table(NativeRtFnTableKind table_kind, NativeRtFnKind fn_kind) {
    if (fn_kind == NativeRtFnKind::None)
        return false;
    if (table_kind == NativeRtFnTableKind::VisibleFunctionTable)
        return fn_kind == NativeRtFnKind::VisibleCallable;
    /* IntersectionFunctionTable accepts intersection + any-hit kinds, NEVER VisibleCallable. */
    switch (fn_kind) {
    case NativeRtFnKind::TriangleIntersection:
    case NativeRtFnKind::BoundingBoxIntersection:
    case NativeRtFnKind::CurveIntersection:
    case NativeRtFnKind::MotionIntersection:
    case NativeRtFnKind::AnyHit:
        return true;
    case NativeRtFnKind::None:
    case NativeRtFnKind::VisibleCallable:
        return false;
    }
    return false;
}

uint32_t required_cap_bit_for_fn(NativeRtFnKind fn_kind) {
    switch (fn_kind) {
    case NativeRtFnKind::TriangleIntersection:    return NATIVE_RT_IFT_CAP_TRIANGLE;
    case NativeRtFnKind::BoundingBoxIntersection: return NATIVE_RT_IFT_CAP_BOUNDING_BOX;
    case NativeRtFnKind::CurveIntersection:       return NATIVE_RT_IFT_CAP_CURVE;
    case NativeRtFnKind::MotionIntersection:      return NATIVE_RT_IFT_CAP_MOTION;
    case NativeRtFnKind::AnyHit:                  return NATIVE_RT_IFT_CAP_ANY_HIT;
    case NativeRtFnKind::VisibleCallable:         return NATIVE_RT_IFT_CAP_VISIBLE_CALL;
    case NativeRtFnKind::None:                    break;
    }
    return 0u;
}

uint32_t derive_aco_call_abi(NativeRtFnTableKind table_kind, bool divergent) {
    const uint32_t base_abi =
        (table_kind == NativeRtFnTableKind::VisibleFunctionTable)
            ? kNativeRtAcoCallAbiRtRecursive
            : kNativeRtAcoCallAbiAhitIsec;
    return base_abi | (divergent ? kNativeRtAcoFnAttribDivergentCall : 0u);
}

void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

void put_u64_le(uint8_t *p, uint64_t v) {
    put_u32_le(p, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    put_u32_le(p + 4, static_cast<uint32_t>(v >> 32u));
}

uint32_t get_u32_le(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

uint64_t get_u64_le(const uint8_t *p) {
    return static_cast<uint64_t>(get_u32_le(p)) |
           (static_cast<uint64_t>(get_u32_le(p + 4)) << 32u);
}

void encode_entry(const NativeRtFnTableGpuEntry &e, uint8_t out[kNativeRtFnTableEntryBytes]) {
    put_u64_le(out + 0, e.code_va);
    put_u64_le(out + 8, e.arg_buffer_va);
    put_u32_le(out + 16, e.arg_buffer_bytes);
    put_u32_le(out + 20, e.rsrc1);
    put_u32_le(out + 24, e.rsrc2);
    put_u32_le(out + 28, e.rsrc3);
    put_u32_le(out + 32, e.aco_call_abi_flags);
    put_u32_le(out + 36, e.fn_kind);
    put_u32_le(out + 40, e.wave_size);
    put_u32_le(out + 44, e.scratch_bytes_per_lane);
    put_u32_le(out + 48, e.slot_flags);
    put_u32_le(out + 52, e.signature_hash);
    /* Bytes [56..63] reserved zero padding. */
    put_u64_le(out + 56, 0ull);
}

void decode_entry(const uint8_t in[kNativeRtFnTableEntryBytes], NativeRtFnTableGpuEntry &e) {
    e.code_va = get_u64_le(in + 0);
    e.arg_buffer_va = get_u64_le(in + 8);
    e.arg_buffer_bytes = get_u32_le(in + 16);
    e.rsrc1 = get_u32_le(in + 20);
    e.rsrc2 = get_u32_le(in + 24);
    e.rsrc3 = get_u32_le(in + 28);
    e.aco_call_abi_flags = get_u32_le(in + 32);
    e.fn_kind = get_u32_le(in + 36);
    e.wave_size = get_u32_le(in + 40);
    e.scratch_bytes_per_lane = get_u32_le(in + 44);
    e.slot_flags = get_u32_le(in + 48);
    e.signature_hash = get_u32_le(in + 52);
}

} // namespace

const char *native_rt_ift_status_name(NativeRtIftStatus status) {
    switch (status) {
    case NativeRtIftStatus::Ok:                      return "Ok";
    case NativeRtIftStatus::InvalidArg:              return "InvalidArg";
    case NativeRtIftStatus::InvalidGpuProfile:       return "InvalidGpuProfile";
    case NativeRtIftStatus::InvalidThreshold:        return "InvalidThreshold";
    case NativeRtIftStatus::SlotOutOfBounds:         return "SlotOutOfBounds";
    case NativeRtIftStatus::TableCountInvalid:       return "TableCountInvalid";
    case NativeRtIftStatus::MisalignedTableVa:       return "MisalignedTableVa";
    case NativeRtIftStatus::MisalignedCodeVa:        return "MisalignedCodeVa";
    case NativeRtIftStatus::MisalignedArgBufferVa:   return "MisalignedArgBufferVa";
    case NativeRtIftStatus::NonCanonicalVa:          return "NonCanonicalVa";
    case NativeRtIftStatus::BufferTooSmall:          return "BufferTooSmall";
    case NativeRtIftStatus::InvalidElfMach:          return "InvalidElfMach";
    case NativeRtIftStatus::UnwhitelistedFunctionVa: return "UnwhitelistedFunctionVa";
    case NativeRtIftStatus::DuplicateWhitelistVa:    return "DuplicateWhitelistVa";
    case NativeRtIftStatus::FunctionKindMismatch:    return "FunctionKindMismatch";
    case NativeRtIftStatus::CapabilityMismatch:      return "CapabilityMismatch";
    case NativeRtIftStatus::WaveSizeMismatch:        return "WaveSizeMismatch";
    case NativeRtIftStatus::SignatureMismatch:       return "SignatureMismatch";
    case NativeRtIftStatus::ScratchBudgetExceeded:   return "ScratchBudgetExceeded";
    case NativeRtIftStatus::LegacySbtRetired:        return "LegacySbtRetired";
    }
    return "Unknown";
}

NativeRtIftStatus NativeRtFnWhitelist::register_function(const gm_native_gpu_profile_t &gpu_profile,
                                                         const NativeRtCompiledFunction &fn) {
    if (!gpu_profile.is_gfx12 || gpu_profile.num_se == 0u || gpu_profile.num_cu == 0u)
        return NativeRtIftStatus::InvalidGpuProfile;
    if (fn.kind == NativeRtFnKind::None || fn.code_size_bytes == 0u)
        return NativeRtIftStatus::InvalidArg;
    if (fn.wave_size != 32u && fn.wave_size != 64u)
        return NativeRtIftStatus::WaveSizeMismatch;
    if (!gm_native_gfx12_elf_mach_valid(gpu_profile.is_gfx12, fn.elf_e_flags))
        return NativeRtIftStatus::InvalidElfMach;
    if (fn.code_va == 0ull || !is_aligned_u64(fn.code_va, GM_NATIVE_GFX12_CODE_ALIGN_BYTES))
        return NativeRtIftStatus::MisalignedCodeVa;
    if (!gm_native_va_is_canonical_48(fn.code_va))
        return NativeRtIftStatus::NonCanonicalVa;
    if (fn.code_size_bytes > std::numeric_limits<uint64_t>::max() - fn.code_va ||
        !gm_native_va_is_canonical_48(fn.code_va + fn.code_size_bytes - 1ull)) {
        return NativeRtIftStatus::NonCanonicalVa;
    }
    if (fn.max_vgprs == 0u || fn.max_vgprs > 256u || fn.max_sgprs == 0u || fn.max_sgprs > 128u)
        return NativeRtIftStatus::InvalidArg;
    if (by_va_.find(fn.code_va) != by_va_.end())
        return NativeRtIftStatus::DuplicateWhitelistVa;

    by_va_[fn.code_va] = fn;
    return NativeRtIftStatus::Ok;
}

const NativeRtCompiledFunction *NativeRtFnWhitelist::lookup(uint64_t code_va) const {
    auto it = by_va_.find(code_va);
    if (it == by_va_.end())
        return nullptr;
    return &it->second;
}

NativeRtIftStatus native_rt_ift_plan_table(const gm_native_gpu_profile_t &gpu_profile,
                                           const NativeRtFnWhitelist &whitelist,
                                           const NativeRtFnTablePlanRequest &req,
                                           NativeRtFnTablePlan &out_plan) {
    out_plan = {};
    if (!gpu_profile.is_gfx12 || gpu_profile.num_se == 0u || gpu_profile.num_cu == 0u)
        return NativeRtIftStatus::InvalidGpuProfile;
    if ((req.capability_flags & ~NATIVE_RT_IFT_CAP_KNOWN_MASK) != 0u)
        return NativeRtIftStatus::InvalidArg;
    if (req.caller_wave_size != 32u && req.caller_wave_size != 64u)
        return NativeRtIftStatus::WaveSizeMismatch;
    if (req.inline_threshold < kNativeRtIftMinInlineThreshold ||
        req.inline_threshold > kNativeRtIftMaxInlineThreshold) {
        return NativeRtIftStatus::InvalidThreshold;
    }
    if (req.slot_count == 0u || req.slot_count > kNativeRtFnMaxTableSlots)
        return NativeRtIftStatus::TableCountInvalid;

    const uint64_t packed_bytes =
        static_cast<uint64_t>(req.slot_count) * static_cast<uint64_t>(kNativeRtFnTableEntryBytes);
    if (req.table_capacity_bytes < packed_bytes)
        return NativeRtIftStatus::BufferTooSmall;
    if (req.table_gpu_va == 0ull || !is_aligned_u64(req.table_gpu_va, kNativeRtFnTableAlignBytes))
        return NativeRtIftStatus::MisalignedTableVa;
    if (!gm_native_va_is_canonical_48(req.table_gpu_va) ||
        packed_bytes > std::numeric_limits<uint64_t>::max() - req.table_gpu_va ||
        !gm_native_va_is_canonical_48(req.table_gpu_va + packed_bytes - 1ull)) {
        return NativeRtIftStatus::NonCanonicalVa;
    }

    const uint32_t aco_abi = derive_aco_call_abi(req.table_kind, req.allow_divergent_lanes);
    std::vector<NativeRtFnTableGpuEntry> entries(req.slot_count);
    std::memset(entries.data(), 0, entries.size() * sizeof(NativeRtFnTableGpuEntry));

    std::unordered_set<uint64_t> unique_vas;
    std::vector<uint64_t> unique_va_list;
    bool any_dynamic_or_recursive = false;
    uint32_t max_callee_scratch = 0u;

    for (const auto &b : req.bindings) {
        if (b.slot_index >= req.slot_count)
            return NativeRtIftStatus::SlotOutOfBounds;

        if (b.code_va == 0ull) {
            /* Explicit clear / unbound slot. */
            std::memset(&entries[b.slot_index], 0, sizeof(NativeRtFnTableGpuEntry));
            continue;
        }

        if (!is_aligned_u64(b.code_va, GM_NATIVE_GFX12_CODE_ALIGN_BYTES))
            return NativeRtIftStatus::MisalignedCodeVa;
        if (!gm_native_va_is_canonical_48(b.code_va))
            return NativeRtIftStatus::NonCanonicalVa;

        const NativeRtCompiledFunction *fn = whitelist.lookup(b.code_va);
        if (!fn)
            return NativeRtIftStatus::UnwhitelistedFunctionVa;

        if (!fn_kind_valid_for_table(req.table_kind, fn->kind))
            return NativeRtIftStatus::FunctionKindMismatch;
        if (b.expected_kind != NativeRtFnKind::None && b.expected_kind != fn->kind)
            return NativeRtIftStatus::FunctionKindMismatch;

        const uint32_t cap_bit = required_cap_bit_for_fn(fn->kind);
        if (cap_bit == 0u || (req.capability_flags & cap_bit) == 0u)
            return NativeRtIftStatus::CapabilityMismatch;

        if (fn->wave_size != req.caller_wave_size)
            return NativeRtIftStatus::WaveSizeMismatch;

        if (req.expected_signature_hash != 0u && fn->signature_hash != req.expected_signature_hash)
            return NativeRtIftStatus::SignatureMismatch;

        if (b.arg_buffer_va != 0ull) {
            if (!is_aligned_u64(b.arg_buffer_va, kNativeRtFnArgBufferAlignBytes))
                return NativeRtIftStatus::MisalignedArgBufferVa;
            if (!gm_native_va_is_canonical_48(b.arg_buffer_va))
                return NativeRtIftStatus::NonCanonicalVa;
            if (b.arg_buffer_bytes == 0u ||
                b.arg_buffer_bytes > std::numeric_limits<uint64_t>::max() - b.arg_buffer_va ||
                !gm_native_va_is_canonical_48(b.arg_buffer_va + b.arg_buffer_bytes - 1ull)) {
                return NativeRtIftStatus::InvalidArg;
            }
        } else if (b.arg_buffer_bytes != 0u) {
            return NativeRtIftStatus::MisalignedArgBufferVa;
        }

        NativeRtFnTableGpuEntry e{};
        e.code_va = fn->code_va;
        e.arg_buffer_va = b.arg_buffer_va;
        e.arg_buffer_bytes = b.arg_buffer_bytes;
        e.rsrc1 = fn->rsrc1;
        e.rsrc2 = fn->rsrc2;
        e.rsrc3 = fn->rsrc3;
        e.aco_call_abi_flags = aco_abi;
        e.fn_kind = static_cast<uint32_t>(fn->kind);
        e.wave_size = fn->wave_size;
        e.scratch_bytes_per_lane = fn->scratch_bytes_per_lane;
        e.slot_flags = NATIVE_RT_SLOT_FLAG_VALID |
                       (b.opaque_hint ? NATIVE_RT_SLOT_FLAG_OPAQUE : 0u) |
                       (b.arg_buffer_va != 0ull ? NATIVE_RT_SLOT_FLAG_HAS_ARG_BUF : 0u) |
                       (req.allow_divergent_lanes ? NATIVE_RT_SLOT_FLAG_DIVERGENT : 0u);
        e.signature_hash = fn->signature_hash;
        entries[b.slot_index] = e;
    }

    uint32_t bound_slots = 0u;
    for (const auto &e : entries) {
        if ((e.slot_flags & NATIVE_RT_SLOT_FLAG_VALID) == 0u)
            continue;
        ++bound_slots;
        const NativeRtCompiledFunction *fn = whitelist.lookup(e.code_va);
        if (!fn)
            return NativeRtIftStatus::UnwhitelistedFunctionVa;
        if (fn->uses_recursion || fn->is_dynamic_library)
            any_dynamic_or_recursive = true;
        if (fn->scratch_bytes_per_lane > max_callee_scratch)
            max_callee_scratch = fn->scratch_bytes_per_lane;
        if (unique_vas.insert(e.code_va).second)
            unique_va_list.push_back(e.code_va);
    }

    /* Dual-strategy dispatcher selection:
     *  - InlineSwitch when unique active functions <= inline_threshold and no force/recursion/dynlib.
     *  - AcoIndirectCall (aco_select_nir p_call / s_swappc_b64) otherwise. */
    const bool use_indirect =
        req.force_indirect || any_dynamic_or_recursive ||
        (unique_va_list.size() > req.inline_threshold);

    /* Combined GFX12 scratch budget (caller + worst-case callee + ACO call frame overhead). */
    const uint64_t call_overhead =
        (use_indirect && bound_slots > 0u) ? kNativeRtAcoCallFrameOverheadBytes : 0ull;
    const uint64_t combined_per_lane =
        static_cast<uint64_t>(req.caller_scratch_bytes_per_lane) +
        static_cast<uint64_t>(max_callee_scratch) +
        call_overhead;
    const uint64_t raw_per_wave = combined_per_lane * static_cast<uint64_t>(req.caller_wave_size);
    if (raw_per_wave > std::numeric_limits<uint32_t>::max())
        return NativeRtIftStatus::ScratchBudgetExceeded;

    const uint32_t aligned_per_wave =
        gm_native_align_scratch_bytes_per_wave(&gpu_profile, static_cast<uint32_t>(raw_per_wave));
    if (req.max_scratch_bytes_per_wave > 0u && aligned_per_wave > req.max_scratch_bytes_per_wave)
        return NativeRtIftStatus::ScratchBudgetExceeded;

    uint32_t tmpring_size = 0u;
    uint64_t scratch_pool_bytes = 0ull;
    if (!gm_native_derive_scratch_tmpring_size(&gpu_profile, gpu_profile.max_scratch_waves,
                                               aligned_per_wave, &tmpring_size,
                                               &scratch_pool_bytes)) {
        return NativeRtIftStatus::ScratchBudgetExceeded;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(packed_bytes), 0u);
    for (uint32_t i = 0u; i < req.slot_count; ++i) {
        encode_entry(entries[i], raw.data() + static_cast<size_t>(i) * kNativeRtFnTableEntryBytes);
    }

    out_plan.table_kind = req.table_kind;
    out_plan.strategy = use_indirect ? NativeRtFnDispatchStrategy::AcoIndirectCall
                                     : NativeRtFnDispatchStrategy::InlineSwitch;
    out_plan.aco_driver_attributes = aco_abi;
    out_plan.slot_count = req.slot_count;
    out_plan.bound_slot_count = bound_slots;
    out_plan.unique_function_count = static_cast<uint32_t>(unique_va_list.size());
    out_plan.caller_wave_size = req.caller_wave_size;
    out_plan.table_gpu_va = req.table_gpu_va;
    out_plan.table_packed_bytes = packed_bytes;
    out_plan.max_callee_scratch_per_lane = max_callee_scratch;
    out_plan.combined_scratch_bytes_per_wave = aligned_per_wave;
    out_plan.combined_tmpring_size = tmpring_size;
    out_plan.combined_scratch_pool_bytes = scratch_pool_bytes;
    if (!use_indirect)
        out_plan.inline_target_vas = std::move(unique_va_list);
    out_plan.packed_entries = std::move(entries);
    out_plan.packed_bytes = std::move(raw);
    return NativeRtIftStatus::Ok;
}

NativeRtIftStatus native_rt_ift_verify_packed_table(const NativeRtFnWhitelist &whitelist,
                                                    NativeRtFnTableKind table_kind,
                                                    uint32_t caller_wave_size,
                                                    const uint8_t *packed_bytes,
                                                    size_t packed_size,
                                                    uint32_t expected_slot_count) {
    if (!packed_bytes || expected_slot_count == 0u || expected_slot_count > kNativeRtFnMaxTableSlots)
        return NativeRtIftStatus::TableCountInvalid;
    if (caller_wave_size != 32u && caller_wave_size != 64u)
        return NativeRtIftStatus::WaveSizeMismatch;

    const size_t need =
        static_cast<size_t>(expected_slot_count) * static_cast<size_t>(kNativeRtFnTableEntryBytes);
    if (packed_size != need)
        return NativeRtIftStatus::BufferTooSmall;

    const uint32_t expected_base_abi =
        (table_kind == NativeRtFnTableKind::VisibleFunctionTable)
            ? kNativeRtAcoCallAbiRtRecursive
            : kNativeRtAcoCallAbiAhitIsec;

    for (uint32_t i = 0u; i < expected_slot_count; ++i) {
        NativeRtFnTableGpuEntry e{};
        decode_entry(packed_bytes + static_cast<size_t>(i) * kNativeRtFnTableEntryBytes, e);

        if ((e.slot_flags & NATIVE_RT_SLOT_FLAG_VALID) == 0u) {
            if (e.code_va != 0ull)
                return NativeRtIftStatus::InvalidArg;
            continue;
        }

        if (!is_aligned_u64(e.code_va, GM_NATIVE_GFX12_CODE_ALIGN_BYTES))
            return NativeRtIftStatus::MisalignedCodeVa;
        if (!gm_native_va_is_canonical_48(e.code_va))
            return NativeRtIftStatus::NonCanonicalVa;

        const NativeRtCompiledFunction *fn = whitelist.lookup(e.code_va);
        if (!fn)
            return NativeRtIftStatus::UnwhitelistedFunctionVa;
        if (!fn_kind_valid_for_table(table_kind, fn->kind) ||
            e.fn_kind != static_cast<uint32_t>(fn->kind)) {
            return NativeRtIftStatus::FunctionKindMismatch;
        }
        if (e.wave_size != caller_wave_size || fn->wave_size != caller_wave_size)
            return NativeRtIftStatus::WaveSizeMismatch;
        if ((e.aco_call_abi_flags & kNativeRtAcoFnAttribAbiMask) != expected_base_abi)
            return NativeRtIftStatus::FunctionKindMismatch;
        if (e.arg_buffer_va != 0ull) {
            if (!is_aligned_u64(e.arg_buffer_va, kNativeRtFnArgBufferAlignBytes))
                return NativeRtIftStatus::MisalignedArgBufferVa;
            if (!gm_native_va_is_canonical_48(e.arg_buffer_va) || e.arg_buffer_bytes == 0u)
                return NativeRtIftStatus::InvalidArg;
        }
    }
    return NativeRtIftStatus::Ok;
}

NativeRtIftStatus native_rt_reject_legacy_sbt(bool requested_legacy_sbt) {
    return requested_legacy_sbt ? NativeRtIftStatus::LegacySbtRetired : NativeRtIftStatus::Ok;
}

} // namespace gm::native
