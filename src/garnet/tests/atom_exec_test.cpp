#include "amd/atom_exec.h"
#include "amd/vbios_rom.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>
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

static void push_u8(std::vector<uint8_t> &b, uint8_t v) { b.push_back(v); }
static void push_u16(std::vector<uint8_t> &b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
static void push_u32(std::vector<uint8_t> &b, uint32_t v) {
    push_u16(b, static_cast<uint16_t>(v & 0xFFFFu));
    push_u16(b, static_cast<uint16_t>(v >> 16));
}

// Encode AtomBIOS operand attribute byte:
//   bits [2:0] = srcArg (0=REG, 1=PS, 2=WS, 3=FB, 4=ID, 5=IMM, 6=PLL, 7=MC)
//   bits [5:3] = srcAlign (0=DW, 1=W0, 2=W8, 3=W16, 4=B0, 5=B8, 6=B16, 7=B24)
//   bits [7:6] = dstSubAlign (0..3)
constexpr uint8_t attr_byte(uint8_t srcArg, uint8_t srcAlign, uint8_t dstSub = 0u) {
    return static_cast<uint8_t>((srcArg & 7u) | ((srcAlign & 7u) << 3) | ((dstSub & 3u) << 6));
}

struct CmdTableSpec {
    uint8_t              slot;
    uint8_t              frev;
    uint8_t              crev;
    uint8_t              wsWords;
    uint8_t              psBytes;
    std::vector<uint8_t> code;
};

struct DataTableSpec {
    uint8_t              slot;
    std::vector<uint8_t> payload; // excluding 4-byte common header
};

static std::vector<uint8_t> build_test_rom(const std::vector<CmdTableSpec> &cmds,
                                           const std::vector<DataTableSpec> &datas = {}) {
    constexpr size_t kRomSize = 32768u;
    std::vector<uint8_t> rom(kRomSize, 0u);
    rom[0] = 0x55u;
    rom[1] = 0xAAu;
    rom[2] = static_cast<uint8_t>(kRomSize / 512u);

    constexpr uint16_t kRomHdr     = 0x0100u;
    constexpr uint16_t kPcirOff    = 0x0140u;
    constexpr uint16_t kMasterData = 0x0200u;
    constexpr uint16_t kMasterCmd  = 0x0400u;

    wr16(rom, 0x18u, kPcirOff);
    wr32(rom, kPcirOff + 0x00u, 0x52494350u);
    wr16(rom, kPcirOff + 0x04u, 0x1002u);
    wr16(rom, kPcirOff + 0x06u, 0x7590u);
    wr16(rom, kPcirOff + 0x10u, static_cast<uint16_t>(kRomSize / 512u));

    wr16(rom, 0x48u, kRomHdr);
    wr16(rom, kRomHdr + 0x00u, 0x0028u);
    rom[kRomHdr + 0x02u] = 2u;
    rom[kRomHdr + 0x03u] = 3u;
    wr32(rom, kRomHdr + 0x04u, 0x4D4F5441u);
    wr16(rom, kRomHdr + 0x1Cu, kPcirOff);
    wr16(rom, kRomHdr + 0x1Eu, kMasterCmd);
    wr16(rom, kRomHdr + 0x20u, kMasterData);

    // Master data table (up to 64 slots = 132 bytes).
    wr16(rom, kMasterData + 0x00u, 132u);
    rom[kMasterData + 0x02u] = 2u;
    rom[kMasterData + 0x03u] = 1u;

    // Master cmd table (up to 64 slots = 132 bytes).
    wr16(rom, kMasterCmd + 0x00u, 132u);
    rom[kMasterCmd + 0x02u] = 2u;
    rom[kMasterCmd + 0x03u] = 1u;

    uint16_t cursor = 0x0600u;
    for (const auto &d : datas) {
        const uint16_t sz = static_cast<uint16_t>(4u + d.payload.size());
        wr16(rom, kMasterData + 4u + static_cast<size_t>(d.slot) * 2u, cursor);
        wr16(rom, cursor + 0u, sz);
        rom[cursor + 2u] = 1u;
        rom[cursor + 3u] = 1u;
        if (!d.payload.empty())
            std::memcpy(rom.data() + cursor + 4u, d.payload.data(), d.payload.size());
        cursor = static_cast<uint16_t>((cursor + sz + 3u) & ~3u);
    }

    for (const auto &c : cmds) {
        const uint16_t sz = static_cast<uint16_t>(6u + c.code.size());
        wr16(rom, kMasterCmd + 4u + static_cast<size_t>(c.slot) * 2u, cursor);
        wr16(rom, cursor + 0u, sz);
        rom[cursor + 2u] = c.frev;
        rom[cursor + 3u] = c.crev;
        rom[cursor + 4u] = c.wsWords;
        rom[cursor + 5u] = c.psBytes;
        if (!c.code.empty())
            std::memcpy(rom.data() + cursor + 6u, c.code.data(), c.code.size());
        cursor = static_cast<uint16_t>((cursor + sz + 3u) & ~3u);
    }

    return rom;
}

struct RegWrite {
    uint32_t reg;
    uint32_t val;
};

struct MockHw {
    std::unordered_map<uint32_t, uint32_t> regs;
    std::unordered_map<uint32_t, uint32_t> pll;
    std::unordered_map<uint32_t, uint32_t> mc;
    std::unordered_map<uint32_t, uint32_t> pci;
    std::unordered_map<uint32_t, uint32_t> smn;
    std::vector<RegWrite> writes;
    uint32_t regReads = 0u;
    uint32_t delayUsTotal = 0u;
    uint32_t delayMsTotal = 0u;
    uint32_t pciePollReadyAfter = 0u; // if > 0, PCIE_DATA returns 0x80000000 after N reads of 0x58184
    uint32_t pcie33Reads = 0u;
    bool     providePci = true;

    amdgpu::AtomHwOps ops() {
        amdgpu::AtomHwOps o {};
        o.ctx = this;
        o.reg_read32 = [](void *c, uint32_t reg) -> uint32_t {
            auto *h = static_cast<MockHw *>(c);
            ++h->regReads;
            if (reg == 0x000Du) { // BIF_BX0_PCIE_DATA
                const uint32_t idx = h->regs[0x000Cu];
                if (idx == 0x00058184u && h->pciePollReadyAfter > 0u) {
                    ++h->pcie33Reads;
                    return (h->pcie33Reads >= h->pciePollReadyAfter) ? 0x80000000u : 0x00000000u;
                }
                auto it = h->smn.find(idx);
                if (it != h->smn.end()) return it->second;
            }
            auto it = h->regs.find(reg);
            return it != h->regs.end() ? it->second : 0u;
        };
        o.reg_write32 = [](void *c, uint32_t reg, uint32_t val) {
            auto *h = static_cast<MockHw *>(c);
            h->regs[reg] = val;
            h->writes.push_back({ reg, val });
        };
        o.pll_read32 = [](void *c, uint32_t idx) -> uint32_t { return static_cast<MockHw *>(c)->pll[idx]; };
        o.pll_write32 = [](void *c, uint32_t idx, uint32_t val) { static_cast<MockHw *>(c)->pll[idx] = val; };
        o.mc_read32 = [](void *c, uint32_t idx) -> uint32_t { return static_cast<MockHw *>(c)->mc[idx]; };
        o.mc_write32 = [](void *c, uint32_t idx, uint32_t val) { static_cast<MockHw *>(c)->mc[idx] = val; };
        if (providePci) {
            o.pci_read32 = [](void *c, uint32_t off) -> uint32_t { return static_cast<MockHw *>(c)->pci[off]; };
            o.pci_write32 = [](void *c, uint32_t off, uint32_t val) { static_cast<MockHw *>(c)->pci[off] = val; };
        }
        o.delay_us = [](void *c, uint32_t us) { static_cast<MockHw *>(c)->delayUsTotal += us; };
        o.delay_ms = [](void *c, uint32_t ms) { static_cast<MockHw *>(c)->delayMsTotal += ms; };
        return o;
    }
};

static void test_core_opcodes_and_modes() {
    std::vector<uint8_t> code;

    // 1. Full DWORD MOVE_REG must NOT pre-read the destination register.
    push_u8(code, 1u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x0010u); push_u32(code, 0x12345678u);
    // 2. Partial BYTE1 MOVE_REG preserves other bytes (0x1234AB78).
    push_u8(code, 1u); push_u8(code, attr_byte(5u, 4u, 1u)); push_u16(code, 0x0010u); push_u8(code, 0xABu);
    // 3. MASK_REG: dst = (dst & directMask) | src -> (0x1234AB78 & 0xFFFFFF00) | 0x5A = 0x1234AB5A.
    push_u8(code, 92u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x0010u);
    push_u32(code, 0xFFFFFF00u); push_u32(code, 0x0000005Au);
    // 4. REG[0] legacy << 2 write quirk: MOVE_REG REG[0], 0x100 -> writes 0x400.
    push_u8(code, 1u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x0000u); push_u32(code, 0x00000100u);

    // 5. ALU + bit ops on WS[0]: MOVE, ADD, SUB, AND, OR, XOR, SHIFT_LEFT, SHIFT_RIGHT (and shift >= 32 safe).
    push_u8(code, 3u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 0x00000010u);
    push_u8(code, 45u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 0x00000005u); // 0x15
    push_u8(code, 51u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 0x00000003u); // 0x12
    push_u8(code, 15u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 0x00000080u); // 0x92
    push_u8(code, 9u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 0x000000FFu); // 0x92
    push_u8(code, 105u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 0x0000000Fu); // 0x9D
    push_u8(code, 21u); push_u8(code, attr_byte(0u, 0u, 0u)); push_u8(code, 0u); push_u8(code, 4u); // 0x9D0
    push_u8(code, 27u); push_u8(code, attr_byte(0u, 0u, 0u)); push_u8(code, 0u); push_u8(code, 2u); // 0x274
    // Write WS[0] into PS[0].
    push_u8(code, 2u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 0u); push_u8(code, 0u);

    // 6. Shift >= 32 (UBSan safety): WS[1] = 0xDEADBEEF; SHIFT_LEFT WS[1], 32 -> 0.
    push_u8(code, 3u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 1u); push_u32(code, 0xDEADBEEFu);
    push_u8(code, 21u); push_u8(code, attr_byte(0u, 0u, 0u)); push_u8(code, 1u); push_u8(code, 32u);
    push_u8(code, 2u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 1u); push_u8(code, 1u);

    // 7. SHL / SHR (source-encoded shift) on WS[2]: 0x00000003 << 8 = 0x300, >> 4 = 0x30.
    push_u8(code, 3u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 2u); push_u32(code, 0x00000003u);
    push_u8(code, 111u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 2u); push_u32(code, 8u);
    push_u8(code, 117u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 2u); push_u32(code, 4u);
    push_u8(code, 2u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 2u); push_u8(code, 2u);

    // 8. MUL, DIV (incl. div-by-0), MUL32, DIV32 via WS[0x40]/WS[0x41].
    push_u8(code, 3u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 3u); push_u32(code, 100u);
    push_u8(code, 39u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 3u); push_u32(code, 7u); // q=14, r=2
    push_u8(code, 2u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 3u); push_u8(code, 0x40u); // PS[3] = 14
    push_u8(code, 2u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 4u); push_u8(code, 0x41u); // PS[4] = 2
    // DIV by 0 must produce 0/0 cleanly without trapping.
    push_u8(code, 39u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 3u); push_u32(code, 0u);
    // MUL32 (0x80000000 * 4 = 0x2_00000000) then DIV32 / 2 -> 0x1_00000000 (hi=1, lo=0).
    push_u8(code, 3u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 3u); push_u32(code, 0x80000000u);
    push_u8(code, 124u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 3u); push_u32(code, 4u);
    push_u8(code, 3u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 3u); push_u8(code, 0x40u); // lo = 0
    push_u8(code, 126u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 3u); push_u32(code, 2u);
    push_u8(code, 2u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 5u); push_u8(code, 0x41u); // PS[5] = 1 (hi)

    // 9. Special WS[0x43..0x45]: Shift = 5 -> OrMask = 0x20, AndMask = ~0x20.
    push_u8(code, 3u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0x43u); push_u32(code, 5u);
    push_u8(code, 2u); push_u8(code, attr_byte(2u, 0u, 0u)); push_u8(code, 6u); push_u8(code, 0x44u); // PS[6] = 0x20

    // 10. FB scratch, PLL, MC, PCI, SETREGBLOCK, SETDATABLOCK + ID read, DELAY, CLEAR, NOP, POSTCARD, PROCESSDS.
    push_u8(code, 59u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u32(code, 16u); // SETFBBASE = 16 (word 4)
    push_u8(code, 4u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 2u); push_u32(code, 0xCAFEBABEu);
    push_u8(code, 2u);  push_u8(code, attr_byte(3u, 0u, 0u)); push_u8(code, 7u); push_u8(code, 2u); // PS[7] = FB[2]

    push_u8(code, 5u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 3u); push_u32(code, 0x11223344u); // PLL[3]
    push_u8(code, 6u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 4u); push_u32(code, 0x55667788u); // MC[4]

    push_u8(code, 56u); push_u8(code, 0u); // SETPORT_PCI
    push_u8(code, 1u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x0040u); push_u32(code, 0xA5A55A5Au);
    push_u8(code, 55u); push_u16(code, 0u); // back to SETPORT_ATI(0 = MMIO)

    push_u8(code, 58u); push_u16(code, 0x0100u); // SETREGBLOCK 0x100
    push_u8(code, 1u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x0005u); push_u32(code, 0x77777777u);
    push_u8(code, 58u); push_u16(code, 0u);

    push_u8(code, 102u); push_u8(code, 1u); // SETDATABLOCK 1
    push_u8(code, 2u);   push_u8(code, attr_byte(4u, 0u, 0u)); push_u8(code, 8u); push_u16(code, 4u); // PS[8] = ID[4]

    push_u8(code, 81u); push_u8(code, 25u); // DELAY_US 25
    push_u8(code, 80u); push_u8(code, 3u);  // DELAY_MS 3
    push_u8(code, 90u);                     // NOP
    push_u8(code, 98u); push_u8(code, 0x42u); // POSTCARD
    push_u8(code, 122u); push_u16(code, 4u); push_u32(code, 0xDEADC0DEu); // PROCESSDS skip 4 bytes

    // CLEAR byte 0 of PS[7] (0xCAFEBABE -> 0xCAFEBA00).
    push_u8(code, 85u); push_u8(code, attr_byte(0u, 4u, 0u)); push_u8(code, 7u);

    // EOT.
    push_u8(code, 91u);

    std::vector<uint8_t> dataPayload(8u, 0u);
    wr32(dataPayload, 0u, 0x31415926u);
    const auto rom = build_test_rom({ { 0u, 2u, 1u, 8u, 0u, code } }, { { 1u, dataPayload } });

    MockHw hw {};
    amdgpu::AtomVm vm {};
    uint32_t ps[12] = {};
    const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, ps, 12u, hw.ops());
    check(res.status == amdgpu::AtomStatus::Ok, "core opcodes executed Ok");
    check(hw.regs[0x0010u] == 0x1234AB5Au, "MOVE + partial MOVE + MASK_REG exact value");
    check(hw.regs[0x0000u] == 0x00000400u, "REG[0] write shifts << 2");
    check(hw.regs[0x0105u] == 0x77777777u, "SETREGBLOCK offsets register writes");
    check(hw.pll[3u] == 0x11223344u && hw.mc[4u] == 0x55667788u && hw.pci[0x0040u] == 0xA5A55A5Au,
          "PLL, MC, and PCI writes executed");
    check(ps[0] == 0x00000274u, "ALU + shift chain result");
    check(ps[1] == 0u, "shift >= 32 yields 0 cleanly");
    check(ps[2] == 0x00000030u, "SHL/SHR source-encoded shift result");
    check(ps[3] == 14u && ps[4] == 2u, "DIV quotient & remainder");
    check(ps[5] == 1u, "MUL32 + DIV32 64-bit arithmetic");
    check(ps[6] == 0x20u, "WS[0x44] OrMask from WS[0x43] Shift");
    check(ps[7] == 0xCAFEBA00u, "FB write/read + CLEAR byte 0");
    check(ps[8] == 0x31415926u, "SETDATABLOCK + ID read");
    check(hw.delayUsTotal == 25u && hw.delayMsTotal == 3u, "DELAY_US and DELAY_MS invoked");

    // Verify full-DWORD MOVE_REG performs zero pre-read (safe for write-only registers).
    {
        std::vector<uint8_t> woCode;
        push_u8(woCode, 1u); push_u8(woCode, attr_byte(5u, 0u, 0u)); push_u16(woCode, 0x0010u); push_u32(woCode, 0x12345678u);
        push_u8(woCode, 91u);
        const auto woRom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, woCode } });
        MockHw woHw {};
        const auto woRes = amdgpu::atom_exec_table(vm, woRom.data(), woRom.size(), 0u, nullptr, 0u, woHw.ops());
        check(woRes.status == amdgpu::AtomStatus::Ok && woHw.regReads == 0u && woHw.regs[0x0010u] == 0x12345678u,
              "full-DWORD MOVE_REG performs zero pre-reads");
    }
}

