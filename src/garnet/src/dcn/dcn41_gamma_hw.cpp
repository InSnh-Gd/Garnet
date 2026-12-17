// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_gamma_hw.cpp: DCN 4.1 MPCC_OGAM and CM_POST_CSC hardware controller.
//
// All kernel MMIO writes pass through dcn41_allow_write() and the Navi 44
// ODM_MEM_PWR_CTRL2 hazard guard. Does not acquire fbLock or busy-wait.

#include "dcn41_gamma_hw.hpp"

#ifdef KERNEL
#include <IOKit/IOLocks.h>
#include "dcn41_hazard_pure.h"
#include "dcn_internal.hpp"
#endif

namespace garnet {
namespace dcn {
namespace {

constexpr uint32_t kSeg2DppCm0CoefFormatOff = 0x0dc6u; // CM0_CM_COEF_FORMAT (stride 0x16b)

uint32_t cm_coef_format_off(uint32_t pipe) {
    return kSeg2DppCm0CoefFormatOff + pipe * DCN41_CM_POST_CSC_STRIDE;
}

void copy_bytes(void *dst, const void *src, size_t len) {
    uint8_t *d = static_cast<uint8_t *>(dst);
    const uint8_t *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0u; i < len; ++i) {
        d[i] = s[i];
    }
}

#ifdef KERNEL

uint32_t kernel_dcn_rd32(void *, uint32_t segIdx, uint32_t regOff) {
    if (!__atomic_load_n(&rdna4dcn::gDcn.armed, __ATOMIC_ACQUIRE) ||
        rdna4dcn::gDcn.dev == nullptr || segIdx >= DCN41_NUM_SEGS) {
        return 0xFFFFFFFFu;
    }
    if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, regOff)) {
        return 0xFFFFFFFFu;
    }
    const uint32_t absAddr = dcn41_abs_rd(&rdna4dcn::gDcn.d, regOff, segIdx);
    if (absAddr == DCN41_BAD_OFFSET) {
        return 0xFFFFFFFFu;
    }
    return rdna4dcn::dcn_rreg(&rdna4dcn::gDcn, absAddr);
}

bool kernel_dcn_wr32(void *, uint32_t segIdx, uint32_t regOff, uint32_t val) {
    if (!__atomic_load_n(&rdna4dcn::gDcn.armed, __ATOMIC_ACQUIRE) ||
        rdna4dcn::gDcn.dev == nullptr || segIdx >= DCN41_NUM_SEGS) {
        return false;
    }
    if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, regOff)) {
        return false;
    }
    if (!rdna4dcn::dcn_display_txn_ok("dcn-gamma")) {
        return false;
    }
    // dcn41_abs() is restricted to seg2; resolve seg1/2/3 via dcn41_abs_rd() then enforce dcn41_allow_write().
    const uint32_t absAddr = dcn41_abs_rd(&rdna4dcn::gDcn.d, regOff, segIdx);
    if (absAddr == DCN41_BAD_OFFSET) {
        return false;
    }
    if (!dcn41_allow_write(&rdna4dcn::gDcn.allow, absAddr, val, "dcn-gamma")) {
        return false;
    }
    amdgpu::WREG32(*rdna4dcn::gDcn.dev, absAddr, val);
    return true;
}

#endif  // KERNEL

DisplayGammaController gSharedGammaController;

}  // namespace

DisplayGammaController &sharedDisplayGammaController() {
    return gSharedGammaController;
}

