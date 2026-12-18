// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Copyright (c) Advanced Micro Devices, Inc. (Linux psp_gfx_if.h / ta_hdcp_if.h / ta_dtm_if.h).
//
// Freestanding AMD PSP v14.0.2 (Navi 44) and v14.0.3 (Navi 48) Trusted Application (TA)
// container parser, ring command builders (LOAD_TA / INVOKE_CMD / UNLOAD_TA),
// shared-memory alignment validation, and session lifecycle tracker.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace amdgpu {
namespace psp_ta {

// ---- PSP Ring Command & Response Layout Constants (psp_gfx_if.h) ----

constexpr uint32_t kPspGfxCmdRespSize    = 1024u;
constexpr uint32_t kPspGfxHeaderBytes    = 28u;
constexpr uint32_t kPspGfxCmdPayloadSize = 836u;
constexpr uint32_t kPspGfxRespOffset     = 864u;
constexpr uint32_t kPspGfxRespBytes      = 160u;
constexpr uint32_t kPspGfxRespSessionOff = kPspGfxRespOffset + 4u;
constexpr uint32_t kPspGfxMaxBufDescs    = 4u;

constexpr uint32_t kGfxCmdIdLoadTa       = 0x00000001u;
constexpr uint32_t kGfxCmdIdUnloadTa     = 0x00000002u;
constexpr uint32_t kGfxCmdIdInvokeCmd    = 0x00000003u;

// ---- Shared-Memory & Binary Staging Constraints ----

constexpr uint32_t kTaBufAlignBytes      = 4096u;
constexpr uint32_t kTaMinSignedBinBytes  = 516u;       // 256 B $PS1 hdr + >= 4 B code + >= 256 B sig
constexpr uint32_t kTaMaxSignedBinBytes  = 1024u * 1024u;
constexpr uint32_t kTaHdcpSharedMemBytes = 16u * 1024u; // PSP_HDCP_SHARED_MEM_SIZE
constexpr uint32_t kTaDtmSharedMemBytes  = 16u * 1024u; // PSP_DTM_SHARED_MEM_SIZE
constexpr uint32_t kTaMinSharedMemBytes  = 4u * 1024u;
constexpr uint32_t kTaMaxSharedMemBytes  = 1024u * 1024u;

// AMD PSP signed firmware header constants ($PS1 at +0x10, size_signed at +0x14, is_signed at +0x30).
constexpr uint32_t kPspSignedHeaderBytes = 256u;
constexpr uint32_t kPspMinSigBytes       = 256u;
constexpr uint32_t kPspSignedMagicOff    = 0x10u;
constexpr uint32_t kPspSignedSizeOff     = 0x14u;
constexpr uint32_t kPspSignedFlagOff     = 0x30u;
constexpr uint32_t kPspSignedMagicPs1    = 0x31535024u; // "$PS1" little-endian

constexpr uint32_t kMaxTaTocEntries      = 16u;
constexpr uint32_t kMaxTaSlots           = 8u;

// ---- Policy Helper (garnet-hdcp=0 explicit kill-switch) ----

constexpr bool hdcp_policy_enabled(bool arg_present, uint32_t arg_value) {
    return !arg_present || arg_value != 0u;
}

// ---- TA Firmware Type IDs (matches enum ta_fw_type in amdgpu_ucode_psp.h) ----

enum class TaFwType : uint32_t {
    Unknown       = 0u,
    Asd           = 1u, // TA_FW_TYPE_PSP_ASD
    Xgmi          = 2u, // TA_FW_TYPE_PSP_XGMI
    Ras           = 3u, // TA_FW_TYPE_PSP_RAS
    Hdcp          = 4u, // TA_FW_TYPE_PSP_HDCP
    Dtm           = 5u, // TA_FW_TYPE_PSP_DTM
    Rap           = 6u, // TA_FW_TYPE_PSP_RAP
    SecureDisplay = 7u, // TA_FW_TYPE_PSP_SECUREDISPLAY
    XgmiAux       = 8u, // TA_FW_TYPE_PSP_XGMI_AUX
    MaxIndex      = 9u,
};

constexpr bool is_known_ta_type(TaFwType t) {
    const uint32_t v = static_cast<uint32_t>(t);
    return v >= static_cast<uint32_t>(TaFwType::Asd) &&
           v < static_cast<uint32_t>(TaFwType::MaxIndex);
}

// ---- AMD HDCP & DTM TA Command IDs (ta_hdcp_if.h / ta_dtm_if.h) ----

// Upstream Linux drivers/gpu/drm/amd/display/modules/hdcp/hdcp_psp.h enum ta_hdcp_command
namespace TaHdcpCmd {
    constexpr uint32_t Initialize                      = 0x00000000u;
    constexpr uint32_t Hdcp1CreateSession              = 0x00000001u;
    constexpr uint32_t Hdcp1DestroySession             = 0x00000002u;
    constexpr uint32_t Hdcp1FirstPartAuth              = 0x00000003u;
    constexpr uint32_t Hdcp1SecondPartAuth             = 0x00000004u;
    constexpr uint32_t Hdcp1EnableEncryption           = 0x00000005u;
    constexpr uint32_t Hdcp1EnableDpStreamEncryption   = 0x00000006u;
    constexpr uint32_t Hdcp1GetEncryptionStatus        = 0x00000007u;
    constexpr uint32_t Hdcp2DestroySession             = 0x00000009u;
    constexpr uint32_t Hdcp2SetEncryption              = 0x0000000Bu;
    constexpr uint32_t Hdcp2GetEncryptionStatus        = 0x0000000Cu;
    constexpr uint32_t Hdcp2CreateSessionV2            = 0x0000000Eu;
    constexpr uint32_t Hdcp2PrepareProcessAuthMsgV2    = 0x0000000Fu;
    constexpr uint32_t Hdcp2EnableDpStreamEncryption   = 0x00000010u;
    constexpr uint32_t HdcpDestroyAllSessions          = 0x00000011u;
    constexpr uint32_t HdcpSetSrm                      = 0x00000012u;
    constexpr uint32_t HdcpGetSrm                      = 0x00000013u;
}

// Upstream Linux drivers/gpu/drm/amd/display/modules/hdcp/hdcp_psp.h enum ta_dtm_command
namespace TaDtmCmd {
    constexpr uint32_t TopologyUpdateV2 = 0x00000002u;
    constexpr uint32_t TopologyAssrEn   = 0x00000003u;
    constexpr uint32_t TopologyUpdateV3 = 0x00000004u;
}

// ---- Pure Status Codes ----

enum class TaStatus : uint32_t {
    Ok = 0u,
    InvalidArg,
    UnsupportedVersion,
    TruncatedContainer,
    InvalidToc,
    DuplicateEntry,
    NotFound,
    UnsignedOrCorruptTa,
    MisalignedAddress,
    InvalidBufferSize,
    AddressOverflow,
    TooManyDescs,
    InvalidSessionId,
    AlreadyLoaded,
    NotLoaded,
    KillSwitchDisabled,
    PspError,
};

// ---- Packed PSP Ring Command ABI Structs (psp_gfx_if.h) ----

struct PspGfxCmdHeader {
    uint32_t buf_size;
    uint32_t buf_version;
    uint32_t cmd_id;
    uint32_t resp_buf_addr_lo;
    uint32_t resp_buf_addr_hi;
    uint32_t resp_offset;
    uint32_t resp_buf_size;
} __attribute__((packed));
static_assert(sizeof(PspGfxCmdHeader) == kPspGfxHeaderBytes,
              "PspGfxCmdHeader must be 28 bytes");

struct PspGfxCmdLoadTa {
    uint32_t app_phy_addr_lo;
    uint32_t app_phy_addr_hi;
    uint32_t app_len;
    uint32_t cmd_buf_phy_addr_lo;
    uint32_t cmd_buf_phy_addr_hi;
    uint32_t cmd_buf_len;
} __attribute__((packed));
static_assert(sizeof(PspGfxCmdLoadTa) == 24u,
              "PspGfxCmdLoadTa must be 24 bytes");

struct PspGfxCmdUnloadTa {
    uint32_t session_id;
} __attribute__((packed));
static_assert(sizeof(PspGfxCmdUnloadTa) == 4u,
              "PspGfxCmdUnloadTa must be 4 bytes");

struct PspGfxBufDesc {
    uint32_t buf_phy_addr_lo;
    uint32_t buf_phy_addr_hi;
    uint32_t buf_size;
} __attribute__((packed));
static_assert(sizeof(PspGfxBufDesc) == 12u,
              "PspGfxBufDesc must be 12 bytes");

struct PspGfxBufList {
    uint32_t      num_desc;
    PspGfxBufDesc buf_desc[kPspGfxMaxBufDescs];
} __attribute__((packed));
static_assert(sizeof(PspGfxBufList) == 52u,
              "PspGfxBufList must be 52 bytes");

struct PspGfxCmdInvokeCmd {
    uint32_t      session_id;
    uint32_t      ta_cmd_id;
    PspGfxBufList buf;
} __attribute__((packed));
static_assert(sizeof(PspGfxCmdInvokeCmd) == 60u,
              "PspGfxCmdInvokeCmd must be 60 bytes");

struct PspGfxResp {
    uint32_t status;
    uint32_t session_id;
    uint32_t fw_addr_lo;
    uint32_t fw_addr_hi;
    uint32_t tmr_size;
    uint32_t reserved[35];
} __attribute__((packed));
static_assert(sizeof(PspGfxResp) == kPspGfxRespBytes,
              "PspGfxResp must be 160 bytes");

union PspGfxCmdPayload {
    PspGfxCmdLoadTa    load_ta;
    PspGfxCmdUnloadTa  unload_ta;
    PspGfxCmdInvokeCmd invoke_cmd;
    uint8_t            raw[kPspGfxCmdPayloadSize];
} __attribute__((packed));
static_assert(sizeof(PspGfxCmdPayload) == kPspGfxCmdPayloadSize,
              "PspGfxCmdPayload must be 836 bytes");

struct PspGfxCmdResp {
    PspGfxCmdHeader  hdr;
    PspGfxCmdPayload cmd;
    PspGfxResp       resp;
} __attribute__((packed));
static_assert(sizeof(PspGfxCmdResp) == kPspGfxCmdRespSize,
              "PspGfxCmdResp must be 1024 bytes");
static_assert(offsetof(PspGfxCmdResp, cmd) == kPspGfxHeaderBytes,
              "PspGfxCmdResp.cmd must start at offset 28");
static_assert(offsetof(PspGfxCmdResp, resp) == kPspGfxRespOffset,
              "PspGfxCmdResp.resp must start at offset 864");
static_assert(offsetof(PspGfxCmdResp, resp) + offsetof(PspGfxResp, session_id) == kPspGfxRespSessionOff,
              "PspGfxCmdResp.resp.session_id must live at offset 868");

// ---- Little-Endian Unaligned Helpers ----

inline uint16_t read_le16(const uint8_t *p) {
    uint16_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t read_le32(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

// ---- Signed TA Sub-Binary & Container Validation (Zero-Copy, Fail-Closed) ----

struct TaBinarySlice {
    const uint8_t *data             = nullptr;
    uint32_t       size             = 0u;
    uint32_t       fw_version       = 0u;
    uint32_t       fw_type          = 0u;
    uint32_t       signed_body_size = 0u;
    bool           signed_header_ok = false;

    bool valid() const {
        return data != nullptr && size >= kTaMinSignedBinBytes && signed_header_ok;
    }
};

struct TaContainerView {
    uint16_t      header_version_major = 0u;
    uint16_t      header_version_minor = 0u;
    uint16_t      ip_version_major     = 0u;
    uint16_t      ip_version_minor     = 0u;
    uint32_t      entry_count          = 0u;
    TaBinarySlice entries[kMaxTaTocEntries] {};

    const TaBinarySlice *find(TaFwType type) const {
        const uint32_t want = static_cast<uint32_t>(type);
        for (uint32_t i = 0u; i < entry_count; ++i) {
            if (entries[i].fw_type == want && entries[i].valid()) {
                return &entries[i];
            }
        }
        return nullptr;
    }

    const TaBinarySlice *hdcp() const { return find(TaFwType::Hdcp); }
    const TaBinarySlice *dtm() const { return find(TaFwType::Dtm); }
    const TaBinarySlice *asd() const { return find(TaFwType::Asd); }
};

// Validates AMD PSP $PS1 signed TA binary framing (256 B header + signed body + >= 256 B signature).
inline TaStatus validate_signed_ta_binary(const uint8_t *bin, uint32_t size,
                                          uint32_t *out_signed_body_size = nullptr) {
    if (out_signed_body_size) *out_signed_body_size = 0u;
    if (!bin || size < kTaMinSignedBinBytes || size > kTaMaxSignedBinBytes) {
        return TaStatus::UnsignedOrCorruptTa;
    }
    const uint32_t magic = read_le32(bin + kPspSignedMagicOff);
    if (magic != kPspSignedMagicPs1) {
        return TaStatus::UnsignedOrCorruptTa;
    }
    const uint32_t signed_body = read_le32(bin + kPspSignedSizeOff);
    const uint32_t is_signed   = read_le32(bin + kPspSignedFlagOff);
    if (is_signed == 0u) {
        return TaStatus::UnsignedOrCorruptTa;
    }
    const uint32_t overhead = kPspSignedHeaderBytes + kPspMinSigBytes;
    if (signed_body == 0u || signed_body > size - overhead) {
        return TaStatus::UnsignedOrCorruptTa;
    }
    if (out_signed_body_size) *out_signed_body_size = signed_body;
    return TaStatus::Ok;
}

// Validates a ta_firmware_header_v2_0/v2_1 container (used by psp_14_0_2_ta.bin and psp_14_0_3_ta.bin)
// and populates zero-copy TaBinarySlice views. Rejects truncated, overlapping-header, duplicate-type,
// or unsigned sub-binaries fail-closed.
inline TaStatus parse_ta_container(const uint8_t *blob, size_t blob_size,
                                   TaContainerView &out) {
    out = {};
    constexpr size_t kCommonHdrSize = 32u;
    constexpr size_t kMinV20HdrSize = 36u;
    constexpr size_t kDescSize      = 16u;

    if (!blob || blob_size < kMinV20HdrSize) {
        return TaStatus::TruncatedContainer;
    }

    const uint32_t total_size   = read_le32(blob + 0u);
    const uint32_t header_size  = read_le32(blob + 4u);
    const uint16_t hdr_ver_maj  = read_le16(blob + 8u);
    const uint16_t hdr_ver_min  = read_le16(blob + 10u);
    const uint16_t ip_ver_maj   = read_le16(blob + 12u);
    const uint16_t ip_ver_min   = read_le16(blob + 14u);
    const uint32_t ucode_size   = read_le32(blob + 20u);
    const uint32_t ucode_offset = read_le32(blob + 24u);

    if (hdr_ver_maj != 2u || hdr_ver_min > 1u) {
        return TaStatus::UnsupportedVersion;
    }

    const size_t desc_off = kCommonHdrSize + (hdr_ver_min == 0u ? 4u : 8u);
    if (blob_size < desc_off || total_size != blob_size) {
        return TaStatus::TruncatedContainer;
    }
    if (header_size < desc_off || ucode_offset < header_size || ucode_offset > blob_size) {
        return TaStatus::InvalidToc;
    }
    const size_t avail_payload = blob_size - ucode_offset;
    if (ucode_size == 0u || ucode_size > avail_payload) {
        return TaStatus::TruncatedContainer;
    }

    const uint32_t count = read_le32(blob + kCommonHdrSize);
    if (count == 0u || count > kMaxTaTocEntries) {
        return TaStatus::InvalidToc;
    }
    if (count > (ucode_offset - desc_off) / kDescSize) {
        return TaStatus::InvalidToc;
    }

    out.header_version_major = hdr_ver_maj;
    out.header_version_minor = hdr_ver_min;
    out.ip_version_major     = ip_ver_maj;
    out.ip_version_minor     = ip_ver_min;

    uint32_t seen_mask = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const size_t off = desc_off + static_cast<size_t>(i) * kDescSize;
        const uint32_t fw_type = read_le32(blob + off + 0u);
        const uint32_t fw_ver  = read_le32(blob + off + 4u);
        const uint32_t rel_off = read_le32(blob + off + 8u);
        const uint32_t sz      = read_le32(blob + off + 12u);

        if (fw_type == 0u || sz == 0u) {
            out = {};
            return TaStatus::InvalidToc;
        }
        if (fw_type < 32u) {
            const uint32_t bit = 1u << fw_type;
            if ((seen_mask & bit) != 0u) {
                out = {};
                return TaStatus::DuplicateEntry;
            }
            seen_mask |= bit;
        }
        if (rel_off > ucode_size || sz > ucode_size - rel_off) {
            out = {};
            return TaStatus::TruncatedContainer;
        }

        const uint8_t *sub_ptr = blob + ucode_offset + rel_off;
        uint32_t signed_body = 0u;
        const TaStatus sig_st = validate_signed_ta_binary(sub_ptr, sz, &signed_body);
        if (sig_st != TaStatus::Ok) {
            out = {};
            return sig_st;
        }

        TaBinarySlice &dst = out.entries[out.entry_count++];
        dst.data             = sub_ptr;
        dst.size             = sz;
        dst.fw_version       = fw_ver;
        dst.fw_type          = fw_type;
        dst.signed_body_size = signed_body;
        dst.signed_header_ok = true;
    }

    return TaStatus::Ok;
}

// Low-stack single-TA lookup for kernel call sites bounded by -Werror=frame-larger-than.
// Validates the entire container TOC and target $PS1 signature before returning out_slice.
inline TaStatus extract_ta_binary(const uint8_t *blob, size_t blob_size,
                                  TaFwType target, TaBinarySlice &out_slice) {
    out_slice = {};
    if (!is_known_ta_type(target)) {
        return TaStatus::InvalidArg;
    }

    constexpr size_t kCommonHdrSize = 32u;
    constexpr size_t kMinV20HdrSize = 36u;
    constexpr size_t kDescSize      = 16u;

    if (!blob || blob_size < kMinV20HdrSize) {
        return TaStatus::TruncatedContainer;
    }

    const uint32_t total_size   = read_le32(blob + 0u);
    const uint32_t header_size  = read_le32(blob + 4u);
    const uint16_t hdr_ver_maj  = read_le16(blob + 8u);
    const uint16_t hdr_ver_min  = read_le16(blob + 10u);
    const uint32_t ucode_size   = read_le32(blob + 20u);
    const uint32_t ucode_offset = read_le32(blob + 24u);

    if (hdr_ver_maj != 2u || hdr_ver_min > 1u) {
        return TaStatus::UnsupportedVersion;
    }

    const size_t desc_off = kCommonHdrSize + (hdr_ver_min == 0u ? 4u : 8u);
    if (blob_size < desc_off || total_size != blob_size) {
        return TaStatus::TruncatedContainer;
    }
    if (header_size < desc_off || ucode_offset < header_size || ucode_offset > blob_size) {
        return TaStatus::InvalidToc;
    }
    if (ucode_size == 0u || ucode_size > blob_size - ucode_offset) {
        return TaStatus::TruncatedContainer;
    }

    const uint32_t count = read_le32(blob + kCommonHdrSize);
    if (count == 0u || count > kMaxTaTocEntries ||
        count > (ucode_offset - desc_off) / kDescSize) {
        return TaStatus::InvalidToc;
    }

    const uint32_t want = static_cast<uint32_t>(target);
    uint32_t seen_mask = 0u;
    bool found = false;

    for (uint32_t i = 0u; i < count; ++i) {
        const size_t off = desc_off + static_cast<size_t>(i) * kDescSize;
        const uint32_t fw_type = read_le32(blob + off + 0u);
        const uint32_t fw_ver  = read_le32(blob + off + 4u);
        const uint32_t rel_off = read_le32(blob + off + 8u);
        const uint32_t sz      = read_le32(blob + off + 12u);

        if (fw_type == 0u || sz == 0u) {
            out_slice = {};
            return TaStatus::InvalidToc;
        }
        if (fw_type < 32u) {
            const uint32_t bit = 1u << fw_type;
            if ((seen_mask & bit) != 0u) {
                out_slice = {};
                return TaStatus::DuplicateEntry;
            }
            seen_mask |= bit;
        }
        if (rel_off > ucode_size || sz > ucode_size - rel_off) {
            out_slice = {};
            return TaStatus::TruncatedContainer;
        }
        if (fw_type == want) {
            const uint8_t *sub_ptr = blob + ucode_offset + rel_off;
            uint32_t signed_body = 0u;
            const TaStatus sig_st = validate_signed_ta_binary(sub_ptr, sz, &signed_body);
            if (sig_st != TaStatus::Ok) {
                out_slice = {};
                return sig_st;
            }
            out_slice.data             = sub_ptr;
            out_slice.size             = sz;
            out_slice.fw_version       = fw_ver;
            out_slice.fw_type          = fw_type;
            out_slice.signed_body_size = signed_body;
            out_slice.signed_header_ok = true;
            found = true;
        }
    }

    return found ? TaStatus::Ok : TaStatus::NotFound;
}

// ---- DMA Buffer Alignment & Shared-Memory Validation ----

constexpr uint32_t required_shmem_bytes(TaFwType type) {
    switch (type) {
    case TaFwType::Hdcp: return kTaHdcpSharedMemBytes;
    case TaFwType::Dtm:  return kTaDtmSharedMemBytes;
    default:             return kTaMinSharedMemBytes;
    }
}

inline TaStatus validate_dma_buffer(uint64_t mc_addr, uint32_t len,
                                    uint32_t min_len, uint32_t max_len,
                                    uint32_t align = kTaBufAlignBytes) {
    if (mc_addr == 0ull || align == 0u || (align & (align - 1u)) != 0u) {
        return TaStatus::InvalidArg;
    }
    if ((mc_addr & static_cast<uint64_t>(align - 1u)) != 0ull) {
        return TaStatus::MisalignedAddress;
    }
    if (len < min_len || len > max_len) {
        return TaStatus::InvalidBufferSize;
    }
    if (mc_addr + static_cast<uint64_t>(len) < mc_addr) {
        return TaStatus::AddressOverflow;
    }
    return TaStatus::Ok;
}

inline TaStatus validate_shmem_for_ta(TaFwType type, uint64_t shmem_mc, uint32_t shmem_len) {
    if (!is_known_ta_type(type)) return TaStatus::InvalidArg;
    return validate_dma_buffer(shmem_mc, shmem_len, required_shmem_bytes(type),
                               kTaMaxSharedMemBytes, kTaBufAlignBytes);
}

// ---- Pure PSP TA Ring Command Builders ----

inline TaStatus build_load_ta_cmd(uint64_t app_mc, uint32_t app_len,
                                  uint64_t shmem_mc, uint32_t shmem_len,
                                  PspGfxCmdResp &out) {
    memset(&out, 0, sizeof(out));
    const TaStatus app_st = validate_dma_buffer(app_mc, app_len,
                                                kTaMinSignedBinBytes, kTaMaxSignedBinBytes,
                                                kTaBufAlignBytes);
    if (app_st != TaStatus::Ok) return app_st;

    const TaStatus shm_st = validate_dma_buffer(shmem_mc, shmem_len,
                                                kTaMinSharedMemBytes, kTaMaxSharedMemBytes,
                                                kTaBufAlignBytes);
    if (shm_st != TaStatus::Ok) return shm_st;

    out.hdr.cmd_id                  = kGfxCmdIdLoadTa;
    out.cmd.load_ta.app_phy_addr_lo = static_cast<uint32_t>(app_mc & 0xFFFFFFFFull);
    out.cmd.load_ta.app_phy_addr_hi = static_cast<uint32_t>(app_mc >> 32);
    out.cmd.load_ta.app_len         = app_len;
    out.cmd.load_ta.cmd_buf_phy_addr_lo = static_cast<uint32_t>(shmem_mc & 0xFFFFFFFFull);
    out.cmd.load_ta.cmd_buf_phy_addr_hi = static_cast<uint32_t>(shmem_mc >> 32);
    out.cmd.load_ta.cmd_buf_len         = shmem_len;
    return TaStatus::Ok;
}

// PSP 14.0.x allocates 0-based TA session IDs (0, 1, 2, ...); 0xFFFFFFFF is the invalid sentinel.
constexpr uint32_t kInvalidTaSessionId = 0xFFFFFFFFu;

inline TaStatus build_invoke_ta_cmd(uint32_t session_id, uint32_t ta_cmd_id,
                                    const PspGfxBufDesc *extra_descs, uint32_t num_descs,
                                    PspGfxCmdResp &out) {
    memset(&out, 0, sizeof(out));
    if (session_id == kInvalidTaSessionId) {
        return TaStatus::InvalidSessionId;
    }
    if (ta_cmd_id == 0xFFFFFFFFu) {
        return TaStatus::InvalidArg;
    }
    if (num_descs > kPspGfxMaxBufDescs) {
        return TaStatus::TooManyDescs;
    }
    if (num_descs > 0u && extra_descs == nullptr) {
        return TaStatus::InvalidArg;
    }

    for (uint32_t i = 0u; i < num_descs; ++i) {
        const uint64_t addr = (static_cast<uint64_t>(extra_descs[i].buf_phy_addr_hi) << 32) |
                              static_cast<uint64_t>(extra_descs[i].buf_phy_addr_lo);
        if (addr == 0ull || extra_descs[i].buf_size == 0u) {
            return TaStatus::InvalidBufferSize;
        }
        if (addr + static_cast<uint64_t>(extra_descs[i].buf_size) < addr) {
            return TaStatus::AddressOverflow;
        }
    }

    out.hdr.cmd_id                    = kGfxCmdIdInvokeCmd;
    out.cmd.invoke_cmd.session_id     = session_id;
    out.cmd.invoke_cmd.ta_cmd_id      = ta_cmd_id;
    out.cmd.invoke_cmd.buf.num_desc   = num_descs;
    for (uint32_t i = 0u; i < num_descs; ++i) {
        out.cmd.invoke_cmd.buf.buf_desc[i] = extra_descs[i];
    }
    return TaStatus::Ok;
}

inline TaStatus build_unload_ta_cmd(uint32_t session_id, PspGfxCmdResp &out) {
    memset(&out, 0, sizeof(out));
    if (session_id == kInvalidTaSessionId) {
        return TaStatus::InvalidSessionId;
    }
    out.hdr.cmd_id              = kGfxCmdIdUnloadTa;
    out.cmd.unload_ta.session_id = session_id;
    return TaStatus::Ok;
}

// ---- Response Validation ----

inline TaStatus validate_load_response(uint32_t psp_status, uint32_t session_id) {
    if (psp_status != 0u) {
        return TaStatus::PspError;
    }
    if (session_id == kInvalidTaSessionId) {
        return TaStatus::InvalidSessionId;
    }
    return TaStatus::Ok;
}

inline TaStatus validate_cmd_response(uint32_t psp_status) {
    return (psp_status == 0u) ? TaStatus::Ok : TaStatus::PspError;
}

// ---- Session Lifecycle Tracker (Trivially Zeroable for PSPContext / S3) ----

enum class TaSessionState : uint8_t {
    Unloaded = 0u,
    Loaded   = 1u,
    Faulted  = 2u,
};

struct TaSessionSlot {
    uint32_t       fw_type         = 0u;
    uint32_t       session_id      = kInvalidTaSessionId;
    uint32_t       fw_version      = 0u;
    uint64_t       shmem_mc        = 0ull;
    uint32_t       shmem_size      = 0u;
    uint32_t       last_psp_status = 0u;
    uint32_t       invoke_count    = 0u;
    uint32_t       generation      = 0u;
    TaSessionState state           = TaSessionState::Unloaded;
    uint8_t        pad[3]          = {};

    bool is_loaded() const {
        return state == TaSessionState::Loaded &&
               session_id != kInvalidTaSessionId &&
               shmem_mc != 0ull && shmem_size >= kTaMinSharedMemBytes;
    }
};

struct TaSessionTable {
    TaSessionSlot slots[kMaxTaSlots] {};

    static constexpr int slot_index(TaFwType type) {
        const uint32_t v = static_cast<uint32_t>(type);
        if (v < static_cast<uint32_t>(TaFwType::Asd) ||
            v >= static_cast<uint32_t>(TaFwType::MaxIndex)) {
            return -1;
        }
        return static_cast<int>(v - 1u);
    }

    const TaSessionSlot *get(TaFwType type) const {
        const int idx = slot_index(type);
        return (idx >= 0) ? &slots[idx] : nullptr;
    }

    TaSessionSlot *get_mut(TaFwType type) {
        const int idx = slot_index(type);
        return (idx >= 0) ? &slots[idx] : nullptr;
    }

    bool is_loaded(TaFwType type) const {
        const TaSessionSlot *s = get(type);
        return s != nullptr && s->is_loaded();
    }

    bool can_load(TaFwType type) const {
        const TaSessionSlot *s = get(type);
        return s != nullptr && !s->is_loaded();
    }

    bool hdcp_and_dtm_ready() const {
        return is_loaded(TaFwType::Hdcp) && is_loaded(TaFwType::Dtm);
    }

    bool has_active_sessions() const {
        for (uint32_t i = 0u; i < kMaxTaSlots; ++i) {
            if (slots[i].is_loaded()) return true;
        }
        return false;
    }

    uint32_t active_count() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxTaSlots; ++i) {
            if (slots[i].is_loaded()) ++n;
        }
        return n;
    }