static void test_branches_switch_calltable_and_iio() {
    // Child table 1: reads shifted PS[0], doubles it, writes to PS[1], returns via EOT.
    std::vector<uint8_t> childCode;
    push_u8(childCode, 3u); push_u8(childCode, attr_byte(1u, 0u, 0u)); push_u8(childCode, 0u); push_u8(childCode, 0u);
    push_u8(childCode, 45u); push_u8(childCode, attr_byte(2u, 0u, 0u)); push_u8(childCode, 0u); push_u8(childCode, 0u);
    push_u8(childCode, 2u); push_u8(childCode, attr_byte(2u, 0u, 0u)); push_u8(childCode, 1u); push_u8(childCode, 0u);
    push_u8(childCode, 91u);

    // Parent table 0 (psShift = 8 bytes = 2 dwords):
    //   - SWITCH PS[0] -> case 2 jumps to match block; default sets PS[1] = 0xDEAD.
    //   - CALLTABLE 1 (sees PS[2..3]), CALLTABLE 5 (empty slot = no-op).
    //   - SETPORT_ATI 1 (IIO method 1 read / 0x81 write): writes REG[0x200] via IIO and reads it back into PS[4].
    std::vector<uint8_t> parentCode;
    // SWITCH PS[0] (dword)
    push_u8(parentCode, 66u); push_u8(parentCode, attr_byte(1u, 0u, 0u)); push_u8(parentCode, 0u);
    push_u8(parentCode, 0x63u); push_u32(parentCode, 1u); push_u16(parentCode, 6u); // dummy target (won't match)
    const size_t case2TargetPatch = parentCode.size() + 5u;
    push_u8(parentCode, 0x63u); push_u32(parentCode, 2u); push_u16(parentCode, 0u); // patched below
    push_u16(parentCode, 0x5A5Au); // end of switch
    // Default (should be skipped when PS[0] == 2): PS[1] = 0xDEAD; EOT
    push_u8(parentCode, 2u); push_u8(parentCode, attr_byte(5u, 0u, 0u)); push_u8(parentCode, 1u); push_u32(parentCode, 0xDEADu);
    push_u8(parentCode, 91u);

    // Match block:
    const uint16_t matchRel = static_cast<uint16_t>(6u + parentCode.size());
    wr16(parentCode, case2TargetPatch, matchRel);
    push_u8(parentCode, 2u); push_u8(parentCode, attr_byte(5u, 0u, 0u)); push_u8(parentCode, 1u); push_u32(parentCode, 0xBEEFu);
    // COMPARE PS[1], 0xBEEF -> JNE (not taken), JE (taken over bad write)
    push_u8(parentCode, 61u); push_u8(parentCode, attr_byte(5u, 0u, 0u)); push_u8(parentCode, 1u); push_u32(parentCode, 0xBEEFu);
    push_u8(parentCode, 73u); push_u16(parentCode, 6u); // JNE not taken
    const size_t jePatch = parentCode.size() + 1u;
    push_u8(parentCode, 68u); push_u16(parentCode, 0u); // JE patched below
    push_u8(parentCode, 2u); push_u8(parentCode, attr_byte(5u, 0u, 0u)); push_u8(parentCode, 1u); push_u32(parentCode, 0xBADu);
    const uint16_t afterJeRel = static_cast<uint16_t>(6u + parentCode.size());
    wr16(parentCode, jePatch, afterJeRel);

    // CALLTABLE 1 (passes PS[2..]), CALLTABLE 5 (empty no-op).
    push_u8(parentCode, 82u); push_u8(parentCode, 1u);
    push_u8(parentCode, 82u); push_u8(parentCode, 5u);

    // Use IIO method 1 (read) / 0x81 (write): writes index to REG[0x20], data to REG[0x21].
    push_u8(parentCode, 55u); push_u16(parentCode, 1u); // SETPORT_ATI 1 -> ioMode = 0x81
    push_u8(parentCode, 1u); push_u8(parentCode, attr_byte(5u, 0u, 0u)); push_u16(parentCode, 0x0099u); push_u32(parentCode, 0x42424242u);
    push_u8(parentCode, 2u); push_u8(parentCode, attr_byte(0u, 0u, 0u)); push_u8(parentCode, 4u); push_u16(parentCode, 0x0099u);
    push_u8(parentCode, 55u); push_u16(parentCode, 0u);
    push_u8(parentCode, 91u);

    // Data slot 23 (offset 0x32): IndirectIOAccess methods 1 (read) and 0x81 (write).
    // Method 0x81 (write): MOVE_INDEX(32,0,0), WRITE(0x20), MOVE_DATA(32,0,0), WRITE(0x21), END
    // Method 0x01 (read):  MOVE_INDEX(32,0,0), WRITE(0x20), READ(0x21), END
    std::vector<uint8_t> iio;
    push_u8(iio, 1u); push_u8(iio, 0x81u); // START 0x81
    push_u8(iio, 6u); push_u8(iio, 32u); push_u8(iio, 0u); push_u8(iio, 0u); // MOVE_INDEX
    push_u8(iio, 3u); push_u16(iio, 0x0020u); // WRITE reg 0x20
    push_u8(iio, 8u); push_u8(iio, 32u); push_u8(iio, 0u); push_u8(iio, 0u); // MOVE_DATA
    push_u8(iio, 3u); push_u16(iio, 0x0021u); // WRITE reg 0x21
    push_u8(iio, 9u); // END
    push_u8(iio, 1u); push_u8(iio, 0x01u); // START 0x01
    push_u8(iio, 6u); push_u8(iio, 32u); push_u8(iio, 0u); push_u8(iio, 0u); // MOVE_INDEX
    push_u8(iio, 3u); push_u16(iio, 0x0020u); // WRITE reg 0x20
    push_u8(iio, 2u); push_u16(iio, 0x0021u); // READ reg 0x21
    push_u8(iio, 9u); // END

    const auto rom = build_test_rom(
        { { 0u, 2u, 1u, 2u, 8u, parentCode }, { 1u, 2u, 1u, 2u, 0u, childCode } },
        { { 23u, iio } });

    MockHw hw {};
    amdgpu::AtomVm vm {};
    uint32_t ps[6] = { 2u, 0u, 21u, 0u, 0u, 0u };
    const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, ps, 6u, hw.ops());
    check(res.status == amdgpu::AtomStatus::Ok, "switch + branch + calltable + IIO executed Ok");
    check(res.maxDepthSeen == 2u, "maxDepthSeen == 2");
    check(ps[1] == 0xBEEFu, "SWITCH + JE branch target selected");
    check(ps[3] == 42u, "CALLTABLE psShift passed PS[2]=21 and wrote PS[3]=42");
    check(hw.regs[0x0020u] == 0x0099u && hw.regs[0x0021u] == 0x42424242u && ps[4] == 0x42424242u,
          "IIO write and read methods executed cleanly");
}