void DisplayGammaController::lock() const {
#ifdef KERNEL
    IOLock *lk = __atomic_load_n(&fLock, __ATOMIC_ACQUIRE);
    if (lk == nullptr) {
        IOLock *fresh = IOLockAlloc();
        if (fresh != nullptr) {
            IOLock *expected = nullptr;
            if (__atomic_compare_exchange_n(&fLock, &expected, fresh, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                lk = fresh;
            } else {
                IOLockFree(fresh);
                lk = expected;
            }
        }
    }
    if (lk != nullptr) {
        IOLockLock(lk);
    }
#endif
}

void DisplayGammaController::unlock() const {
#ifdef KERNEL
    IOLock *lk = __atomic_load_n(&fLock, __ATOMIC_ACQUIRE);
    if (lk != nullptr) {
        IOLockUnlock(lk);
    }
#endif
}

void DisplayGammaController::setMmioOps(const GammaMmioOps &ops) {
    lock();
    fMmio = ops;
    unlock();
}

bool DisplayGammaController::hasMmioLocked() const {
    if (fMmio.read32 != nullptr && fMmio.write32 != nullptr) {
        return true;
    }
#ifdef KERNEL
    return __atomic_load_n(&rdna4dcn::gDcn.armed, __ATOMIC_ACQUIRE) &&
           rdna4dcn::gDcn.dev != nullptr;
#else
    return false;
#endif
}

uint32_t DisplayGammaController::rd32Locked(uint32_t segIdx, uint32_t regOff) const {
    if (fMmio.read32 != nullptr) {
        return fMmio.read32(fMmio.ctx, segIdx, regOff);
    }
#ifdef KERNEL
    return kernel_dcn_rd32(nullptr, segIdx, regOff);
#else
    (void)segIdx;
    (void)regOff;
    return 0xFFFFFFFFu;
#endif
}

bool DisplayGammaController::wr32Locked(uint32_t segIdx, uint32_t regOff, uint32_t val) const {
    if (fMmio.write32 != nullptr) {
        return fMmio.write32(fMmio.ctx, segIdx, regOff, val);
    }
#ifdef KERNEL
    return kernel_dcn_wr32(nullptr, segIdx, regOff, val);
#else
    (void)segIdx;
    (void)regOff;
    (void)val;
    return false;
#endif
}

dcn41_gamma_status_t DisplayGammaController::programOgamLocked(uint32_t pipe,
                                                               const dcn41_gamma_pwl_t &pwl) {
    if (!hasMmioLocked()) {
        return DCN41_GAMMA_ERR_HW_UNAVAILABLE;
    }

    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    const uint32_t ctrlOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_CONTROL);

    if (pwl.is_identity) {
        const uint32_t bypassVal = dcn41_gamma_make_ogam_control(true, 0u);
        if (!wr32Locked(DCN41_GAMMA_SEG3_IDX, ctrlOff, bypassVal)) {
            return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
        }
        st.bypass_switches++;
        st.ogam_updates++;
        return DCN41_GAMMA_OK;
    }

    // Ensure OGAM SRAM is powered on (clear PWR_FORCE, set PWR_DIS) and issue 2 readbacks
    // for SRAM wake-up settling without any unbounded busy-wait.
    const uint32_t pwrOff = dcn41_mpcc_mem_pwr_ctrl_off(pipe);
    uint32_t pwrVal = rd32Locked(DCN41_GAMMA_SEG3_IDX, pwrOff);
    if (pwrVal == 0xFFFFFFFFu) {
        pwrVal = 0u;
    }
    pwrVal &= ~DCN41_MPCC_OGAM_MEM_PWR_FORCE_MASK;
    pwrVal |= DCN41_MPCC_OGAM_MEM_PWR_DIS_BIT;
    if (!wr32Locked(DCN41_GAMMA_SEG3_IDX, pwrOff, pwrVal)) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }
    (void)rd32Locked(DCN41_GAMMA_SEG3_IDX, pwrOff);
    (void)rd32Locked(DCN41_GAMMA_SEG3_IDX, pwrOff);

    // Choose inactive bank (RAMA vs RAMB) from live hardware status for tear-free VUpdate flip.
    const uint32_t curCtrl = rd32Locked(DCN41_GAMMA_SEG3_IDX, ctrlOff);
    const uint8_t targetBank = dcn41_gamma_choose_inactive_ogam_bank(
        (curCtrl == 0xFFFFFFFFu) ? 0u : curCtrl);

    const uint32_t lutIdxOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_LUT_INDEX);
    const uint32_t lutDataOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_LUT_DATA);
    const uint32_t lutCtrlOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_LUT_CONTROL);

    if (pwl.channels_identical) {
        if (!wr32Locked(DCN41_GAMMA_SEG3_IDX, lutCtrlOff,
                        dcn41_gamma_make_lut_control(targetBank, DCN41_MPCC_OGAM_LUT_WRITE_MASK_ALL)) ||
            !wr32Locked(DCN41_GAMMA_SEG3_IDX, lutIdxOff, 0u)) {
            return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
        }
        for (uint32_t i = 0u; i < DCN41_GAMMA_PWL_ENTRIES; ++i) {
            if (!wr32Locked(DCN41_GAMMA_SEG3_IDX, lutDataOff, pwl.lut_data[0][i])) {
                return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
            }
        }
    } else {
        static const uint32_t kChanMasks[3] = {
            DCN41_MPCC_OGAM_LUT_WRITE_MASK_R,
            DCN41_MPCC_OGAM_LUT_WRITE_MASK_G,
            DCN41_MPCC_OGAM_LUT_WRITE_MASK_B,
        };
        for (uint32_t c = 0u; c < 3u; ++c) {
            if (!wr32Locked(DCN41_GAMMA_SEG3_IDX, lutCtrlOff,
                            dcn41_gamma_make_lut_control(targetBank, kChanMasks[c])) ||
                !wr32Locked(DCN41_GAMMA_SEG3_IDX, lutIdxOff, 0u)) {
                return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
            }
            for (uint32_t i = 0u; i < DCN41_GAMMA_PWL_ENTRIES; ++i) {
                if (!wr32Locked(DCN41_GAMMA_SEG3_IDX, lutDataOff, pwl.lut_data[c][i])) {
                    return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
                }
            }
        }
    }

    // Program PWL start/end/offset/region descriptors for the inactive bank.
    // Hardware channel order in register map is B, G, R; pwl array index is R=0, G=1, B=2.
    if (!wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_CNTL_B),
                    pwl.start_cntl[2]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_CNTL_G),
                    pwl.start_cntl[1]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_CNTL_R),
                    pwl.start_cntl[0]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_SLOPE_B),
                    pwl.start_slope[2]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_SLOPE_G),
                    pwl.start_slope[1]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_SLOPE_R),
                    pwl.start_slope[0]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_BASE_B),
                    pwl.start_base[2]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_BASE_G),
                    pwl.start_base[1]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_START_BASE_R),
                    pwl.start_base[0]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_END_CNTL1_B),
                    pwl.end_cntl1[2]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_END_CNTL2_B),
                    pwl.end_cntl2[2]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_END_CNTL1_G),
                    pwl.end_cntl1[1]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_END_CNTL2_G),
                    pwl.end_cntl2[1]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_END_CNTL1_R),
                    pwl.end_cntl1[0]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_END_CNTL2_R),
                    pwl.end_cntl2[0]) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_OFFSET_B), 0u) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_OFFSET_G), 0u) ||
        !wr32Locked(DCN41_GAMMA_SEG3_IDX,
                    dcn41_mpcc_ogam_bank_off(pipe, targetBank, DCN41_MPCC_OGAM_BANK_OFFSET_R), 0u)) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }

    for (uint32_t r = 0u; r < DCN41_GAMMA_REGION_REG_COUNT; ++r) {
        if (!wr32Locked(DCN41_GAMMA_SEG3_IDX,
                        dcn41_mpcc_ogam_bank_off(pipe, targetBank,
                                                 DCN41_MPCC_OGAM_BANK_REGION_0_1 + r),
                        pwl.region_regs[r])) {
            return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
        }
    }

    // Atomically flip MPCC_OGAM_SELECT to targetBank; hardware latches cleanly on VUpdate.
    const uint32_t enableVal = dcn41_gamma_make_ogam_control(false, targetBank);
    if (!wr32Locked(DCN41_GAMMA_SEG3_IDX, ctrlOff, enableVal)) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }

    st.active_ogam_bank = targetBank;
    st.ogam_updates++;
    return DCN41_GAMMA_OK;
}

