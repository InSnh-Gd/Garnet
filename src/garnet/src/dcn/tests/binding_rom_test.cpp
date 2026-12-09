// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host test validating AtomBIOS DisplayObjectInfo v1.5 direct-path binding
// against dp_binding.h and dcn41_atom_pure.h (synthetic built-in fixtures or
// an external ROM file passed on argv[1]).
#include "dcn41_atom_pure.h"
#include "dp_binding.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

void put_le16(std::vector<uint8_t> &b, size_t off, uint16_t v) {
    b.at(off) = static_cast<uint8_t>(v & 0xFFu);
    b.at(off + 1u) = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void put_le32(std::vector<uint8_t> &b, size_t off, uint32_t v) {
    put_le16(b, off, static_cast<uint16_t>(v & 0xFFFFu));
    put_le16(b, off + 2u, static_cast<uint16_t>(v >> 16));
}

void fix_rom_checksum(std::vector<uint8_t> &b) {
    b.at(b.size() - 1u) = 0u;
    uint8_t sum = 0u;
    for (uint8_t x : b) sum = static_cast<uint8_t>(sum + x);
    b.at(b.size() - 1u) = static_cast<uint8_t>(0u - sum);
}

// Build a minimal valid ATOM ROM image containing DisplayObjectInfo v1.5 + gpio_pin_lut v2.1.
std::vector<uint8_t> make_synthetic_rom(bool navi48Layout) {
    std::vector<uint8_t> rom(2048u, 0u);
    put_le16(rom, 0u, 0xAA55u);
    rom[2] = static_cast<uint8_t>(rom.size() / 512u);
    put_le16(rom, 0x18u, 0xA0u);
    put_le16(rom, 0x48u, 0x60u);

    // atom_rom_header_v2_3 at 0x60
    put_le16(rom, 0x60u, 0x2Cu);
    rom[0x62u] = 2u;
    rom[0x63u] = 3u;
    put_le32(rom, 0x64u, 0x4D4F5441u); // "ATOM"
    put_le16(rom, 0x78u, 0x1DA2u);
    put_le16(rom, 0x7Au, navi48Layout ? 0xE490u : 0xE470u);
    put_le16(rom, 0x7Cu, 0xA0u);
    put_le16(rom, 0x80u, 0xC0u); // master data table

    // PCIR at 0xA0
    put_le32(rom, 0xA0u, 0x52494350u);
    put_le16(rom, 0xA4u, 0x1002u);
    put_le16(rom, 0xA6u, navi48Layout ? 0x7550u : 0x7590u);
    put_le16(rom, 0xAAu, 0x18u);
    put_le16(rom, 0xB0u, static_cast<uint16_t>(rom.size() / 512u));

    // Master Data Table v2.1 at 0xC0 (size 0x4A)
    put_le16(rom, 0xC0u, 0x4Au);
    rom[0xC2u] = 2u;
    rom[0xC3u] = 1u;
    put_le16(rom, 0xC0u + 4u + rdna4atom::kMasterDataSlotGpioPinLut * 2u, 0x200u);
    put_le16(rom, 0xC0u + 4u + rdna4atom::kMasterDataSlotDisplayObjectInfo * 2u, 0x300u);

    // gpio_pin_lut v2.1 at 0x200: 4 DDC + 4 HPD = 8 entries (4 + 64 = 68 bytes)
    put_le16(rom, 0x200u, 68u);
    rom[0x202u] = 2u;
    rom[0x203u] = 1u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const size_t e = 0x204u + i * 8u;
        put_le32(rom, e, rdna4atom::kDcn41GpioDdc1AAbs + i * 4u);
        rom[e + 4u] = 0u;
        rom[e + 5u] = 0u;
        rom[e + 6u] = static_cast<uint8_t>(0x90u + i);
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        const size_t e = 0x204u + (4u + i) * 8u;
        put_le32(rom, e, rdna4atom::kDcn41GpioHpdAAbs);
        rom[e + 4u] = static_cast<uint8_t>(i * 8u);
        rom[e + 5u] = static_cast<uint8_t>(i * 8u);
        rom[e + 6u] = static_cast<uint8_t>(i + 1u);
    }

    // DisplayObjectInfo v1.5 at 0x300: Navi 48 (2xDP+2xHDMI) or Navi 44 (1xDP+2xHDMI)
    struct PathSpec { uint16_t conn; uint16_t enc; uint16_t tag; uint8_t i2c; uint8_t hpd; uint32_t rate; };
    const std::vector<PathSpec> specs = navi48Layout
        ? std::vector<PathSpec>{
              { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u },
              { 0x3213u, 0x221Eu, 0x0080u, 0x91u, 2u, 13500u },
              { 0x330Cu, 0x2120u, 0x0200u, 0x92u, 3u, 12000u },
              { 0x340Cu, 0x2220u, 0x0400u, 0x93u, 4u, 12000u },
          }
        : std::vector<PathSpec>{
              { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u },
              { 0x320Cu, 0x221Eu, 0x0080u, 0x91u, 2u, 12000u },
              { 0x330Cu, 0x2120u, 0x0200u, 0x92u, 3u, 12000u },
          };

    const size_t disp = 0x300u;
    const size_t recStart = 8u + specs.size() * 16u;
    size_t recCur = recStart;
    rom[disp + 2u] = 1u;
    rom[disp + 3u] = 5u;
    put_le16(rom, disp + 4u, 0x0001u);
    rom[disp + 6u] = static_cast<uint8_t>(specs.size());

    for (size_t i = 0u; i < specs.size(); ++i) {
        const size_t p = disp + 8u + i * 16u;
        put_le16(rom, p + 0u, specs[i].conn);
        put_le16(rom, p + 2u, static_cast<uint16_t>(recCur));
        put_le16(rom, p + 4u, specs[i].enc);
        put_le16(rom, p + 12u, specs[i].tag);

        const size_t r = disp + recCur;
        // type=1 I2C (4B), type=2 HPD (4B), type=4 max link rate (8B), type=0xFF end (2B)
        rom[r + 0u] = rdna4atom::kAtomRecI2c;
        rom[r + 1u] = 4u;
        rom[r + 2u] = specs[i].i2c;
        rom[r + 4u] = rdna4atom::kAtomRecHpdInt;
        rom[r + 5u] = 4u;
        rom[r + 6u] = specs[i].hpd;
        rom[r + 8u] = rdna4atom::kAtomRecMaxLinkRate;
        rom[r + 9u] = 8u;
        put_le32(rom, r + 10u, specs[i].rate);
        rom[r + 16u] = rdna4atom::kAtomRecEnd;
        rom[r + 17u] = 2u;
        recCur += 18u;
    }
    put_le16(rom, disp, static_cast<uint16_t>(recCur));
    fix_rom_checksum(rom);
    return rom;
}

