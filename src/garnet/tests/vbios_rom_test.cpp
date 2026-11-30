#include "amd/vbios_rom.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

namespace {

static int gFailures = 0;

static void check(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++gFailures;
    }
}

static void wr16(std::vector<uint8_t> &buf, size_t off, uint16_t v) {
    buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

static void wr32(std::vector<uint8_t> &buf, size_t off, uint32_t v) {
    wr16(buf, off + 0, static_cast<uint16_t>(v & 0xFFFFu));
    wr16(buf, off + 2, static_cast<uint16_t>(v >> 16));
}

struct SyntheticRomCfg {
    size_t   size      = 58880u;
    uint16_t vendor    = 0x1002u;
    uint16_t device    = 0x7590u;
    uint16_t subVendor = 0x1EFEu;
    uint16_t subDevice = 0x0035u;
    uint32_t scratch0  = 0x004Cu;
    uint32_t bootSclk  = 120000u;
    uint32_t bootMclk  = 90000u;
    bool     addPcir   = true;
};

static std::vector<uint8_t> make_synthetic_rom(const SyntheticRomCfg &cfg) {
    std::vector<uint8_t> rom(cfg.size, 0u);
    rom[0] = 0x55u;
    rom[1] = 0xAAu;
    const size_t blocks = cfg.size / 512u;
    rom[2] = static_cast<uint8_t>(blocks <= 255u ? blocks : 0x80u);

    constexpr uint16_t kPcirOff      = 0x01B4u;
    constexpr uint16_t kRomHdrOff    = 0x0188u;
    constexpr uint16_t kMasterData   = 0x0200u;
    constexpr uint16_t kFwiOff       = 0x0300u;
    constexpr uint16_t kMasterCmd    = 0x0400u;
    constexpr uint16_t kAsicInitOff  = 0x0500u;

    if (cfg.addPcir) {
        wr16(rom, 0x18u, kPcirOff);
        wr32(rom, kPcirOff + 0x00u, 0x52494350u); // "PCIR"
        wr16(rom, kPcirOff + 0x04u, cfg.vendor);
        wr16(rom, kPcirOff + 0x06u, cfg.device);
        wr16(rom, kPcirOff + 0x0Au, 0x0018u);
        wr16(rom, kPcirOff + 0x10u, static_cast<uint16_t>(blocks));
    }

    wr16(rom, 0x48u, kRomHdrOff);
    wr16(rom, kRomHdrOff + 0x00u, 0x0028u);
    rom[kRomHdrOff + 0x02u] = 2u;
    rom[kRomHdrOff + 0x03u] = 3u;
    wr32(rom, kRomHdrOff + 0x04u, 0x4D4F5441u); // "ATOM"
    wr16(rom, kRomHdrOff + 0x18u, cfg.subVendor);
    wr16(rom, kRomHdrOff + 0x1Au, cfg.subDevice);
    wr16(rom, kRomHdrOff + 0x1Cu, cfg.addPcir ? kPcirOff : 0u);
    wr16(rom, kRomHdrOff + 0x1Eu, kMasterCmd);
    wr16(rom, kRomHdrOff + 0x20u, kMasterData);

    // Master data table with firmware_info at slot 4 (offset 4 + 4*2 = 12).
    wr16(rom, kMasterData + 0x00u, 0x004Au);
    rom[kMasterData + 0x02u] = 2u;
    rom[kMasterData + 0x03u] = 1u;
    wr16(rom, kMasterData + 0x0Cu, kFwiOff);

    // firmware_info v3.x
    wr16(rom, kFwiOff + 0x00u, 0x0040u);
    rom[kFwiOff + 0x02u] = 3u;
    rom[kFwiOff + 0x03u] = 4u;
    wr32(rom, kFwiOff + 0x08u, cfg.bootSclk);
    wr32(rom, kFwiOff + 0x0Cu, cfg.bootMclk);
    wr32(rom, kFwiOff + 0x18u, cfg.scratch0);

    // Master command table with asic_init at slot 0.
    wr16(rom, kMasterCmd + 0x00u, 0x0020u);
    rom[kMasterCmd + 0x02u] = 2u;
    rom[kMasterCmd + 0x03u] = 1u;
    wr16(rom, kMasterCmd + 0x04u, kAsicInitOff);

    // Minimal asic_init v2.1 table containing a single EOT (0x5B).
    wr16(rom, kAsicInitOff + 0x00u, 0x0007u);
    rom[kAsicInitOff + 0x02u] = 2u;
    rom[kAsicInitOff + 0x03u] = 1u;
    rom[kAsicInitOff + 0x04u] = 0u;
    rom[kAsicInitOff + 0x05u] = 0u;
    rom[kAsicInitOff + 0x06u] = 0x5Bu;
    return rom;
}

struct VfctEntrySpec {
    amdgpu::VbiosPciIdentity pci;
    std::vector<uint8_t>     image;
};

static std::vector<uint8_t> make_vfct(const std::vector<VfctEntrySpec> &entries,
                                      bool corruptChecksum = false) {
    constexpr size_t kHdrSize = 0x4Cu;
    constexpr size_t kEntryHdr = 28u;
    size_t total = kHdrSize;
    for (const auto &e : entries) total += kEntryHdr + e.image.size();

    std::vector<uint8_t> tbl(total, 0u);
    wr32(tbl, 0x00u, 0x54434656u); // "VFCT"
    wr32(tbl, 0x04u, static_cast<uint32_t>(total));
    tbl[0x08u] = 1u;
    wr32(tbl, 0x34u, static_cast<uint32_t>(kHdrSize));
    wr32(tbl, 0x38u, 0u);

    size_t off = kHdrSize;
    for (const auto &e : entries) {
        wr32(tbl, off + 0u,  e.pci.bus);
        wr32(tbl, off + 4u,  e.pci.slot);
        wr32(tbl, off + 8u,  e.pci.function);
        wr16(tbl, off + 12u, e.pci.vendor);
        wr16(tbl, off + 14u, e.pci.device);
        wr16(tbl, off + 16u, e.pci.subVendor);
        wr16(tbl, off + 18u, e.pci.subDevice);
        wr32(tbl, off + 24u, static_cast<uint32_t>(e.image.size()));
        off += kEntryHdr;
        if (!e.image.empty()) {
            std::memcpy(tbl.data() + off, e.image.data(), e.image.size());
            off += e.image.size();
        }
    }

    uint8_t sum = 0u;
    for (uint8_t b : tbl) sum = static_cast<uint8_t>(sum + b);
    tbl[0x09u] = static_cast<uint8_t>(0u - sum + (corruptChecksum ? 1u : 0u));
    return tbl;
}

static void test_early_ready_polling() {
    struct MockEarly {
        std::vector<uint32_t> pspSeq;
        std::vector<uint32_t> vramSeq;
        size_t pspIdx = 0;
        size_t vramIdx = 0;
        uint32_t sleptMs = 0;
        uint32_t sleepCalls = 0;
    };
    auto makeOps = [](MockEarly &m) {
        amdgpu::EarlyReadyOps ops {};
        ops.ctx = &m;
        ops.read_psp_c2pmsg33 = [](void *c) -> uint32_t {
            auto *s = static_cast<MockEarly *>(c);
            const uint32_t v = s->pspSeq[s->pspIdx < s->pspSeq.size() ? s->pspIdx : s->pspSeq.size() - 1];
            if (s->pspIdx + 1 < s->pspSeq.size()) ++s->pspIdx;
            return v;
        };
        ops.read_rcc_memsize = [](void *c) -> uint32_t {
            auto *s = static_cast<MockEarly *>(c);
            const uint32_t v = s->vramSeq[s->vramIdx < s->vramSeq.size() ? s->vramIdx : s->vramSeq.size() - 1];
            if (s->vramIdx + 1 < s->vramSeq.size()) ++s->vramIdx;
            return v;
        };
        ops.sleep_ms = [](void *c, uint32_t ms) {
            auto *s = static_cast<MockEarly *>(c);
            s->sleptMs += ms;
            ++s->sleepCalls;
        };
        return ops;
    };

    // 1. Primary GOP card: ready immediately with zero sleep.
    {
        MockEarly m { { 0x80000000u }, { 16384u } };
        const auto res = amdgpu::vbios_wait_early_ready(makeOps(m), 2000u, 10u);
        check(res.ready && res.pspReady && res.vramReady, "gop immediate ready");
        check(res.polls == 1u && res.sleeps == 0u && res.elapsedMs == 0u, "gop zero sleep");
        check(m.sleepCalls == 0u && res.vramMB == 16384u, "gop zero callback sleep & vram");
    }

    // 2. Cold secondary card: PSP settles on poll 4, VRAM settles on poll 7 (60 ms).
    {
        MockEarly m {
            { 0u, 0x10u, 0x20u, 0x80000000u },
            { 0u, 0u, 0u, 0u, 0u, 0u, 16384u }
        };
        const auto res = amdgpu::vbios_wait_early_ready(makeOps(m), 2000u, 10u);
        check(res.ready && res.pspReady && res.vramReady, "cold secondary ready within bound");
        check(res.polls == 7u && res.sleeps == 6u && res.elapsedMs == 60u, "cold secondary exact polls/elapsed");
        check(m.sleptMs == 60u && res.vramMB == 16384u, "cold secondary slept 60 ms");
    }

    // 3. Timeout with stuck PSP bootloader.
    {
        MockEarly m { { 0x00000001u }, { 16384u } };
        const auto res = amdgpu::vbios_wait_early_ready(makeOps(m), 2000u, 10u);
        check(!res.ready && !res.pspReady && res.vramReady, "stuck PSP reports pspReady=false, vramReady=true");
        check(res.elapsedMs == 2000u && res.sleeps == 200u, "stuck PSP exact 2000 ms bound");
    }

    // 4. Timeout with stuck VRAM size.
    {
        MockEarly m { { 0x80000000u }, { 0u } };
        const auto res = amdgpu::vbios_wait_early_ready(makeOps(m), 25u, 10u);
        check(!res.ready && res.pspReady && !res.vramReady, "stuck VRAM reports pspReady=true, vramReady=false");
        check(res.elapsedMs == 25u && res.sleeps == 3u, "non-multiple timeout clamps final nap");
    }

    // 5. All-ones bus error (0xFFFFFFFF) must NEVER pass bit-31 PSP check or VRAM check.
    {
        MockEarly m { { 0xFFFFFFFFu }, { 0xFFFFFFFFu } };
        const auto res = amdgpu::vbios_wait_early_ready(makeOps(m), 30u, 10u);
        check(!res.ready && !res.pspReady && !res.vramReady, "0xFFFFFFFF bus error rejected");
    }

    // 6. Null callbacks fail closed without crashing.
    {
        amdgpu::EarlyReadyOps empty {};
        const auto res = amdgpu::vbios_wait_early_ready(empty, 100u, 10u);
        check(!res.ready && res.polls == 0u, "null early-ready ops rejected");
    }
}

static void test_validation_and_bounds() {
    const SyntheticRomCfg cfg {};
    const amdgpu::VbiosPciIdentity pci { 9u, 0u, 0u, cfg.vendor, cfg.device, cfg.subVendor, cfg.subDevice };
    const auto validRom = make_synthetic_rom(cfg);

    amdgpu::VbiosInfo info {};
    check(amdgpu::vbios_validate(validRom.data(), validRom.size(), &pci, info), "valid synthetic RDNA4 ROM");
    check(info.imageSize == cfg.size && info.pciVendor == cfg.vendor && info.pciDevice == cfg.device,
          "validated ROM metadata");
    check(info.asicInitOffset == 0x0500u && info.asicInitFormatRev == 2u && info.asicInitContentRev == 1u,
          "validated asic_init header");
    check(info.biosScratch0Dword == cfg.scratch0 && info.bootupSclkIn10Khz == cfg.bootSclk &&
          info.bootupMclkIn10Khz == cfg.bootMclk, "validated firmware_info fields");

    // Large >128 KiB ROM using PCIR imageLength while legacy byte[2] is 0x80.
    {
        SyntheticRomCfg bigCfg = cfg;
        bigCfg.size = 262144u;
        const auto bigRom = make_synthetic_rom(bigCfg);
        amdgpu::VbiosInfo bigInfo {};
        check(amdgpu::vbios_validate(bigRom.data(), bigRom.size(), &pci, bigInfo), "256 KiB ROM validates via PCIR size");
        check(bigInfo.imageSize == 262144u, "256 KiB imageSize parsed");
    }

    // Bad 0xAA55 signature.
    {
        auto bad = validRom;
        bad[0] = 0x00u;
        check(!amdgpu::vbios_validate(bad.data(), bad.size(), &pci, info), "bad 0xAA55 rejected");
    }
    // Truncated buffer shorter than declared size.
    {
        check(!amdgpu::vbios_validate(validRom.data(), validRom.size() - 512u, &pci, info),
              "truncated ROM rejected");
    }
    // Too small (< 32 KiB).
    {
        std::vector<uint8_t> tiny(16384u, 0u);
        tiny[0] = 0x55u; tiny[1] = 0xAAu; tiny[2] = 32u;
        check(!amdgpu::vbios_validate(tiny.data(), tiny.size(), nullptr, info), "< 32 KiB ROM rejected");
    }
    // Bad "ATOM" magic.
    {
        auto bad = validRom;
        bad[0x0188u + 4u] = 'X';
        check(!amdgpu::vbios_validate(bad.data(), bad.size(), &pci, info), "bad ATOM magic rejected");
    }
    // OOB master command table.
    {
        auto bad = validRom;
        wr16(bad, 0x0188u + 0x1Eu, 0xFFFEu);
        check(!amdgpu::vbios_validate(bad.data(), bad.size(), &pci, info), "OOB masterCmd rejected");
    }
    // OOB asic_init table.
    {
        auto bad = validRom;
        wr16(bad, 0x0400u + 0x04u, 0xFFF8u);
        check(!amdgpu::vbios_validate(bad.data(), bad.size(), &pci, info), "OOB asic_init rejected");
    }
    // PCI device ID mismatch.
    {
        auto wrongPci = pci;
        wrongPci.device = 0x7550u;
        check(!amdgpu::vbios_validate(validRom.data(), validRom.size(), &wrongPci, info),
              "PCI device mismatch rejected");
    }
    // Missing PCIR rejected when expectedPci is provided, accepted when null.
    {
        SyntheticRomCfg noPcirCfg = cfg;
        noPcirCfg.addPcir = false;
        const auto noPcir = make_synthetic_rom(noPcirCfg);
        check(!amdgpu::vbios_validate(noPcir.data(), noPcir.size(), &pci, info),
              "missing PCIR rejected with expectedPci");
        check(amdgpu::vbios_validate(noPcir.data(), noPcir.size(), nullptr, info),
              "missing PCIR accepted without expectedPci");
    }
}

static void test_vfct_exprom_smuio_fallback() {
    const SyntheticRomCfg cfgPrimary { 58880u, 0x1002u, 0x7550u, 0x1002u, 0x0E36u, 0x004Cu, 0u, 0u, true };
    const SyntheticRomCfg cfgSecondary { 58880u, 0x1002u, 0x7590u, 0x1EFEu, 0x0035u, 0x004Cu, 0u, 0u, true };
    const amdgpu::VbiosPciIdentity primaryPci { 3u, 0u, 0u, 0x1002u, 0x7550u, 0x1002u, 0x0E36u };
    const amdgpu::VbiosPciIdentity secondaryPci { 9u, 0u, 0u, 0x1002u, 0x7590u, 0x1EFEu, 0x0035u };

    const auto primaryRom = make_synthetic_rom(cfgPrimary);
    const auto secondaryRom = make_synthetic_rom(cfgSecondary);

    std::vector<uint8_t> out(amdgpu::kVbiosMaxBytes, 0u);
    size_t outSize = 0u;
    amdgpu::VbiosInfo info {};

    // 1. Multi-entry VFCT picks exact matching BDF/PCI entry.
    {
        const auto vfct = make_vfct({ { primaryPci, primaryRom }, { secondaryPci, secondaryRom } });
        amdgpu::VbiosAcquireSources src {};
        src.vfctBytes = vfct.data();
        src.vfctLength = vfct.size();
        const auto got = amdgpu::vbios_acquire(src, secondaryPci, out.data(), out.size(), outSize, info);
        check(got == amdgpu::VbiosSource::Vfct && outSize == secondaryRom.size(),
              "multi-entry VFCT matches secondary BDF");
        check(info.pciDevice == 0x7590u && std::memcmp(out.data(), secondaryRom.data(), outSize) == 0,
              "multi-entry VFCT returns secondary ROM bytes");
    }

    // 2. VFCT belonging ONLY to primary GPU is skipped for secondary -> falls back to Expansion ROM BAR.
    {
        const auto primaryOnlyVfct = make_vfct({ { primaryPci, primaryRom } });
        amdgpu::VbiosAcquireSources src {};
        src.vfctBytes    = primaryOnlyVfct.data();
        src.vfctLength   = primaryOnlyVfct.size();
        src.expRomBytes  = secondaryRom.data();
        src.expRomLength = secondaryRom.size();
        const auto got = amdgpu::vbios_acquire(src, secondaryPci, out.data(), out.size(), outSize, info);
        check(got == amdgpu::VbiosSource::ExpansionRom && outSize == secondaryRom.size(),
              "mismatched VFCT falls back to PCI Expansion ROM");
    }

    // 3. Corrupt VFCT checksum and duplicate VFCT entries are rejected.
    {
        const auto badCsumVfct = make_vfct({ { secondaryPci, secondaryRom } }, true);
        const uint8_t *ptr = nullptr;
        size_t sz = 0u;
        check(!amdgpu::vbios_extract_vfct(badCsumVfct.data(), badCsumVfct.size(), secondaryPci, ptr, sz, info),
              "bad VFCT checksum rejected");

        const auto dupVfct = make_vfct({ { secondaryPci, secondaryRom }, { secondaryPci, secondaryRom } });
        check(!amdgpu::vbios_extract_vfct(dupVfct.data(), dupVfct.size(), secondaryPci, ptr, sz, info),
              "duplicate matching VFCT entries rejected");
    }

    // 4. SMUIO indirect ROM MMIO fallback with NBIF 6.3.1 / NBIO 7.11.4 SMN ROM offset (<< 17).
    struct MockSmuio {
        std::vector<uint8_t> spiFlash;
        uint32_t romIndexByte = 0u;
        uint32_t smnRomOffsetReg = 0u;
        uint32_t smnReads = 0u;
        uint32_t lastSmnAddr = 0u;
        uint32_t lastIdxReg = 0u;
        uint32_t expectedIdxReg = 0u;
        uint32_t expectedDataReg = 0u;
    };
    auto makeSmuioOps = [](MockSmuio &m) {
        amdgpu::SmuioRomOps ops {};
        ops.ctx = &m;
        ops.reg_write32 = [](void *c, uint32_t reg, uint32_t val) {
            auto *s = static_cast<MockSmuio *>(c);
            s->lastIdxReg = reg;
            if (reg == s->expectedIdxReg) s->romIndexByte = val;
        };
        ops.reg_read32 = [](void *c, uint32_t reg) -> uint32_t {
            auto *s = static_cast<MockSmuio *>(c);
            if (reg != s->expectedDataReg || s->romIndexByte + 4u > s->spiFlash.size()) return 0xFFFFFFFFu;
            const uint8_t *p = s->spiFlash.data() + s->romIndexByte;
            const uint32_t v = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
            s->romIndexByte += 4u;
            return v;
        };
        ops.smn_read32 = [](void *c, uint32_t smnDword) -> uint32_t {
            auto *s = static_cast<MockSmuio *>(c);
            ++s->smnReads;
            s->lastSmnAddr = smnDword;
            return s->smnRomOffsetReg;
        };
        return ops;
    };

    // NBIF 6.3.1 with offset units = 3 -> 3 << 17 = 0x60000 byte offset in SPI flash.
    {
        constexpr uint32_t kOffsetUnits = 3u;
        constexpr uint32_t kOffsetBytes = kOffsetUnits << 17;
        MockSmuio m {};
        m.spiFlash.assign(kOffsetBytes + secondaryRom.size(), 0xEEu);
        std::memcpy(m.spiFlash.data() + kOffsetBytes, secondaryRom.data(), secondaryRom.size());
        m.smnRomOffsetReg = kOffsetUnits;
        m.expectedIdxReg  = 0x16800u + amdgpu::kSmuioRomIndexDword;
        m.expectedDataReg = 0x16800u + amdgpu::kSmuioRomDataDword;

        amdgpu::SmuioRomConfig scfg { 0x16800u, 0x04040000u, 6u, 3u, 1u };
        auto sops = makeSmuioOps(m);

        std::vector<uint8_t> corruptExpRom(65536u, 0xFFu);
        amdgpu::VbiosAcquireSources src {};
        src.expRomBytes  = corruptExpRom.data();
        src.expRomLength = corruptExpRom.size();
        src.smuioOps     = &sops;
        src.smuioCfg     = &scfg;

        const auto got = amdgpu::vbios_acquire(src, secondaryPci, out.data(), out.size(), outSize, info);
        check(got == amdgpu::VbiosSource::SmuioMmio && outSize == secondaryRom.size(),
              "SMUIO MMIO fallback succeeds with NBIF 6.3.1 SMN offset");
        check(m.smnReads == 1u && m.lastSmnAddr == 0x04040000u + amdgpu::kNbifRomOffsetCtrlDword,
              "SMUIO MMIO read REGS_ROM_OFFSET_CTRL via SMN");
        check(std::memcmp(out.data(), secondaryRom.data(), outSize) == 0,
              "SMUIO MMIO bytes match SPI ROM at shifted offset");
    }

    // NBIO 7.11.4 also uses SMN ROM offset; NBIO 7.11.3 uses zero offset without SMN read.
    check(amdgpu::vbios_nbif_uses_rom_offset(6, 3, 1), "NBIF 6.3.1 uses ROM offset");
    check(amdgpu::vbios_nbif_uses_rom_offset(7, 11, 4), "NBIO 7.11.4 uses ROM offset");
    check(amdgpu::vbios_nbif_uses_rom_offset(7, 11, 5), "NBIO 7.11.5 uses ROM offset");
    check(!amdgpu::vbios_nbif_uses_rom_offset(7, 11, 0), "NBIO 7.11.0 uses zero ROM offset");
    check(!amdgpu::vbios_nbif_uses_rom_offset(7, 11, 3), "NBIO 7.11.3 uses zero ROM offset");

    {
        MockSmuio m {};
        m.spiFlash = secondaryRom;
        m.expectedIdxReg  = 0x16800u + amdgpu::kSmuioRomIndexDword;
        m.expectedDataReg = 0x16800u + amdgpu::kSmuioRomDataDword;
        amdgpu::SmuioRomConfig scfg { 0x16800u, 0u, 7u, 11u, 3u };
        auto sops = makeSmuioOps(m);
        check(amdgpu::vbios_read_smuio_rom(sops, scfg, &secondaryPci, out.data(), out.size(), outSize, info),
              "NBIO 7.11.3 reads SMUIO ROM at offset 0");
        check(m.smnReads == 0u, "NBIO 7.11.3 performs zero SMN reads");
    }

    // SMN bus error 0xFFFFFFFF fails closed.
    {
        MockSmuio m {};
        m.spiFlash = secondaryRom;
        m.smnRomOffsetReg = 0xFFFFFFFFu;
        m.expectedIdxReg  = 0x16800u + amdgpu::kSmuioRomIndexDword;
        m.expectedDataReg = 0x16800u + amdgpu::kSmuioRomDataDword;
        amdgpu::SmuioRomConfig scfg { 0x16800u, 0x04040000u, 7u, 11u, 4u };
        auto sops = makeSmuioOps(m);
        check(!amdgpu::vbios_read_smuio_rom(sops, scfg, &secondaryPci, out.data(), out.size(), outSize, info),
              "NBIO 7.11.4 SMN 0xFFFFFFFF fails closed");
    }
}

static void test_need_post_conservative() {
    // 1. BIOS_SCRATCH_7 bit 9 set -> already POSTed GOP.
    {
        const amdgpu::VbiosPostProbe p { amdgpu::kAtomS7AsicInitCompleteMask, 16384u, false, false };
        check(amdgpu::vbios_evaluate_post(p) == amdgpu::VbiosPostDecision::AlreadyPostedGop,
              "scratch7 bit 9 -> AlreadyPostedGop");
        check(!amdgpu::vbios_need_post(p), "scratch7 bit 9 -> need_post=false");
    }
    // 2. Active OTG overrides clear scratch7 -> never re-POST live GOP display.
    {
        const amdgpu::VbiosPostProbe p { 0u, 16384u, true, false };
        check(amdgpu::vbios_evaluate_post(p) == amdgpu::VbiosPostDecision::AlreadyPostedGop,
              "active OTG -> AlreadyPostedGop");
        check(!amdgpu::vbios_need_post(p), "active OTG -> need_post=false");
    }
    // 3. Located console FB overrides clear scratch7 -> never re-POST console GPU.
    {
        const amdgpu::VbiosPostProbe p { 0u, 16384u, false, true };
        check(!amdgpu::vbios_need_post(p), "console FB located -> need_post=false");
    }
    // 4. Unreadable MMIO 0xFFFFFFFF -> Indeterminate (never cold POST blindly).
    {
        const amdgpu::VbiosPostProbe p { 0xFFFFFFFFu, 16384u, false, false };
        check(amdgpu::vbios_evaluate_post(p) == amdgpu::VbiosPostDecision::Indeterminate,
              "0xFFFFFFFF scratch7 -> Indeterminate");
        check(!amdgpu::vbios_need_post(p), "Indeterminate -> need_post=false");
    }
    // 5. Clear scratch7 + inactive OTG + no console FB -> NeedsColdPost.
    {
        const amdgpu::VbiosPostProbe p { 0u, 16384u, false, false };
        check(amdgpu::vbios_evaluate_post(p) == amdgpu::VbiosPostDecision::NeedsColdPost,
              "un-POSTed secondary -> NeedsColdPost");
        check(amdgpu::vbios_need_post(p), "un-POSTed secondary -> need_post=true");
    }

    // Scratch7 offset resolution priority.
    amdgpu::VbiosInfo info {};
    info.biosScratch0Dword = 0x004Cu;
    check(amdgpu::vbios_resolve_scratch7_dword(&info, 0x0020u) == 0x0053u,
          "scratch7 prefers firmware_info biosScratch0Dword + 7");
    info.biosScratch0Dword = 0u;
    check(amdgpu::vbios_resolve_scratch7_dword(&info, 0x0014u) == 0x0053u,
          "scratch7 falls back to NBIO base[1] + 0x3f");
    check(amdgpu::vbios_resolve_scratch7_dword(nullptr, 0u) == amdgpu::kBiosScratch7AbsFallback,
          "scratch7 falls back to 0x0053");
}

static void test_external_rom_file(const char *path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        std::fprintf(stderr, "FAIL: could not open external ROM %s\n", path);
        ++gFailures;
        return;
    }
    const auto sz = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<uint8_t> bytes(sz);
    f.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(sz));

    amdgpu::VbiosInfo info {};
    check(amdgpu::vbios_validate(bytes.data(), bytes.size(), nullptr, info),
          "external RDNA4 VBIOS validates");
    check(info.asicInitOffset != 0u && info.asicInitFormatRev == 2u && info.asicInitContentRev >= 1u,
          "external RDNA4 VBIOS has v2.1+ asic_init table");
    std::printf("vbios_rom_test: external ROM OK: %zu bytes, PCI %04x:%04x (sub %04x:%04x), "
                "asic_init @ 0x%04x (%u B, v%u.%u), scratch0=0x%04x\n",
                info.imageSize, info.pciVendor, info.pciDevice, info.subVendor, info.subDevice,
                info.asicInitOffset, info.asicInitSize, info.asicInitFormatRev, info.asicInitContentRev,
                info.biosScratch0Dword);
}

} // namespace

int main(int argc, char **argv) {
    test_early_ready_polling();
    test_validation_and_bounds();
    test_vfct_exprom_smuio_fallback();
    test_need_post_conservative();
    if (argc > 1) test_external_rom_file(argv[1]);

    if (gFailures != 0) {
        std::fprintf(stderr, "vbios_rom_test: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("vbios_rom_test: PASS\n");
    return 0;
}
