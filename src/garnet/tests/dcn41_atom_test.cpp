#include "dcn/dcn41_atom_pure.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>

using Bytes = std::vector<uint8_t>;
using rdna4atom::Board;
using rdna4atom::ConnectorKind;
using rdna4atom::DisplayTopology;
using rdna4atom::FrlEncoderBudget;
using rdna4atom::PciIdentity;

static void expect(bool pass, const char *what) {
    if (!pass) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::exit(1);
    }
}

static void write(Bytes &bytes, size_t offset, uint32_t value, size_t width) {
    for (size_t index = 0; index < width; ++index)
        bytes.at(offset + index) = static_cast<uint8_t>(value >> (8u * index));
}

static void checksum(Bytes &bytes, size_t offset) {
    bytes.at(offset) = 0;
    uint8_t sum = 0;
    for (const auto value : bytes) sum += value;
    bytes.at(offset) = static_cast<uint8_t>(0u - sum);
}

static constexpr PciIdentity kBoard { 1, 2, 0, 0x1002, 0x7590, 0x1234, 0xabcd };

static Bytes rom_fixture() {
    Bytes bytes(1024);
    write(bytes, 0, 0x0002aa55, 3);
    write(bytes, 0x18, 0xa0, 2);
    write(bytes, 0x48, 0x60, 2);
    write(bytes, 0x60, 0x0302002c, 4);
    write(bytes, 0x64, 0x4d4f5441, 4);
    write(bytes, 0x78, 0xabcd1234, 4);
    write(bytes, 0x7c, 0xa0, 2);
    write(bytes, 0x80, 0xc0, 2);
    write(bytes, 0xa0, 0x52494350, 4);
    write(bytes, 0xa4, 0x75901002, 4);
    write(bytes, 0xaa, 0x18, 2);
    write(bytes, 0xb0, 2, 2);
    write(bytes, 0xc0, 0x0102004a, 4);
    write(bytes, 0xf4, 0x120, 2);
    write(bytes, 0xfa, 0x180, 2);
    write(bytes, 0x120, 0x00040054, 4);
    write(bytes, 0x13a, 0x70, 1);
    write(bytes, 0x160, 0x0506, 2);
    write(bytes, 0x180, 0x050400d4, 4);
    write(bytes, 0x18c, 4000, 2);
    write(bytes, 0x1b8, 120, 4);
    write(bytes, 0x1bc, 34, 4);
    write(bytes, 0x1c0, 56, 4);
    checksum(bytes, bytes.size() - 1);
    return bytes;
}

struct SyntheticConn {
    uint16_t connObjId;
    uint16_t encObjId;
    uint16_t deviceTag;
    uint8_t  i2cId;
    uint8_t  hpdPinId;
    uint32_t maxLinkRateMbps;
    uint8_t  bracketLen;
    uint8_t  bracketWidth;
    uint8_t  bracketConnId;
};

struct SyntheticGpio {
    uint32_t reg;
    uint8_t  shift;
    uint8_t  maskShift;
    uint8_t  id;
};