dcn41_gamma_status_t DisplayGammaController::programCscLocked(uint32_t pipe,
                                                              const dcn41_csc_encoded_t &csc) {
    if (!hasMmioLocked()) {
        return DCN41_GAMMA_ERR_HW_UNAVAILABLE;
    }

    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    const uint32_t ctrlOff = dcn41_cm_post_csc_off(pipe, DCN41_CM_POST_CSC_REL_CONTROL);

    if (csc.is_identity) {
        if (!wr32Locked(DCN41_GAMMA_SEG2_IDX, ctrlOff, dcn41_gamma_make_csc_control(true, 0u))) {
            return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
        }
        st.bypass_switches++;
        st.csc_updates++;
        return DCN41_GAMMA_OK;
    }

    // Ensure S2.13 fixed-point coefficient format (bit 4 = 0) before enabling CM_POST_CSC.
    if (!wr32Locked(DCN41_GAMMA_SEG2_IDX, cm_coef_format_off(pipe), 0u)) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }

    const uint32_t curCtrl = rd32Locked(DCN41_GAMMA_SEG2_IDX, ctrlOff);
    const uint8_t targetBank = dcn41_gamma_choose_inactive_csc_bank(
        (curCtrl == 0xFFFFFFFFu) ? 0u : curCtrl);

    for (uint32_t k = 0u; k < DCN41_GAMMA_CSC_REG_COUNT; ++k) {
        if (!wr32Locked(DCN41_GAMMA_SEG2_IDX,
                        dcn41_cm_post_csc_bank_off(pipe, targetBank, k),
                        csc.regs[k])) {
            return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
        }
    }

    if (!wr32Locked(DCN41_GAMMA_SEG2_IDX, ctrlOff,
                    dcn41_gamma_make_csc_control(false, targetBank))) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }

    st.active_csc_bank = targetBank;
    st.csc_updates++;
    return DCN41_GAMMA_OK;
}

dcn41_gamma_status_t DisplayGammaController::programHdrMultLocked(uint32_t pipe,
                                                                  uint32_t multE6m12,
                                                                  bool clearCmBypass) {
    if (!hasMmioLocked()) {
        return DCN41_GAMMA_ERR_HW_UNAVAILABLE;
    }
    const uint32_t hdrOff = dcn41_cm_hdr_mult_off(pipe);
    uint32_t hdrVal = rd32Locked(DCN41_GAMMA_SEG2_IDX, hdrOff);
    if (hdrVal == 0xFFFFFFFFu) {
        hdrVal = 0u;
    }
    const uint32_t nextHdr = (hdrVal & ~DCN41_CM_HDR_MULT_MASK) | (multE6m12 & DCN41_CM_HDR_MULT_MASK);
    if (!wr32Locked(DCN41_GAMMA_SEG2_IDX, hdrOff, nextHdr)) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }
    if (clearCmBypass) {
        const uint32_t cmOff = dcn41_cm_control_off(pipe);
        const uint32_t cmCtl = rd32Locked(DCN41_GAMMA_SEG2_IDX, cmOff);
        if (cmCtl != 0xFFFFFFFFu && (cmCtl & DCN41_CM_CONTROL_BYPASS_BIT) != 0u) {
            if (!wr32Locked(DCN41_GAMMA_SEG2_IDX, cm_coef_format_off(pipe), 0u) ||
                !wr32Locked(DCN41_GAMMA_SEG2_IDX, cmOff, cmCtl & ~DCN41_CM_CONTROL_BYPASS_BIT)) {
                return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
            }
        }
    }
    return DCN41_GAMMA_OK;
}

