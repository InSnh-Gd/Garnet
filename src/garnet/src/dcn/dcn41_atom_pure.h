#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna4atom {

struct PciIdentity {
    uint8_t bus, slot, function;
    uint16_t vendor, device, subVendor, subDevice;
};

struct Board {
    uint32_t channels, channelWidthBytes;
    uint32_t crystalKhz;
    uint32_t dramClockChange100Ns, stutterExit100Ns, stutterEnterExit100Ns;
};

inline uint16_t le16(const uint8_t *bytes) {
    return static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
}

inline uint32_t le32(const uint8_t *bytes) {
    return le16(bytes) | (static_cast<uint32_t>(le16(bytes + 2)) << 16);
}

inline bool checksum_ok(const uint8_t *bytes, size_t length) {
    uint8_t sum = 0;
    for (size_t index = 0; index < length; ++index) sum += bytes[index];
    return sum == 0;
}

inline bool contains(size_t size, size_t offset, size_t length) {
    return offset <= size && length <= size - offset;
}

inline bool table(const uint8_t *image, size_t length, size_t offset, uint16_t minimum,
                  uint8_t format, uint8_t content) {
    if (offset == 0 || !contains(length, offset, 4)) return false;
    const uint16_t declared = le16(image + offset);
    return declared >= minimum && contains(length, offset, declared) &&
           image[offset + 2] == format && image[offset + 3] == content;
}

inline bool parse_rom(const uint8_t *image, size_t length, const PciIdentity &pci, Board &out) {
    out = {};
    if (!image || length < 0x4a || le16(image) != 0xaa55) return false;
    const size_t romSize = static_cast<size_t>(image[2]) * 512u;
    if (romSize < 0x4a || romSize > length || !checksum_ok(image, romSize)) return false;

    // atomfirmware.h: atom_rom_header_v2_2 prefix, ATOM master data v2.1.
    const size_t rom = le16(image + 0x48);
    if (!table(image, romSize, rom, 0x28, 2, 2) && !table(image, romSize, rom, 0x28, 2, 3)) return false;
    if (le32(image + rom + 4) != 0x4d4f5441u ||
        le16(image + rom + 0x18) != pci.subVendor || le16(image + rom + 0x1a) != pci.subDevice)
        return false;
    const size_t pciOffset = le16(image + 0x18);
    if (pciOffset != le16(image + rom + 0x1c) || !contains(romSize, pciOffset, 0x18) ||
        le32(image + pciOffset) != 0x52494350u || le16(image + pciOffset + 4) != pci.vendor ||
        le16(image + pciOffset + 6) != pci.device)
        return false;
    const size_t pciImageBytes = static_cast<size_t>(le16(image + pciOffset + 0x10)) * 512u;
    if (pciImageBytes < romSize || pciImageBytes > length) return false;
    const size_t master = le16(image + rom + 0x20);
    if (!table(image, romSize, master, 0x4a, 2, 1)) return false;

    // DCN4x moved geometry to atom_umc_info_v4_0. DCE 4.5 has the SoC latency fields.
    const size_t umc = le16(image + master + 0x34);
    const size_t dce = le16(image + master + 0x3a);
    if (!table(image, romSize, umc, 0x54, 4, 0) || !table(image, romSize, dce, 0x44, 4, 5) ||
        image[umc + 0x1a] != 0x70)
        return false;
    const uint32_t channels = image[umc + 0x40];
    const uint32_t width = image[umc + 0x41];
    const uint32_t crystalKhz = le16(image + dce + 0x0c) * 10u;
    if (!channels || channels > 32 || width < 3 || width > 6 || !crystalKhz) return false;
    out = {channels, (1u << width) / 8u, crystalKhz, le32(image + dce + 0x38),
           le32(image + dce + 0x3c), le32(image + dce + 0x40)};
    return true;
}

