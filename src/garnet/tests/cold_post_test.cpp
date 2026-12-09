// cold_post_test.cpp — Host tests for cohesive secondary GPU cold-POST module:
// bounded MP0_SMN_C2PMSG_33 / RCC_CONFIG_MEMSIZE polling, VBIOS waterfall with
// corruption & foreign-ROM rejection, need_post() truth table, and bounded
// AtomBIOS asic_init execution with register-access bounds enforcement.
#include "amd/cold_post.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void expect_u64(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s: got %#llx want %#llx\n",
                     what, (unsigned long long)got, (unsigned long long)want);
    }
}

std::string slurp(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void wr16(std::vector<uint8_t> &buf, size_t off, uint16_t v) {
    buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void wr32(std::vector<uint8_t> &buf, size_t off, uint32_t v) {
    wr16(buf, off + 0, static_cast<uint16_t>(v & 0xFFFFu));
    wr16(buf, off + 2, static_cast<uint16_t>(v >> 16));
}

void push_u8(std::vector<uint8_t> &b, uint8_t v) { b.push_back(v); }
void push_u16(std::vector<uint8_t> &b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
void push_u32(std::vector<uint8_t> &b, uint32_t v) {
    push_u16(b, static_cast<uint16_t>(v & 0xFFFFu));
    push_u16(b, static_cast<uint16_t>(v >> 16));
}

constexpr uint8_t attr_byte(uint8_t srcArg, uint8_t srcAlign, uint8_t dstSub = 0u) {
    return static_cast<uint8_t>((srcArg & 7u) | ((srcAlign & 7u) << 3) | ((dstSub & 3u) << 6));
}

std::vector<uint8_t> build_cold_post_rom(uint16_t vendorId,
                                         uint16_t deviceId,
                                         uint16_t subVendor,
                                         uint16_t subDevice,
                                         const std::vector<uint8_t> &asicInitCode,
                                         const std::vector<uint8_t> &iioPayload = {},
                                         bool fixLegacyChecksum = true) {
    constexpr size_t kRomSize = 65536u;
    std::vector<uint8_t> rom(kRomSize, 0u);
    rom[0] = 0x55u;
    rom[1] = 0xAAu;
    rom[2] = static_cast<uint8_t>(kRomSize / 512u); // 128 * 512 = 64 KiB

    constexpr uint16_t kRomHdr     = 0x0100u;
    constexpr uint16_t kPcirOff    = 0x0140u;
    constexpr uint16_t kMasterData = 0x0200u;
    constexpr uint16_t kMasterCmd  = 0x0400u;
    constexpr uint16_t kFwiOff     = 0x0600u;
    constexpr uint16_t kIioOff     = 0x0700u;
    constexpr uint16_t kAsicInit   = 0x0800u;

    wr16(rom, 0x18u, kPcirOff);
    wr32(rom, kPcirOff + 0x00u, 0x52494350u); // "PCIR"
    wr16(rom, kPcirOff + 0x04u, vendorId);
    wr16(rom, kPcirOff + 0x06u, deviceId);
    wr16(rom, kPcirOff + 0x10u, static_cast<uint16_t>(kRomSize / 512u));

    wr16(rom, 0x48u, kRomHdr);
    wr16(rom, kRomHdr + 0x00u, 0x0028u);
    rom[kRomHdr + 0x02u] = 2u;
    rom[kRomHdr + 0x03u] = 3u;
    wr32(rom, kRomHdr + 0x04u, 0x4D4F5441u); // "ATOM"
    wr16(rom, kRomHdr + 0x18u, subVendor);
    wr16(rom, kRomHdr + 0x1Au, subDevice);
    wr16(rom, kRomHdr + 0x1Cu, kPcirOff);
    wr16(rom, kRomHdr + 0x1Eu, kMasterCmd);
    wr16(rom, kRomHdr + 0x20u, kMasterData);

    // Master data table (slot 4 = firmware_info, slot 23 = iio).
    wr16(rom, kMasterData + 0x00u, 132u);
    rom[kMasterData + 0x02u] = 2u;
    rom[kMasterData + 0x03u] = 1u;
    wr16(rom, kMasterData + 4u + 4u * 2u, kFwiOff);

    // firmware_info v3.x with bios_scratch_reg_startaddr = 0x004C (scratch7 = 0x0053).
    wr16(rom, kFwiOff + 0x00u, 0x0020u);
    rom[kFwiOff + 0x02u] = 3u;
    rom[kFwiOff + 0x03u] = 4u;
    wr32(rom, kFwiOff + 0x08u, 150000u); // bootup SCLK
    wr32(rom, kFwiOff + 0x0Cu, 100000u); // bootup MCLK
    wr32(rom, kFwiOff + 0x18u, 0x004Cu); // BIOS_SCRATCH_0

    if (!iioPayload.empty()) {
        wr16(rom, kMasterData + 4u + 23u * 2u, kIioOff);
        wr16(rom, kIioOff + 0x00u, static_cast<uint16_t>(4u + iioPayload.size()));
        rom[kIioOff + 0x02u] = 1u;
        rom[kIioOff + 0x03u] = 1u;
        std::memcpy(rom.data() + kIioOff + 4u, iioPayload.data(), iioPayload.size());
    }

    // Master cmd table (slot 0 = asic_init v2.1).
    wr16(rom, kMasterCmd + 0x00u, 132u);
    rom[kMasterCmd + 0x02u] = 2u;
    rom[kMasterCmd + 0x03u] = 1u;
    wr16(rom, kMasterCmd + 4u, kAsicInit);

    wr16(rom, kAsicInit + 0x00u, static_cast<uint16_t>(6u + asicInitCode.size()));
    rom[kAsicInit + 0x02u] = 2u;
    rom[kAsicInit + 0x03u] = 1u;
    rom[kAsicInit + 0x04u] = 4u; // 4 workspace dwords
    rom[kAsicInit + 0x05u] = 0u;
    if (!asicInitCode.empty()) {
        std::memcpy(rom.data() + kAsicInit + 6u, asicInitCode.data(), asicInitCode.size());
    }

    if (fixLegacyChecksum) {
        uint8_t sum = 0u;
        for (size_t i = 0u; i + 1u < kRomSize; ++i) sum = static_cast<uint8_t>(sum + rom[i]);
        rom[kRomSize - 1u] = static_cast<uint8_t>(0u - sum);
    }
    return rom;
}

std::vector<uint8_t> build_vfct_table(const amdgpu::VbiosPciIdentity &id,
                                      const std::vector<uint8_t> &rom) {
    constexpr size_t kHdr = 0x4Cu;
    constexpr size_t kImgHdr = 28u;
    const size_t total = kHdr + kImgHdr + rom.size();
    std::vector<uint8_t> t(total, 0u);
    wr32(t, 0x00u, 0x54434656u); // "VFCT"
    wr32(t, 0x04u, static_cast<uint32_t>(total));
    t[0x08u] = 1u;
    wr32(t, 0x34u, static_cast<uint32_t>(kHdr));

    wr32(t, kHdr + 0u, id.bus);
    wr32(t, kHdr + 4u, id.slot);
    wr32(t, kHdr + 8u, id.function);
    wr16(t, kHdr + 12u, id.vendor);
    wr16(t, kHdr + 14u, id.device);
    wr16(t, kHdr + 16u, id.subVendor);
    wr16(t, kHdr + 18u, id.subDevice);
    wr32(t, kHdr + 24u, static_cast<uint32_t>(rom.size()));
    std::memcpy(t.data() + kHdr + kImgHdr, rom.data(), rom.size());

    uint8_t sum = 0u;
    for (size_t i = 0u; i < total; ++i) sum = static_cast<uint8_t>(sum + t[i]);
    t[0x09u] = static_cast<uint8_t>(0u - sum);
    return t;
}

std::vector<uint8_t> make_rdna4_asic_init_code(uint32_t expectedVramShiftReg = 0x0006u) {
    std::vector<uint8_t> code;
    // Write MM_INDEX_HI (expectedVramShiftReg) = (RCC_CONFIG_MEMSIZE - 1) >> 11
    push_u8(code, 3u);  push_u8(code, attr_byte(0u, 0u, 0u)); push_u8(code, 0u); push_u16(code, amdgpu::kRccConfigMemsizeDword);
    push_u8(code, 51u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 1u);
    push_u8(code, 27u); push_u8(code, attr_byte(0u, 0u, 0u)); push_u8(code, 0u); push_u8(code, 11u);
    push_u8(code, 1u);  push_u8(code, attr_byte(2u, 0u, 0u)); push_u16(code, static_cast<uint16_t>(expectedVramShiftReg)); push_u8(code, 0u);
    // BIOS_SCRATCH_7 (0x0053) |= ATOM_S7_ASIC_INIT_COMPLETE_MASK (0x00000200)
    push_u8(code, 13u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x0053u); push_u32(code, amdgpu::kAtomS7AsicInitCompleteMask);
    push_u8(code, 91u); // EOT
    return code;
}

struct MockColdPostEnv {
    std::unordered_map<uint32_t, uint32_t> regs;
    std::vector<uint8_t> smuioFlash;
    uint32_t smuioRomBaseBytes = 0u;
    uint32_t smuioCursor = 0u;
    uint32_t smuioIdxReg = 0x1000u + amdgpu::kSmuioRomIndexDword;
    uint32_t smuioDataReg = 0x1000u + amdgpu::kSmuioRomDataDword;
    uint32_t nbioRomOffReg = 0x2000u + amdgpu::kNbifRomOffsetCtrlDword;

    uint32_t pspReadyOnPoll = 1u;
    uint32_t vramReadyOnPoll = 1u;
    uint32_t pspPolls = 0u;
    uint32_t vramPolls = 0u;
    uint32_t sleepCalls = 0u;
    uint32_t vramMB = 16384u;
    bool     deadMmio = false;

    amdgpu::EarlyReadyOps early_ops() {
        amdgpu::EarlyReadyOps o {};
        o.ctx = this;
        o.read_psp_c2pmsg33 = [](void *c) -> uint32_t {
            auto *e = static_cast<MockColdPostEnv *>(c);
            ++e->pspPolls;
            if (e->deadMmio) return 0xFFFFFFFFu;
            return (e->pspPolls >= e->pspReadyOnPoll) ? amdgpu::kMp0C2pMsg33ReadyBit : 0u;
        };
        o.read_rcc_memsize = [](void *c) -> uint32_t {
            auto *e = static_cast<MockColdPostEnv *>(c);
            ++e->vramPolls;
            if (e->deadMmio) return 0xFFFFFFFFu;
            return (e->vramPolls >= e->vramReadyOnPoll) ? e->vramMB : 0u;
        };
        o.sleep_ms = [](void *c, uint32_t) { ++static_cast<MockColdPostEnv *>(c)->sleepCalls; };
        return o;
    }

    amdgpu::SmuioRomOps smuio_ops() {
        amdgpu::SmuioRomOps o {};
        o.ctx = this;
        o.reg_write32 = [](void *c, uint32_t reg, uint32_t val) {
            auto *e = static_cast<MockColdPostEnv *>(c);
            if (reg == e->smuioIdxReg) e->smuioCursor = val;
        };
        o.reg_read32 = [](void *c, uint32_t reg) -> uint32_t {
            auto *e = static_cast<MockColdPostEnv *>(c);
            if (reg != e->smuioDataReg) return 0xFFFFFFFFu;
            const size_t off = e->smuioCursor;
            e->smuioCursor += 4u;
            if (off + 4u > e->smuioFlash.size()) return 0xFFFFFFFFu;
            return static_cast<uint32_t>(e->smuioFlash[off + 0]) |
                   (static_cast<uint32_t>(e->smuioFlash[off + 1]) << 8) |
                   (static_cast<uint32_t>(e->smuioFlash[off + 2]) << 16) |
                   (static_cast<uint32_t>(e->smuioFlash[off + 3]) << 24);
        };
        o.smn_read32 = [](void *c, uint32_t smnDword) -> uint32_t {
            auto *e = static_cast<MockColdPostEnv *>(c);
            if (smnDword == e->nbioRomOffReg) return e->smuioRomBaseBytes >> 17;
            return 0xFFFFFFFFu;
        };
        return o;
    }

    amdgpu::AtomHwOps atom_ops() {
        amdgpu::AtomHwOps o {};
        o.ctx = this;
        o.reg_read32 = [](void *c, uint32_t reg) -> uint32_t {
            auto *e = static_cast<MockColdPostEnv *>(c);
            auto it = e->regs.find(reg);
            return it != e->regs.end() ? it->second : 0u;
        };
        o.reg_write32 = [](void *c, uint32_t reg, uint32_t val) {
            static_cast<MockColdPostEnv *>(c)->regs[reg] = val;
        };
        o.delay_us = [](void *, uint32_t) {};
        o.delay_ms = [](void *, uint32_t) {};
        return o;
    }
};

void test_opt_in_and_need_post_truth_table() {
    using namespace amdgpu;
    expect(!cold_post_opt_in(false, 0u) && !cold_post_opt_in(false, 1u), "cold-post absent OFF");
    expect(!cold_post_opt_in(true, 0u) && !cold_post_opt_in(true, 2u), "cold-post non-1 OFF");
    expect(cold_post_opt_in(true, 1u), "garnet-cold-post=1 enables cold POST");

    // Complete need_post() truth table.
    expect(!vbios_need_post({ kAtomS7AsicInitCompleteMask, 16384u, false, false }),
           "BIOS_SCRATCH_7 bit 9 set -> need_post=false");
    expect(!vbios_need_post({ 0u, 16384u, true, false }),
           "active OTG -> need_post=false");
    expect(!vbios_need_post({ 0u, 16384u, false, true }),
           "console FB located -> need_post=false");
    expect(!vbios_need_post({ 0xFFFFFFFFu, 16384u, false, false }),
           "dead 0xFFFFFFFF scratch7 -> Indeterminate (need_post=false)");
    expect(vbios_evaluate_post({ 0xFFFFFFFFu, 16384u, false, false }) == VbiosPostDecision::Indeterminate,
           "0xFFFFFFFF scratch7 classified Indeterminate");
    expect(vbios_need_post({ 0u, 16384u, false, false }),
           "un-POSTed secondary GPU (scratch7=0, no OTG, no console FB) -> need_post=true");
}

void test_early_ready_poll_and_vbios_waterfall() {
    using namespace amdgpu;

    const VbiosPciIdentity secPci { 3u, 0u, 0u, 0x1002u, 0x7590u, 0x1458u, 0x2415u };
    const VbiosPciIdentity priPci { 1u, 0u, 0u, 0x1002u, 0x7550u, 0x1002u, 0x0E3Au };

    const auto secRom = build_cold_post_rom(secPci.vendor, secPci.device,
                                            secPci.subVendor, secPci.subDevice,
                                            make_rdna4_asic_init_code());
    const auto priRom = build_cold_post_rom(priPci.vendor, priPci.device,
                                            priPci.subVendor, priPci.subDevice,
                                            make_rdna4_asic_init_code());
    expect(vbios_legacy_rom_checksum_ok(secRom.data(), secRom.size()),
           "synthetic ROM legacy 8-bit checksum valid");

    // Corrupt checksum rejected when strict checksum enabled.
    auto badCsumRom = secRom;
    badCsumRom[secRom.size() - 1u] ^= 0x01u;
    VbiosInfo info {};
    expect(!vbios_validate_with_checksum(badCsumRom.data(), badCsumRom.size(), &secPci, true, info),
           "corrupt legacy checksum rejected under strict validation");

    // 1. Early readiness timeout (PSP never ready) fails closed.
    {
        MockColdPostEnv env {};
        env.pspReadyOnPoll = 999u;
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.probeCtx = &env;
        plan.earlyTimeoutMs = 50u;
        plan.earlyPollMs = 10u;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::EarlyReadyTimeout, "PSP timeout fails closed");
        expect(cold_post_is_fatal(rep.status), "EarlyReadyTimeout is fatal");
        expect(!rep.earlyReady.pspReady && rep.earlyReady.vramReady, "reports PSP unready");
    }

    // 2. Foreign primary VFCT skipped -> falls back to SMUIO MMIO with NBIO 7.11.4 ROM offset!
    {
        MockColdPostEnv env {};
        env.pspReadyOnPoll = 3u;
        env.vramReadyOnPoll = 4u;
        env.regs[kRccConfigMemsizeDword] = 16384u;
        env.regs[0x0053u] = 0u;
        // Put valid secondary ROM at flash offset 2 * 128 KiB = 256 KiB.
        env.smuioRomBaseBytes = 2u << 17;
        env.smuioFlash.assign(env.smuioRomBaseBytes + secRom.size(), 0xFFu);
        std::memcpy(env.smuioFlash.data() + env.smuioRomBaseBytes, secRom.data(), secRom.size());

        const auto foreignVfct = build_vfct_table(priPci, priRom);
        auto corruptExpRom = secRom;
        corruptExpRom[0] = 0x00u; // break 0x55 0xAA

        auto smuioOps = env.smuio_ops();
        SmuioRomConfig smuioCfg { 0x1000u, 0x2000u, 7u, 11u, 4u };

        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.vfctBytes = foreignVfct.data();
        plan.vbiosSources.vfctLength = foreignVfct.size();
        plan.vbiosSources.expRomBytes = corruptExpRom.data();
        plan.vbiosSources.expRomLength = corruptExpRom.size();
        plan.vbiosSources.smuioOps = &smuioOps;
        plan.vbiosSources.smuioCfg = &smuioCfg;
        plan.atomOps = env.atom_ops();
        plan.pciId = secPci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;
        plan.requireLegacyChecksum = true;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::ColdPosted, "secondary cold-POST via SMUIO MMIO succeeds");
        expect(rep.vbiosSource == VbiosSource::SmuioMmio, "skipped foreign VFCT and corrupt ExpROM -> SmuioMmio");
        expect_u64("earlyReady settled on poll 4", rep.earlyReady.polls, 4u);
        expect_u64("MM_INDEX_HI computed from 16 GiB VRAM", env.regs[0x0006u], 7u);
        expect((rep.scratch7Post & kAtomS7AsicInitCompleteMask) != 0u,
               "BIOS_SCRATCH_7 bit 9 set after cold POST");
        expect(std::strcmp(cold_post_ioreg_value(rep.status), "cold-posted") == 0,
               "IORegistry status is cold-posted");
    }

    // 3. Already-POSTed GOP card skips AtomBIOS completely with 0 sleeps.
    {
        MockColdPostEnv env {};
        env.regs[0x0053u] = kAtomS7AsicInitCompleteMask;
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.atomOps = env.atom_ops();
        plan.pciId = secPci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::AlreadyPostedGop, "GOP card returns AlreadyPostedGop");
        expect_u64("zero sleeps on already-POSTed GOP card", rep.earlyReady.sleeps, 0u);
        expect_u64("zero AtomBIOS steps executed on GOP card", rep.atomResult.steps, 0u);
        expect(std::strcmp(cold_post_ioreg_value(rep.status), "gop") == 0, "IORegistry status is gop");
    }

    // 4. Un-POSTed secondary GPU with opt-in OFF reports UnpostedSkipped cleanly.
    {
        MockColdPostEnv env {};
        env.regs[0x0053u] = 0u;
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.expRomBytes = secRom.data();
        plan.vbiosSources.expRomLength = secRom.size();
        plan.atomOps = env.atom_ops();
        plan.pciId = secPci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = false;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::UnpostedSkipped, "opt-in OFF skips execution cleanly");
        expect(!cold_post_is_fatal(rep.status), "UnpostedSkipped is non-fatal");
        expect(rep.vbiosSource == VbiosSource::ExpansionRom, "still acquired validated Expansion ROM");
    }
}