dcn41_gamma_status_t DisplayGammaController::programHdr10PqScaleLocked(uint32_t pipe) {
    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    const uint32_t effRw = dcn41_hdr_refwhite_clamp(st.hdr10_ref_white_nits);
    if (effRw == DCN41_HDR_REFWHITE_DEFAULT_NITS) {
        st.hdr10_pq_scale_active = false;
        return forceBypassLocked(pipe);
    }
    if (!hasMmioLocked()) {
        st.hdr10_pq_scale_active = false;
        return DCN41_GAMMA_OK;
    }
    // Always keep CM_POST_CSC bypassed in wire-format HDR10 PQ mode so no stale SDR CSC applies.
    const uint32_t cscCtrlOff = dcn41_cm_post_csc_off(pipe, DCN41_CM_POST_CSC_REL_CONTROL);
    if (!wr32Locked(DCN41_GAMMA_SEG2_IDX, cscCtrlOff, dcn41_gamma_make_csc_control(true, 0u))) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }
    const dcn41_gamma_status_t bld =
        dcn41_gamma_build_hdr_pq_scale_pwl(effRw, st.hdr10_peak_nits, &fScratchPwl);
    if (bld != DCN41_GAMMA_OK) {
        return bld;
    }
    const dcn41_gamma_status_t res = programOgamLocked(pipe, fScratchPwl);
    if (res == DCN41_GAMMA_OK) {
        st.hdr10_pq_scale_active = !fScratchPwl.is_identity;
    }
    return res;
}

dcn41_gamma_status_t DisplayGammaController::programHdr10Fp16Locked(uint32_t pipe,
                                                                    dcn41_hdr_gamut_t gamut) {
    if (!hasMmioLocked()) {
        return DCN41_GAMMA_ERR_HW_UNAVAILABLE;
    }
    dcn41_gamma_status_t res = dcn41_csc_build_hdr_gamut(gamut, &fScratchCsc);
    if (res != DCN41_GAMMA_OK) return res;
    res = dcn41_gamma_build_pq_oetf_pwl(&fScratchPwl);
    if (res != DCN41_GAMMA_OK) return res;

    const uint32_t mult = dcn41_cm_hdr_mult_for_nits(fPipes[pipe].hdr10_ref_white_nits);
    res = programHdrMultLocked(pipe, mult, /*clearCmBypass=*/true);
    if (res != DCN41_GAMMA_OK) return res;
    res = programCscLocked(pipe, fScratchCsc);
    if (res != DCN41_GAMMA_OK) return res;
    fPipes[pipe].hdr10_pq_scale_active = false;
    return programOgamLocked(pipe, fScratchPwl);
}

dcn41_gamma_status_t DisplayGammaController::forceBypassLocked(uint32_t pipe) {
    if (!hasMmioLocked()) {
        return DCN41_GAMMA_OK;
    }
    const uint32_t ogamCtrlOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_CONTROL);
    const uint32_t cscCtrlOff = dcn41_cm_post_csc_off(pipe, DCN41_CM_POST_CSC_REL_CONTROL);
    bool ok = wr32Locked(DCN41_GAMMA_SEG3_IDX, ogamCtrlOff, dcn41_gamma_make_ogam_control(true, 0u));
    // Always bypass both blocks: after HPD the previous connector may have left the
    // CSC programmed even when this pipe has no valid CSC snapshot.
    ok = wr32Locked(DCN41_GAMMA_SEG2_IDX, cscCtrlOff, dcn41_gamma_make_csc_control(true, 0u)) && ok;
    if (!ok) {
        return DCN41_GAMMA_ERR_HW_WRITE_FAILED;
    }
    fPipes[pipe].bypass_switches++;
    return DCN41_GAMMA_OK;
}

dcn41_gamma_status_t DisplayGammaController::applyGammaTable(uint32_t pipe,
                                                             uint32_t channelCount,
                                                             uint32_t dataCount,
                                                             uint32_t dataWidth,
                                                             const void *data,
                                                             bool syncToVbl) {
    (void)syncToVbl;
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }

    const dcn41_gamma_status_t valid =
        dcn41_gamma_validate_table(channelCount, dataCount, dataWidth, data);
    if (valid != DCN41_GAMMA_OK) {
        return valid;
    }

    lock();
    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    if (st.hdr10_active) {
        st.hdr10_refusals++;
        unlock();
        return DCN41_GAMMA_ERR_HDR10_LOCKED;
    }

    const dcn41_gamma_status_t enc =
        dcn41_gamma_encode_table(channelCount, dataCount, dataWidth, data, &fScratchPwl);
    if (enc != DCN41_GAMMA_OK) {
        unlock();
        return enc;
    }

    const bool black = dcn41_gamma_pwl_is_black(&fScratchPwl);
    st.ogam_black = black;
    if (black) {
        // Honored while connected (intentional fade), but never retained as the
        // SDR snapshot that HPD/DPMS/S3 restores.
        st.black_fades++;
    } else {
        // Snapshot for atomic S3 resume restoration even if currently quiesced.
        copy_bytes(&st.last_pwl, &fScratchPwl, sizeof(dcn41_gamma_pwl_t));
        st.ogam_valid = true;
    }

    if (st.quiesced) {
        unlock();
        return DCN41_GAMMA_ERR_QUIESCED;
    }

    const dcn41_gamma_status_t hw = programOgamLocked(pipe, black ? fScratchPwl : st.last_pwl);
    unlock();
    return hw;
}