inline bool extract_vfct_rom(const uint8_t *bytes, size_t length, const PciIdentity &pci,
                             Board &out, const uint8_t *&romOut, size_t &romSizeOut) {
    out = {};
    romOut = nullptr;
    romSizeOut = 0;
    constexpr size_t kTableHeader = 0x4c;
    constexpr size_t kImageHeader = 28;
    constexpr size_t kMaxVfctBytes = 4u << 20;
    if (!bytes || length < kTableHeader || length > kMaxVfctBytes || le32(bytes) != 0x54434656u ||
        le32(bytes + 4) != length || bytes[8] != 1 || !checksum_ok(bytes, length))
        return false;

    const size_t images = le32(bytes + 0x34);
    const size_t library = le32(bytes + 0x38);
    const size_t end = library ? library : length;
    if (images < kTableHeader || end > length || !contains(end, images, kImageHeader)) return false;
    const uint8_t *matched = nullptr;
    size_t matchedSize = 0;
    for (size_t offset = images; offset < end;) {
        if (!contains(end, offset, kImageHeader)) return false;
        const uint8_t *entry = bytes + offset;
        const size_t size = le32(entry + 24);
        offset += kImageHeader;
        if (!contains(end, offset, size)) return false;
        if (le32(entry) == pci.bus && le32(entry + 4) == pci.slot && le32(entry + 8) == pci.function &&
            le16(entry + 12) == pci.vendor && le16(entry + 14) == pci.device) {
            const uint16_t subVendor = le16(entry + 16), subDevice = le16(entry + 18);
            if (matched || !size || ((subVendor || subDevice) &&
                (subVendor != pci.subVendor || subDevice != pci.subDevice))) return false;
            matched = bytes + offset;
            matchedSize = size;
        }
        offset += size;
    }
    if (!matched || !parse_rom(matched, matchedSize, pci, out)) return false;
    romOut = matched;
    romSizeOut = static_cast<size_t>(matched[2]) * 512u;
    return true;
}

inline bool parse_vfct(const uint8_t *bytes, size_t length, const PciIdentity &pci, Board &out) {
    const uint8_t *rom = nullptr;
    size_t romSize = 0;
    return extract_vfct_rom(bytes, length, pci, out, rom, romSize);
}

// ---- AtomBIOS DisplayObjectInfo v1.5 (slot 22) + gpio_pin_lut v2.1 (slot 12) ----

constexpr uint16_t kMasterDataSlotGpioPinLut        = 12u;
constexpr uint16_t kMasterDataSlotDisplayObjectInfo = 22u;
constexpr size_t   kMaxConnectors                   = 8u;
constexpr size_t   kMaxGpioPins                     = 32u;
// DCN 4.01 silicon (dcn4_soc_bb.h) has a single HDMI 2.1 FRL link encoder.
constexpr uint8_t  kMaxHdmiFrlOutputs               = 1u;

constexpr uint8_t  kConnObjIdDviI                   = 0x01u;
constexpr uint8_t  kConnObjIdDviD                   = 0x03u;
constexpr uint8_t  kConnObjIdHdmiA                  = 0x0Cu;
constexpr uint8_t  kConnObjIdHdmiB                  = 0x0Du;
constexpr uint8_t  kConnObjIdDp                     = 0x13u;
constexpr uint8_t  kConnObjIdEdp                    = 0x14u;
constexpr uint8_t  kConnObjIdUsbC                   = 0x17u;

constexpr uint8_t  kAtomRecI2c                      = 1u;
constexpr uint8_t  kAtomRecHpdInt                   = 2u;
constexpr uint8_t  kAtomRecConnCaps                 = 3u;
constexpr uint8_t  kAtomRecMaxLinkRate              = 4u;
constexpr uint8_t  kAtomRecBracketLayout            = 25u;
constexpr uint8_t  kAtomRecEnd                      = 0xFFu;

// DCN 4.01 DC_GPIO_DDC1_A..DDC4_A (stride 4) and DC_GPIO_HPD_A dword addresses.
constexpr uint32_t kDcn41GpioDdc1AAbs               = 0x5D91u;
constexpr uint32_t kDcn41GpioDdc1ASeg2              = 0x28D1u;
constexpr uint32_t kDcn41GpioHpdAAbs                = 0x5DB5u;
constexpr uint32_t kDcn41GpioHpdASeg2               = 0x28F5u;