static void test_fail_closed_security_guards() {
    amdgpu::AtomVm vm {};

    // 1. Unknown opcode fails closed with exact opcode & PC and writes no further registers.
    {
        std::vector<uint8_t> code;
        push_u8(code, 1u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x10u); push_u32(code, 1u);
        push_u8(code, 0xFEu); // unknown opcode
        push_u8(code, 1u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x11u); push_u32(code, 2u);
        push_u8(code, 91u);
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::UnknownOpcode && res.opcode == 0xFEu,
              "unknown opcode fails closed with exact opcode");
        check(res.tableRelPc == 6u + 8u, "unknown opcode reports exact tableRelPc");
        check(hw.regs.count(0x11u) == 0u, "no register written after unknown opcode");
    }

    // 2. Infinite loop hits hard step budget cleanly.
    {
        std::vector<uint8_t> code;
        push_u8(code, 67u); push_u16(code, 6u); // JMP +6 (self)
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops(), 1234u);
        check(res.status == amdgpu::AtomStatus::StepBudgetExceeded && res.steps == 1234u,
              "infinite loop aborts at exact maxSteps");
    }

    // 3. Call stack overflow (> 16 frames).
    {
        std::vector<uint8_t> code;
        push_u8(code, 82u); push_u8(code, 0u); // recursive CALLTABLE 0
        push_u8(code, 91u);
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 1u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::StackOverflow, "recursive CALLTABLE hits StackOverflow");
    }

    // 4. Workspace overflow (excessive wsWords or OOB WS index).
    {
        std::vector<uint8_t> code;
        push_u8(code, 3u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 5u); push_u32(code, 1u);
        push_u8(code, 91u);
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 2u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::WorkspaceOverflow, "OOB WS index hits WorkspaceOverflow");
    }

    // 5. Parameter OOB.
    {
        std::vector<uint8_t> code;
        push_u8(code, 2u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 4u); push_u32(code, 1u);
        push_u8(code, 91u);
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        uint32_t ps[2] = {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, ps, 2u, hw.ops());
        check(res.status == amdgpu::AtomStatus::ParamOutOfRange, "OOB PS index hits ParamOutOfRange");
    }

    // 6. FB scratch OOB.
    {
        std::vector<uint8_t> code;
        push_u8(code, 59u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u32(code, 2000u); // > 1024 bytes
        push_u8(code, 4u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 1u);
        push_u8(code, 91u);
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::FbOutOfRange, "OOB FB access hits FbOutOfRange");
    }

    // 7. Jump target OOB and jump into 6-byte header.
    {
        std::vector<uint8_t> code;
        push_u8(code, 67u); push_u16(code, 2u); // target inside header (< 6)
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::OutOfBounds, "jump into table header rejected");
    }

    // 8. Truncated instruction / missing EOT hits OutOfBounds.
    {
        std::vector<uint8_t> code;
        push_u8(code, 1u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x10u); // missing 4-byte imm
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::OutOfBounds, "truncated instruction rejected");
    }

    // 9. Bad switch case magic.
    {
        std::vector<uint8_t> code;
        push_u8(code, 66u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u32(code, 1u);
        push_u8(code, 0x77u); push_u32(code, 1u); push_u16(code, 6u); // invalid magic (expected 0x63)
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::BadSwitchCase, "bad switch case magic rejected");
    }

    // 10. Null callbacks & missing PCI / IIO methods fail closed.
    {
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, { 91u } } });
        amdgpu::AtomHwOps nullOps {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, nullOps);
        check(res.status == amdgpu::AtomStatus::NullCallback, "null reg callbacks rejected");
    }
    {
        std::vector<uint8_t> code;
        push_u8(code, 56u); push_u8(code, 0u);
        push_u8(code, 1u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x40u); push_u32(code, 1u);
        push_u8(code, 91u);
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        hw.providePci = false;
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::UnsupportedIoMode, "missing PCI callback rejected");
    }
    {
        std::vector<uint8_t> code;
        push_u8(code, 55u); push_u16(code, 9u); // undefined IIO method 9
        push_u8(code, 1u);  push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x10u); push_u32(code, 1u);
        push_u8(code, 91u);
        const auto rom = build_test_rom({ { 0u, 2u, 1u, 0u, 0u, code } });
        MockHw hw {};
        const auto res = amdgpu::atom_exec_table(vm, rom.data(), rom.size(), 0u, nullptr, 0u, hw.ops());
        check(res.status == amdgpu::AtomStatus::BadIioMethod, "undefined IIO method rejected");
    }
}

