#include "vbios_rom.h"

namespace amdgpu {
namespace {

constexpr uint16_t kPciRomSignature  = 0xAA55u;
constexpr uint32_t kPcirSignature    = 0x52494350u; // "PCIR"
constexpr uint32_t kAtomMagic        = 0x4D4F5441u; // "ATOM"
constexpr uint32_t kVfctSignature    = 0x54434656u; // "VFCT"
constexpr size_t   kVfctTableHeader  = 0x4Cu;
constexpr size_t   kVfctImageHeader  = 28u;
constexpr size_t   kMaxVfctBytes     = 4u * 1024u * 1024u;
constexpr size_t   kRomHeaderProbe   = 4096u;
constexpr uint16_t kAtomDataSlotFwi  = 4u;

inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(rd16(p)) | (static_cast<uint32_t>(rd16(p + 2)) << 16);
}

inline bool span_ok(size_t total, size_t off, size_t len) {
    return off <= total && len <= total - off;
}

inline bool checksum_zero(const uint8_t *p, size_t len) {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum = static_cast<uint8_t>(sum + p[i]);
    return sum == 0;
}

inline void copy_bytes(uint8_t *dst, const uint8_t *src, size_t len) {
    for (size_t i = 0; i < len; ++i) dst[i] = src[i];
}

// Parse legacy byte[2] and optional PCIR image length from the header probe.
bool probe_rom_declared_size(const uint8_t *hdr, size_t avail, size_t &outSize) {
    outSize = 0;
    if (!hdr || avail < 0x4Au || rd16(hdr) != kPciRomSignature) return false;
    const size_t legacySize = static_cast<size_t>(hdr[2]) * 512u;
    size_t declared = legacySize;
    const size_t pcirOff = rd16(hdr + 0x18);
    if (pcirOff != 0 && span_ok(avail, pcirOff, 0x18) && rd32(hdr + pcirOff) == kPcirSignature) {
        const size_t pcirSize = static_cast<size_t>(rd16(hdr + pcirOff + 0x10)) * 512u;
        if (pcirSize == 0) return false;
        if (legacySize != 0 && pcirSize < legacySize) return false;
        declared = pcirSize;
    }
    if (declared < kVbiosMinBytes || declared > kVbiosMaxBytes || (declared & 3u) != 0u) return false;
    outSize = declared;
    return true;
}

} // namespace

const char *vbios_source_name(VbiosSource src) {
    switch (src) {
    case VbiosSource::Vfct:         return "vfct";
    case VbiosSource::ExpansionRom: return "pci-exp-rom";
    case VbiosSource::SmuioMmio:    return "smuio-mmio";
    default:                        return "none";
    }
}

EarlyReadyResult vbios_wait_early_ready(const EarlyReadyOps &ops,
                                        uint32_t timeoutMs,
                                        uint32_t pollIntervalMs) {
    EarlyReadyResult res {};
    if (!ops.read_psp_c2pmsg33 || !ops.read_rcc_memsize) return res;

    const uint32_t stepMs = pollIntervalMs == 0u ? 1u : pollIntervalMs;
    while (true) {
        res.pspValue = ops.read_psp_c2pmsg33(ops.ctx);
        res.vramMB   = ops.read_rcc_memsize(ops.ctx);
        res.polls++;
        res.pspReady  = (res.pspValue != 0xFFFFFFFFu) && ((res.pspValue & kMp0C2pMsg33ReadyBit) != 0u);
        res.vramReady = (res.vramMB != 0u) && (res.vramMB != 0xFFFFFFFFu);
        if (res.pspReady && res.vramReady) {
            res.ready = true;
            return res;
        }
        if (res.elapsedMs >= timeoutMs || !ops.sleep_ms) return res;
        const uint32_t rem = timeoutMs - res.elapsedMs;
        const uint32_t nap = rem < stepMs ? rem : stepMs;
        ops.sleep_ms(ops.ctx, nap);
        res.sleeps++;
        res.elapsedMs += nap;
    }
}

bool vbios_nbif_uses_rom_offset(uint8_t major, uint8_t minor, uint8_t rev) {
    if (major == 6u && minor == 3u && rev == 1u) return true;
    const uint32_t pack = (static_cast<uint32_t>(major) << 16) |
                          (static_cast<uint32_t>(minor) << 8) | rev;
    return pack >= ((7u << 16) | (11u << 8) | 4u);
}