enum class ConnectorKind : uint8_t {
    Unknown     = 0u,
    DisplayPort = 1u,
    Hdmi        = 2u,
    Dvi         = 3u,
    Edp         = 4u,
    UsbC        = 5u,
};

struct GpioPinEntry {
    uint32_t dataAReg { 0u };
    uint8_t  bitShift { 0u };
    uint8_t  maskBitShift { 0u };
    uint8_t  gpioId { 0u };
    bool     valid { false };
};

struct ConnectorInfo {
    uint16_t      connectorObjId { 0u };
    uint16_t      encoderObjId { 0u };
    uint16_t      extEncoderObjId { 0u };
    uint16_t      deviceTag { 0u };
    uint16_t      priorityId { 0u };
    ConnectorKind kind { ConnectorKind::Unknown };
    uint8_t       connectorEnum { 0u };
    uint8_t       dig { 0xFFu };
    uint8_t       phy { 0xFFu };
    uint8_t       i2cId { 0u };
    uint8_t       ddcLine { 0xFFu };
    uint32_t      ddcReg { 0u };
    uint8_t       hpdPinId { 0u };
    uint8_t       hpdIndex { 0xFFu };
    uint32_t      hpdReg { 0u };
    uint32_t      maxLinkRateMbps { 0u };
    uint8_t       bracketLen { 0u };
    uint8_t       bracketWidth { 0u };
    uint8_t       bracketConnId { 0u };
    bool          directPath { false };
    bool          hasI2c { false };
    bool          hasHpd { false };
    bool          hasBracket { false };
    bool          frlCapable { false };
};

struct DisplayTopology {
    bool          valid { false };
    bool          hasGpioLut { false };
    uint16_t      displayObjectInfoOffset { 0u };
    uint16_t      gpioPinLutOffset { 0u };
    uint16_t      versionSupported { 0u };
    uint8_t       count { 0u };
    uint8_t       dpCount { 0u };
    uint8_t       hdmiCount { 0u };
    uint8_t       maxFrlOutputs { kMaxHdmiFrlOutputs };
    ConnectorInfo connectors[kMaxConnectors] {};
};

inline ConnectorKind decode_connector_kind(uint16_t connectorObjId) {
    if ((connectorObjId & 0xF000u) != 0x3000u) return ConnectorKind::Unknown;
    switch (connectorObjId & 0xFFu) {
        case kConnObjIdDp:    return ConnectorKind::DisplayPort;
        case kConnObjIdHdmiA:
        case kConnObjIdHdmiB: return ConnectorKind::Hdmi;
        case kConnObjIdDviI:
        case kConnObjIdDviD:  return ConnectorKind::Dvi;
        case kConnObjIdEdp:   return ConnectorKind::Edp;
        case kConnObjIdUsbC:  return ConnectorKind::UsbC;
        default:              return ConnectorKind::Unknown;
    }
}

// Map internal UNIPHY A..D encoder object IDs to DCN 4.01 DIG/PHY index 0..3.
inline uint8_t decode_uniphy_index(uint16_t encoderObjId) {
    if ((encoderObjId & 0xF000u) != 0x2000u) return 0xFFu;
    const uint8_t id = static_cast<uint8_t>(encoderObjId & 0xFFu);
    const uint8_t inst = static_cast<uint8_t>((encoderObjId >> 8) & 0x0Fu);
    if (inst != 1u && inst != 2u) return 0xFFu;
    if (id == 0x1Eu) return static_cast<uint8_t>(inst - 1u);
    if (id == 0x20u) return static_cast<uint8_t>(inst + 1u);
    return 0xFFu;
}

inline uint8_t ddc_line_from_gpio_reg(uint32_t dataAReg) {
    if (dataAReg >= kDcn41GpioDdc1AAbs && dataAReg <= kDcn41GpioDdc1AAbs + 20u &&
        ((dataAReg - kDcn41GpioDdc1AAbs) & 3u) == 0u) {
        return static_cast<uint8_t>((dataAReg - kDcn41GpioDdc1AAbs) / 4u);
    }
    if (dataAReg >= kDcn41GpioDdc1ASeg2 && dataAReg <= kDcn41GpioDdc1ASeg2 + 20u &&
        ((dataAReg - kDcn41GpioDdc1ASeg2) & 3u) == 0u) {
        return static_cast<uint8_t>((dataAReg - kDcn41GpioDdc1ASeg2) / 4u);
    }
    return 0xFFu;
}

