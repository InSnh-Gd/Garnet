#include "atom_exec.h"
#include "vbios_rom.h"

namespace amdgpu {
namespace {

constexpr uint8_t kArgReg = 0u;
constexpr uint8_t kArgPs  = 1u;
constexpr uint8_t kArgWs  = 2u;
constexpr uint8_t kArgFb  = 3u;
constexpr uint8_t kArgId  = 4u;
constexpr uint8_t kArgImm = 5u;
constexpr uint8_t kArgPll = 6u;
constexpr uint8_t kArgMc  = 7u;

constexpr uint8_t kSrcDword  = 0u;
constexpr uint8_t kSrcWord0  = 1u;
constexpr uint8_t kSrcWord8  = 2u;
constexpr uint8_t kSrcWord16 = 3u;

constexpr uint8_t kWsQuotient   = 0x40u;
constexpr uint8_t kWsRemainder  = 0x41u;
constexpr uint8_t kWsDataPtr    = 0x42u;
constexpr uint8_t kWsShift      = 0x43u;
constexpr uint8_t kWsOrMask     = 0x44u;
constexpr uint8_t kWsAndMask    = 0x45u;
constexpr uint8_t kWsFbWindow   = 0x46u;
constexpr uint8_t kWsAttributes = 0x47u;
constexpr uint8_t kWsRegPtr     = 0x48u;

constexpr uint8_t kIoMm    = 0u;
constexpr uint8_t kIoPci   = 1u;
constexpr uint8_t kIoSysIo = 2u;
constexpr uint8_t kIoIio   = 0x80u;

constexpr uint8_t kIioNop       = 0u;
constexpr uint8_t kIioStart     = 1u;
constexpr uint8_t kIioRead      = 2u;
constexpr uint8_t kIioWrite     = 3u;
constexpr uint8_t kIioClear     = 4u;
constexpr uint8_t kIioSet       = 5u;
constexpr uint8_t kIioMoveIndex = 6u;
constexpr uint8_t kIioMoveAttr  = 7u;
constexpr uint8_t kIioMoveData  = 8u;
constexpr uint8_t kIioEnd       = 9u;

constexpr uint8_t  kCaseMagic = 0x63u;
constexpr uint16_t kCaseEnd   = 0x5A5Au;
constexpr uint16_t kDataIioEntryOff = 0x32u; // data table slot 23

constexpr uint32_t kArgMask[8] = {
    0xFFFFFFFFu, 0x0000FFFFu, 0x00FFFF00u, 0xFFFF0000u,
    0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0xFF000000u,
};
constexpr uint8_t kArgShift[8] = { 0, 0, 8, 16, 0, 8, 16, 24 };
constexpr uint8_t kDstToSrc[8][4] = {
    { 0, 0, 0, 0 },
    { 1, 2, 3, 0 },
    { 1, 2, 3, 0 },
    { 1, 2, 3, 0 },
    { 4, 5, 6, 7 },
    { 4, 5, 6, 7 },
    { 4, 5, 6, 7 },
    { 4, 5, 6, 7 },
};
constexpr uint8_t kDefDst[8] = { 0, 0, 1, 2, 0, 1, 2, 3 };
constexpr uint8_t kIioLen[10] = { 1, 2, 3, 3, 3, 3, 4, 4, 4, 3 };
constexpr uint8_t kSixArgMap[6] = { kArgReg, kArgPs, kArgWs, kArgFb, kArgPll, kArgMc };

inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(rd16(p)) | (static_cast<uint32_t>(rd16(p + 2)) << 16);
}

inline bool span_ok(size_t total, size_t off, size_t len) {
    return off <= total && len <= total - off;
}

inline uint32_t bit_mask_u32(uint8_t width) {
    if (width == 0u) return 0u;
    if (width >= 32u) return 0xFFFFFFFFu;
    return (1u << width) - 1u;
}

inline uint32_t safe_shl(uint32_t v, uint32_t s) { return s < 32u ? (v << s) : 0u; }
inline uint32_t safe_shr(uint32_t v, uint32_t s) { return s < 32u ? (v >> s) : 0u; }

struct ExecCtx {
    AtomVm          &vm;
    const uint8_t   *rom;
    size_t           romSize;
    uint16_t         masterCmd;
    uint16_t         masterCmdSize;
    uint16_t         masterData;
    uint16_t         masterDataSize;
    const AtomHwOps &ops;
    uint32_t         maxSteps;
    uint32_t         steps;
    uint32_t         depth; // active frame count (1..kAtomMaxCallDepth)
    uint32_t         wsTop;
    AtomStatus       err;

    AtomVm::Frame &cur() { return vm.frames[depth - 1u]; }

    bool fetch_u8(uint32_t &pc, uint8_t &out) {
        const uint32_t lim = cur().tableEnd;
        if (pc >= lim || pc >= romSize) { err = AtomStatus::OutOfBounds; return false; }
        out = rom[pc++];
        return true;
    }

    bool fetch_u16(uint32_t &pc, uint16_t &out) {
        const uint32_t lim = cur().tableEnd;
        if (!span_ok(lim, pc, 2u) || !span_ok(romSize, pc, 2u)) { err = AtomStatus::OutOfBounds; return false; }
        out = rd16(rom + pc);
        pc += 2u;
        return true;
    }

