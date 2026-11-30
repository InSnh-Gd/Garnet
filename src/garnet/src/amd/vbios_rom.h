#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu {

// Pre-discovery bootstrap BAR5/SMN dword offsets (consistent across RDNA 4).
constexpr uint32_t kMp0C2pMsg33Dword      = 0x16061u;   // MP0_SMN_C2PMSG_33 (byte 0x58184); bit 31 = PSP BL ready
constexpr uint32_t kMp0C2pMsg33ReadyBit   = 0x80000000u;
constexpr uint32_t kRccConfigMemsizeDword = 0x0de3u;    // RCC_DEV0_EPF0_RCC_CONFIG_MEMSIZE (byte 0x378c)
constexpr uint32_t kEarlyReadyTimeoutMs   = 2000u;
constexpr uint32_t kEarlyReadyPollMs      = 10u;

// SMUIO v14.0.2 indirect ROM window (soc15_hw_ip.h / smuio_14_0_2_offset.h).
constexpr uint16_t kSmuioHwId             = 4u;
constexpr uint32_t kSmuioRomIndexDword    = 0x00e4u;    // regROM_INDEX, BASE_IDX 0
constexpr uint32_t kSmuioRomDataDword     = 0x00e5u;    // regROM_DATA,  BASE_IDX 0

// NBIF v6.3.1 / NBIO v7.11.4 SMN ROM offset control (nbif_6_3_1_{offset,sh_mask}.h).
constexpr uint32_t kNbifRomOffsetCtrlDword   = 0xcc23u; // regREGS_ROM_OFFSET_CTRL
constexpr uint8_t  kNbifRomOffsetCtrlBaseIdx = 5u;
constexpr uint32_t kNbifRomOffsetShift       = 0u;
constexpr uint32_t kNbifRomOffsetMask        = 0x7Fu;
constexpr uint32_t kNbifRomOffsetUnitShift   = 17u;     // 128 KiB units (<< 17)

// NBIF v6.3.1 BIOS scratch registers (nbif_6_3_1_offset.h, BASE_IDX 1).
constexpr uint8_t  kNbifBiosScratchBaseIdx     = 1u;
constexpr uint32_t kNbifBiosScratch0Dword      = 0x0038u; // regBIF_BX0_BIOS_SCRATCH_0
constexpr uint32_t kNbifBiosScratch7Dword      = 0x003fu; // regBIF_BX0_BIOS_SCRATCH_7
constexpr uint32_t kBiosScratch0AbsFallback    = 0x004cu; // NBIO base[1] (0x14) + 0x38
constexpr uint32_t kBiosScratch7AbsFallback    = 0x0053u; // NBIO base[1] (0x14) + 0x3f
constexpr uint32_t kAtomS7AsicInitCompleteMask = 0x00000200u;

// Validated RDNA 4 VBIOS image size limits.
constexpr size_t kVbiosMinBytes = 32u * 1024u;
constexpr size_t kVbiosMaxBytes = 2u * 1024u * 1024u;

struct VbiosPciIdentity {
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  function;
    uint16_t vendor;
    uint16_t device;
    uint16_t subVendor;
    uint16_t subDevice;
};

enum class VbiosSource : uint8_t {
    None         = 0,
    Vfct         = 1,
    ExpansionRom = 2,
    SmuioMmio    = 3,
};

struct VbiosInfo {
    size_t   imageSize;
    uint16_t romHeaderOffset;
    uint8_t  romFormatRev;
    uint8_t  romContentRev;
    uint16_t masterCmdOffset;
    uint16_t masterCmdSize;
    uint16_t masterDataOffset;
    uint16_t masterDataSize;
    uint16_t asicInitOffset;
    uint16_t asicInitSize;
    uint8_t  asicInitFormatRev;
    uint8_t  asicInitContentRev;
    uint16_t pciVendor;
    uint16_t pciDevice;
    uint16_t subVendor;
    uint16_t subDevice;
    uint32_t bootupSclkIn10Khz;
    uint32_t bootupMclkIn10Khz;
    uint32_t biosScratch0Dword; // 0 if absent from firmware_info
    bool     hasPcir;
};

struct EarlyReadyOps {
    void *ctx;
    uint32_t (*read_psp_c2pmsg33)(void *ctx);
    uint32_t (*read_rcc_memsize)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
};

struct EarlyReadyResult {
    bool     ready;
    bool     pspReady;
    bool     vramReady;
    uint32_t pspValue;
    uint32_t vramMB;
    uint32_t polls;
    uint32_t sleeps;
    uint32_t elapsedMs;
};