static Bytes topology_rom_fixture(uint16_t pciDevice,
                                  const std::vector<SyntheticConn> &conns,
                                  const std::vector<SyntheticGpio> &gpios,
                                  bool includeGpioSlot = true) {
    Bytes bytes(2048u, 0u);
    write(bytes, 0, 0x0004aa55u, 3); // 4 * 512 = 2048
    write(bytes, 0x18, 0xa0u, 2);
    write(bytes, 0x48, 0x60u, 2);
    write(bytes, 0x60, 0x0302002cu, 4);
    write(bytes, 0x64, 0x4d4f5441u, 4);
    write(bytes, 0x78, 0xabcd1234u, 4);
    write(bytes, 0x7c, 0xa0u, 2);
    write(bytes, 0x80, 0xc0u, 2);
    write(bytes, 0xa0, 0x52494350u, 4);
    write(bytes, 0xa4, static_cast<uint32_t>(0x1002u) | (static_cast<uint32_t>(pciDevice) << 16), 4);
    write(bytes, 0xaa, 0x18u, 2);
    write(bytes, 0xb0, 4u, 2);
    write(bytes, 0xc0, 0x0102004au, 4);
    write(bytes, 0xf4, 0x120u, 2);
    write(bytes, 0xfa, 0x180u, 2);
    write(bytes, 0x120, 0x00040054u, 4);
    write(bytes, 0x13a, 0x70u, 1);
    write(bytes, 0x160, 0x0506u, 2);
    write(bytes, 0x180, 0x050400d4u, 4);
    write(bytes, 0x18c, 4000u, 2);
    write(bytes, 0x1b8, 120u, 4);
    write(bytes, 0x1bc, 34u, 4);
    write(bytes, 0x1c0, 56u, 4);

    if (includeGpioSlot) {
        const size_t lutOff = 0x260u;
        write(bytes, 0xc0u + 4u + rdna4atom::kMasterDataSlotGpioPinLut * 2u, lutOff, 2);
        const uint16_t lutSize = static_cast<uint16_t>(4u + gpios.size() * 8u);
        write(bytes, lutOff, lutSize, 2);
        bytes[lutOff + 2u] = 2u;
        bytes[lutOff + 3u] = 1u;
        for (size_t i = 0u; i < gpios.size(); ++i) {
            const size_t e = lutOff + 4u + i * 8u;
            write(bytes, e, gpios[i].reg, 4);
            bytes[e + 4u] = gpios[i].shift;
            bytes[e + 5u] = gpios[i].maskShift;
            bytes[e + 6u] = gpios[i].id;
        }
    }

    const size_t dispOff = 0x400u;
    write(bytes, 0xc0u + 4u + rdna4atom::kMasterDataSlotDisplayObjectInfo * 2u, dispOff, 2);
    bytes[dispOff + 2u] = 1u;
    bytes[dispOff + 3u] = 5u;
    write(bytes, dispOff + 4u, 0x0001u, 2);
    bytes[dispOff + 6u] = static_cast<uint8_t>(conns.size());

    size_t recCur = 8u + conns.size() * 16u;
    for (size_t i = 0u; i < conns.size(); ++i) {
        const auto &c = conns[i];
        const size_t p = dispOff + 8u + i * 16u;
        write(bytes, p + 0u, c.connObjId, 2);
        write(bytes, p + 2u, static_cast<uint16_t>(recCur), 2);
        write(bytes, p + 4u, c.encObjId, 2);
        write(bytes, p + 12u, c.deviceTag, 2);

        const size_t r = dispOff + recCur;
        size_t pos = r;
        if (c.i2cId != 0u) {
            bytes[pos + 0u] = rdna4atom::kAtomRecI2c;
            bytes[pos + 1u] = 4u;
            bytes[pos + 2u] = c.i2cId;
            pos += 4u;
        }
        if (c.hpdPinId != 0u) {
            bytes[pos + 0u] = rdna4atom::kAtomRecHpdInt;
            bytes[pos + 1u] = 4u;
            bytes[pos + 2u] = c.hpdPinId;
            pos += 4u;
        }
        if (c.maxLinkRateMbps != 0u) {
            bytes[pos + 0u] = rdna4atom::kAtomRecMaxLinkRate;
            bytes[pos + 1u] = 8u;
            write(bytes, pos + 2u, c.maxLinkRateMbps, 4);
            pos += 8u;
        }
        if (c.bracketConnId != 0u) {
            bytes[pos + 0u] = rdna4atom::kAtomRecBracketLayout;
            bytes[pos + 1u] = 8u;
            bytes[pos + 2u] = c.bracketLen;
            bytes[pos + 3u] = c.bracketWidth;
            bytes[pos + 4u] = c.bracketConnId;
            pos += 8u;
        }
        bytes[pos + 0u] = rdna4atom::kAtomRecEnd;
        bytes[pos + 1u] = 2u;
        pos += 2u;
        recCur = pos - dispOff;
    }
    write(bytes, dispOff, static_cast<uint16_t>(recCur), 2);
    checksum(bytes, bytes.size() - 1u);
    return bytes;
}