    bool fetch_u32(uint32_t &pc, uint32_t &out) {
        const uint32_t lim = cur().tableEnd;
        if (!span_ok(lim, pc, 4u) || !span_ok(romSize, pc, 4u)) { err = AtomStatus::OutOfBounds; return false; }
        out = rd32(rom + pc);
        pc += 4u;
        return true;
    }

    bool reg_bounds_ok(uint32_t regDword, bool isWrite) {
        if (ops.maxRegDword != 0u && regDword >= ops.maxRegDword) {
            err = AtomStatus::RegOutOfBounds;
            return false;
        }
        if (ops.reg_allowed && !ops.reg_allowed(ops.ctx, regDword, isWrite)) {
            err = AtomStatus::RegOutOfBounds;
            return false;
        }
        return true;
    }

    void index_iio() {
        for (unsigned i = 0; i < 256u; ++i) vm.iioTable[i] = 0u;
        vm.iioTableEnd = 0u;
        if (kDataIioEntryOff + 2u > masterDataSize) return;
        const uint16_t iioTableOff = rd16(rom + masterData + kDataIioEntryOff);
        if (iioTableOff == 0u || !span_ok(romSize, iioTableOff, 4u)) return;
        const uint16_t iioTableSz = rd16(rom + iioTableOff);
        if (iioTableSz < 4u || !span_ok(romSize, iioTableOff, iioTableSz)) return;
        const size_t tableEnd = static_cast<size_t>(iioTableOff) + iioTableSz;
        vm.iioTableEnd = static_cast<uint32_t>(tableEnd);
        size_t pos = static_cast<size_t>(iioTableOff) + 4u;
        while (pos + 2u <= tableEnd && rom[pos] == kIioStart) {
            const uint8_t id = rom[pos + 1u];
            const size_t start = pos + 2u;
            pos += 2u;
            while (pos < tableEnd && rom[pos] != kIioEnd) {
                const uint8_t op = rom[pos];
                if (op >= 10u || !span_ok(tableEnd, pos, kIioLen[op])) return;
                pos += kIioLen[op];
            }
            if (pos >= tableEnd) return;
            vm.iioTable[id] = static_cast<uint32_t>(start);
            pos++; // skip ATOM_IIO_END
        }
    }

    bool exec_iio(uint32_t base, uint32_t index, uint32_t data, uint32_t &outVal) {
        uint32_t temp = 0xCDCDCDCDu;
        const size_t lim = (vm.iioTableEnd != 0u && vm.iioTableEnd <= romSize)
                               ? static_cast<size_t>(vm.iioTableEnd)
                               : romSize;
        size_t pos = base;
        while (pos < lim) {
            if (++steps > maxSteps) { err = AtomStatus::StepBudgetExceeded; return false; }
            const uint8_t op = rom[pos];
            switch (op) {
            case kIioNop:
                pos += 1u;
                break;
            case kIioRead: {
                if (!span_ok(lim, pos, 3u)) { err = AtomStatus::OutOfBounds; return false; }
                const uint32_t reg = rd16(rom + pos + 1u);
                if (!reg_bounds_ok(reg, false)) return false;
                temp = ops.reg_read32(ops.ctx, reg);
                pos += 3u;
                break;
            }
            case kIioWrite: {
                if (!span_ok(lim, pos, 3u)) { err = AtomStatus::OutOfBounds; return false; }
                const uint32_t reg = rd16(rom + pos + 1u);
                if (!reg_bounds_ok(reg, true)) return false;
                ops.reg_write32(ops.ctx, reg, temp);
                pos += 3u;
                break;
            }
            case kIioClear: {
                if (!span_ok(lim, pos, 3u)) { err = AtomStatus::OutOfBounds; return false; }
                const uint32_t m = safe_shl(bit_mask_u32(rom[pos + 1u]), rom[pos + 2u]);
                temp &= ~m;
                pos += 3u;
                break;
            }
            case kIioSet: {
                if (!span_ok(lim, pos, 3u)) { err = AtomStatus::OutOfBounds; return false; }
                const uint32_t m = safe_shl(bit_mask_u32(rom[pos + 1u]), rom[pos + 2u]);
                temp |= m;
                pos += 3u;
                break;
            }
            case kIioMoveIndex:
            case kIioMoveAttr:
            case kIioMoveData: {
                if (!span_ok(lim, pos, 4u)) { err = AtomStatus::OutOfBounds; return false; }
                const uint32_t src = (op == kIioMoveIndex) ? index
                                   : (op == kIioMoveData)  ? data
                                                           : static_cast<uint32_t>(vm.ioAttr);
                const uint32_t widthMask = bit_mask_u32(rom[pos + 1u]);
                const uint8_t  srcShift  = rom[pos + 2u];
                const uint8_t  dstShift  = rom[pos + 3u];
                temp &= ~safe_shl(widthMask, dstShift);
                temp |= safe_shl(safe_shr(src, srcShift) & widthMask, dstShift);
                pos += 4u;
                break;
            }
            case kIioEnd:
                outVal = temp;
                return true;
            default:
                err = AtomStatus::BadIioMethod;
                return false;
            }
        }
        err = AtomStatus::OutOfBounds;
        return false;
    }