const uint8_t *find_atom_rom_slice(const std::vector<uint8_t> &bytes, size_t *outLen) {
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
            *outLen = romSize;
            return bytes.data() + off;
        }
    }
    return nullptr;
}

int verify_rom_image(const uint8_t *rom, size_t romLen, const char *label) {
    rdna4atom::DisplayTopology topo {};
    if (!rdna4atom::parse_display_topology(rom, romLen, topo)) {
        std::fprintf(stderr, "FAIL (%s): parse_display_topology failed\n", label);
        return 3;
    }
    unsigned directDp = 0u;
    for (uint8_t i = 0u; i < topo.count; ++i) {
        const auto &c = topo.connectors[i];
        const bool proof = rdna4_binding_direct_path(
            rom, romLen, topo.displayObjectInfoOffset, c.connectorObjId, c.encoderObjId) != 0;
        const uint32_t be = rdna4_binding_encoder(c.encoderObjId);
        if (c.kind == rdna4atom::ConnectorKind::DisplayPort && proof && be < 4u && c.dig == be) {
            ++directDp;
        }
        if (c.directPath != proof) {
            std::fprintf(stderr, "FAIL (%s): directPath mismatch on connector %u\n", label, i);
            return 4;
        }
    }
    if (directDp == 0u) {
        std::fprintf(stderr, "FAIL (%s): zero direct DP paths found\n", label);
        return 4;
    }
    std::printf("binding_rom_test (%s): PASS (%u connectors: %u DP, %u HDMI; %u direct DP)\n",
                label, topo.count, topo.dpCount, topo.hdmiCount, directDp);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 1) {
        const auto n48 = make_synthetic_rom(true);
        const auto n44 = make_synthetic_rom(false);
        const int rc48 = verify_rom_image(n48.data(), n48.size(), "synthetic-navi48-2dp2hdmi");
        if (rc48 != 0) return rc48;
        return verify_rom_image(n44.data(), n44.size(), "synthetic-navi44-1dp2hdmi");
    }
    if (argc != 2) return 2;

    FILE *f = std::fopen(argv[1], "rb");
    if (!f) return 2;
    std::fseek(f, 0, SEEK_END);
    const long length = std::ftell(f);
    std::rewind(f);
    if (length <= 0) {
        std::fclose(f);
        return 2;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    const size_t got = std::fread(bytes.data(), 1u, bytes.size(), f);
    std::fclose(f);
    if (got != bytes.size()) return 2;

    size_t sliceLen = 0u;
    const uint8_t *slice = find_atom_rom_slice(bytes, &sliceLen);
    if (!slice) return 3;
    return verify_rom_image(slice, sliceLen, argv[1]);
}