inline uint8_t hpd_index_from_gpio_shift(uint32_t dataAReg, uint8_t bitShift) {
    if (dataAReg != kDcn41GpioHpdAAbs && dataAReg != kDcn41GpioHpdASeg2) return 0xFFu;
    switch (bitShift) {
        case 0u:  return 0u;
        case 8u:  return 1u;
        case 16u: return 2u;
        case 24u: return 3u;
        case 26u: return 4u;
        default:  return 0xFFu;
    }
}

inline bool locate_master_data_table(const uint8_t *image, size_t length,
                                     size_t &romSizeOut, size_t &masterOffOut,
                                     uint16_t &masterSizeOut) {
    romSizeOut = 0u;
    masterOffOut = 0u;
    masterSizeOut = 0u;
    if (!image || length < 0x4Au || le16(image) != 0xAA55u) return false;
    const size_t romSize = static_cast<size_t>(image[2]) * 512u;
    if (romSize < 0x4Au || romSize > length || !checksum_ok(image, romSize)) return false;

    const size_t romHdr = le16(image + 0x48u);
    if (!table(image, romSize, romHdr, 0x22u, 2u, 2u) &&
        !table(image, romSize, romHdr, 0x22u, 2u, 3u)) {
        return false;
    }
    if (le32(image + romHdr + 4u) != 0x4D4F5441u) return false;

    const size_t masterOff = le16(image + romHdr + 0x20u);
    if (!table(image, romSize, masterOff, 4u, 2u, 1u)) return false;
    romSizeOut = romSize;
    masterOffOut = masterOff;
    masterSizeOut = le16(image + masterOff);
    return true;
}

inline uint16_t master_data_slot_offset(const uint8_t *image, size_t masterOff,
                                        uint16_t masterSize, uint16_t slot) {
    const size_t entryRel = 4u + static_cast<size_t>(slot) * 2u;
    if (!contains(masterSize, entryRel, 2u)) return 0u;
    return le16(image + masterOff + entryRel);
}

inline bool parse_gpio_pin_lut(const uint8_t *image, size_t romSize, size_t lutOff,
                               GpioPinEntry *entries, size_t maxEntries, size_t &outCount) {
    outCount = 0u;
    if (!image || !entries || maxEntries == 0u || !table(image, romSize, lutOff, 4u, 2u, 1u)) {
        return false;
    }
    const uint16_t declared = le16(image + lutOff);
    if (((declared - 4u) % 8u) != 0u) return false;
    const size_t total = (declared - 4u) / 8u;
    for (size_t i = 0u; i < total && outCount < maxEntries; ++i) {
        const uint8_t *e = image + lutOff + 4u + i * 8u;
        GpioPinEntry pin {};
        pin.dataAReg = le32(e);
        pin.bitShift = e[4];
        pin.maskBitShift = e[5];
        pin.gpioId = e[6];
        pin.valid = (pin.dataAReg != 0u && pin.gpioId != 0u);
        if (pin.valid) entries[outCount++] = pin;
    }
    return outCount > 0u;
}

inline const GpioPinEntry *find_gpio_pin(const GpioPinEntry *entries, size_t count, uint8_t gpioId) {
    if (!entries || gpioId == 0u) return nullptr;
    for (size_t i = 0u; i < count; ++i) {
        if (entries[i].valid && entries[i].gpioId == gpioId) return &entries[i];
    }
    return nullptr;
}