    bool reg_read(uint32_t idx, uint32_t &outVal) {
        const uint32_t reg = idx + vm.regBlock;
        if (vm.ioMode == kIoMm) {
            if (!reg_bounds_ok(reg, false)) return false;
            outVal = ops.reg_read32(ops.ctx, reg);
            return true;
        }
        if (vm.ioMode == kIoPci) {
            if (!ops.pci_read32) { err = AtomStatus::UnsupportedIoMode; return false; }
            outVal = ops.pci_read32(ops.ctx, reg);
            return true;
        }
        if ((vm.ioMode & kIoIio) != 0u) {
            const uint32_t method = vm.iioTable[vm.ioMode & 0x7Fu];
            if (method == 0u) { err = AtomStatus::BadIioMethod; return false; }
            return exec_iio(method, reg, 0u, outVal);
        }
        err = AtomStatus::UnsupportedIoMode;
        return false;
    }

    bool reg_write(uint32_t idx, uint32_t val) {
        const uint32_t reg = idx + vm.regBlock;
        if (vm.ioMode == kIoMm) {
            if (!reg_bounds_ok(reg, true)) return false;
            // AtomBIOS legacy convention: dword write to reg 0 (MM_INDEX) shifts by 2.
            ops.reg_write32(ops.ctx, reg, reg == 0u ? (val << 2) : val);
            return true;
        }
        if (vm.ioMode == kIoPci) {
            if (!ops.pci_write32) { err = AtomStatus::UnsupportedIoMode; return false; }
            ops.pci_write32(ops.ctx, reg, val);
            return true;
        }
        if ((vm.ioMode & kIoIio) != 0u) {
            const uint32_t method = vm.iioTable[vm.ioMode & 0xFFu];
            if (method == 0u) { err = AtomStatus::BadIioMethod; return false; }
            uint32_t ignored = 0;
            return exec_iio(method, reg, val, ignored);
        }
        err = AtomStatus::UnsupportedIoMode;
        return false;
    }

    bool read_direct(uint8_t align, uint32_t &pc, uint32_t &outVal) {
        if (align == kSrcDword) return fetch_u32(pc, outVal);
        if (align == kSrcWord0 || align == kSrcWord8 || align == kSrcWord16) {
            uint16_t v = 0;
            if (!fetch_u16(pc, v)) return false;
            outVal = v;
            return true;
        }
        uint8_t v = 0;
        if (!fetch_u8(pc, v)) return false;
        outVal = v;
        return true;
    }

    bool skip_arg(uint8_t arg, uint8_t align, uint32_t &pc) {
        uint32_t step = 0u;
        switch (arg) {
        case kArgReg:
        case kArgId:  step = 2u; break;
        case kArgPs:
        case kArgWs:
        case kArgFb:
        case kArgPll:
        case kArgMc:  step = 1u; break;
        case kArgImm:
            step = (align == kSrcDword) ? 4u : ((align <= kSrcWord16) ? 2u : 1u);
            break;
        default:
            err = AtomStatus::OutOfBounds;
            return false;
        }
        if (!span_ok(cur().tableEnd, pc, step) || !span_ok(romSize, pc, step)) {
            err = AtomStatus::OutOfBounds;
            return false;
        }
        pc += step;
        return true;
    }

    bool read_arg_raw(uint8_t arg, uint8_t align, uint32_t &pc, uint32_t *saved, uint32_t &outVal) {
        uint32_t val = 0u;
        switch (arg) {
        case kArgReg: {
            uint16_t idx = 0;
            if (!fetch_u16(pc, idx) || !reg_read(idx, val)) return false;
            break;
        }
        case kArgPs: {
            uint8_t idx = 0;
            if (!fetch_u8(pc, idx)) return false;
            const AtomVm::Frame &f = cur();
            if (idx >= f.psSize || f.psBase + idx >= kAtomMaxPsDwords) {
                err = AtomStatus::ParamOutOfRange;
                return false;
            }
            val = vm.psPool[f.psBase + idx];
            break;
        }
        case kArgWs: {
            uint8_t idx = 0;
            if (!fetch_u8(pc, idx)) return false;
            switch (idx) {
            case kWsQuotient:   val = vm.divmul[0]; break;
            case kWsRemainder:  val = vm.divmul[1]; break;
            case kWsDataPtr:    val = vm.dataBlock; break;
            case kWsShift:      val = vm.shift; break;
            case kWsOrMask:     val = safe_shl(1u, vm.shift); break;
            case kWsAndMask:    val = ~safe_shl(1u, vm.shift); break;
            case kWsFbWindow:   val = vm.fbBase; break;
            case kWsAttributes: val = vm.ioAttr; break;
            case kWsRegPtr:     val = vm.regBlock; break;
            default: {
                const AtomVm::Frame &f = cur();
                if (idx >= f.wsSize || f.wsBase + idx >= kAtomMaxWsDwords) {
                    err = AtomStatus::WorkspaceOverflow;
                    return false;
                }
                val = vm.wsPool[f.wsBase + idx];
                break;
            }
            }
            break;
        }
        case kArgId: {
            uint16_t idx = 0;
            if (!fetch_u16(pc, idx)) return false;
            const size_t addr = static_cast<size_t>(vm.dataBlock) + idx;
            const size_t byteOff = kArgShift[align] / 8u;
            const size_t byteLen = (align == kSrcDword) ? 4u : ((align <= kSrcWord16) ? 2u : 1u);
            if (span_ok(romSize, addr, 4u)) {
                val = rd32(rom + addr);
            } else if (span_ok(romSize, addr + byteOff, byteLen)) {
                uint32_t raw = 0u;
                for (size_t i = 0; i < byteLen; ++i)
                    raw |= static_cast<uint32_t>(rom[addr + byteOff + i]) << (8u * i);
                val = raw << kArgShift[align];
            } else {
                err = AtomStatus::OutOfBounds;
                return false;
            }
            break;
        }
        case kArgFb: {
            uint8_t idx = 0;
            if (!fetch_u8(pc, idx)) return false;
            const uint32_t wordIdx = (vm.fbBase / 4u) + idx;
            if ((vm.fbBase & 3u) != 0u || wordIdx >= kAtomMaxFbDwords) {
                err = AtomStatus::FbOutOfRange;
                return false;
            }
            val = vm.fbScratch[wordIdx];
            break;
        }
        case kArgImm:
            return read_direct(align, pc, outVal);
        case kArgPll: {
            uint8_t idx = 0;
            if (!fetch_u8(pc, idx)) return false;
            val = ops.pll_read32 ? ops.pll_read32(ops.ctx, idx) : 0u;
            break;
        }
        case kArgMc: {
            uint8_t idx = 0;
            if (!fetch_u8(pc, idx)) return false;
            val = ops.mc_read32 ? ops.mc_read32(ops.ctx, idx) : 0u;
            break;
        }
        default:
            err = AtomStatus::OutOfBounds;
            return false;
        }

        if (saved) *saved = val;
        outVal = (val & kArgMask[align]) >> kArgShift[align];
        return true;
    }