dcn41_gamma_status_t DisplayGammaController::applyClut(uint32_t pipe,
                                                       const dcn41_clut_entry_t *entries,
                                                       uint32_t entryCount) {
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }

    const dcn41_gamma_status_t valid = dcn41_gamma_validate_clut(entries, entryCount);
    if (valid != DCN41_GAMMA_OK) {
        return valid;
    }

    lock();
    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    if (st.hdr10_active) {
        st.hdr10_refusals++;
        unlock();
        return DCN41_GAMMA_ERR_HDR10_LOCKED;
    }

    const dcn41_gamma_status_t enc = dcn41_gamma_encode_clut(entries, entryCount, &fScratchPwl);
    if (enc != DCN41_GAMMA_OK) {
        unlock();
        return enc;
    }

    const bool black = dcn41_gamma_pwl_is_black(&fScratchPwl);
    st.ogam_black = black;
    if (black) {
        st.black_fades++;
    } else {
        copy_bytes(&st.last_pwl, &fScratchPwl, sizeof(dcn41_gamma_pwl_t));
        st.ogam_valid = true;
    }

    if (st.quiesced) {
        unlock();
        return DCN41_GAMMA_ERR_QUIESCED;
    }

    const dcn41_gamma_status_t hw = programOgamLocked(pipe, black ? fScratchPwl : st.last_pwl);
    unlock();
    return hw;
}

dcn41_gamma_status_t DisplayGammaController::applyPostCsc(uint32_t pipe,
                                                          const dcn41_csc_matrix_q16_t *matrix) {
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    if (matrix == nullptr) {
        return DCN41_GAMMA_ERR_NULL;
    }

    lock();
    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    if (st.hdr10_active) {
        st.hdr10_refusals++;
        unlock();
        return DCN41_GAMMA_ERR_HDR10_LOCKED;
    }

    const dcn41_gamma_status_t enc = dcn41_csc_encode_s3_13(matrix, &fScratchCsc);
    if (enc != DCN41_GAMMA_OK) {
        unlock();
        return enc;
    }

    const bool black = dcn41_csc_is_black(&fScratchCsc);
    st.csc_black = black;
    if (!black) {
        copy_bytes(&st.last_csc, &fScratchCsc, sizeof(dcn41_csc_encoded_t));
        st.csc_valid = true;
    }

    if (st.quiesced) {
        unlock();
        return DCN41_GAMMA_ERR_QUIESCED;
    }

    const dcn41_gamma_status_t hw = programCscLocked(pipe, black ? fScratchCsc : st.last_csc);
    unlock();
    return hw;
}

dcn41_gamma_status_t DisplayGammaController::setHdr10Active(uint32_t pipe, bool hdr10Active) {
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }

    lock();
    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    const bool wasHdr = st.hdr10_active;
    const bool wasFp16 = st.hdr10_fp16_active;
    st.hdr10_active = hdr10Active;
    if (!hdr10Active) {
        st.hdr10_fp16_active = false;
        st.hdr10_pq_scale_active = false;
    }

    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    if (!st.quiesced) {
        if (hdr10Active && (!wasHdr || (!st.hdr10_fp16_active && hasMmioLocked()))) {
            // Entering HDR10 (or re-enforcing after a modeset): bypass SDR OGAM/CSC at
            // 203 nits, or program the configured PQ-domain reference-white LUT.
            res = programHdr10PqScaleLocked(pipe);
        } else if (!hdr10Active && wasHdr) {
            if (wasFp16 && hasMmioLocked()) {
                res = programHdrMultLocked(pipe, DCN41_CM_HDR_MULT_ONE, /*clearCmBypass=*/false);
            }
            // Returning to SDR: restore the saved ColorSync/Night Shift LUT & CSC.
            // last_pwl/last_csc only ever hold non-black tables.
            if (res == DCN41_GAMMA_OK) {
                if (st.ogam_valid && hasMmioLocked()) {
                    res = programOgamLocked(pipe, st.last_pwl);
                } else {
                    res = forceBypassLocked(pipe);
                }
            }
            if (res == DCN41_GAMMA_OK && st.csc_valid && hasMmioLocked()) {
                res = programCscLocked(pipe, st.last_csc);
            }
            if (res == DCN41_GAMMA_OK) {
                st.ogam_black = false;
                st.csc_black = false;
            }
        }
    }
    unlock();
    return res;
}