// Parse DisplayObjectInfo v1.5 (slot 22) and optional gpio_pin_lut v2.1 (slot 12).
// Degrades cleanly (returns false, zeroed out) if slot 22 is absent or malformed.
inline bool parse_display_topology(const uint8_t *image, size_t length, DisplayTopology &out) {
    out = {};
    size_t romSize = 0u;
    size_t masterOff = 0u;
    uint16_t masterSize = 0u;
    if (!locate_master_data_table(image, length, romSize, masterOff, masterSize)) return false;

    const uint16_t dispOff =
        master_data_slot_offset(image, masterOff, masterSize, kMasterDataSlotDisplayObjectInfo);
    if (!table(image, romSize, dispOff, 8u, 1u, 5u)) return false;

    const uint16_t dispSize = le16(image + dispOff);
    const uint8_t numPaths = image[dispOff + 6u];
    if (numPaths == 0u || numPaths > kMaxConnectors) return false;
    const size_t pathsBytes = static_cast<size_t>(numPaths) * 16u;
    if (!contains(dispSize, 8u, pathsBytes)) return false;

    GpioPinEntry gpioEntries[kMaxGpioPins] {};
    size_t gpioCount = 0u;
    const uint16_t gpioOff =
        master_data_slot_offset(image, masterOff, masterSize, kMasterDataSlotGpioPinLut);
    const bool hasGpio = (gpioOff != 0u) &&
                         parse_gpio_pin_lut(image, romSize, gpioOff, gpioEntries, kMaxGpioPins, gpioCount);

    DisplayTopology parsed {};
    parsed.hasGpioLut = hasGpio;
    parsed.displayObjectInfoOffset = dispOff;
    parsed.gpioPinLutOffset = hasGpio ? gpioOff : 0u;
    parsed.versionSupported = le16(image + dispOff + 4u);
    parsed.maxFrlOutputs = kMaxHdmiFrlOutputs;

    const size_t minRecOff = 8u + pathsBytes;
    for (uint8_t i = 0u; i < numPaths; ++i) {
        const uint8_t *p = image + dispOff + 8u + static_cast<size_t>(i) * 16u;
        ConnectorInfo c {};
        c.connectorObjId = le16(p + 0u);
        const uint16_t recOff = le16(p + 2u);
        c.encoderObjId = le16(p + 4u);
        c.extEncoderObjId = le16(p + 6u);
        const uint16_t encRecOff = le16(p + 8u);
        const uint16_t extEncRecOff = le16(p + 10u);
        c.deviceTag = le16(p + 12u);
        c.priorityId = le16(p + 14u);

        c.kind = decode_connector_kind(c.connectorObjId);
        c.connectorEnum = static_cast<uint8_t>((c.connectorObjId >> 8) & 0x0Fu);
        const uint8_t uniphy = decode_uniphy_index(c.encoderObjId);
        c.dig = uniphy;
        c.phy = uniphy;
        c.directPath = (c.extEncoderObjId == 0u && encRecOff == 0u && extEncRecOff == 0u && c.priorityId == 0u);

        if (recOff != 0u) {
            if (recOff < minRecOff || recOff >= dispSize) return false;
            size_t rpos = recOff;
            for (uint32_t recGuard = 0u; recGuard < 32u && rpos + 2u <= dispSize; ++recGuard) {
                const uint8_t *rec = image + dispOff + rpos;
                const uint8_t rtype = rec[0];
                const uint8_t rlen = rec[1];
                if (rtype == kAtomRecEnd) break;
                if (rlen < 2u || !contains(dispSize, rpos, rlen)) return false;

                if (rtype == kAtomRecI2c && rlen >= 4u) {
                    c.i2cId = rec[2];
                    c.hasI2c = true;
                    const GpioPinEntry *pin = hasGpio ? find_gpio_pin(gpioEntries, gpioCount, c.i2cId) : nullptr;
                    if (pin) {
                        c.ddcReg = pin->dataAReg;
                        c.ddcLine = ddc_line_from_gpio_reg(pin->dataAReg);
                    }
                    if (c.ddcLine == 0xFFu && c.i2cId >= 0x90u && c.i2cId <= 0x95u) {
                        c.ddcLine = static_cast<uint8_t>(c.i2cId - 0x90u);
                    }
                } else if (rtype == kAtomRecHpdInt && rlen >= 4u) {
                    c.hpdPinId = rec[2];
                    c.hasHpd = true;
                    const GpioPinEntry *pin = hasGpio ? find_gpio_pin(gpioEntries, gpioCount, c.hpdPinId) : nullptr;
                    if (pin) {
                        c.hpdReg = pin->dataAReg;
                        c.hpdIndex = hpd_index_from_gpio_shift(pin->dataAReg, pin->bitShift);
                    }
                    if (c.hpdIndex == 0xFFu && c.hpdPinId >= 1u && c.hpdPinId <= 5u) {
                        c.hpdIndex = static_cast<uint8_t>(c.hpdPinId - 1u);
                    }
                } else if (rtype == kAtomRecMaxLinkRate) {
                    if (rlen >= 6u) c.maxLinkRateMbps = le32(rec + 2u);
                    else if (rlen >= 4u) c.maxLinkRateMbps = le16(rec + 2u);
                } else if (rtype == kAtomRecBracketLayout && rlen >= 5u) {
                    c.bracketLen = rec[2];
                    c.bracketWidth = rec[3];
                    c.bracketConnId = rec[4];
                    c.hasBracket = true;
                }
                rpos += rlen;
            }
        }

        c.frlCapable = (c.kind == ConnectorKind::Hdmi && c.maxLinkRateMbps >= 3000u);
        if (c.kind == ConnectorKind::DisplayPort || c.kind == ConnectorKind::Edp || c.kind == ConnectorKind::UsbC) {
            ++parsed.dpCount;
        } else if (c.kind == ConnectorKind::Hdmi) {
            ++parsed.hdmiCount;
        }
        parsed.connectors[parsed.count++] = c;
    }

    parsed.valid = (parsed.count > 0u);
    out = parsed;
    return out.valid;
}