void test_asic_init_bounds_hazard_and_step_cap() {
    using namespace amdgpu;
    const VbiosPciIdentity pci { 3u, 0u, 0u, 0x1002u, 0x7550u, 0x1002u, 0x0E3Au }; // Navi 48 identity

    // 1. Register-access hazard guard blocks ODM_MEM_PWR_CTRL2 (0x52EF) fail-closed.
    {
        std::vector<uint8_t> code;
        push_u8(code, 1u); push_u8(code, attr_byte(5u, 0u, 0u));
        push_u16(code, static_cast<uint16_t>(kColdPostHazardRegDword)); push_u32(code, 0x1234u);
        push_u8(code, 91u);
        const auto rom = build_cold_post_rom(pci.vendor, pci.device, pci.subVendor, pci.subDevice, code);

        MockColdPostEnv env {};
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.expRomBytes = rom.data();
        plan.vbiosSources.expRomLength = rom.size();
        plan.atomOps = env.atom_ops();
        plan.pciId = pci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::AsicInitFailed &&
               rep.atomResult.status == AtomStatus::RegOutOfBounds,
               "hazard register 0x52EF write blocked fail-closed with RegOutOfBounds");
        expect(env.regs.find(kColdPostHazardRegDword) == env.regs.end(),
               "hazard register 0x52EF was never written");
    }

    // 2. Register-access maxRegDword bound blocks out-of-range MMIO via regBlock + idx.
    {
        std::vector<uint8_t> code;
        push_u8(code, 58u); push_u16(code, 0x8000u); // SETREGBLOCK 0x8000
        push_u8(code, 1u);  push_u8(code, attr_byte(5u, 0u, 0u));
        push_u16(code, 0x1000u); push_u32(code, 0xCAFEu); // reg = 0x9000 >= maxRegDword(0x8000)
        push_u8(code, 91u);
        const auto rom = build_cold_post_rom(pci.vendor, pci.device, pci.subVendor, pci.subDevice, code);

        MockColdPostEnv env {};
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.expRomBytes = rom.data();
        plan.vbiosSources.expRomLength = rom.size();
        plan.atomOps = env.atom_ops();
        plan.pciId = pci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;
        plan.maxRegDword = 0x8000u;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::AsicInitFailed &&
               rep.atomResult.status == AtomStatus::RegOutOfBounds,
               "out-of-range regBlock+idx rejected with RegOutOfBounds");
        expect(env.regs.find(0x9000u) == env.regs.end(), "out-of-range register never written");
    }

    // 3. Step-budget exhaustion aborts infinite loop cleanly.
    {
        std::vector<uint8_t> code;
        push_u8(code, 67u); push_u16(code, 6u); // JMP rel 6 (self)
        const auto rom = build_cold_post_rom(pci.vendor, pci.device, pci.subVendor, pci.subDevice, code);

        MockColdPostEnv env {};
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.expRomBytes = rom.data();
        plan.vbiosSources.expRomLength = rom.size();
        plan.atomOps = env.atom_ops();
        plan.pciId = pci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;
        plan.maxSteps = 64u;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::AsicInitFailed &&
               rep.atomResult.status == AtomStatus::StepBudgetExceeded,
               "infinite loop aborted at exact step cap");
        expect_u64("stopped at 64 steps", rep.atomResult.steps, 64u);
    }

    // 4. IIO method writing hazard register 0x52EF is also caught by reg_bounds_ok.
    {
        std::vector<uint8_t> iio;
        push_u8(iio, 1u); push_u8(iio, 0x81u); // START write method id 0x81 (port 1)
        push_u8(iio, 3u); push_u16(iio, static_cast<uint16_t>(kColdPostHazardRegDword)); // IIO_WRITE 0x52EF
        push_u8(iio, 9u); // END

        std::vector<uint8_t> code;
        push_u8(code, 55u); push_u16(code, 1u); // SETPORT_ATI(IIO port 1)
        push_u8(code, 1u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x10u); push_u32(code, 1u);
        push_u8(code, 91u);
        const auto rom = build_cold_post_rom(pci.vendor, pci.device, pci.subVendor, pci.subDevice, code, iio);

        MockColdPostEnv env {};
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.expRomBytes = rom.data();
        plan.vbiosSources.expRomLength = rom.size();
        plan.atomOps = env.atom_ops();
        plan.pciId = pci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::AsicInitFailed &&
               rep.atomResult.status == AtomStatus::RegOutOfBounds,
               "IIO write to hazard register 0x52EF blocked fail-closed");
    }
}