bool vbios_read_rom_offset_bytes(const SmuioRomOps &ops, const SmuioRomConfig &cfg,
                                 uint32_t &outOffsetBytes) {
    outOffsetBytes = 0;
    if (!vbios_nbif_uses_rom_offset(cfg.nbioMajor, cfg.nbioMinor, cfg.nbioRev)) return true;
    if (!ops.smn_read32 || cfg.nbioBase5 == 0u || cfg.nbioBase5 == 0xFFFFFFFFu) return false;
    const uint32_t raw = ops.smn_read32(ops.ctx, cfg.nbioBase5 + kNbifRomOffsetCtrlDword);
    if (raw == 0xFFFFFFFFu) return false;
    const uint32_t units = (raw & kNbifRomOffsetMask) >> kNbifRomOffsetShift;
    outOffsetBytes = units << kNbifRomOffsetUnitShift;
    return true;
}

bool vbios_validate(const uint8_t *image, size_t length,
                    const VbiosPciIdentity *expectedPci, VbiosInfo &outInfo) {
    outInfo = {};
    if (!image || length < kVbiosMinBytes || length > kVbiosMaxBytes) return false;

    size_t declaredSize = 0;
    if (!probe_rom_declared_size(image, length, declaredSize)) return false;
    if (declaredSize > length) return false;

    // AtomBIOS ROM header (atom_rom_header_v2_2 / v2_3).
    const size_t romHdr = rd16(image + 0x48);
    if (romHdr == 0 || !span_ok(declaredSize, romHdr, 4)) return false;
    const uint16_t romHdrSize = rd16(image + romHdr);
    if (romHdrSize < 0x22u || !span_ok(declaredSize, romHdr, romHdrSize)) return false;
    if (rd32(image + romHdr + 4) != kAtomMagic) return false;

    const uint16_t atomSubVendor = rd16(image + romHdr + 0x18);
    const uint16_t atomSubDevice = rd16(image + romHdr + 0x1A);
    const uint16_t pciBacklink   = rd16(image + romHdr + 0x1C);
    const uint16_t masterCmd     = rd16(image + romHdr + 0x1E);
    const uint16_t masterData    = rd16(image + romHdr + 0x20);

    // Optional PCI Data Structure validation (mandatory when PCI identity is checked).
    const size_t pcirOff = rd16(image + 0x18);
    bool hasPcir = false;
    uint16_t pciVendor = 0;
    uint16_t pciDevice = 0;
    if (pcirOff != 0 && span_ok(declaredSize, pcirOff, 0x18) && rd32(image + pcirOff) == kPcirSignature) {
        hasPcir = true;
        pciVendor = rd16(image + pcirOff + 4);
        pciDevice = rd16(image + pcirOff + 6);
        if (pciBacklink != 0 && pciBacklink != pcirOff) return false;
    }

    if (expectedPci) {
        if (!hasPcir) return false;
        if (pciVendor != expectedPci->vendor || pciDevice != expectedPci->device) return false;
        if (expectedPci->subVendor != 0 &&
            (atomSubVendor != expectedPci->subVendor || atomSubDevice != expectedPci->subDevice))
            return false;
    }

    // Master command & data table header bounds checks.
    if (masterCmd == 0 || !span_ok(declaredSize, masterCmd, 4)) return false;
    const uint16_t masterCmdSize = rd16(image + masterCmd);
    if (masterCmdSize < 6u || !span_ok(declaredSize, masterCmd, masterCmdSize)) return false;

    if (masterData == 0 || !span_ok(declaredSize, masterData, 4)) return false;
    const uint16_t masterDataSize = rd16(image + masterData);
    if (masterDataSize < 4u || !span_ok(declaredSize, masterData, masterDataSize)) return false;

    // Validate asic_init (command table slot 0) when present.
    const uint16_t asicInitOff = rd16(image + masterCmd + 4);
    uint16_t asicInitSize = 0;
    uint8_t  asicInitFrev = 0;
    uint8_t  asicInitCrev = 0;
    if (asicInitOff != 0) {
        if (!span_ok(declaredSize, asicInitOff, 6)) return false;
        asicInitSize = rd16(image + asicInitOff);
        asicInitFrev = image[asicInitOff + 2];
        asicInitCrev = image[asicInitOff + 3];
        if (asicInitSize < 6u || !span_ok(declaredSize, asicInitOff, asicInitSize)) return false;
    }

    // Extract optional bootup clocks and BIOS scratch base from firmware_info (data slot 4).
    uint32_t bootupSclk = 0;
    uint32_t bootupMclk = 0;
    uint32_t scratch0   = 0;
    const size_t fwiEntryOff = 4u + static_cast<size_t>(kAtomDataSlotFwi) * 2u;
    if (fwiEntryOff + 2u <= masterDataSize) {
        const uint16_t fwiOff = rd16(image + masterData + fwiEntryOff);
        if (fwiOff != 0 && span_ok(declaredSize, fwiOff, 4)) {
            const uint16_t fwiSize = rd16(image + fwiOff);
            const uint8_t  fwiFrev = image[fwiOff + 2];
            if (fwiSize >= 0x1Cu && span_ok(declaredSize, fwiOff, fwiSize) && fwiFrev >= 3u) {
                bootupSclk = rd32(image + fwiOff + 0x08);
                bootupMclk = rd32(image + fwiOff + 0x0C);
                scratch0   = rd32(image + fwiOff + 0x18);
            }
        }
    }

    outInfo.imageSize          = declaredSize;
    outInfo.romHeaderOffset    = static_cast<uint16_t>(romHdr);
    outInfo.romFormatRev       = image[romHdr + 2];
    outInfo.romContentRev      = image[romHdr + 3];
    outInfo.masterCmdOffset    = masterCmd;
    outInfo.masterCmdSize      = masterCmdSize;
    outInfo.masterDataOffset   = masterData;
    outInfo.masterDataSize     = masterDataSize;
    outInfo.asicInitOffset     = asicInitOff;
    outInfo.asicInitSize       = asicInitSize;
    outInfo.asicInitFormatRev  = asicInitFrev;
    outInfo.asicInitContentRev = asicInitCrev;
    outInfo.pciVendor          = pciVendor;
    outInfo.pciDevice          = pciDevice;
    outInfo.subVendor          = atomSubVendor;
    outInfo.subDevice          = atomSubDevice;
    outInfo.bootupSclkIn10Khz  = bootupSclk;
    outInfo.bootupMclkIn10Khz  = bootupMclk;
    outInfo.biosScratch0Dword  = scratch0;
    outInfo.hasPcir            = hasPcir;
    return true;
}