    TaStatus record_loaded(TaFwType type, uint32_t session_id, uint32_t fw_version,
                           uint64_t shmem_mc, uint32_t shmem_size) {
        TaSessionSlot *s = get_mut(type);
        if (!s) return TaStatus::InvalidArg;
        if (s->is_loaded()) return TaStatus::AlreadyLoaded;
        if (session_id == kInvalidTaSessionId) return TaStatus::InvalidSessionId;
        const TaStatus shm_st = validate_shmem_for_ta(type, shmem_mc, shmem_size);
        if (shm_st != TaStatus::Ok) return shm_st;

        s->fw_type         = static_cast<uint32_t>(type);
        s->session_id      = session_id;
        s->fw_version      = fw_version;
        s->shmem_mc        = shmem_mc;
        s->shmem_size      = shmem_size;
        s->last_psp_status = 0u;
        s->invoke_count    = 0u;
        s->generation     += 1u;
        s->state           = TaSessionState::Loaded;
        return TaStatus::Ok;
    }

    void record_invoke_result(TaFwType type, uint32_t psp_status) {
        TaSessionSlot *s = get_mut(type);
        if (!s) return;
        s->last_psp_status = psp_status;
        if (psp_status == 0u && s->is_loaded()) {
            s->invoke_count += 1u;
        }
    }