dcn41_gamma_status_t DisplayGammaController::setHdr10RefWhiteForPipes(const uint32_t *pipes,
                                                                      uint32_t pipeCount,
                                                                      uint32_t refWhiteNits,
                                                                      uint32_t peakNits,
                                                                      bool applyHwNow) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        if (pipes[i] >= DCN41_GAMMA_MAX_PIPES) {
            return DCN41_GAMMA_ERR_BAD_PIPE;
        }
    }

    const uint32_t effRw = dcn41_hdr_refwhite_clamp(refWhiteNits);
    lock();
    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        bool dup = false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (pipes[j] == pipes[i]) { dup = true; break; }
        }
        if (dup) continue;
        const uint32_t p = pipes[i];
        dcn41_gamma_pipe_state_t &st = fPipes[p];
        st.hdr10_ref_white_nits = effRw;
        st.hdr10_peak_nits = peakNits;
        if (applyHwNow && !st.quiesced && st.hdr10_active && hasMmioLocked()) {
            const dcn41_gamma_status_t pr = st.hdr10_fp16_active
                ? programHdr10Fp16Locked(p, st.hdr10_gamut)
                : programHdr10PqScaleLocked(p);
            if (pr != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = pr;
        } else if (!st.hdr10_active) {
            st.hdr10_pq_scale_active = false;
        }
    }
    unlock();
    return res;
}

dcn41_gamma_status_t DisplayGammaController::setHdr10Fp16Mode(const uint32_t *pipes,
                                                              uint32_t pipeCount,
                                                              bool enable,
                                                              dcn41_hdr_gamut_t gamut) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        if (pipes[i] >= DCN41_GAMMA_MAX_PIPES) {
            return DCN41_GAMMA_ERR_BAD_PIPE;
        }
    }

    lock();
    const uint32_t leadPipe = pipes[0];
    if (enable && !fPipes[leadPipe].hdr10_active) {
        unlock();
        return DCN41_GAMMA_ERR_HDR10_LOCKED;
    }

    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        const uint32_t p = pipes[i];
        dcn41_gamma_pipe_state_t &st = fPipes[p];
        if (enable) {
            st.hdr10_active = true;
            st.hdr10_fp16_active = true;
            st.hdr10_gamut = gamut;
            if (!st.quiesced) {
                const dcn41_gamma_status_t pr = programHdr10Fp16Locked(p, gamut);
                if (pr != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = pr;
            }
        } else {
            const bool wasFp16 = st.hdr10_fp16_active;
            st.hdr10_fp16_active = false;
            if (!st.quiesced && wasFp16 && hasMmioLocked()) {
                const dcn41_gamma_status_t mr =
                    programHdrMultLocked(p, DCN41_CM_HDR_MULT_ONE, /*clearCmBypass=*/false);
                if (mr != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = mr;
                if (st.hdr10_active) {
                    const dcn41_gamma_status_t br = programHdr10PqScaleLocked(p);
                    if (br != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = br;
                } else {
                    st.hdr10_pq_scale_active = false;
                    dcn41_gamma_status_t sr = st.ogam_valid ? programOgamLocked(p, st.last_pwl)
                                                            : forceBypassLocked(p);
                    if (sr == DCN41_GAMMA_OK && st.csc_valid) {
                        sr = programCscLocked(p, st.last_csc);
                    }
                    if (sr != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = sr;
                }
            }
        }
    }
    unlock();
    return res;
}

dcn41_gamma_status_t DisplayGammaController::setHdr10Fp16Active(uint32_t pipe,
                                                                bool enable,
                                                                dcn41_hdr_gamut_t gamut) {
    return setHdr10Fp16Mode(&pipe, 1u, enable, gamut);
}

void DisplayGammaController::quiesceForS3(uint32_t pipe) {
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return;
    }
    lock();
    fPipes[pipe].quiesced = true;
    unlock();
}

void DisplayGammaController::quiesceAllForS3() {
    lock();
    for (uint32_t p = 0u; p < DCN41_GAMMA_MAX_PIPES; ++p) {
        fPipes[p].quiesced = true;
    }
    unlock();
}

dcn41_gamma_status_t DisplayGammaController::restorePipeAfterResume(uint32_t pipe) {
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }

    lock();
    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    st.quiesced = false;

    if (st.hdr10_active) {
        const dcn41_gamma_status_t res = st.hdr10_fp16_active
            ? programHdr10Fp16Locked(pipe, st.hdr10_gamut)
            : programHdr10PqScaleLocked(pipe);
        if (res == DCN41_GAMMA_OK) {
            st.s3_restores++;
        }
        unlock();
        return res;
    }

    // Start from clean BYPASS so the currently latched all-zero fade can never be
    // replayed, then restore the last valid non-black SDR state.
    dcn41_gamma_status_t res = forceBypassLocked(pipe);
    if (res == DCN41_GAMMA_OK && st.ogam_valid) {
        res = programOgamLocked(pipe, st.last_pwl);
    }
    if (res == DCN41_GAMMA_OK && st.csc_valid) {
        res = programCscLocked(pipe, st.last_csc);
    }
    if (res == DCN41_GAMMA_OK) {
        st.ogam_black = false;
        st.csc_black = false;
        st.s3_restores++;
    }
    unlock();
    return res;
}