bool vbios_extract_vfct(const uint8_t *vfctBytes, size_t vfctLength,
                        const VbiosPciIdentity &pci,
                        const uint8_t *&outRomPtr, size_t &outRomSize,
                        VbiosInfo &outInfo) {
    outRomPtr  = nullptr;
    outRomSize = 0;
    outInfo    = {};

    if (!vfctBytes || vfctLength < kVfctTableHeader || vfctLength > kMaxVfctBytes) return false;
    if (rd32(vfctBytes) != kVfctSignature || rd32(vfctBytes + 4) != vfctLength ||
        vfctBytes[8] != 1u || !checksum_zero(vfctBytes, vfctLength))
        return false;

    const size_t imagesOff = rd32(vfctBytes + 0x34);
    const size_t libOff    = rd32(vfctBytes + 0x38);
    const size_t end       = libOff ? libOff : vfctLength;
    if (imagesOff < kVfctTableHeader || end > vfctLength || !span_ok(end, imagesOff, kVfctImageHeader))
        return false;

    const uint8_t *matched = nullptr;
    size_t matchedSize = 0;
    for (size_t off = imagesOff; off < end;) {
        if (!span_ok(end, off, kVfctImageHeader)) return false;
        const uint8_t *entry = vfctBytes + off;
        const size_t imgLen  = rd32(entry + 24);
        off += kVfctImageHeader;
        if (!span_ok(end, off, imgLen)) return false;

        if (rd32(entry + 0) == pci.bus &&
            rd32(entry + 4) == pci.slot &&
            rd32(entry + 8) == pci.function &&
            rd16(entry + 12) == pci.vendor &&
            rd16(entry + 14) == pci.device) {
            const uint16_t subV = rd16(entry + 16);
            const uint16_t subD = rd16(entry + 18);
            if (matched || imgLen == 0) return false;
            if ((subV || subD) && (subV != pci.subVendor || subD != pci.subDevice)) return false;
            matched = vfctBytes + off;
            matchedSize = imgLen;
        }
        off += imgLen;
    }

    if (!matched) return false;
    if (!vbios_validate(matched, matchedSize, &pci, outInfo)) {
        outInfo = {};
        return false;
    }
    outRomPtr  = matched;
    outRomSize = outInfo.imageSize;
    return true;
}

bool vbios_read_expansion_rom(const uint8_t *barBytes, size_t barLength,
                              const VbiosPciIdentity *expectedPci,
                              uint8_t *outBuf, size_t outCap,
                              size_t &outSize, VbiosInfo &outInfo) {
    outSize = 0;
    outInfo = {};
    if (!barBytes || !outBuf || barLength < kVbiosMinBytes) return false;

    size_t declared = 0;
    if (!probe_rom_declared_size(barBytes, barLength, declared)) return false;
    if (declared > barLength || declared > outCap) return false;

    copy_bytes(outBuf, barBytes, declared);
    if (!vbios_validate(outBuf, declared, expectedPci, outInfo)) {
        outInfo = {};
        return false;
    }
    outSize = outInfo.imageSize;
    return true;
}

