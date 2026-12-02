#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kAtomMaxCallDepth    = 16u;
constexpr uint32_t kAtomMaxWsDwords     = 256u;
constexpr uint32_t kAtomMaxPsDwords     = 256u;
constexpr uint32_t kAtomMaxFbDwords     = 256u;
constexpr uint32_t kAtomDefaultMaxSteps = 250000u;

constexpr uint8_t  kAtomCmdAsicInit     = 0u;
constexpr uint32_t kAtomAsicInitPsWords = 18u; // sizeof(asic_init_ps_allocation_v2_1) / 4

struct AtomHwOps {
    void *ctx;
    uint32_t (*reg_read32)(void *ctx, uint32_t regDword);
    void     (*reg_write32)(void *ctx, uint32_t regDword, uint32_t value);
    uint32_t (*ind_read32)(void *ctx, uint32_t indexReg, uint32_t indexVal);
    void     (*ind_write32)(void *ctx, uint32_t indexReg, uint32_t indexVal, uint32_t value);
    uint32_t (*pll_read32)(void *ctx, uint32_t idx);
    void     (*pll_write32)(void *ctx, uint32_t idx, uint32_t value);
    uint32_t (*mc_read32)(void *ctx, uint32_t idx);
    void     (*mc_write32)(void *ctx, uint32_t idx, uint32_t value);
    uint32_t (*pci_read32)(void *ctx, uint32_t offset);
    void     (*pci_write32)(void *ctx, uint32_t offset, uint32_t value);
    void     (*delay_us)(void *ctx, uint32_t us);
    void     (*delay_ms)(void *ctx, uint32_t ms);
    uint32_t maxRegDword; // 0 = unbounded; non-zero enforces regDword < maxRegDword
    bool     (*reg_allowed)(void *ctx, uint32_t regDword, bool isWrite);
};

enum class AtomStatus : uint8_t {
    Ok = 0,
    InvalidImage,
    InvalidTable,
    UnknownOpcode,
    OutOfBounds,
    StackOverflow,
    WorkspaceOverflow,
    ParamOutOfRange,
    FbOutOfRange,
    StepBudgetExceeded,
    BadSwitchCase,
    UnsupportedIoMode,
    BadIioMethod,
    NullCallback,
    RegOutOfBounds,
};

struct AtomExecResult {
    AtomStatus status       { AtomStatus::Ok };
    uint8_t    tableIndex   { 0 };
    uint8_t    opcode       { 0 };
    uint16_t   tableBase    { 0 };
    uint32_t   pc           { 0 };
    uint32_t   tableRelPc   { 0 };
    uint32_t   steps        { 0 };
    uint32_t   maxDepthSeen { 0 };
};

// Pre-allocated VM scratchpad (~3.5 KiB); caller owns storage so execution makes zero allocations.
struct AtomVm {
    struct Frame {
        uint8_t  tableIndex;
        uint16_t tableBase;
        uint32_t tableEnd;
        uint32_t pc;
        uint32_t wsBase;
        uint32_t wsSize;
        uint32_t psBase;
        uint32_t psSize;
        uint32_t psShift;
    };

    Frame    frames[kAtomMaxCallDepth];
    uint32_t wsPool[kAtomMaxWsDwords];
    uint32_t psPool[kAtomMaxPsDwords];
    uint32_t fbScratch[kAtomMaxFbDwords];
    uint32_t iioTable[256];
    uint32_t iioTableEnd;

    uint16_t dataBlock;
    uint16_t ioAttr;
    uint16_t regBlock;
    uint8_t  shift;
    uint8_t  ioMode;
    uint32_t fbBase;
    uint32_t divmul[2];
    bool     csEqual;
    bool     csAbove;
};

const char *atom_status_name(AtomStatus st);

// Execute any AtomBIOS command table by index with explicit parameter words and step budget.
// Parameters are copied into vm.psPool and copied back out on AtomStatus::Ok.
AtomExecResult atom_exec_table(AtomVm &vm,
                               const uint8_t *rom, size_t romSize,
                               uint8_t tableIndex,
                               uint32_t *params, uint32_t paramWords,
                               const AtomHwOps &ops,
                               uint32_t maxSteps = kAtomDefaultMaxSteps);

// Execute the RDNA 4 atomfirmware asic_init command table (table 0) with v2.1 parameters.
AtomExecResult atom_exec_asic_init(AtomVm &vm,
                                   const uint8_t *rom, size_t romSize,
                                   bool fbReset,
                                   const AtomHwOps &ops,
                                   uint32_t maxSteps = kAtomDefaultMaxSteps);

} // namespace amdgpu