static Bytes vfct_fixture(const Bytes &rom, uint16_t pciDevice = 0x7590u) {
    Bytes bytes(0x4c + 28);
    write(bytes, 0, 0x54434656, 4);
    write(bytes, 4, bytes.size() + rom.size(), 4);
    write(bytes, 8, 1, 1);
    write(bytes, 0x34, 0x4c, 4);
    write(bytes, 0x4c, 1, 4);
    write(bytes, 0x50, 2, 4);
    write(bytes, 0x58, static_cast<uint32_t>(0x1002u) | (static_cast<uint32_t>(pciDevice) << 16), 4);
    write(bytes, 0x60, 1, 4);
    write(bytes, 0x64, rom.size(), 4);
    bytes.insert(bytes.end(), rom.begin(), rom.end());
    checksum(bytes, 9);
    return bytes;
}

static void fixtures() {
    const auto rom = rom_fixture();
    const auto vfct = vfct_fixture(rom);
    Board board {};
    const uint8_t *romPtr = nullptr;
    size_t romSize = 0;
    expect(rdna4atom::extract_vfct_rom(vfct.data(), vfct.size(), kBoard, board, romPtr, romSize),
           "extract matching VFCT ROM slice with omitted subsystem and matching ATOM subsystem");
    expect(romPtr == vfct.data() + 0x4c + 28 && romSize == rom.size() &&
           std::equal(rom.begin(), rom.end(), romPtr),
           "extracted VFCT ROM pointer and byte length match validated image");
    expect(rdna4atom::parse_vfct(vfct.data(), vfct.size(), kBoard, board), "decode matching VFCT with omitted subsystem and matching ATOM subsystem");
    expect(board.channels == 6 && board.channelWidthBytes == 4 && board.crystalKhz == 40000 &&
           board.dramClockChange100Ns == 120 && board.stutterExit100Ns == 34 &&
           board.stutterEnterExit100Ns == 56, "decode independent UMC and DCE values in the documented units");

    // Graceful degradation when a ROM lacks DisplayObjectInfo slot 22.
    DisplayTopology missingTopo {};
    expect(!rdna4atom::parse_display_topology(rom.data(), rom.size(), missingTopo) &&
           !missingTopo.valid && missingTopo.count == 0u,
           "ROM without slot 22 degrades gracefully to empty topology");

    auto wrongPci = kBoard;
    wrongPci.bus = 2;
    expect(!rdna4atom::extract_vfct_rom(vfct.data(), vfct.size(), wrongPci, board, romPtr, romSize) &&
           board.channels == 0 && romPtr == nullptr && romSize == 0,
           "do not reuse board or ROM slice after a rejected exact BDF match");
    wrongPci = kBoard;
    wrongPci.subDevice = 0xabce;
    expect(!rdna4atom::parse_vfct(vfct.data(), vfct.size(), wrongPci, board), "reject mismatched ATOM subsystem");

    auto malformed = vfct;
    write(malformed, 0x5c, 0xabce1234, 4);
    checksum(malformed, 9);
    expect(!rdna4atom::parse_vfct(malformed.data(), malformed.size(), kBoard, board), "reject contradictory VFCT subsystem");
    malformed = vfct;
    malformed.insert(malformed.end(), vfct.begin() + 0x4c, vfct.end());
    write(malformed, 4, malformed.size(), 4);
    checksum(malformed, 9);
    expect(!rdna4atom::parse_vfct(malformed.data(), malformed.size(), kBoard, board), "reject duplicate matching VFCT images");
    malformed = vfct;
    write(malformed, 0x64, UINT32_MAX, 4);
    checksum(malformed, 9);
    expect(!rdna4atom::parse_vfct(malformed.data(), malformed.size(), kBoard, board), "reject VFCT image crossing the table boundary");

    malformed = rom;
    write(malformed, 0x180, 0x05040040, 4);
    checksum(malformed, malformed.size() - 1);
    expect(!rdna4atom::parse_rom(malformed.data(), malformed.size(), kBoard, board), "reject DCE latency fields beyond the declared table");
    write(malformed, 0x180, 0x060400d4, 4);
    checksum(malformed, malformed.size() - 1);
    expect(!rdna4atom::parse_rom(malformed.data(), malformed.size(), kBoard, board), "reject unknown DCE revision");
    malformed = rom;
    write(malformed, 0x161, 255, 1);
    checksum(malformed, malformed.size() - 1);
    expect(!rdna4atom::parse_rom(malformed.data(), malformed.size(), kBoard, board), "reject invalid width encoding before shift");

    // Multi-image AIB UEFI GOP ROM: PCIR image length covers trailing GOP image (romSize < pciImageBytes <= length).
    Bytes multiRom = rom;
    write(multiRom, 0xb0, 4, 2); // PCIR ImageLength = 4 * 512 = 2048 bytes (legacy ROM size = 1024 bytes)
    checksum(multiRom, 1023);
    multiRom.resize(2048, 0);
    expect(rdna4atom::parse_rom(multiRom.data(), multiRom.size(), kBoard, board) &&
           board.channels == 6 && board.crystalKhz == 40000,
           "accept multi-image AIB UEFI GOP ROM where romSize <= pciImageBytes <= length");
    expect(!rdna4atom::parse_rom(multiRom.data(), 1536, kBoard, board),
           "reject multi-image ROM whose PCIR image length exceeds buffer length");
    Bytes shortPci = rom;
    write(shortPci, 0xb0, 1, 2); // PCIR ImageLength = 512 < romSize (1024)
    checksum(shortPci, shortPci.size() - 1);
    expect(!rdna4atom::parse_rom(shortPci.data(), shortPci.size(), kBoard, board),
           "reject ROM whose PCIR image length is smaller than legacy ROM size");

    // ---- DisplayObjectInfo v1.5 + gpio_pin_lut v2.1 topology tests ----
    const std::vector<SyntheticGpio> stdGpios {
        { 0x5D91u, 0u, 0u, 0x90u },
        { 0x5D95u, 0u, 0u, 0x91u },
        { 0x5D99u, 0u, 0u, 0x92u },
        { 0x5D9Du, 0u, 0u, 0x93u },
        { 0x5DB5u, 0u, 0u, 1u },
        { 0x5DB5u, 8u, 8u, 2u },
        { 0x5DB5u, 16u, 16u, 3u },
        { 0x5DB5u, 24u, 24u, 4u },
        { 0x5DB5u, 26u, 26u, 5u },
    };

    // 1. Navi 48 AIB layout: 2x DP 2.1a (UHBR13.5 13500) + 2x HDMI 2.1 (FRL 12000).
    {
        const std::vector<SyntheticConn> n48Conns {
            { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u, 16u, 5u, 1u },
            { 0x3213u, 0x221Eu, 0x0080u, 0x91u, 2u, 13500u, 16u, 5u, 2u },
            { 0x330Cu, 0x2120u, 0x0200u, 0x92u, 3u, 12000u, 14u, 5u, 3u },
            { 0x340Cu, 0x2220u, 0x0400u, 0x93u, 4u, 12000u, 14u, 5u, 4u },
        };
        const Bytes n48Rom = topology_rom_fixture(0x7550u, n48Conns, stdGpios);
        const Bytes n48Vfct = vfct_fixture(n48Rom, 0x7550u);
        PciIdentity n48Pci = kBoard;
        n48Pci.device = 0x7550u;
        DisplayTopology topo {};
        expect(rdna4atom::parse_vfct_display_topology(n48Vfct.data(), n48Vfct.size(), n48Pci, topo),
               "parse Navi 48 VFCT DisplayObjectInfo v1.5 + gpio_pin_lut v2.1");
        expect(topo.valid && topo.hasGpioLut && topo.count == 4u &&
               topo.dpCount == 2u && topo.hdmiCount == 2u && topo.maxFrlOutputs == 1u,
               "Navi 48 2xDP+2xHDMI connector counts and single-FRL cap");
        expect(topo.connectors[0].kind == ConnectorKind::DisplayPort &&
               topo.connectors[0].dig == 0u && topo.connectors[0].ddcLine == 0u &&
               topo.connectors[0].ddcReg == 0x5D91u && topo.connectors[0].hpdIndex == 0u &&
               topo.connectors[0].hpdReg == 0x5DB5u && topo.connectors[0].maxLinkRateMbps == 13500u &&
               topo.connectors[0].hasBracket && topo.connectors[0].bracketConnId == 1u &&
               !topo.connectors[0].frlCapable,
               "Navi 48 DP0 UNIPHY A / DDC0 / HPD0 / UHBR13.5 / bracket decoded");
        expect(topo.connectors[2].kind == ConnectorKind::Hdmi &&
               topo.connectors[2].dig == 2u && topo.connectors[2].ddcLine == 2u &&
               topo.connectors[2].hpdIndex == 2u && topo.connectors[2].maxLinkRateMbps == 12000u &&
               topo.connectors[2].frlCapable,
               "Navi 48 HDMI0 UNIPHY C / DDC2 / HPD2 / FRL 12G decoded");
        expect(topo.connectors[3].kind == ConnectorKind::Hdmi &&
               topo.connectors[3].dig == 3u && topo.connectors[3].ddcLine == 3u &&
               topo.connectors[3].hpdIndex == 3u && topo.connectors[3].frlCapable,
               "Navi 48 HDMI1 UNIPHY D / DDC3 / HPD3 / FRL 12G decoded");

        // Enforce DCN 4.01 single FRL encoder cap across dual simultaneous HDMI outputs.
        FrlEncoderBudget frl {};
        expect(!frl.assign_hdmi_frl(&topo, 0u, true), "DP connector never granted HDMI FRL encoder");
        expect(frl.assign_hdmi_frl(&topo, 2u, true) && frl.ownerDig == 2u,
               "first HDMI 2.1 output acquires sole DCN 4.01 FRL encoder");
        expect(!frl.assign_hdmi_frl(&topo, 3u, true) && frl.ownerDig == 2u,
               "second simultaneous HDMI output denied FRL (forced TMDS)");
        frl.release(2u);
        expect(frl.assign_hdmi_frl(&topo, 3u, true) && frl.ownerDig == 3u,
               "second HDMI acquires FRL once first releases it");
    }

    // 2. Navi 44 AIB layout: 1x DP + 2x HDMI with non-identity AUX/DDC/HPD remapping in gpio_pin_lut!
    {
        const std::vector<SyntheticGpio> remappedGpios {
            { 0x5D9Du, 0u, 0u, 0x90u }, // i2cId 0x90 -> DDC3 (reg 0x5D9D)
            { 0x5D91u, 0u, 0u, 0x91u }, // i2cId 0x91 -> DDC0 (reg 0x5D91)
            { 0x5D99u, 0u, 0u, 0x92u }, // i2cId 0x92 -> DDC2 (reg 0x5D99)
            { 0x5DB5u, 16u, 16u, 1u },  // hpdPin 1 -> HPD2 (shift 16)
            { 0x5DB5u, 24u, 24u, 2u },  // hpdPin 2 -> HPD3 (shift 24)
            { 0x5DB5u, 0u, 0u, 3u },    // hpdPin 3 -> HPD0 (shift 0)
        };
        const std::vector<SyntheticConn> n44Conns {
            { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u, 0u, 0u, 0u }, // DIG0 -> DDC3, HPD2
            { 0x320Cu, 0x221Eu, 0x0080u, 0x91u, 2u, 12000u, 0u, 0u, 0u }, // DIG1 -> DDC0, HPD3
            { 0x330Cu, 0x2120u, 0x0200u, 0x92u, 3u, 0u,     0u, 0u, 0u }, // DIG2 -> DDC2, HPD0 (TMDS-only)
        };
        const Bytes n44Rom = topology_rom_fixture(0x7590u, n44Conns, remappedGpios);
        DisplayTopology topo {};
        expect(rdna4atom::parse_display_topology(n44Rom.data(), n44Rom.size(), topo),
               "parse Navi 44 1xDP+2xHDMI non-identity GPIO remapped ROM");
        expect(topo.count == 3u && topo.dpCount == 1u && topo.hdmiCount == 2u,
               "Navi 44 1xDP+2xHDMI counts");
        expect(topo.connectors[0].dig == 0u && topo.connectors[0].ddcLine == 3u && topo.connectors[0].hpdIndex == 2u,
               "non-identity DIG0 -> DDC3 / HPD2 resolved via gpio_pin_lut");
        expect(topo.connectors[1].dig == 1u && topo.connectors[1].ddcLine == 0u && topo.connectors[1].hpdIndex == 3u &&
               topo.connectors[1].frlCapable,
               "non-identity DIG1 -> DDC0 / HPD3 FRL-capable resolved");
        expect(topo.connectors[2].dig == 2u && topo.connectors[2].ddcLine == 2u && topo.connectors[2].hpdIndex == 0u &&
               !topo.connectors[2].frlCapable,
               "non-identity DIG2 -> DDC2 / HPD0 TMDS-only resolved");
    }

    // 3. Navi 44 3x DP + 1x HDMI without slot 12 (fallback I2C/HPD decode).
    {
        const std::vector<SyntheticConn> conns3dp {
            { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u, 0u, 0u, 0u },
            { 0x3213u, 0x221Eu, 0x0080u, 0x91u, 2u, 13500u, 0u, 0u, 0u },
            { 0x3313u, 0x2120u, 0x0200u, 0x92u, 3u, 13500u, 0u, 0u, 0u },
            { 0x340Cu, 0x2220u, 0x0400u, 0x93u, 4u, 12000u, 0u, 0u, 0u },
        };
        const Bytes noLutRom = topology_rom_fixture(0x7590u, conns3dp, {}, /*includeGpioSlot=*/false);
        DisplayTopology topo {};
        expect(rdna4atom::parse_display_topology(noLutRom.data(), noLutRom.size(), topo) &&
               !topo.hasGpioLut && topo.dpCount == 3u && topo.hdmiCount == 1u &&
               topo.connectors[3].ddcLine == 3u && topo.connectors[3].hpdIndex == 3u,
               "3xDP+1xHDMI without gpio_pin_lut degrades cleanly using standard ID mapping");
    }

    // 4. Bounds checks on malformed DisplayObjectInfo v1.5 tables.
    {
        const std::vector<SyntheticConn> one {
            { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u, 0u, 0u, 0u },
        };
        const Bytes base = topology_rom_fixture(0x7550u, one, stdGpios);
        DisplayTopology topo {};

        // numPaths == 0 -> rejected
        Bytes bad = base;
        bad[0x406u] = 0u;
        checksum(bad, bad.size() - 1u);
        expect(!rdna4atom::parse_display_topology(bad.data(), bad.size(), topo),
               "reject DisplayObjectInfo with numPaths == 0");

        // recOff points inside path array -> rejected
        bad = base;
        write(bad, 0x408u + 2u, 8u, 2);
        checksum(bad, bad.size() - 1u);
        expect(!rdna4atom::parse_display_topology(bad.data(), bad.size(), topo),
               "reject path record offset overlapping path array");

        // TLV rlen == 0 -> rejected (no infinite loop)
        bad = base;
        bad[0x400u + 8u + 16u + 1u] = 0u;
        checksum(bad, bad.size() - 1u);
        expect(!rdna4atom::parse_display_topology(bad.data(), bad.size(), topo),
               "reject TLV record with length < 2");

        // TLV rlen crosses dispSize -> rejected
        bad = base;
        bad[0x400u + 8u + 16u + 1u] = 0xFEu;
        checksum(bad, bad.size() - 1u);
        expect(!rdna4atom::parse_display_topology(bad.data(), bad.size(), topo),
               "reject TLV record exceeding DisplayObjectInfo declared size");
    }
}

