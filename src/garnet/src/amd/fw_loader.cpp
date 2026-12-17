// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Validates per-IP microcode blobs and builds a lazy PSP staging table.

#include "fw_loader.h"

#include "../fw/fw_table.h"
#include "amdgpu_log.h"
#include "amdgpu_ucode_extract.h"
#include "amdgpu_ucode_psp.h"

#include <IOKit/IOLib.h>
#include <string.h>

namespace amdgpu {

namespace {

bool append_entry(FwLoaderState &st, uint32_t fwType, const uint8_t *src, uint32_t size) {
    if (!src || size == 0u || st.count >= kFwLoaderMaxEntries) return false;
    for (uint32_t i = 0u; i < st.count; ++i) {
        if (st.entries[i].fwType == fwType) return false;
    }
    FwPayloadEntry &e = st.entries[st.count++];
    e.fwType = fwType;
    e.src    = src;
    e.size   = size;
    e.mc     = 0ull;
    e.staged = false;
    return true;
}

bool has_type(const FwLoaderState &st, uint32_t fwType) {
    for (uint32_t i = 0u; i < st.count; ++i) {
        if (st.entries[i].fwType == fwType) return true;
    }
    return false;
}

kern_return_t fetch_required_blob(FwId id, const FwBlob *&out) {
    const FwBlob *b = fw_get(id);
    if (!b || !b->data || b->size == 0u) {
        out = nullptr;
        return kIOReturnNotFound;
    }
    out = b;
    return kIOReturnSuccess;
}

bool extract_and_append(FwLoaderState &st, uint64_t hostFile, const FwBlob *blob) {
    UcodePayload payloads[kMaxUcodePayloadsPerFile] {};
    const uint32_t n = amdgpu_ucode_extract(hostFile, blob->data, blob->size, payloads);
    if (n == 0u) return false;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint64_t off = payloads[i].offset_bytes;
        const uint64_t sz  = payloads[i].size_bytes;
        if (sz == 0u || off > blob->size || sz > blob->size - off) return false;
        if (!append_entry(st, payloads[i].fw_type, blob->data + off, payloads[i].size_bytes)) {
            return false;
        }
    }
    return true;
}

kern_return_t loader_callback(void *ctx, uint32_t fwType, uint64_t &outBus, uint32_t &outSize) {
    auto *st = static_cast<FwLoaderState *>(ctx);
    if (!st || !st->dev || !st->psp) return kIOReturnUnsupported;
    for (uint32_t i = 0u; i < st->count; ++i) {
        FwPayloadEntry &e = st->entries[i];
        if (e.fwType != fwType) continue;
        if (e.staged) {
            outBus  = e.mc;
            outSize = e.size;
            return kIOReturnSuccess;
        }
        uint64_t mc = 0ull;
        const kern_return_t kr = psp_fw_buf_stage(*st->dev, *st->psp, e.src, e.size, &mc);
        if (kr != kIOReturnSuccess) return kr;
        e.mc     = mc;
        e.staged = true;
        outBus   = mc;
        outSize  = e.size;
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

} // namespace

kern_return_t fw_loader_prepare(DeviceContext &dev, PSPContext &psp, FwLoaderState &state) {
    bzero(&state, sizeof(state));
    struct ScopedFwState {
        FwLoaderState *ptr { static_cast<FwLoaderState *>(IOMalloc(sizeof(FwLoaderState))) };
        ~ScopedFwState() { if (ptr) IOFree(ptr, sizeof(FwLoaderState)); }
    } nextBuf;
    if (!nextBuf.ptr) return kIOReturnNoMemory;
    bzero(nextBuf.ptr, sizeof(FwLoaderState));
    FwLoaderState &next = *nextBuf.ptr;

    const FwBlob *bSmu = nullptr;
    const FwBlob *bImu = nullptr;
    const FwBlob *bRlc = nullptr;
    const FwBlob *bPfp = nullptr;
    const FwBlob *bMe  = nullptr;
    const FwBlob *bMec = nullptr;
    const FwBlob *bMes = nullptr;
    const FwBlob *bSdma = nullptr;

    if (fetch_required_blob(FwId::SMU, bSmu) != kIOReturnSuccess ||
        fetch_required_blob(FwId::GC_IMU, bImu) != kIOReturnSuccess ||
        fetch_required_blob(FwId::GC_RLC, bRlc) != kIOReturnSuccess ||
        fetch_required_blob(FwId::GC_PFP, bPfp) != kIOReturnSuccess ||
        fetch_required_blob(FwId::GC_ME, bMe) != kIOReturnSuccess ||
        fetch_required_blob(FwId::GC_MEC, bMec) != kIOReturnSuccess ||
        fetch_required_blob(FwId::GC_UNI_MES, bMes) != kIOReturnSuccess ||
        fetch_required_blob(FwId::SDMA, bSdma) != kIOReturnSuccess) {
        return kIOReturnNotFound;
    }

    // 1. SMU (common_firmware_header)
    if (bSmu->size < sizeof(common_firmware_header)) return kIOReturnBadArgument;
    common_firmware_header smuHdr {};
    memcpy(&smuHdr, bSmu->data, sizeof(smuHdr));
    if (smuHdr.header_size_bytes < sizeof(common_firmware_header) ||
        smuHdr.ucode_size_bytes == 0u ||
        smuHdr.ucode_array_offset_bytes < smuHdr.header_size_bytes ||
        smuHdr.ucode_array_offset_bytes > bSmu->size ||
        smuHdr.ucode_size_bytes > bSmu->size - smuHdr.ucode_array_offset_bytes) {
        return kIOReturnBadArgument;
    }
    if (!append_entry(next, PSPGfxFwType::SMU,
                      bSmu->data + smuHdr.ucode_array_offset_bytes,
                      smuHdr.ucode_size_bytes)) {
        return kIOReturnBadArgument;
    }
    next.smuPresent = true;

    // 2. IMU (requires both IRAM and DRAM parts)
    if (!extract_and_append(next, kHostFwFile_IMU, bImu) ||
        !has_type(next, PSPGfxFwType::IMU_I) ||
        !has_type(next, PSPGfxFwType::IMU_D)) {
        return kIOReturnBadArgument;
    }
    next.imuPresent = true;

    // 3. RLC (requires RLC_G; optional RLC_IRAM / tap delays / restore lists)
    if (!extract_and_append(next, kHostFwFile_RLC, bRlc) ||
        !has_type(next, PSPGfxFwType::RLC_G)) {
        return kIOReturnBadArgument;
    }
    next.rlcPresent = true;

    // 4. CP RS64 (PFP + ME + MEC code and data pairs)
    if (!extract_and_append(next, kHostFwFile_CP_PFP, bPfp) ||
        !has_type(next, PSPGfxFwType::RS64_PFP) ||
        !has_type(next, PSPGfxFwType::RS64_PFP_P0) ||
        !extract_and_append(next, kHostFwFile_CP_ME, bMe) ||
        !has_type(next, PSPGfxFwType::RS64_ME) ||
        !has_type(next, PSPGfxFwType::RS64_ME_P0) ||
        !extract_and_append(next, kHostFwFile_CP_MEC, bMec) ||
        !has_type(next, PSPGfxFwType::RS64_MEC) ||
        !has_type(next, PSPGfxFwType::RS64_MEC_P0) ||
        !has_type(next, PSPGfxFwType::RS64_MEC_P1)) {
        return kIOReturnBadArgument;
    }
    next.cpPresent = true;

    // 5. Unified MES (CP_MES + CP_MES_DATA + CP_MES_KIQ + MES_KIQ_STACK)
    if (!extract_and_append(next, kHostFwFile_MES_UNI, bMes) ||
        !has_type(next, PSPGfxFwType::CP_MES) ||
        !has_type(next, PSPGfxFwType::CP_MES_DATA) ||
        !has_type(next, PSPGfxFwType::CP_MES_KIQ) ||
        !has_type(next, PSPGfxFwType::MES_KIQ_STACK)) {
        return kIOReturnBadArgument;
    }
    next.mesPresent = true;

    // 6. SDMA v7 (SDMA_UCODE_TH0)
    if (!extract_and_append(next, kHostFwFile_SDMA, bSdma) ||
        !has_type(next, PSPGfxFwType::SDMA_UCODE_TH0)) {
        return kIOReturnBadArgument;
    }
    next.sdmaPresent = true;

    // 7. Optional DCN DMUB (validated by amdgpu_ucode_extract; ignored if absent or malformed)
    const FwBlob *bDmub = fw_get(FwId::DCN_DMUB);
    if (bDmub && bDmub->data && bDmub->size > 0u) {
        if (extract_and_append(next, kHostFwFile_DCN_DMUB, bDmub) &&
            has_type(next, PSPGfxFwType::DMUB)) {
            next.dmubPresent = true;
        }
    }

    // 8. Optional VCN 5.0.0 (populated per discovered active instance mask)
    const FwBlob *bVcn = fw_get(FwId::VCN);
    if (bVcn && bVcn->data && bVcn->size > 0u) {
        VcnFirmware vfw {};
        if (vcn_firmware_parse(bVcn->data, bVcn->size, vfw) && vfw.payload && vfw.size > 0u) {
            const uint8_t mask = dev.vcnDiscovery.activeMask;
            bool added = false;
            if ((mask & 0x1u) != 0u) {
                added |= append_entry(next, PSPGfxFwType::VCN, vfw.payload, vfw.size);
            }
            if ((mask & 0x2u) != 0u) {
                added |= append_entry(next, PSPGfxFwType::VCN1, vfw.payload, vfw.size);
            }
            if (added) {
                next.vcnPresent = true;
                next.vcnVersion = vfw.version;
            }
        }
    }

    // 9. Optional PSP Trusted Application container (psp_14_0_2_ta.bin / psp_14_0_3_ta.bin).
    // Validated fail-closed via signed $PS1 TOC extraction without blocking core GPU boot;
    // when absent or corrupt, psp.ta_fw_blob remains null so psp_ta_load() fails closed with kIOReturnNotFound.
    const uint8_t *validatedTaBlob     = nullptr;
    uint64_t       validatedTaBlobSize = 0ull;
    const FwBlob  *bPspTa              = fw_get(FwId::PSP_TA);
    if (bPspTa && bPspTa->data && bPspTa->size > 0u) {
        psp_ta::TaBinarySlice hdcpSlice {};
        psp_ta::TaBinarySlice dtmSlice {};
        const psp_ta::TaStatus hdcpSt = psp_ta::extract_ta_binary(
            bPspTa->data, bPspTa->size, psp_ta::TaFwType::Hdcp, hdcpSlice);
        const psp_ta::TaStatus dtmSt = psp_ta::extract_ta_binary(
            bPspTa->data, bPspTa->size, psp_ta::TaFwType::Dtm, dtmSlice);
        if (hdcpSt == psp_ta::TaStatus::Ok && hdcpSlice.valid()) {
            next.pspTaHdcpPresent = true;
            next.pspTaHdcpVersion = hdcpSlice.fw_version;
        }
        if (dtmSt == psp_ta::TaStatus::Ok && dtmSlice.valid()) {
            next.pspTaDtmPresent = true;
            next.pspTaDtmVersion = dtmSlice.fw_version;
        }
        if (next.pspTaHdcpPresent || next.pspTaDtmPresent) {
            next.pspTaPresent   = true;
            validatedTaBlob     = bPspTa->data;
            validatedTaBlobSize = bPspTa->size;
        }
    }

    // Commit atomically and reset the PSP staging bump pointer for fresh lazy staging.
    next.dev = &dev;
    next.psp = &psp;
    psp.fwBufBumpOffset = 0ull;
    psp.ta_fw_blob      = validatedTaBlob;
    psp.ta_fw_blob_size = validatedTaBlobSize;
    state = next;
    return kIOReturnSuccess;
}

const FwPayloadEntry *fw_loader_find(const FwLoaderState &state, uint32_t fwType) {
    for (uint32_t i = 0u; i < state.count; ++i) {
        if (state.entries[i].fwType == fwType) return &state.entries[i];
    }
    return nullptr;
}

FirmwareLoader fw_loader_make(FwLoaderState &state) {
    FirmwareLoader fl {};
    fl.ctx = &state;
    fl.fn  = &loader_callback;
    return fl;
}

} // namespace amdgpu