inline bool parse_vfct_display_topology(const uint8_t *vfct, size_t length, const PciIdentity &pci,
                                        DisplayTopology &out) {
    out = {};
    Board board {};
    const uint8_t *rom = nullptr;
    size_t romSize = 0u;
    if (!extract_vfct_rom(vfct, length, pci, board, rom, romSize)) return false;
    return parse_display_topology(rom, romSize, out);
}

inline const ConnectorInfo *find_connector_by_dig(const DisplayTopology &topo, uint8_t dig) {
    if (!topo.valid || dig >= 4u) return nullptr;
    for (uint8_t i = 0u; i < topo.count && i < kMaxConnectors; ++i) {
        if (topo.connectors[i].dig == dig) return &topo.connectors[i];
    }
    return nullptr;
}

// Tracks DCN 4.01's single HDMI 2.1 FRL link encoder (max_num_hdmi_frl_outputs = 1).
// Simultaneous dual-HDMI configurations grant FRL to at most one output and force TMDS on the second.
struct FrlEncoderBudget {
    uint8_t maxOutputs { kMaxHdmiFrlOutputs };
    uint8_t ownerDig { 0xFFu };

    void reset(uint8_t maxOut = kMaxHdmiFrlOutputs) {
        maxOutputs = (maxOut > kMaxHdmiFrlOutputs) ? kMaxHdmiFrlOutputs : maxOut;
        ownerDig = 0xFFu;
    }

    bool try_acquire(uint8_t dig) {
        if (maxOutputs == 0u || dig >= 4u) return false;
        if (ownerDig == 0xFFu || ownerDig == dig) {
            ownerDig = dig;
            return true;
        }
        return false;
    }

    void release(uint8_t dig) {
        if (ownerDig == dig) ownerDig = 0xFFu;
    }

    bool assign_hdmi_frl(const DisplayTopology *topo, uint8_t dig, bool wantsFrl) {
        if (!wantsFrl || dig >= 4u) {
            release(dig);
            return false;
        }
        if (topo && topo->valid) {
            const ConnectorInfo *c = find_connector_by_dig(*topo, dig);
            if (!c || c->kind != ConnectorKind::Hdmi || !c->frlCapable) {
                release(dig);
                return false;
            }
        }
        return try_acquire(dig);
    }
};

} // namespace rdna4atom