static const uint8_t *find_rom_slice_cli(const Bytes &bytes, size_t *outLen) {
    if (bytes.size() >= 0x4Au && rdna4atom::le16(bytes.data()) == 0xAA55u) {
        *outLen = bytes.size();
        return bytes.data();
    }
    for (size_t off = 0u; off + 0x4Au <= bytes.size(); off += 512u) {
        if (rdna4atom::le16(bytes.data() + off) != 0xAA55u) continue;
        size_t romSize = 0u, masterOff = 0u;
        uint16_t masterSize = 0u;
        if (rdna4atom::locate_master_data_table(bytes.data() + off, bytes.size() - off,
                                                romSize, masterOff, masterSize)) {
            *outLen = bytes.size() - off;
            return bytes.data() + off;
        }
    }
    return nullptr;
}

int main(int argc, char **argv) {
    if (argc != 1) {
        expect(argc == 4 || argc == 5 || argc == 7 || argc == 8,
               "usage: dcn41_atom_test FILE [DEVICE] SUBVENDOR SUBDEVICE [BUS SLOT FUNCTION]");
        std::ifstream in(argv[1], std::ios::binary);
        expect(static_cast<bool>(in), "open firmware file");
        const Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto pci = kBoard;
        const bool hasDeviceArg = (argc == 5 || argc == 8);
        int argi = 2;
        if (hasDeviceArg) {
            pci.device = static_cast<uint16_t>(std::strtoul(argv[argi++], nullptr, 0));
        }
        pci.subVendor = static_cast<uint16_t>(std::strtoul(argv[argi++], nullptr, 0));
        pci.subDevice = static_cast<uint16_t>(std::strtoul(argv[argi++], nullptr, 0));
        Board board {};
        DisplayTopology topo {};
        if (argc == 7 || argc == 8) {
            pci.bus = static_cast<uint8_t>(std::strtoul(argv[argi++], nullptr, 0));
            pci.slot = static_cast<uint8_t>(std::strtoul(argv[argi++], nullptr, 0));
            pci.function = static_cast<uint8_t>(std::strtoul(argv[argi++], nullptr, 0));
            expect(rdna4atom::parse_vfct(bytes.data(), bytes.size(), pci, board), "decode external VFCT");
            (void)rdna4atom::parse_vfct_display_topology(bytes.data(), bytes.size(), pci, topo);
        } else {
            size_t sliceLen = 0u;
            const uint8_t *slice = find_rom_slice_cli(bytes, &sliceLen);
            expect(slice != nullptr && rdna4atom::parse_rom(slice, sliceLen, pci, board),
                   "decode external ATOM ROM");
            (void)rdna4atom::parse_display_topology(slice, sliceLen, topo);
        }
        std::printf("channels=%u channel_width_bytes=%u crystal_khz=%u mclk_change_100ns=%u sr_exit_100ns=%u sr_enter_exit_100ns=%u\n",
                    board.channels, board.channelWidthBytes, board.crystalKhz, board.dramClockChange100Ns,
                    board.stutterExit100Ns, board.stutterEnterExit100Ns);
        if (topo.valid) {
            std::printf("topology: %u connectors (dp=%u hdmi=%u gpio_lut=%u)\n",
                        topo.count, topo.dpCount, topo.hdmiCount, topo.hasGpioLut ? 1u : 0u);
            for (uint8_t i = 0u; i < topo.count; ++i) {
                const auto &c = topo.connectors[i];
                std::printf("  [%u] obj=%#06x enc=%#06x kind=%u dig=%u ddc=%u(reg=%#x) hpd=%u(reg=%#x) maxRate=%uMbps frl=%u\n",
                            i, c.connectorObjId, c.encoderObjId, static_cast<unsigned>(c.kind),
                            c.dig, c.ddcLine, c.ddcReg, c.hpdIndex, c.hpdReg,
                            c.maxLinkRateMbps, c.frlCapable ? 1u : 0u);
            }
        }
        return 0;
    }
    fixtures();
    std::puts("DCN 4.01 ATOM board inputs: PASS");
    return 0;
}