void test_scratch7_and_smuio_nbif_configs() {
    using namespace amdgpu;

    // 1. BIOS_SCRATCH_7 resolution matches NBIF firmware_info / base[1] / 0x0053 fallback (never 0x35C7).
    VbiosInfo fwi {};
    fwi.biosScratch0Dword = 0x004Cu;
    expect_u64("scratch7 from firmware_info 0x004C", vbios_resolve_scratch7_dword(&fwi, 0u), 0x0053u);
    expect_u64("scratch7 from NBIF base[1]=0x14", vbios_resolve_scratch7_dword(nullptr, 0x0014u), 0x0053u);
    expect_u64("scratch7 fallback without discovery", vbios_resolve_scratch7_dword(nullptr, 0u), kBiosScratch7AbsFallback);

    // 2. SMUIO SPI flash fallback on NBIF 6.3.1 (Navi 44/48) with non-zero ROM offset and real subVendor/subDevice.
    const VbiosPciIdentity pci { 3u, 0u, 0u, 0x1002u, 0x7550u, 0x148Cu, 0x2433u };
    const auto rom = build_cold_post_rom(pci.vendor, pci.device, pci.subVendor, pci.subDevice,
                                         make_rdna4_asic_init_code());
    {
        MockColdPostEnv env {};
        env.smuioRomBaseBytes = 2u << 17; // 256 KiB SPI offset
        env.smuioFlash.assign(env.smuioRomBaseBytes + rom.size(), 0xFFu);
        std::memcpy(env.smuioFlash.data() + env.smuioRomBaseBytes, rom.data(), rom.size());

        const SmuioRomConfig nbif631 { 0x1000u, 0x2000u, 6u, 3u, 1u };
        const SmuioRomOps smuioOps = env.smuio_ops();
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.smuioOps = &smuioOps;
        plan.vbiosSources.smuioCfg = &nbif631;
        plan.atomOps = env.atom_ops();
        plan.pciId = pci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::ColdPosted &&
               rep.vbiosSource == VbiosSource::SmuioMmio &&
               rep.scratch7Dword == 0x0053u &&
               (rep.scratch7Post & kAtomS7AsicInitCompleteMask) != 0u,
               "NBIF 6.3.1 SmuioRomConfig enables SPI flash cold-POST fallback with offset and subIDs");
    }

    // 3. NBIF 6.3.1 with missing base[5] (0) fails closed instead of reading arbitrary SMN address.
    {
        MockColdPostEnv env {};
        env.smuioFlash = rom;
        const SmuioRomConfig badBase5 { 0x1000u, 0u, 6u, 3u, 1u };
        const SmuioRomOps smuioOps = env.smuio_ops();
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.smuioOps = &smuioOps;
        plan.vbiosSources.smuioCfg = &badBase5;
        plan.atomOps = env.atom_ops();
        plan.pciId = pci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::VbiosAcquireFailed,
               "NBIF 6.3.1 SmuioRomConfig without valid base[5] fails closed");
    }

    // 4. Null SmuioRomConfig cleanly disables SMUIO fallback when VFCT and Expansion ROM are absent.
    {
        MockColdPostEnv env {};
        env.smuioFlash = rom;
        const SmuioRomOps smuioOps = env.smuio_ops();
        ColdPostPlan plan {};
        plan.earlyOps = env.early_ops();
        plan.vbiosSources.smuioOps = &smuioOps;
        plan.vbiosSources.smuioCfg = nullptr;
        plan.atomOps = env.atom_ops();
        plan.pciId = pci;
        plan.probeCtx = &env;
        plan.read_reg32 = [](void *c, uint32_t r) -> uint32_t {
            return static_cast<MockColdPostEnv *>(c)->regs[r];
        };
        plan.optInColdPost = true;

        AtomVm vm {};
        std::vector<uint8_t> romBuf(kVbiosMaxBytes);
        const auto rep = cold_post_run(plan, vm, romBuf.data(), romBuf.size());
        expect(rep.status == ColdPostStatus::VbiosAcquireFailed,
               "nullptr SmuioRomConfig cleanly skips SMUIO flash acquisition");
    }
}