    bool read_src(uint8_t attr, uint32_t &pc, uint32_t &outVal) {
        return read_arg_raw(attr & 7u, (attr >> 3) & 7u, pc, nullptr, outVal);
    }

    bool read_dst(uint8_t dstArg, uint8_t attr, uint32_t &pc, uint32_t *saved, uint32_t &outVal) {
        const uint8_t dstAlign = kDstToSrc[(attr >> 3) & 7u][(attr >> 6) & 3u];
        return read_arg_raw(dstArg, dstAlign, pc, saved, outVal);
    }

    bool write_dst(uint8_t dstArg, uint8_t attr, uint32_t dptr, uint32_t val, uint32_t saved) {
        const uint8_t dstAlign = kDstToSrc[(attr >> 3) & 7u][(attr >> 6) & 3u];
        uint32_t merged = (val << kArgShift[dstAlign]) & kArgMask[dstAlign];
        merged |= (saved & ~kArgMask[dstAlign]);

        switch (dstArg) {
        case kArgReg: {
            uint16_t idx = 0;
            if (!fetch_u16(dptr, idx)) return false;
            return reg_write(idx, merged);
        }
        case kArgPs: {
            uint8_t idx = 0;
            if (!fetch_u8(dptr, idx)) return false;
            const AtomVm::Frame &f = cur();
            if (idx >= f.psSize || f.psBase + idx >= kAtomMaxPsDwords) {
                err = AtomStatus::ParamOutOfRange;
                return false;
            }
            vm.psPool[f.psBase + idx] = merged;
            return true;
        }
        case kArgWs: {
            uint8_t idx = 0;
            if (!fetch_u8(dptr, idx)) return false;
            switch (idx) {
            case kWsQuotient:   vm.divmul[0] = merged; break;
            case kWsRemainder:  vm.divmul[1] = merged; break;
            case kWsDataPtr:    vm.dataBlock = static_cast<uint16_t>(merged); break;
            case kWsShift:      vm.shift = static_cast<uint8_t>(merged); break;
            case kWsOrMask:
            case kWsAndMask:    break;
            case kWsFbWindow:   vm.fbBase = merged; break;
            case kWsAttributes: vm.ioAttr = static_cast<uint16_t>(merged); break;
            case kWsRegPtr:     vm.regBlock = static_cast<uint16_t>(merged); break;
            default: {
                const AtomVm::Frame &f = cur();
                if (idx >= f.wsSize || f.wsBase + idx >= kAtomMaxWsDwords) {
                    err = AtomStatus::WorkspaceOverflow;
                    return false;
                }
                vm.wsPool[f.wsBase + idx] = merged;
                break;
            }
            }
            return true;
        }
        case kArgFb: {
            uint8_t idx = 0;
            if (!fetch_u8(dptr, idx)) return false;
            const uint32_t wordIdx = (vm.fbBase / 4u) + idx;
            if ((vm.fbBase & 3u) != 0u || wordIdx >= kAtomMaxFbDwords) {
                err = AtomStatus::FbOutOfRange;
                return false;
            }
            vm.fbScratch[wordIdx] = merged;
            return true;
        }
        case kArgPll: {
            uint8_t idx = 0;
            if (!fetch_u8(dptr, idx)) return false;
            if (ops.pll_write32) ops.pll_write32(ops.ctx, idx, merged);
            return true;
        }
        case kArgMc: {
            uint8_t idx = 0;
            if (!fetch_u8(dptr, idx)) return false;
            if (ops.mc_write32) ops.mc_write32(ops.ctx, idx, merged);
            return true;
        }
        default:
            err = AtomStatus::OutOfBounds;
            return false;
        }
    }