dcn41_gamma_status_t DisplayGammaController::resetForHpdReconnect(uint32_t pipe) {
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }

    lock();
    dcn41_gamma_pipe_state_t &st = fPipes[pipe];
    // Clear whatever the old link left latched. Keep hdr10_active so PQ bypass or
    // linear-FP16 PQ OETF remains enforced; otherwise re-apply the last non-black SDR
    // state so a reconnect does not silently drop ColorSync/Night Shift.
    dcn41_gamma_status_t res = forceBypassLocked(pipe);
    if (res == DCN41_GAMMA_OK) {
        if (st.hdr10_active) {
            if (st.hdr10_fp16_active) {
                res = programHdr10Fp16Locked(pipe, st.hdr10_gamut);
            } else if (dcn41_hdr_refwhite_clamp(st.hdr10_ref_white_nits) !=
                       DCN41_HDR_REFWHITE_DEFAULT_NITS) {
                res = programHdr10PqScaleLocked(pipe);
            } else {
                st.hdr10_pq_scale_active = false;
            }
        } else {
            if (st.ogam_valid) {
                res = programOgamLocked(pipe, st.last_pwl);
            }
            if (res == DCN41_GAMMA_OK && st.csc_valid) {
                res = programCscLocked(pipe, st.last_csc);
            }
        }
    }
    if (res == DCN41_GAMMA_OK) {
        st.ogam_black = false;
        st.csc_black = false;
    }
    st.hpd_resets++;
    unlock();
    return res;
}

dcn41_gamma_status_t DisplayGammaController::applyGammaTableForPipes(const uint32_t *pipes,
                                                                     uint32_t pipeCount,
                                                                     uint32_t channelCount,
                                                                     uint32_t dataCount,
                                                                     uint32_t dataWidth,
                                                                     const void *data,
                                                                     bool syncToVbl) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        const dcn41_gamma_status_t st =
            applyGammaTable(pipes[i], channelCount, dataCount, dataWidth, data, syncToVbl);
        if (st != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = st;
    }
    return res;
}

dcn41_gamma_status_t DisplayGammaController::applyClutForPipes(const uint32_t *pipes,
                                                               uint32_t pipeCount,
                                                               const dcn41_clut_entry_t *entries,
                                                               uint32_t entryCount) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        const dcn41_gamma_status_t st = applyClut(pipes[i], entries, entryCount);
        if (st != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = st;
    }
    return res;
}

dcn41_gamma_status_t DisplayGammaController::stageDeferredSdrGammaForPipes(const uint32_t *pipes,
                                                                           uint32_t pipeCount,
                                                                           uint32_t channelCount,
                                                                           uint32_t dataCount,
                                                                           uint32_t dataWidth,
                                                                           const void *data) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        if (pipes[i] >= DCN41_GAMMA_MAX_PIPES) {
            return DCN41_GAMMA_ERR_BAD_PIPE;
        }
    }
    const dcn41_gamma_status_t valid =
        dcn41_gamma_validate_table(channelCount, dataCount, dataWidth, data);
    if (valid != DCN41_GAMMA_OK) {
        return valid;
    }

    lock();
    const dcn41_gamma_status_t enc =
        dcn41_gamma_encode_table(channelCount, dataCount, dataWidth, data, &fScratchPwl);
    if (enc != DCN41_GAMMA_OK) {
        unlock();
        return enc;
    }

    const bool black = dcn41_gamma_pwl_is_black(&fScratchPwl);
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        bool dup = false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (pipes[j] == pipes[i]) { dup = true; break; }
        }
        if (dup) continue;
        dcn41_gamma_pipe_state_t &st = fPipes[pipes[i]];
        st.ogam_black = black;
        if (black) {
            st.black_fades++;
        } else {
            copy_bytes(&st.last_pwl, &fScratchPwl, sizeof(dcn41_gamma_pwl_t));
            st.ogam_valid = true;
        }
    }
    unlock();
    return DCN41_GAMMA_OK;
}

dcn41_gamma_status_t DisplayGammaController::stageDeferredSdrClutForPipes(const uint32_t *pipes,
                                                                          uint32_t pipeCount,
                                                                          const dcn41_clut_entry_t *entries,
                                                                          uint32_t entryCount) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        if (pipes[i] >= DCN41_GAMMA_MAX_PIPES) {
            return DCN41_GAMMA_ERR_BAD_PIPE;
        }
    }
    const dcn41_gamma_status_t valid = dcn41_gamma_validate_clut(entries, entryCount);
    if (valid != DCN41_GAMMA_OK) {
        return valid;
    }

    lock();
    const dcn41_gamma_status_t enc = dcn41_gamma_encode_clut(entries, entryCount, &fScratchPwl);
    if (enc != DCN41_GAMMA_OK) {
        unlock();
        return enc;
    }

    const bool black = dcn41_gamma_pwl_is_black(&fScratchPwl);
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        bool dup = false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (pipes[j] == pipes[i]) { dup = true; break; }
        }
        if (dup) continue;
        dcn41_gamma_pipe_state_t &st = fPipes[pipes[i]];
        st.ogam_black = black;
        if (black) {
            st.black_fades++;
        } else {
            copy_bytes(&st.last_pwl, &fScratchPwl, sizeof(dcn41_gamma_pwl_t));
            st.ogam_valid = true;
        }
    }
    unlock();
    return DCN41_GAMMA_OK;
}