struct SmuioRomOps {
    void *ctx;
    uint32_t (*reg_read32)(void *ctx, uint32_t dwordOffset);
    void (*reg_write32)(void *ctx, uint32_t dwordOffset, uint32_t value);
    uint32_t (*smn_read32)(void *ctx, uint32_t smnDwordOffset);
};

struct SmuioRomConfig {
    uint32_t smuioBase0;
    uint32_t nbioBase5;
    uint8_t  nbioMajor;
    uint8_t  nbioMinor;
    uint8_t  nbioRev;
};

struct VbiosAcquireSources {
    const uint8_t        *vfctBytes;
    size_t                vfctLength;
    const uint8_t        *expRomBytes;
    size_t                expRomLength;
    const SmuioRomOps    *smuioOps;
    const SmuioRomConfig *smuioCfg;
};

struct VbiosPostProbe {
    uint32_t biosScratch7;
    uint32_t rccConfigMemsize;
    bool     anyOtgActive;
    bool     consoleFbLocated;
};

enum class VbiosPostDecision : uint8_t {
    AlreadyPostedGop = 0,
    NeedsColdPost    = 1,
    Indeterminate    = 2,
};

const char *vbios_source_name(VbiosSource src);

// Bounded early-boot poll for PSP bootloader readiness and non-zero VRAM size.
// Completes in one read with zero sleeps when already ready.
EarlyReadyResult vbios_wait_early_ready(const EarlyReadyOps &ops,
                                        uint32_t timeoutMs = kEarlyReadyTimeoutMs,
                                        uint32_t pollIntervalMs = kEarlyReadyPollMs);

// True on NBIF 6.3.1 and NBIO >= 7.11.4; false on NBIO 7.11.0-3 (offset 0).
bool vbios_nbif_uses_rom_offset(uint8_t major, uint8_t minor, uint8_t rev);

// Read REGS_ROM_OFFSET_CTRL via SMN when applicable and return byte offset (<< 17).
bool vbios_read_rom_offset_bytes(const SmuioRomOps &ops, const SmuioRomConfig &cfg,
                                 uint32_t &outOffsetBytes);

// Validate raw VBIOS image (0xAA55, size in [32 KiB, 2 MiB], "ATOM", master tables,
// and optional PCI vendor/device/subsystem identity).
bool vbios_validate(const uint8_t *image, size_t length,
                    const VbiosPciIdentity *expectedPci, VbiosInfo &outInfo);

// Extract a PCI-identity-matched, validated VBIOS slice from an ACPI VFCT table.
bool vbios_extract_vfct(const uint8_t *vfctBytes, size_t vfctLength,
                        const VbiosPciIdentity &pci,
                        const uint8_t *&outRomPtr, size_t &outRomSize,
                        VbiosInfo &outInfo);

// Extract and validate a VBIOS image from a mapped PCI Expansion ROM BAR window.
bool vbios_read_expansion_rom(const uint8_t *barBytes, size_t barLength,
                              const VbiosPciIdentity *expectedPci,
                              uint8_t *outBuf, size_t outCap,
                              size_t &outSize, VbiosInfo &outInfo);

// Read and validate a VBIOS image through SMUIO ROM_INDEX/ROM_DATA MMIO.
bool vbios_read_smuio_rom(const SmuioRomOps &ops, const SmuioRomConfig &cfg,
                          const VbiosPciIdentity *expectedPci,
                          uint8_t *outBuf, size_t outCap,
                          size_t &outSize, VbiosInfo &outInfo);

// Acquire a validated VBIOS in explicit fallback order: VFCT -> Expansion ROM -> SMUIO MMIO.
VbiosSource vbios_acquire(const VbiosAcquireSources &sources,
                          const VbiosPciIdentity &pci,
                          uint8_t *outBuf, size_t outCap,
                          size_t &outSize, VbiosInfo &outInfo);

// Conservative POST predicate: never re-POSTs an active GOP display or unreadable MMIO.
VbiosPostDecision vbios_evaluate_post(const VbiosPostProbe &probe);
bool vbios_need_post(const VbiosPostProbe &probe);

// Resolve BIOS_SCRATCH_7 dword offset from VBIOS firmware_info, NBIO base[1], or fallback.
uint32_t vbios_resolve_scratch7_dword(const VbiosInfo *info, uint32_t nbioBase1);

} // namespace amdgpu
