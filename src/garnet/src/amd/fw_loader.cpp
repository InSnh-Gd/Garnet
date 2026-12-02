// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Firmware payload validation and lazy PSP staging for active RDNA4 ASICs.

#include "fw_loader.h"
#include "amdgpu_log.h"
#include "amdgpu_ucode_extract.h"
#include "../fw/fw_table.h"

#include <string.h>

namespace amdgpu {

namespace {

struct RequiredSpec {
    FwId        id;
    uint64_t    hostType;
    const char *label;
    uint32_t    reqCount;
    uint32_t    reqTypes[4];
};

bool has_type_in(const UcodePayload *arr, uint32_t n, uint32_t fwType) {
    for (uint32_t i = 0; i < n; ++i) {
        if (arr[i].fw_type == fwType) return true;
    }
    return false;
}

bool append_entry(FwLoaderState &dst, uint32_t fwType, const uint8_t *src, uint32_t size) {
    if (dst.count >= kFwLoaderMaxEntries || src == nullptr || size == 0u) return false;
    FwPayloadEntry &e = dst.entries[dst.count++];
    e.fw_type = fwType;
    e.src     = src;
    e.size    = size;
    e.mc      = 0;
    e.staged  = false;
    return true;
}

} // anonymous namespace

kern_return_t fw_loader_prepare(DeviceContext &dev, PSPContext &psp, FwLoaderState &state) {
    // Always clear state first so a failed re-prepare never leaks prior entries.
    state = FwLoaderState {};

    const RequiredSpec required[] = {
        { FwId::SMU,        0x100u + PSPGfxFwType::SMU, "smu", 1u,
          { PSPGfxFwType::SMU, 0u, 0u, 0u } },
        { FwId::GC_IMU,     kHostFwFile_IMU,            "imu", 2u,
          { PSPGfxFwType::IMU_I, PSPGfxFwType::IMU_D, 0u, 0u } },
        { FwId::GC_RLC,     kHostFwFile_RLC,            "rlc", 1u,
          { PSPGfxFwType::RLC_G, 0u, 0u, 0u } },
        { FwId::GC_PFP,     kHostFwFile_CP_PFP,         "pfp", 2u,
          { PSPGfxFwType::RS64_PFP, PSPGfxFwType::RS64_PFP_P0, 0u, 0u } },
        { FwId::GC_ME,      kHostFwFile_CP_ME,          "me",  2u,
          { PSPGfxFwType::RS64_ME, PSPGfxFwType::RS64_ME_P0, 0u, 0u } },
        { FwId::GC_MEC,     kHostFwFile_CP_MEC,         "mec", 3u,
          { PSPGfxFwType::RS64_MEC, PSPGfxFwType::RS64_MEC_P0, PSPGfxFwType::RS64_MEC_P1, 0u } },
        { FwId::GC_UNI_MES, kHostFwFile_MES_UNI,        "mes", 4u,
          { PSPGfxFwType::CP_MES, PSPGfxFwType::CP_MES_DATA,
            PSPGfxFwType::CP_MES_KIQ, PSPGfxFwType::MES_KIQ_STACK } },
        { FwId::SDMA,       kHostFwFile_SDMA,           "sdma", 1u,
          { PSPGfxFwType::SDMA_UCODE_TH0, 0u, 0u, 0u } },
    };

    FwLoaderState staged {};
    staged.dev = &dev;
    staged.psp = &psp;

    for (const RequiredSpec &spec : required) {
        const FwBlob *blob = fw_get(spec.id);
        if (!blob || !blob->data || blob->size == 0u) {
            UCODE_LOG("fw_loader: missing required blob %s", spec.label);
            return kIOReturnNotFound;
        }

        UcodePayload payloads[kMaxUcodePayloadsPerFile] = {};
        const uint32_t n = amdgpu_ucode_extract(spec.hostType, blob->data, blob->size, payloads);
        if (n == 0u || n > kMaxUcodePayloadsPerFile) {
            UCODE_LOG("fw_loader: %s (%s, %llu B) extract failed",
                      spec.label, blob->name ? blob->name : "?",
                      static_cast<unsigned long long>(blob->size));
            return kIOReturnBadArgument;
        }

        for (uint32_t r = 0; r < spec.reqCount; ++r) {
            if (!has_type_in(payloads, n, spec.reqTypes[r])) {
                UCODE_LOG("fw_loader: %s missing required sub-payload type %u",
                          spec.label, spec.reqTypes[r]);
                return kIOReturnBadArgument;
            }
        }

        for (uint32_t i = 0; i < n; ++i) {
            const UcodePayload &p = payloads[i];
            if (p.size_bytes == 0u || p.offset_bytes > blob->size ||
                p.size_bytes > blob->size - p.offset_bytes) {
                UCODE_LOG("fw_loader: %s payload type %u out of bounds", spec.label, p.fw_type);
                return kIOReturnBadArgument;
            }
            if (!append_entry(staged, p.fw_type, blob->data + p.offset_bytes, p.size_bytes)) {
                return kIOReturnNoSpace;
            }
        }
    }

    // Optional DCN 4.01 DMCUB firmware: invalid or missing blob is skipped non-fatally.
    if (const FwBlob *dmub = fw_get(FwId::DCN_DMUB); dmub && dmub->data && dmub->size > 0u) {
        UcodePayload dmubPayloads[kMaxUcodePayloadsPerFile] = {};
        const uint32_t n = amdgpu_ucode_extract(kHostFwFile_DCN_DMUB, dmub->data, dmub->size, dmubPayloads);
        if (n == 1u && dmubPayloads[0].fw_type == PSPGfxFwType::DMUB) {
            if (append_entry(staged, dmubPayloads[0].fw_type,
                             dmub->data + dmubPayloads[0].offset_bytes,
                             dmubPayloads[0].size_bytes)) {
                staged.dmubPresent = true;
            }
        }
    }

    // Optional VCN 5.0.0 firmware: emit per-instance payload types for discovered active instances.
    if (const FwBlob *vcn = fw_get(FwId::VCN); vcn && vcn->data && vcn->size > 0u) {
        VcnFirmware parsed {};
        if (vcn_firmware_parse(vcn->data, vcn->size, parsed)) {
            const uint32_t activeMask = dev.vcnDiscovery.activeMask;
            bool ok = true;
            if ((activeMask & (1u << 0)) != 0u) {
                ok = ok && append_entry(staged, PSPGfxFwType::VCN, parsed.payload, parsed.size);
            }
            if ((activeMask & (1u << 1)) != 0u) {
                ok = ok && append_entry(staged, PSPGfxFwType::VCN1, parsed.payload, parsed.size);
            }
            if (ok) {
                staged.vcnVersion = parsed.version;
            }
        }
    }

    staged.smuPresent  = true;
    staged.imuPresent  = true;
    staged.rlcPresent  = true;
    staged.cpPresent   = true;
    staged.mesPresent  = true;
    staged.sdmaPresent = true;

    // Reset PSP bump pointer only after all required payloads validate cleanly.
    psp.fwBufBumpOffset = 0;
    state = staged;

    UCODE_LOG("fw_loader: %u payloads ready (dmub=%d vcn=%#x)",
              state.count, state.dmubPresent ? 1 : 0, state.vcnVersion);
    return kIOReturnSuccess;
}

const FwPayloadEntry *fw_loader_find(const FwLoaderState &state, uint32_t fw_type) {
    for (uint32_t i = 0; i < state.count; ++i) {
        if (state.entries[i].fw_type == fw_type) return &state.entries[i];
    }
    return nullptr;
}

static kern_return_t fw_loader_get_payload_cb(void *rawCtx, uint32_t fw_type,
                                              uint64_t &out_bus, uint32_t &out_size) {
    auto *state = static_cast<FwLoaderState *>(rawCtx);
    if (!state || !state->dev || !state->psp) return kIOReturnUnsupported;
    FwPayloadEntry *found = nullptr;
    for (uint32_t i = 0; i < state->count; ++i) {
        if (state->entries[i].fw_type == fw_type) {
            found = &state->entries[i];
            break;
        }
    }
    if (!found || !found->src || found->size == 0u) return kIOReturnUnsupported;

    if (!found->staged) {
        uint64_t stagedMc = 0;
        const kern_return_t r = psp_fw_buf_stage(*state->dev, *state->psp, found->src, found->size, &stagedMc);
        if (r != kIOReturnSuccess) {
            UCODE_LOG("fw_loader: staging type %u (%u B) failed kr=%#x",
                      fw_type, found->size, static_cast<unsigned>(r));
            return r;
        }
        found->mc     = stagedMc;
        found->staged = true;
    }
    out_bus  = found->mc;
    out_size = found->size;
    return kIOReturnSuccess;
}

FirmwareLoader fw_loader_make(FwLoaderState &state) {
    FirmwareLoader loader {};
    loader.ctx = &state;
    loader.fn  = &fw_loader_get_payload_cb;
    return loader;
}

} // namespace amdgpu