dcn41_gamma_status_t DisplayGammaController::setHdr10ActiveForPipes(const uint32_t *pipes,
                                                                    uint32_t pipeCount,
                                                                    bool hdr10Active) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    if (hdr10Active && pipeCount > 1u && pipes[0] < DCN41_GAMMA_MAX_PIPES) {
        lock();
        const uint32_t leadRw = fPipes[pipes[0]].hdr10_ref_white_nits;
        const uint32_t leadPeak = fPipes[pipes[0]].hdr10_peak_nits;
        for (uint32_t i = 1u; i < pipeCount; ++i) {
            const uint32_t p = pipes[i];
            if (p >= DCN41_GAMMA_MAX_PIPES || p == pipes[0]) continue;
            fPipes[p].hdr10_ref_white_nits = leadRw;
            fPipes[p].hdr10_peak_nits = leadPeak;
        }
        unlock();
    }
    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        const dcn41_gamma_status_t st = setHdr10Active(pipes[i], hdr10Active);
        if (st != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = st;
    }
    if (!hdr10Active && pipeCount > 1u && pipes[0] < DCN41_GAMMA_MAX_PIPES) {
        lock();
        const dcn41_gamma_pipe_state_t &lead = fPipes[pipes[0]];
        for (uint32_t i = 1u; i < pipeCount; ++i) {
            const uint32_t p = pipes[i];
            if (p >= DCN41_GAMMA_MAX_PIPES || p == pipes[0]) continue;
            dcn41_gamma_pipe_state_t &dst = fPipes[p];
            if (lead.ogam_valid && !dst.ogam_valid) {
                copy_bytes(&dst.last_pwl, &lead.last_pwl, sizeof(dcn41_gamma_pwl_t));
                dst.ogam_valid = true;
                if (!dst.quiesced && hasMmioLocked()) {
                    const dcn41_gamma_status_t pr = programOgamLocked(p, dst.last_pwl);
                    if (pr != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = pr;
                }
            }
            if (lead.csc_valid && !dst.csc_valid) {
                copy_bytes(&dst.last_csc, &lead.last_csc, sizeof(dcn41_csc_encoded_t));
                dst.csc_valid = true;
                if (!dst.quiesced && hasMmioLocked()) {
                    const dcn41_gamma_status_t pr = programCscLocked(p, dst.last_csc);
                    if (pr != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = pr;
                }
            }
        }
        unlock();
    }
    return res;
}

dcn41_gamma_status_t DisplayGammaController::syncTransitionForPipes(const uint32_t *pipes,
                                                                    uint32_t pipeCount,
                                                                    bool reconnect) {
    if (pipes == nullptr || pipeCount == 0u || pipeCount > DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    for (uint32_t i = 0u; i < pipeCount; ++i) {
        const dcn41_gamma_status_t st = reconnect ? resetForHpdReconnect(pipes[i])
                                                  : restorePipeAfterResume(pipes[i]);
        if (st != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = st;
    }
    return res;
}

dcn41_gamma_status_t DisplayGammaController::releaseOdmPartner(uint32_t partnerPipe) {
    if (partnerPipe >= DCN41_GAMMA_MAX_PIPES) {
        return DCN41_GAMMA_ERR_BAD_PIPE;
    }
    lock();
    dcn41_gamma_pipe_state_t &st = fPipes[partnerPipe];
    const bool wasFp16 = st.hdr10_fp16_active;
    st.hdr10_active = false;
    st.hdr10_fp16_active = false;
    st.hdr10_pq_scale_active = false;
    st.hdr10_ref_white_nits = DCN41_HDR_REFWHITE_DEFAULT_NITS;
    st.hdr10_peak_nits = 0u;
    st.ogam_valid = false;
    st.csc_valid = false;
    st.ogam_black = false;
    st.csc_black = false;
    dcn41_gamma_status_t res = DCN41_GAMMA_OK;
    if (!st.quiesced) {
        if (wasFp16 && hasMmioLocked()) {
            res = programHdrMultLocked(partnerPipe, DCN41_CM_HDR_MULT_ONE, /*clearCmBypass=*/false);
        }
        const dcn41_gamma_status_t bp = forceBypassLocked(partnerPipe);
        if (bp != DCN41_GAMMA_OK && res == DCN41_GAMMA_OK) res = bp;
    }
    unlock();
    return res;
}

bool DisplayGammaController::getPipeState(uint32_t pipe, dcn41_gamma_pipe_state_t *outState) const {
    if (pipe >= DCN41_GAMMA_MAX_PIPES || outState == nullptr) {
        return false;
    }
    lock();
    copy_bytes(outState, &fPipes[pipe], sizeof(dcn41_gamma_pipe_state_t));
    unlock();
    return true;
}

bool DisplayGammaController::getHdr10Flags(uint32_t pipe,
                                           bool *outHdr10Active,
                                           bool *outHdr10Fp16Active) const {
    if (pipe >= DCN41_GAMMA_MAX_PIPES) {
        return false;
    }
    lock();
    if (outHdr10Active) *outHdr10Active = fPipes[pipe].hdr10_active;
    if (outHdr10Fp16Active) *outHdr10Fp16Active = fPipes[pipe].hdr10_fp16_active;
    unlock();
    return true;
}

}  // namespace dcn
}  // namespace garnet