    bool push_table(uint8_t tableIdx, uint32_t psBase, uint32_t psSize) {
        if (depth >= kAtomMaxCallDepth) { err = AtomStatus::StackOverflow; return false; }
        const size_t entryOff = 4u + static_cast<size_t>(tableIdx) * 2u;
        if (entryOff + 2u > masterCmdSize) { err = AtomStatus::OutOfBounds; return false; }
        const uint16_t base = rd16(rom + masterCmd + entryOff);
        if (base == 0u) {
            if (depth == 0u) { err = AtomStatus::InvalidTable; return false; }
            return true; // CALLTABLE to empty slot is a documented no-op
        }
        if (!span_ok(romSize, base, 6u)) { err = AtomStatus::InvalidTable; return false; }
        const uint16_t sz = rd16(rom + base);
        if (sz < 6u || !span_ok(romSize, base, sz)) { err = AtomStatus::InvalidTable; return false; }

        const uint32_t wsWords = rom[base + 4u];
        const uint32_t psShift = (rom[base + 5u] & 0x7Fu) / 4u;
        if (wsWords > kAtomMaxWsDwords - wsTop) { err = AtomStatus::WorkspaceOverflow; return false; }
        for (uint32_t i = 0; i < wsWords; ++i) vm.wsPool[wsTop + i] = 0u;

        AtomVm::Frame &f = vm.frames[depth++];
        f.tableIndex = tableIdx;
        f.tableBase  = base;
        f.tableEnd   = static_cast<uint32_t>(base) + sz;
        f.pc         = static_cast<uint32_t>(base) + 6u;
        f.wsBase     = wsTop;
        f.wsSize     = wsWords;
        f.psBase     = psBase;
        f.psSize     = psSize;
        f.psShift    = psShift;
        wsTop += wsWords;
        return true;
    }

    bool jump_target_ok(uint16_t relTarget, uint32_t &outPc) {
        const AtomVm::Frame &f = cur();
        if (relTarget < 6u) { err = AtomStatus::OutOfBounds; return false; }
        const uint32_t target = static_cast<uint32_t>(f.tableBase) + relTarget;
        if (target >= f.tableEnd || target >= romSize) { err = AtomStatus::OutOfBounds; return false; }
        outPc = target;
        return true;
    }
};

} // namespace

const char *atom_status_name(AtomStatus st) {
    switch (st) {
    case AtomStatus::Ok:                 return "ok";
    case AtomStatus::InvalidImage:       return "invalid-image";
    case AtomStatus::InvalidTable:       return "invalid-table";
    case AtomStatus::UnknownOpcode:      return "unknown-opcode";
    case AtomStatus::OutOfBounds:        return "out-of-bounds";
    case AtomStatus::StackOverflow:      return "stack-overflow";
    case AtomStatus::WorkspaceOverflow:  return "workspace-overflow";
    case AtomStatus::ParamOutOfRange:    return "param-out-of-range";
    case AtomStatus::FbOutOfRange:       return "fb-out-of-range";
    case AtomStatus::StepBudgetExceeded: return "step-budget-exceeded";
    case AtomStatus::BadSwitchCase:      return "bad-switch-case";
    case AtomStatus::UnsupportedIoMode:  return "unsupported-io-mode";
    case AtomStatus::BadIioMethod:       return "bad-iio-method";
    case AtomStatus::NullCallback:       return "null-callback";
    case AtomStatus::RegOutOfBounds:     return "reg-out-of-bounds";
    default:                             return "unknown";
    }
}