bool vbios_read_smuio_rom(const SmuioRomOps &ops, const SmuioRomConfig &cfg,
                          const VbiosPciIdentity *expectedPci,
                          uint8_t *outBuf, size_t outCap,
                          size_t &outSize, VbiosInfo &outInfo) {
    outSize = 0;
    outInfo = {};
    if (!ops.reg_read32 || !ops.reg_write32 || !outBuf || outCap < kVbiosMinBytes) return false;
    if (cfg.smuioBase0 == 0u || cfg.smuioBase0 == 0xFFFFFFFFu) return false;

    uint32_t romOffsetBytes = 0;
    if (!vbios_read_rom_offset_bytes(ops, cfg, romOffsetBytes)) return false;

    const uint32_t idxReg  = cfg.smuioBase0 + kSmuioRomIndexDword;
    const uint32_t dataReg = cfg.smuioBase0 + kSmuioRomDataDword;

    ops.reg_write32(ops.ctx, idxReg, romOffsetBytes);
    auto readChunk = [&](size_t byteOff, size_t byteLen) {
        for (size_t off = byteOff; off < byteOff + byteLen; off += 4u) {
            const uint32_t dw = ops.reg_read32(ops.ctx, dataReg);
            outBuf[off + 0] = static_cast<uint8_t>(dw & 0xFFu);
            outBuf[off + 1] = static_cast<uint8_t>((dw >> 8) & 0xFFu);
            outBuf[off + 2] = static_cast<uint8_t>((dw >> 16) & 0xFFu);
            outBuf[off + 3] = static_cast<uint8_t>((dw >> 24) & 0xFFu);
        }
    };

    // Read the initial header probe to inspect 0xAA55 + legacy/PCIR image length.
    readChunk(0u, kRomHeaderProbe);

    size_t declared = 0;
    if (!probe_rom_declared_size(outBuf, kRomHeaderProbe, declared)) return false;
    if (declared > outCap) return false;

    // ROM_INDEX auto-increments on each ROM_DATA read.
    readChunk(kRomHeaderProbe, declared - kRomHeaderProbe);

    if (!vbios_validate(outBuf, declared, expectedPci, outInfo)) {
        outInfo = {};
        return false;
    }
    outSize = outInfo.imageSize;
    return true;
}

VbiosSource vbios_acquire(const VbiosAcquireSources &sources,
                          const VbiosPciIdentity &pci,
                          uint8_t *outBuf, size_t outCap,
                          size_t &outSize, VbiosInfo &outInfo) {
    outSize = 0;
    outInfo = {};
    if (!outBuf || outCap < kVbiosMinBytes) return VbiosSource::None;

    if (sources.vfctBytes && sources.vfctLength > 0) {
        const uint8_t *romPtr = nullptr;
        size_t romSize = 0;
        if (vbios_extract_vfct(sources.vfctBytes, sources.vfctLength, pci, romPtr, romSize, outInfo) &&
            romSize <= outCap) {
            copy_bytes(outBuf, romPtr, romSize);
            outSize = romSize;
            return VbiosSource::Vfct;
        }
        outInfo = {};
    }

    if (sources.expRomBytes && sources.expRomLength > 0) {
        if (vbios_read_expansion_rom(sources.expRomBytes, sources.expRomLength, &pci,
                                     outBuf, outCap, outSize, outInfo))
            return VbiosSource::ExpansionRom;
    }

    if (sources.smuioOps && sources.smuioCfg) {
        if (vbios_read_smuio_rom(*sources.smuioOps, *sources.smuioCfg, &pci,
                                 outBuf, outCap, outSize, outInfo))
            return VbiosSource::SmuioMmio;
    }

    return VbiosSource::None;
}

VbiosPostDecision vbios_evaluate_post(const VbiosPostProbe &probe) {
    if (probe.anyOtgActive || probe.consoleFbLocated) return VbiosPostDecision::AlreadyPostedGop;
    if (probe.biosScratch7 == 0xFFFFFFFFu) return VbiosPostDecision::Indeterminate;
    if ((probe.biosScratch7 & kAtomS7AsicInitCompleteMask) != 0u) return VbiosPostDecision::AlreadyPostedGop;
    return VbiosPostDecision::NeedsColdPost;
}

bool vbios_need_post(const VbiosPostProbe &probe) {
    return vbios_evaluate_post(probe) == VbiosPostDecision::NeedsColdPost;
}

uint32_t vbios_resolve_scratch7_dword(const VbiosInfo *info, uint32_t nbioBase1) {
    if (info && info->biosScratch0Dword != 0u && info->biosScratch0Dword < 0x100000u)
        return info->biosScratch0Dword + 7u;
    if (nbioBase1 != 0u && nbioBase1 != 0xFFFFFFFFu)
        return nbioBase1 + kNbifBiosScratch7Dword;
    return kBiosScratch7AbsFallback;
}

} // namespace amdgpu