void test_kernel_cold_post_contracts(const std::string &root) {
    const std::string cp     = slurp(root + "/src/garnet/src/amd/cold_post.cpp");
    const std::string stages = slurp(root + "/src/garnet/src/GarnetDriverStages.cpp");

    expect(cp.find("extendedConfigRead32(offset)") != std::string::npos &&
           cp.find("extendedConfigWrite32(offset, val)") != std::string::npos,
           "cold_post.cpp dispatches >= 0x100 PCI config offsets to extendedConfig{Read,Write}32");
    expect(cp.find("cold_post_reg_access_allowed") != std::string::npos,
           "cold_post.cpp wires AtomBIOS register-access bounds & hazard guard");
    expect(stages.find("cold_post_wait_early_ready") != std::string::npos &&
           stages.find("cold_post_acquire_vbios_kernel") != std::string::npos &&
           stages.find("cold_post_exec_asic_init_kernel") != std::string::npos,
           "GarnetDriverStages.cpp delegates cold-POST and S3 wake POST to cold_post module");
    expect(stages.find("s3-wake: POST status indeterminate") != std::string::npos,
           "s3PostIfNeeded fails closed on Indeterminate (0xFFFFFFFF) scratch7");
}

} // namespace

int main(int argc, char **argv) {
    test_opt_in_and_need_post_truth_table();
    test_early_ready_poll_and_vbios_waterfall();
    test_asic_init_bounds_hazard_and_step_cap();
    test_scratch7_and_smuio_nbif_configs();
    if (argc > 1) test_kernel_cold_post_contracts(argv[1]);

    if (gFail != 0) {
        std::fprintf(stderr, "cold_post_test: %d/%d FAILED\n", gFail, gRun);
        return 1;
    }
    std::printf("cold_post_test: %d/%d PASS\n", gRun, gRun);
    return 0;
}