AtomExecResult atom_exec_table(AtomVm &vm,
                               const uint8_t *rom, size_t romSize,
                               uint8_t tableIndex,
                               uint32_t *params, uint32_t paramWords,
                               const AtomHwOps &ops,
                               uint32_t maxSteps) {
    AtomExecResult res {};
    res.tableIndex = tableIndex;

    if (!ops.reg_read32 || !ops.reg_write32) {
        res.status = AtomStatus::NullCallback;
        return res;
    }

    VbiosInfo info {};
    if (!vbios_validate(rom, romSize, nullptr, info)) {
        res.status = AtomStatus::InvalidImage;
        return res;
    }
    if (paramWords > kAtomMaxPsDwords || (paramWords > 0u && !params)) {
        res.status = AtomStatus::ParamOutOfRange;
        return res;
    }

    // Reset VM architectural state cleanly before execution.
    vm.dataBlock = 0u;
    vm.ioAttr    = 0u;
    vm.regBlock  = 0u;
    vm.shift     = 0u;
    vm.ioMode    = kIoMm;
    vm.fbBase    = 0u;
    vm.divmul[0] = 0u;
    vm.divmul[1] = 0u;
    vm.csEqual   = false;
    vm.csAbove   = false;
    for (uint32_t i = 0; i < kAtomMaxFbDwords; ++i) vm.fbScratch[i] = 0u;
    for (uint32_t i = 0; i < paramWords; ++i) vm.psPool[i] = params[i];

    ExecCtx ex {
        vm, rom, info.imageSize,
        info.masterCmdOffset, info.masterCmdSize,
        info.masterDataOffset, info.masterDataSize,
        ops, maxSteps == 0u ? kAtomDefaultMaxSteps : maxSteps,
        0u, 0u, 0u, AtomStatus::Ok
    };
    ex.index_iio();

    if (!ex.push_table(tableIndex, 0u, paramWords)) {
        res.status = ex.err;
        return res;
    }
    res.maxDepthSeen = 1u;

    while (ex.depth > 0u) {
        AtomVm::Frame &f = ex.cur();
        const uint32_t insnPc = f.pc;
        uint8_t op = 0u;
        if (!ex.fetch_u8(f.pc, op)) {
            res.status     = ex.err;
            res.tableIndex = f.tableIndex;
            res.tableBase  = f.tableBase;
            res.pc         = insnPc;
            res.tableRelPc = insnPc - f.tableBase;
            res.steps      = ex.steps;
            return res;
        }
        if (++ex.steps > ex.maxSteps) {
            res.status     = AtomStatus::StepBudgetExceeded;
            res.tableIndex = f.tableIndex;
            res.opcode     = op;
            res.tableBase  = f.tableBase;
            res.pc         = insnPc;
            res.tableRelPc = insnPc - f.tableBase;
            res.steps      = ex.steps - 1u;
            return res;
        }

        bool ok = true;
        if (op >= 1u && op <= 6u) {
            // MOVE
            const uint8_t dstArg = kSixArgMap[op - 1u];
            uint8_t attr = 0u;
            uint32_t src = 0u, saved = 0u, ignored = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            const uint32_t dptr = f.pc;
            if (ok) {
                if (((attr >> 3) & 7u) != kSrcDword) {
                    ok = ex.read_dst(dstArg, attr, f.pc, &saved, ignored);
                } else {
                    const uint8_t dstAlign = kDstToSrc[0][(attr >> 6) & 3u];
                    ok = ex.skip_arg(dstArg, dstAlign, f.pc);
                }
            }
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) ok = ex.write_dst(dstArg, attr, dptr, src, saved);
        } else if (op >= 7u && op <= 18u) {
            // AND (7..12) / OR (13..18)
            const bool isOr = (op >= 13u);
            const uint8_t dstArg = kSixArgMap[isOr ? (op - 13u) : (op - 7u)];
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u, saved = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            const uint32_t dptr = f.pc;
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, &saved, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) ok = ex.write_dst(dstArg, attr, dptr, isOr ? (dst | src) : (dst & src), saved);
        } else if (op >= 19u && op <= 30u) {
            // SHIFT_LEFT (19..24) / SHIFT_RIGHT (25..30) with direct 1-byte shift
            const bool isRight = (op >= 25u);
            const uint8_t dstArg = kSixArgMap[isRight ? (op - 25u) : (op - 19u)];
            uint8_t attr = 0u;
            uint32_t dst = 0u, saved = 0u, sh = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) {
                attr = static_cast<uint8_t>((attr & 0x38u) | (kDefDst[(attr >> 3) & 7u] << 6));
                const uint32_t dptr = f.pc;
                ok = ex.read_dst(dstArg, attr, f.pc, &saved, dst);
                if (ok) ok = ex.read_direct(4u /* BYTE0 */, f.pc, sh);
                if (ok) ok = ex.write_dst(dstArg, attr, dptr, isRight ? safe_shr(dst, sh) : safe_shl(dst, sh), saved);
            }
        } else if (op >= 31u && op <= 42u) {
            // MUL (31..36) / DIV (37..42)
            const bool isDiv = (op >= 37u);
            const uint8_t dstArg = kSixArgMap[isDiv ? (op - 37u) : (op - 31u)];
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, nullptr, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) {
                if (!isDiv) {
                    vm.divmul[0] = dst * src;
                } else if (src != 0u) {
                    vm.divmul[0] = dst / src;
                    vm.divmul[1] = dst % src;
                } else {
                    vm.divmul[0] = 0u;
                    vm.divmul[1] = 0u;
                }
            }
        } else if (op >= 43u && op <= 54u) {
            // ADD (43..48) / SUB (49..54)
            const bool isSub = (op >= 49u);
            const uint8_t dstArg = kSixArgMap[isSub ? (op - 49u) : (op - 43u)];
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u, saved = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            const uint32_t dptr = f.pc;
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, &saved, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) ok = ex.write_dst(dstArg, attr, dptr, isSub ? (dst - src) : (dst + src), saved);
        } else if (op == 55u) {
            // SETPORT ATI
            uint16_t port = 0u;
            ok = ex.fetch_u16(f.pc, port);
            if (ok) {
                if (port == 0u) vm.ioMode = kIoMm;
                else if (port < 0x80u) vm.ioMode = static_cast<uint8_t>(kIoIio | port);
                else { ex.err = AtomStatus::BadIioMethod; ok = false; }
            }
        } else if (op == 56u || op == 57u) {
            // SETPORT PCI (56) / SYSIO (57)
            uint8_t unused = 0u;
            ok = ex.fetch_u8(f.pc, unused);
            if (ok) vm.ioMode = (op == 56u) ? kIoPci : kIoSysIo;
        } else if (op == 58u) {
            // SETREGBLOCK
            ok = ex.fetch_u16(f.pc, vm.regBlock);
        } else if (op == 59u) {
            // SETFBBASE
            uint8_t attr = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) ok = ex.read_src(attr, f.pc, vm.fbBase);
        } else if (op >= 60u && op <= 65u) {
            // COMPARE
            const uint8_t dstArg = kSixArgMap[op - 60u];
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, nullptr, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) {
                vm.csEqual = (dst == src);
                vm.csAbove = (dst > src);
            }
        } else if (op == 66u) {
            // SWITCH
            uint8_t attr = 0u;
            uint32_t src = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) {
                const uint8_t align = (attr >> 3) & 7u;
                bool done = false;
                while (!done) {
                    if (!span_ok(f.tableEnd, f.pc, 2u)) { ex.err = AtomStatus::OutOfBounds; ok = false; break; }
                    if (rd16(rom + f.pc) == kCaseEnd) {
                        f.pc += 2u;
                        done = true;
                        break;
                    }
                    uint8_t magic = 0u;
                    uint32_t caseVal = 0u;
                    uint16_t relTgt = 0u;
                    if (!ex.fetch_u8(f.pc, magic)) { ok = false; break; }
                    if (magic != kCaseMagic) { ex.err = AtomStatus::BadSwitchCase; ok = false; break; }
                    if (!ex.read_direct(align, f.pc, caseVal) || !ex.fetch_u16(f.pc, relTgt)) { ok = false; break; }
                    if (caseVal == src) {
                        uint32_t absTgt = 0u;
                        if (!ex.jump_target_ok(relTgt, absTgt)) { ok = false; break; }
                        f.pc = absTgt;
                        done = true;
                    }
                }
            }
        } else if (op >= 67u && op <= 73u) {
            // JUMP: ALWAYS(67), EQUAL(68), BELOW(69), ABOVE(70), BELOWOREQUAL(71), ABOVEOREQUAL(72), NOTEQUAL(73)
            uint16_t relTgt = 0u;
            ok = ex.fetch_u16(f.pc, relTgt);
            if (ok) {
                bool take = false;
                switch (op) {
                case 67u: take = true; break;
                case 68u: take = vm.csEqual; break;
                case 69u: take = !(vm.csAbove || vm.csEqual); break;
                case 70u: take = vm.csAbove; break;
                case 71u: take = !vm.csAbove; break;
                case 72u: take = (vm.csAbove || vm.csEqual); break;
                case 73u: take = !vm.csEqual; break;
                default:  break;
                }
                if (take) {
                    uint32_t absTgt = 0u;
                    ok = ex.jump_target_ok(relTgt, absTgt);
                    if (ok) f.pc = absTgt;
                }
            }
        } else if (op >= 74u && op <= 79u) {
            // TEST
            const uint8_t dstArg = kSixArgMap[op - 74u];
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, nullptr, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) vm.csEqual = ((dst & src) == 0u);
        } else if (op == 80u || op == 81u) {
            // DELAY_MS (80) / DELAY_US (81)
            uint8_t count = 0u;
            ok = ex.fetch_u8(f.pc, count);
            if (ok) {
                if (op == 80u) {
                    if (ops.delay_ms) ops.delay_ms(ops.ctx, count);
                } else {
                    if (ops.delay_us) ops.delay_us(ops.ctx, count);
                }
            }
        } else if (op == 82u) {
            // CALLTABLE
            uint8_t childIdx = 0u;
            ok = ex.fetch_u8(f.pc, childIdx);
            if (ok) {
                const uint32_t childPsBase = f.psBase + f.psShift;
                const uint32_t childPsSize = (f.psSize > f.psShift) ? (f.psSize - f.psShift) : 0u;
                ok = ex.push_table(childIdx, childPsBase, childPsSize);
                if (ok && ex.depth > res.maxDepthSeen) res.maxDepthSeen = ex.depth;
            }
        } else if (op >= 84u && op <= 89u) {
            // CLEAR
            const uint8_t dstArg = kSixArgMap[op - 84u];
            uint8_t attr = 0u;
            uint32_t saved = 0u, ignored = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) {
                attr = static_cast<uint8_t>((attr & 0x38u) | (kDefDst[(attr >> 3) & 7u] << 6));
                const uint32_t dptr = f.pc;
                const uint8_t dstAlign = kDstToSrc[(attr >> 3) & 7u][(attr >> 6) & 3u];
                if (dstAlign != kSrcDword) ok = ex.read_dst(dstArg, attr, f.pc, &saved, ignored);
                else ok = ex.skip_arg(dstArg, dstAlign, f.pc);
                if (ok) ok = ex.write_dst(dstArg, attr, dptr, 0u, saved);
            }
        } else if (op == 90u || op == 121u) {
            // NOP (90) / DEBUG (121)
        } else if (op == 91u) {
            // EOT: pop current frame and release its workspace slice.
            ex.wsTop = f.wsBase;
            ex.depth--;
        } else if (op >= 92u && op <= 97u) {
            // MASK: dst = (dst & directMask) | src
            const uint8_t dstArg = kSixArgMap[op - 92u];
            uint8_t attr = 0u;
            uint32_t dst = 0u, mask = 0u, src = 0u, saved = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            const uint32_t dptr = f.pc;
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, &saved, dst);
            if (ok) ok = ex.read_direct((attr >> 3) & 7u, f.pc, mask);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) ok = ex.write_dst(dstArg, attr, dptr, (dst & mask) | src, saved);
        } else if (op == 98u) {
            // POSTCARD
            uint8_t code = 0u;
            ok = ex.fetch_u8(f.pc, code);
        } else if (op == 102u) {
            // SETDATABLOCK
            uint8_t idx = 0u;
            ok = ex.fetch_u8(f.pc, idx);
            if (ok) {
                if (idx == 0u) {
                    vm.dataBlock = 0u;
                } else if (idx == 255u) {
                    vm.dataBlock = f.tableBase;
                } else {
                    const size_t entryOff = 4u + static_cast<size_t>(idx) * 2u;
                    if (entryOff + 2u > ex.masterDataSize) {
                        ex.err = AtomStatus::OutOfBounds;
                        ok = false;
                    } else {
                        vm.dataBlock = rd16(rom + ex.masterData + entryOff);
                    }
                }
            }
        } else if (op >= 103u && op <= 108u) {
            // XOR
            const uint8_t dstArg = kSixArgMap[op - 103u];
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u, saved = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            const uint32_t dptr = f.pc;
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, &saved, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) ok = ex.write_dst(dstArg, attr, dptr, dst ^ src, saved);
        } else if (op >= 109u && op <= 120u) {
            // SHL (109..114) / SHR (115..120) with source-encoded shift operand
            const bool isRight = (op >= 115u);
            const uint8_t dstArg = kSixArgMap[isRight ? (op - 115u) : (op - 109u)];
            uint8_t attr = 0u;
            uint32_t dst = 0u, saved = 0u, sh = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            const uint32_t dptr = f.pc;
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, &saved, dst);
            if (ok) ok = ex.read_src(attr, f.pc, sh);
            if (ok) {
                const uint8_t dstAlign = kDstToSrc[(attr >> 3) & 7u][(attr >> 6) & 3u];
                const uint8_t shiftAmt = static_cast<uint8_t>(sh);
                const uint32_t shifted = isRight ? safe_shr(saved, shiftAmt) : safe_shl(saved, shiftAmt);
                const uint32_t aligned = (shifted & kArgMask[dstAlign]) >> kArgShift[dstAlign];
                ok = ex.write_dst(dstArg, attr, dptr, aligned, saved);
            }
        } else if (op == 122u) {
            // PROCESSDS: skip inline data block length
            uint16_t skipLen = 0u;
            ok = ex.fetch_u16(f.pc, skipLen);
            if (ok) {
                if (!span_ok(f.tableEnd, f.pc, skipLen)) { ex.err = AtomStatus::OutOfBounds; ok = false; }
                else f.pc += skipLen;
            }
        } else if (op == 123u || op == 124u) {
            // MUL32 (PS / WS) -> 64-bit product in divmul[0] (lo), divmul[1] (hi)
            const uint8_t dstArg = (op == 123u) ? kArgPs : kArgWs;
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, nullptr, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) {
                const uint64_t prod = static_cast<uint64_t>(dst) * static_cast<uint64_t>(src);
                vm.divmul[0] = static_cast<uint32_t>(prod & 0xFFFFFFFFu);
                vm.divmul[1] = static_cast<uint32_t>(prod >> 32);
            }
        } else if (op == 125u || op == 126u) {
            // DIV32 (PS / WS): 64-bit ((divmul[1]<<32)|dst) / src -> divmul[0] (lo), divmul[1] (hi)
            const uint8_t dstArg = (op == 125u) ? kArgPs : kArgWs;
            uint8_t attr = 0u;
            uint32_t dst = 0u, src = 0u;
            ok = ex.fetch_u8(f.pc, attr);
            if (ok) ok = ex.read_dst(dstArg, attr, f.pc, nullptr, dst);
            if (ok) ok = ex.read_src(attr, f.pc, src);
            if (ok) {
                if (src != 0u) {
                    const uint64_t num = (static_cast<uint64_t>(vm.divmul[1]) << 32) | dst;
                    const uint64_t quo = num / src;
                    vm.divmul[0] = static_cast<uint32_t>(quo & 0xFFFFFFFFu);
                    vm.divmul[1] = static_cast<uint32_t>(quo >> 32);
                } else {
                    vm.divmul[0] = 0u;
                    vm.divmul[1] = 0u;
                }
            }
        } else {
            ex.err = AtomStatus::UnknownOpcode;
            ok = false;
        }

        if (!ok) {
            res.status     = ex.err;
            res.tableIndex = f.tableIndex;
            res.opcode     = op;
            res.tableBase  = f.tableBase;
            res.pc         = insnPc;
            res.tableRelPc = insnPc - f.tableBase;
            res.steps      = ex.steps;
            return res;
        }
    }

    for (uint32_t i = 0; i < paramWords; ++i) params[i] = vm.psPool[i];
    res.status = AtomStatus::Ok;
    res.steps  = ex.steps;
    return res;
}

