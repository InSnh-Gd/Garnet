//
//  cold_post_pure.h — Cold-POST orchestration, VBIOS integrity checks,
//  and AtomBIOS register-access safety predicates.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "atom_exec.h"
#include "dcn/dcn41_hazard_pure.h"
#include "vbios_rom.h"

namespace amdgpu {

// DCN41 ODM_MEM_PWR_CTRL2 read/write hazard register — never accessed by cold POST.
constexpr uint32_t kColdPostHazardRegDword = rdna4dcn_hazard::kAbsOdmMemPwrCtrl2;
// Upper dword bound for direct/indexed AtomBIOS MMIO register accesses (16-bit reg + 16-bit regBlock).
constexpr uint32_t kColdPostDefaultMaxRegDword = 0x20000u;

// Strict opt-in boot-arg gate for executing AtomBIOS asic_init on un-POSTed secondary GPUs.
constexpr bool cold_post_opt_in(bool present, uint32_t value) {
    return present && value == 1u;
}

// Pure register-access bounds & hazard-deny guard for AtomBIOS bytecode execution.
constexpr bool cold_post_reg_access_allowed(uint32_t regDword,
                                            bool /*isWrite*/,
                                            uint32_t maxRegDword = kColdPostDefaultMaxRegDword,
                                            uint32_t denyRegDword = kColdPostHazardRegDword) {
    if (maxRegDword != 0u && regDword >= maxRegDword) return false;
    if (denyRegDword != 0u && regDword == denyRegDword) return false;
    return true;
}

// Compute 8-bit Option ROM checksum over the legacy header-declared block (hdr[2] * 512 bytes).
// Returns true iff length covers the legacy block and the byte sum wraps to 0.
inline bool vbios_legacy_rom_checksum_ok(const uint8_t *image, size_t length) {
    if (!image || length < 512u) return false;
    if (image[0] != 0x55u || image[1] != 0xAAu) return false;
    const size_t legacyLen = static_cast<size_t>(image[2]) * 512u;
    if (legacyLen < 512u || legacyLen > length) return false;
    uint8_t sum = 0u;
    for (size_t i = 0u; i < legacyLen; ++i) {
        sum = static_cast<uint8_t>(sum + image[i]);
    }
    return sum == 0u;
}

// Validate a VBIOS image with optional strict legacy Option ROM checksum enforcement.
// Note: ACPI VFCT images may carry firmware-patched runtime tables whose legacy 8-bit sum
// is not recomputed; PCI Expansion ROM / flash reads can request requireLegacyChecksum = true.
inline bool vbios_validate_with_checksum(const uint8_t *image,
                                         size_t length,
                                         const VbiosPciIdentity *expectedPci,
                                         bool requireLegacyChecksum,
                                         VbiosInfo &outInfo) {
    if (!vbios_validate(image, length, expectedPci, outInfo)) return false;
    if (requireLegacyChecksum && !vbios_legacy_rom_checksum_ok(image, outInfo.imageSize)) {
        outInfo = {};
        return false;
    }
    return true;
}

enum class ColdPostStatus : uint8_t {
    AlreadyPostedGop     = 0,
    ColdPosted           = 1,
    UnpostedSkipped      = 2,
    IndeterminateSkipped = 3,
    EarlyReadyTimeout    = 4,
    VbiosAcquireFailed   = 5,
    VbiosInvalid         = 6,
    AsicInitFailed       = 7,
    NullArgument         = 8,
};

constexpr const char *cold_post_status_name(ColdPostStatus st) {
    switch (st) {
    case ColdPostStatus::AlreadyPostedGop:     return "already-posted-gop";
    case ColdPostStatus::ColdPosted:           return "cold-posted";
    case ColdPostStatus::UnpostedSkipped:      return "unposted-skipped";
    case ColdPostStatus::IndeterminateSkipped: return "indeterminate";
    case ColdPostStatus::EarlyReadyTimeout:    return "early-ready-timeout";
    case ColdPostStatus::VbiosAcquireFailed:   return "vbios-acquire-failed";
    case ColdPostStatus::VbiosInvalid:         return "vbios-invalid";
    case ColdPostStatus::AsicInitFailed:       return "asic-init-failed";
    case ColdPostStatus::NullArgument:         return "null-argument";
    }
    return "unknown";
}

constexpr const char *cold_post_ioreg_value(ColdPostStatus st) {
    switch (st) {
    case ColdPostStatus::AlreadyPostedGop:     return "gop";
    case ColdPostStatus::ColdPosted:           return "cold-posted";
    case ColdPostStatus::UnpostedSkipped:      return "unposted-skipped";
    case ColdPostStatus::IndeterminateSkipped: return "indeterminate";
    default:                                   return "cold-post-failed";
    }
}

constexpr bool cold_post_is_fatal(ColdPostStatus st) {
    return st == ColdPostStatus::EarlyReadyTimeout ||
           st == ColdPostStatus::VbiosAcquireFailed ||
           st == ColdPostStatus::VbiosInvalid ||
           st == ColdPostStatus::AsicInitFailed ||
           st == ColdPostStatus::NullArgument;
}

struct ColdPostReport {
    ColdPostStatus    status        { ColdPostStatus::NullArgument };
    VbiosSource       vbiosSource   { VbiosSource::None };
    EarlyReadyResult  earlyReady    {};
    VbiosPostDecision postDecision  { VbiosPostDecision::Indeterminate };
    AtomExecResult    atomResult    {};
    VbiosInfo         vbiosInfo     {};
    size_t            vbiosSize     { 0u };
    uint32_t          scratch7Dword { 0u };
    uint32_t          scratch7Pre   { 0u };
    uint32_t          scratch7Post  { 0u };
    uint32_t          vramMBPre     { 0u };
    uint32_t          vramMBPost    { 0u };
    bool              hasVbiosInfo  { false };
};

struct ColdPostPlan {
    EarlyReadyOps        earlyOps              {};
    VbiosAcquireSources  vbiosSources          {};
    AtomHwOps            atomOps               {};
    VbiosPciIdentity     pciId                 {};
    void                *probeCtx              { nullptr };
    uint32_t           (*read_reg32)(void *ctx, uint32_t regDword) { nullptr };
    uint32_t             nbioBase1             { 0u };
    uint32_t             memsizeDword          { kRccConfigMemsizeDword };
    bool                 anyOtgActive          { false };
    bool                 consoleFbLocated      { false };
    bool                 optInColdPost         { false };
    bool                 skipEarlyReadyPoll    { false };
    bool                 requireLegacyChecksum { false };
    uint32_t             earlyTimeoutMs        { kEarlyReadyTimeoutMs };
    uint32_t             earlyPollMs           { kEarlyReadyPollMs };
    uint32_t             maxSteps              { kAtomDefaultMaxSteps };
    uint32_t             maxRegDword           { kColdPostDefaultMaxRegDword };
    uint32_t             denyRegDword          { kColdPostHazardRegDword };
};

// Pure end-to-end secondary GPU cold-POST orchestrator:
//   1. Bounded MP0_SMN_C2PMSG_33 + RCC_CONFIG_MEMSIZE readiness poll.
//   2. Conservative need_post() check (BIOS_SCRATCH_7 bit 9, active OTG, console FB).
//   3. VBIOS waterfall acquisition (VFCT -> Expansion ROM -> SMUIO MMIO) + validation.
//   4. Opt-in bounded AtomBIOS asic_init execution with register-access bounds enforcement.
// Caller supplies pre-allocated romBuf (at least kVbiosMinBytes) and AtomVm scratchpad.
inline ColdPostReport cold_post_execute(const ColdPostPlan &plan,
                                        AtomVm &vm,
                                        uint8_t *romBuf,
                                        size_t romCap) {
    ColdPostReport rep {};
    if (!romBuf || romCap < kVbiosMinBytes || !plan.read_reg32) {
        rep.status = ColdPostStatus::NullArgument;
        return rep;
    }

    // 1. Bounded early PSP bootloader + VRAM readiness poll.
    if (!plan.skipEarlyReadyPoll) {
        rep.earlyReady = vbios_wait_early_ready(plan.earlyOps, plan.earlyTimeoutMs, plan.earlyPollMs);
        rep.vramMBPre = rep.earlyReady.vramMB;
        rep.vramMBPost = rep.earlyReady.vramMB;
        if (!rep.earlyReady.ready) {
            rep.status = ColdPostStatus::EarlyReadyTimeout;
            return rep;
        }
    } else {
        rep.vramMBPre = plan.read_reg32(plan.probeCtx, plan.memsizeDword);
        rep.vramMBPost = rep.vramMBPre;
    }

    // 2. Initial conservative POST probe before touching VBIOS fallback sources.
    rep.scratch7Dword = vbios_resolve_scratch7_dword(nullptr, plan.nbioBase1);
    rep.scratch7Pre = plan.read_reg32(plan.probeCtx, rep.scratch7Dword);
    rep.scratch7Post = rep.scratch7Pre;

    VbiosPostProbe probe { rep.scratch7Pre, rep.vramMBPre, plan.anyOtgActive, plan.consoleFbLocated };
    rep.postDecision = vbios_evaluate_post(probe);
    if (rep.postDecision == VbiosPostDecision::AlreadyPostedGop) {
        rep.status = ColdPostStatus::AlreadyPostedGop;
        return rep;
    }
    if (rep.postDecision == VbiosPostDecision::Indeterminate) {
        rep.status = ColdPostStatus::IndeterminateSkipped;
        return rep;
    }

    // 3. Acquire and validate VBIOS via waterfall: VFCT -> PCI Expansion ROM -> SMUIO MMIO.
    size_t romSize = 0u;
    VbiosInfo info {};
    const VbiosSource src = vbios_acquire(plan.vbiosSources, plan.pciId, romBuf, romCap, romSize, info);
    rep.vbiosSource = src;
    if (src == VbiosSource::None || romSize == 0u) {
        if (!plan.optInColdPost) {
            rep.status = ColdPostStatus::UnpostedSkipped;
            return rep;
        }
        rep.status = ColdPostStatus::VbiosAcquireFailed;
        return rep;
    }

    if (plan.requireLegacyChecksum && src != VbiosSource::Vfct &&
        !vbios_legacy_rom_checksum_ok(romBuf, romSize)) {
        rep.status = ColdPostStatus::VbiosInvalid;
        return rep;
    }

    rep.vbiosInfo = info;
    rep.vbiosSize = romSize;
    rep.hasVbiosInfo = true;

    // Re-evaluate scratch7 if VBIOS firmware_info specifies a different scratch base.
    const uint32_t romScratch7 = vbios_resolve_scratch7_dword(&info, plan.nbioBase1);
    if (romScratch7 != rep.scratch7Dword) {
        rep.scratch7Dword = romScratch7;
        rep.scratch7Pre = plan.read_reg32(plan.probeCtx, rep.scratch7Dword);
        rep.scratch7Post = rep.scratch7Pre;
        probe.biosScratch7 = rep.scratch7Pre;
        rep.postDecision = vbios_evaluate_post(probe);
        if (rep.postDecision == VbiosPostDecision::AlreadyPostedGop) {
            rep.status = ColdPostStatus::AlreadyPostedGop;
            return rep;
        }
        if (rep.postDecision == VbiosPostDecision::Indeterminate) {
            rep.status = ColdPostStatus::IndeterminateSkipped;
            return rep;
        }
    }

    if (!plan.optInColdPost) {
        rep.status = ColdPostStatus::UnpostedSkipped;
        return rep;
    }

    // 4. Execute bounded AtomBIOS asic_init with register-access bounds enforcement.
    struct BoundedAtomCtx {
        AtomHwOps inner;
        uint32_t  maxRegDword;
        uint32_t  denyRegDword;
    } boundedCtx { plan.atomOps, plan.maxRegDword, plan.denyRegDword };

    AtomHwOps guardedOps = plan.atomOps;
    guardedOps.ctx = &boundedCtx;
    guardedOps.maxRegDword = plan.maxRegDword;
    guardedOps.reg_allowed = [](void *c, uint32_t regDword, bool isWrite) -> bool {
        const auto *b = static_cast<const BoundedAtomCtx *>(c);
        if (!cold_post_reg_access_allowed(regDword, isWrite, b->maxRegDword, b->denyRegDword)) {
            return false;
        }
        if (b->inner.reg_allowed) {
            return b->inner.reg_allowed(b->inner.ctx, regDword, isWrite);
        }
        return true;
    };
    guardedOps.reg_read32 = plan.atomOps.reg_read32
        ? +[](void *c, uint32_t r) -> uint32_t {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              return b->inner.reg_read32(b->inner.ctx, r);
          }
        : nullptr;
    guardedOps.reg_write32 = plan.atomOps.reg_write32
        ? +[](void *c, uint32_t r, uint32_t v) {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              b->inner.reg_write32(b->inner.ctx, r, v);
          }
        : nullptr;
    guardedOps.ind_read32 = plan.atomOps.ind_read32
        ? +[](void *c, uint32_t ir, uint32_t iv) -> uint32_t {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              return b->inner.ind_read32(b->inner.ctx, ir, iv);
          }
        : nullptr;
    guardedOps.ind_write32 = plan.atomOps.ind_write32
        ? +[](void *c, uint32_t ir, uint32_t iv, uint32_t v) {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              b->inner.ind_write32(b->inner.ctx, ir, iv, v);
          }
        : nullptr;
    guardedOps.pll_read32 = plan.atomOps.pll_read32
        ? +[](void *c, uint32_t idx) -> uint32_t {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              return b->inner.pll_read32(b->inner.ctx, idx);
          }
        : nullptr;
    guardedOps.pll_write32 = plan.atomOps.pll_write32
        ? +[](void *c, uint32_t idx, uint32_t v) {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              b->inner.pll_write32(b->inner.ctx, idx, v);
          }
        : nullptr;
    guardedOps.mc_read32 = plan.atomOps.mc_read32
        ? +[](void *c, uint32_t idx) -> uint32_t {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              return b->inner.mc_read32(b->inner.ctx, idx);
          }
        : nullptr;
    guardedOps.mc_write32 = plan.atomOps.mc_write32
        ? +[](void *c, uint32_t idx, uint32_t v) {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              b->inner.mc_write32(b->inner.ctx, idx, v);
          }
        : nullptr;
    guardedOps.pci_read32 = plan.atomOps.pci_read32
        ? +[](void *c, uint32_t off) -> uint32_t {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              return b->inner.pci_read32(b->inner.ctx, off);
          }
        : nullptr;
    guardedOps.pci_write32 = plan.atomOps.pci_write32
        ? +[](void *c, uint32_t off, uint32_t v) {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              b->inner.pci_write32(b->inner.ctx, off, v);
          }
        : nullptr;
    guardedOps.delay_us = plan.atomOps.delay_us
        ? +[](void *c, uint32_t us) {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              b->inner.delay_us(b->inner.ctx, us);
          }
        : nullptr;
    guardedOps.delay_ms = plan.atomOps.delay_ms
        ? +[](void *c, uint32_t ms) {
              const auto *b = static_cast<const BoundedAtomCtx *>(c);
              b->inner.delay_ms(b->inner.ctx, ms);
          }
        : nullptr;

    rep.atomResult = atom_exec_asic_init(vm, romBuf, romSize, true, guardedOps, plan.maxSteps);
    if (rep.atomResult.status != AtomStatus::Ok) {
        rep.status = ColdPostStatus::AsicInitFailed;
        return rep;
    }

    rep.scratch7Post = plan.read_reg32(plan.probeCtx, rep.scratch7Dword);
    const uint32_t vramPost = plan.read_reg32(plan.probeCtx, plan.memsizeDword);
    if (vramPost != 0u && vramPost != 0xFFFFFFFFu) {
        rep.vramMBPost = vramPost;
    }
    rep.status = ColdPostStatus::ColdPosted;
    return rep;
}

} // namespace amdgpu