    void mark_unloaded(TaFwType type, uint32_t last_psp_status = 0u) {
        TaSessionSlot *s = get_mut(type);
        if (!s) return;
        const uint32_t next_gen = s->generation + 1u;
        s->session_id      = kInvalidTaSessionId;
        s->shmem_mc        = 0ull;
        s->shmem_size      = 0u;
        s->last_psp_status = last_psp_status;
        s->invoke_count    = 0u;
        s->generation      = next_gen;
        s->state           = TaSessionState::Unloaded;
    }

    void mark_faulted(TaFwType type, uint32_t last_psp_status) {
        TaSessionSlot *s = get_mut(type);
        if (!s) return;
        const uint32_t next_gen = s->generation + 1u;
        s->session_id      = kInvalidTaSessionId;
        s->shmem_mc        = 0ull;
        s->shmem_size      = 0u;
        s->last_psp_status = last_psp_status;
        s->invoke_count    = 0u;
        s->generation      = next_gen;
        s->state           = TaSessionState::Faulted;
    }

    // Invalidates every slot (e.g. after S3 suspend or Mode-1 GPU reset) while bumping
    // generations so stale session handles cannot be invoked after resume.
    void invalidate_all_after_reset() {
        for (uint32_t i = 0u; i < kMaxTaSlots; ++i) {
            const uint32_t next_gen = slots[i].generation + 1u;
            slots[i] = {};
            slots[i].generation = next_gen;
            slots[i].state      = TaSessionState::Unloaded;
        }
    }

    // Produces deterministic S3/reset teardown order: HDCP must unload before DTM
    // because HDCP sessions reference DTM display topology state.
    uint32_t build_unload_order(TaFwType out_order[kMaxTaSlots]) const {
        static constexpr TaFwType kTeardownPriority[kMaxTaSlots] = {
            TaFwType::Hdcp,
            TaFwType::SecureDisplay,
            TaFwType::Dtm,
            TaFwType::Rap,
            TaFwType::Ras,
            TaFwType::XgmiAux,
            TaFwType::Xgmi,
            TaFwType::Asd,
        };
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxTaSlots; ++i) {
            if (is_loaded(kTeardownPriority[i])) {
                out_order[n++] = kTeardownPriority[i];
            }
        }
        return n;
    }
};

} // namespace psp_ta
} // namespace amdgpu