AtomExecResult atom_exec_asic_init(AtomVm &vm,
                                   const uint8_t *rom, size_t romSize,
                                   bool fbReset,
                                   const AtomHwOps &ops,
                                   uint32_t maxSteps) {
    AtomExecResult res {};
    res.tableIndex = kAtomCmdAsicInit;

    VbiosInfo info {};
    if (!vbios_validate(rom, romSize, nullptr, info)) {
        res.status = AtomStatus::InvalidImage;
        return res;
    }
    if (info.asicInitOffset == 0u || info.asicInitFormatRev != 2u || info.asicInitContentRev < 1u) {
        res.status = AtomStatus::InvalidTable;
        res.tableBase = info.asicInitOffset;
        return res;
    }

    // asic_init_ps_allocation_v2_1 (atomfirmware.h):
    //   ps[0]: bits[23:0] = bootup sclk (10 kHz), bits[31:24] = engineflag (0 = normal)
    //   ps[1]: bits[23:0] = bootup mclk (10 kHz), bits[31:24] = memflag (0x20 = self-refresh exit)
    uint32_t ps[kAtomAsicInitPsWords] = {};
    const uint32_t memFlag = fbReset ? 0u : 0x20u;
    ps[0] = (info.bootupSclkIn10Khz & 0x00FFFFFFu);
    ps[1] = (info.bootupMclkIn10Khz & 0x00FFFFFFu) | (memFlag << 24);

    return atom_exec_table(vm, rom, romSize, kAtomCmdAsicInit, ps, kAtomAsicInitPsWords, ops, maxSteps);
}

} // namespace amdgpu