static void test_realistic_rdna4_asic_init_fixture() {
    // Mirrors RDNA 4 (Navi 44 / Navi 48) asic_init v2.1 bytecode sequence:
    //   1. Poll MP0_SMN_C2PMSG_33 (0x00058184) via PCIE_INDEX (0x000c) / PCIE_DATA (0x000d)
    //      until == 0x80000000 with DELAY_US 20 between retries.
    //   2. Read RCC_CONFIG_MEMSIZE (0x0de3) -> compute (vramMB - 1) >> 11 into MM_INDEX_HI (0x0006).
    //   3. Set BIOS_SCRATCH_7 (0x0053) |= ATOM_S7_ASIC_INIT_COMPLETE_MASK (0x00000200).
    //   4. EOT.
    std::vector<uint8_t> code;
    // MOVE_REG REG[0x000c], 0x00058184
    push_u8(code, 1u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x000Cu); push_u32(code, 0x00058184u);
    const uint16_t pollLoopRel = static_cast<uint16_t>(6u + code.size());
    // COMPARE_REG REG[0x000d], 0x80000000
    push_u8(code, 60u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x000Du); push_u32(code, 0x80000000u);
    const size_t jeDonePatch = code.size() + 1u;
    push_u8(code, 68u); push_u16(code, 0u); // JE done
    push_u8(code, 81u); push_u8(code, 20u); // DELAY_US 20
    push_u8(code, 67u); push_u16(code, pollLoopRel); // JMP pollLoop

    const uint16_t doneRel = static_cast<uint16_t>(6u + code.size());
    wr16(code, jeDonePatch, doneRel);

    // MOVE_WS WS[0], REG[0x0de3] (RCC_CONFIG_MEMSIZE)
    push_u8(code, 3u); push_u8(code, attr_byte(0u, 0u, 0u)); push_u8(code, 0u); push_u16(code, 0x0DE3u);
    // SUB_WS WS[0], 1; SHIFT_RIGHT_WS WS[0], 11; MOVE_REG REG[0x0006], WS[0]
    push_u8(code, 51u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u8(code, 0u); push_u32(code, 1u);
    push_u8(code, 27u); push_u8(code, attr_byte(0u, 0u, 0u)); push_u8(code, 0u); push_u8(code, 11u);
    push_u8(code, 1u);  push_u8(code, attr_byte(2u, 0u, 0u)); push_u16(code, 0x0006u); push_u8(code, 0u);
    // OR_REG REG[0x0053], 0x00000200 (BIOS_SCRATCH_7 |= ATOM_S7_ASIC_INIT_COMPLETE_MASK)
    push_u8(code, 13u); push_u8(code, attr_byte(5u, 0u, 0u)); push_u16(code, 0x0053u); push_u32(code, 0x00000200u);
    push_u8(code, 91u); // EOT

    const auto rom = build_test_rom({ { 0u, 2u, 1u, 4u, 0u, code } });

    MockHw hw {};
    hw.regs[0x0DE3u] = 16384u;
    hw.regs[0x0053u] = 0u;
    hw.pciePollReadyAfter = 3u;

    amdgpu::AtomVm vm {};
    const auto res = amdgpu::atom_exec_asic_init(vm, rom.data(), rom.size(), true, hw.ops());
    check(res.status == amdgpu::AtomStatus::Ok, "synthetic RDNA4 asic_init completed Ok");
    check(hw.pcie33Reads == 3u && hw.delayUsTotal == 40u, "synthetic RDNA4 polled PSP 3x with 40 us delay");
    check(hw.regs[0x0006u] == 7u, "synthetic RDNA4 programmed MM_INDEX_HI = (16384-1)>>11 = 7");
    check((hw.regs[0x0053u] & amdgpu::kAtomS7AsicInitCompleteMask) != 0u,
          "synthetic RDNA4 set BIOS_SCRATCH_7 ASIC_INIT_COMPLETE bit");
}

static void test_replay_external_rom(const char *path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        std::fprintf(stderr, "FAIL: could not open external ROM %s\n", path);
        ++gFailures;
        return;
    }
    const auto sz = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<uint8_t> rom(sz);
    f.read(reinterpret_cast<char *>(rom.data()), static_cast<std::streamsize>(sz));

    MockHw hw {};
    hw.regs[0x004Cu] = 0u;
    hw.regs[0x004Eu] = 0u;
    hw.regs[0x0050u] = 0u;
    hw.regs[0x0053u] = 0u;
    hw.regs[0x0DE3u] = 16384u; // 16 GiB Navi 44 VRAM
    hw.pciePollReadyAfter = 3u; // ready on 3rd SMN poll of MP0_SMN_C2PMSG_33 (0x58184)

    amdgpu::AtomVm vm {};
    const auto res = amdgpu::atom_exec_asic_init(vm, rom.data(), rom.size(), true, hw.ops());
    check(res.status == amdgpu::AtomStatus::Ok, "captured RDNA4 VBIOS asic_init replayed Ok");
    check(hw.pcie33Reads == 3u, "captured RDNA4 VBIOS polled MP0_SMN_C2PMSG_33");
    check(hw.regs[0x0006u] == 7u, "captured RDNA4 VBIOS wrote MM_INDEX_HI = 7 for 16 GiB VRAM");
    check((hw.regs[0x0053u] & amdgpu::kAtomS7AsicInitCompleteMask) != 0u,
          "captured RDNA4 VBIOS set BIOS_SCRATCH_7 bit 9 (0x200)");

    std::printf("atom_exec_test: captured VBIOS replay OK: steps=%u maxDepth=%u writes=%zu delayUs=%u\n",
                res.steps, res.maxDepthSeen, hw.writes.size(), hw.delayUsTotal);
    for (const auto &w : hw.writes)
        std::printf("  write REG[0x%04x] = 0x%08x\n", w.reg, w.val);
}

} // namespace

int main(int argc, char **argv) {
    test_core_opcodes_and_modes();
    test_branches_switch_calltable_and_iio();
    test_fail_closed_security_guards();
    test_realistic_rdna4_asic_init_fixture();
    if (argc > 1) test_replay_external_rom(argv[1]);

    if (gFailures != 0) {
        std::fprintf(stderr, "atom_exec_test: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("atom_exec_test: PASS\n");
    return 0;
}
