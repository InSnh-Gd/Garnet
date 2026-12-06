// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions ported from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_ip.h,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)
// Register offsets and firmware command constants derived from AMD's
// MIT-licensed Linux kernel headers (mp_14_0_2_offset.h, mmhub_4_1_0_offset.h,
// nbif_6_3_1_offset.h, smuio_14_0_2_offset.h, thm_14_0_2_offset.h,
// smu_v14_0_2_ppsmc.h, soc24.c; Copyright Advanced Micro Devices, Inc.).

#pragma once

#include <stdint.h>

namespace amdgpu {

struct IPVersion {
    uint8_t major;
    uint8_t minor;
    uint8_t rev;
};

constexpr uint16_t kDiscoverySmuioHwId = 4u;

// Hardware IP block indices covering RDNA4 Navi 44 and Navi 48.
enum class IPBlock : uint8_t {
    GC = 0,
    HDP,
    SDMA0,
    SDMA1,
    MP0,
    MP1,
    NBIO,
    OSSSYS,
    GMC,
    MMHUB,
    UMC,
    DMU,
    SMUIO,
    THM,
    VCN,
    Count,
};

struct IPBaseTable {
    static constexpr int kMaxBaseSegments = 16;
    uint32_t  base[static_cast<int>(IPBlock::Count)][kMaxBaseSegments];
    IPVersion version[static_cast<int>(IPBlock::Count)];

    constexpr IPBaseTable() : base{}, version{} {
        for (int i = 0; i < static_cast<int>(IPBlock::Count); ++i) {
            for (int j = 0; j < kMaxBaseSegments; ++j) {
                base[i][j] = 0xFFFFFFFFu;
            }
            version[i] = { 0, 0, 0 };
        }
    }

    bool isResolved(IPBlock block) const {
        const uint32_t b = base[static_cast<int>(block)][0];
        return b != 0xFFFFFFFFu && b != 0u;
    }

    bool isResolved(IPBlock block, int baseIdx) const {
        if (baseIdx < 0 || baseIdx >= kMaxBaseSegments) {
            return false;
        }
        const uint32_t b = base[static_cast<int>(block)][baseIdx];
        return b != 0xFFFFFFFFu && b != 0u;
    }

    uint32_t get(IPBlock block) const {
        return base[static_cast<int>(block)][0];
    }

    void set(IPBlock block, uint32_t b) {
        base[static_cast<int>(block)][0] = b;
    }

    uint32_t getBase(IPBlock block, int baseIdx) const {
        if (baseIdx < 0 || baseIdx >= kMaxBaseSegments) {
            return 0xFFFFFFFFu;
        }
        return base[static_cast<int>(block)][baseIdx];
    }

    void setBase(IPBlock block, int baseIdx, uint32_t b) {
        if (baseIdx < 0 || baseIdx >= kMaxBaseSegments) {
            return;
        }
        base[static_cast<int>(block)][baseIdx] = b;
    }

    IPVersion getVersion(IPBlock block) const {
        return version[static_cast<int>(block)];
    }

    void setVersion(IPBlock block, IPVersion v) {
        version[static_cast<int>(block)] = v;
    }

    bool isVersion(IPBlock block, uint8_t maj, uint8_t min, uint8_t rev) const {
        const IPVersion &v = version[static_cast<int>(block)];
        return v.major == maj && v.minor == min && v.rev == rev;
    }

    bool isVersionRange(IPBlock block,
                        uint8_t loMaj, uint8_t loMin, uint8_t loRev,
                        uint8_t hiMaj, uint8_t hiMin, uint8_t hiRev) const {
        const IPVersion &v = version[static_cast<int>(block)];
        const uint32_t pack = (static_cast<uint32_t>(v.major) << 16) |
                              (static_cast<uint32_t>(v.minor) << 8) | v.rev;
        const uint32_t lo = (static_cast<uint32_t>(loMaj) << 16) |
                            (static_cast<uint32_t>(loMin) << 8) | loRev;
        const uint32_t hi = (static_cast<uint32_t>(hiMaj) << 16) |
                            (static_cast<uint32_t>(hiMin) << 8) | hiRev;
        return pack >= lo && pack <= hi;
    }
};

// MP0 / PSP mailbox dword offsets (mp_14_0_2_offset.h, BASE_IDX 0).
namespace MP0Regs {
    constexpr uint32_t C2PMSG_35  = 0x0063u;
    constexpr uint32_t C2PMSG_36  = 0x0064u;
    constexpr uint32_t C2PMSG_64  = 0x0080u;
    constexpr uint32_t C2PMSG_67  = 0x0083u;
    constexpr uint32_t C2PMSG_69  = 0x0085u;
    constexpr uint32_t C2PMSG_70  = 0x0086u;
    constexpr uint32_t C2PMSG_71  = 0x0087u;
    constexpr uint32_t C2PMSG_81  = 0x0091u;
    constexpr uint32_t C2PMSG_101 = 0x00A5u;
    constexpr uint32_t C2PMSG_102 = 0x00A6u;
    constexpr uint32_t C2PMSG_103 = 0x00A7u;
}

// MP1 / SMU mailbox dword offsets (mp_14_0_2_offset.h, BASE_IDX 1).
namespace MP1Regs {
    constexpr uint32_t C2PMSG_53 = 0x0075u;  // DebugSMC parameter
    constexpr uint32_t C2PMSG_54 = 0x0076u;  // DebugSMC response
    constexpr uint32_t C2PMSG_66 = 0x0082u;  // PPSMC message ID
    constexpr uint32_t C2PMSG_75 = 0x008Bu;  // DebugSMC message ID
    constexpr uint32_t C2PMSG_82 = 0x0092u;  // PPSMC parameter / return value
    constexpr uint32_t C2PMSG_90 = 0x009Au;  // PPSMC response
    constexpr uint32_t C2PMSG_92 = 0x009Cu;  // Auxiliary mailbox
}

// DebugSMC opcodes (smu_v14_0_2_ppt.c).
namespace DebugSMC {
    constexpr uint32_t Mode1Reset = 0x02u;
}

// D3Hot sequences for PPSMC::ArmD3 (smu14_driver_if_v14_0.h D3HOTSequence_e).
namespace D3HotSeq {
    constexpr uint32_t Baco   = 0u;
    constexpr uint32_t Msr    = 1u;
    constexpr uint32_t Bamaco = 2u;
    constexpr uint32_t Ulps   = 3u;
}

// SMUIO v14.0.2 Golden TSC counter (smuio_14_0_2_offset.h, BASE_IDX 1).
namespace SMUIORegs {
    constexpr int      GOLDEN_TSC_BASE_IDX    = 1;
    constexpr uint32_t GOLDEN_TSC_COUNT_UPPER = 0x002Du;
    constexpr uint32_t GOLDEN_TSC_COUNT_LOWER = 0x002Eu;
}

// THM v14.0.2 thermal & fan tachometer offsets (thm_14_0_2_offset.h, BASE_IDX 0).
namespace THMRegs {
    constexpr uint32_t TCON_CUR_TMP  = 0x0000u;
    constexpr uint32_t CG_TACH_STATUS = 0x0015u;
}

// MMHUB v4.1.0 register dword offsets (mmhub_4_1_0_offset.h, BASE_IDX 0).
namespace MMHUBRegs {
    constexpr uint32_t MMMC_VM_FB_LOCATION_BASE = 0x0554u;
    constexpr uint32_t MMMC_VM_FB_LOCATION_TOP  = 0x0555u;
    constexpr uint32_t MMMC_VM_FB_OFFSET        = 0x04C7u;
    constexpr uint32_t kFBBaseMask              = 0x00FFFFFFu;
    constexpr uint32_t kFBBaseShift             = 24u;

    constexpr uint32_t MMVM_CONTEXT0_CNTL                       = 0x0564u;
    constexpr uint32_t MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32  = 0x05CFu;
    constexpr uint32_t MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32  = 0x05D0u;
    constexpr uint32_t MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32 = 0x05EFu;
    constexpr uint32_t MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32 = 0x05F0u;
    constexpr uint32_t MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32   = 0x060Fu;
    constexpr uint32_t MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32   = 0x0610u;

    constexpr uint32_t MMMC_VM_AGP_TOP                          = 0x0556u;
    constexpr uint32_t MMMC_VM_AGP_BOT                          = 0x0557u;
    constexpr uint32_t MMMC_VM_AGP_BASE                         = 0x0558u;
    constexpr uint32_t MMMC_VM_SYSTEM_APERTURE_LOW_ADDR         = 0x0559u;
    constexpr uint32_t MMMC_VM_SYSTEM_APERTURE_HIGH_ADDR        = 0x055Au;
    constexpr uint32_t MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB = 0x04C8u;
    constexpr uint32_t MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB = 0x04C9u;
    constexpr uint32_t MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB_AT_4C8 = 0x04C8u;
    constexpr uint32_t MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB_AT_4C9 = 0x04C9u;
    constexpr uint32_t MMMC_VM_MX_L1_TLB_CNTL                   = 0x055Bu;

    constexpr uint32_t MMVM_L2_CNTL                             = 0x04E4u;
    constexpr uint32_t MMVM_L2_CNTL2                            = 0x04E5u;
    constexpr uint32_t MMVM_L2_CNTL3                            = 0x04E6u;
    constexpr uint32_t MMVM_L2_CNTL4                            = 0x04FDu;
    constexpr uint32_t MMVM_L2_CNTL5                            = 0x0503u;
    constexpr uint32_t MMVM_L2_PROTECTION_FAULT_CNTL            = 0x04ECu;
    constexpr uint32_t MMVM_L2_PROTECTION_FAULT_CNTL2           = 0x04EDu;
    constexpr uint32_t MMVM_L2_PROTECTION_FAULT_STATUS          = 0x04F1u;
    constexpr uint32_t MMVM_L2_PROTECTION_FAULT_ADDR_LO32       = 0x04F2u;
    constexpr uint32_t MMVM_L2_PROTECTION_FAULT_ADDR_HI32       = 0x04F3u;
    constexpr uint32_t MMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32 = 0x04F4u;
    constexpr uint32_t MMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32 = 0x04F5u;
    constexpr uint32_t MMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32  = 0x04F7u;
    constexpr uint32_t MMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32  = 0x04F8u;
    constexpr uint32_t MMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32 = 0x04F9u;
    constexpr uint32_t MMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32 = 0x04FAu;
    constexpr uint32_t MMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32     = 0x04FBu;
    constexpr uint32_t MMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32     = 0x04FCu;

    constexpr uint32_t MMVM_CONTEXT1_CNTL                       = 0x0565u;
    constexpr uint32_t MMVM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32 = 0x05F1u;
    constexpr uint32_t MMVM_CONTEXT1_PAGE_TABLE_START_ADDR_HI32 = 0x05F2u;
    constexpr uint32_t MMVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32   = 0x0611u;
    constexpr uint32_t MMVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32   = 0x0612u;

    constexpr uint32_t MMVM_INVALIDATE_ENG0_SEM                 = 0x0575u;
    constexpr uint32_t MMVM_INVALIDATE_ENG0_REQ                 = 0x0587u;
    constexpr uint32_t MMVM_INVALIDATE_ENG0_ACK                 = 0x0599u;
    constexpr uint32_t MMVM_INVALIDATE_ENG0_ADDR_RANGE_LO32     = 0x05ABu;
    constexpr uint32_t MMVM_INVALIDATE_ENG0_ADDR_RANGE_HI32     = 0x05ACu;
}

// GFX12 PTE flag bits (drivers/gpu/drm/amd/amdgpu/amdgpu_vm.h).
namespace PTEFlags {
    constexpr uint64_t VALID          = (1ULL << 0);
    constexpr uint64_t SYSTEM         = (1ULL << 1);
    constexpr uint64_t SNOOPED        = (1ULL << 2);
    constexpr uint64_t TMZ            = (1ULL << 3);
    constexpr uint64_t EXECUTABLE     = (1ULL << 4);
    constexpr uint64_t READABLE       = (1ULL << 5);
    constexpr uint64_t WRITEABLE      = (1ULL << 6);
    constexpr uint64_t FRAG_4K        = 0ULL;
    constexpr uint64_t FRAG_2M        = (9ULL << 7);
    constexpr uint64_t FRAG_MASK      = (0x1FULL << 7);
    constexpr uint64_t MTYPE_GFX12_UC = (2ULL << 54);
    constexpr uint64_t PRT_GFX12 = (1ULL << 56);
    constexpr uint64_t DCC_GFX12      = (1ULL << 58);
    constexpr uint64_t IS_PTE         = (1ULL << 63);
    constexpr uint64_t PRT_LEAF  = PRT_GFX12 | SNOOPED | SYSTEM | IS_PTE;
    constexpr uint64_t SYSMEM_RW      = VALID | SYSTEM | SNOOPED |
                                        EXECUTABLE | READABLE | WRITEABLE |
                                        IS_PTE | MTYPE_GFX12_UC;
}

constexpr uint32_t kAMDGPUGPUPageSize  = 4096u;
constexpr uint32_t kAMDGPUGPUPageShift = 12u;

// PPSMC messages for SMU 14.0.2 / 14.0.3 (smu_v14_0_2_ppsmc.h).
namespace PPSMC {
    constexpr uint32_t TestMessage                    = 0x01;
    constexpr uint32_t GetSmuVersion                  = 0x02;
    constexpr uint32_t GetDriverIfVersion             = 0x03;
    constexpr uint32_t SetAllowedFeaturesMaskLow      = 0x04;
    constexpr uint32_t SetAllowedFeaturesMaskHigh     = 0x05;
    constexpr uint32_t EnableAllSmuFeatures           = 0x06;
    constexpr uint32_t DisableAllSmuFeatures          = 0x07;
    constexpr uint32_t EnableSmuFeaturesLow           = 0x08;
    constexpr uint32_t EnableSmuFeaturesHigh          = 0x09;
    constexpr uint32_t DisableSmuFeaturesLow          = 0x0A;
    constexpr uint32_t DisableSmuFeaturesHigh         = 0x0B;
    constexpr uint32_t GetRunningSmuFeaturesLow       = 0x0C;
    constexpr uint32_t GetRunningSmuFeaturesHigh      = 0x0D;
    constexpr uint32_t SetDriverDramAddrHigh          = 0x0E;
    constexpr uint32_t SetDriverDramAddrLow           = 0x0F;
    constexpr uint32_t SetToolsDramAddrHigh           = 0x10;
    constexpr uint32_t SetToolsDramAddrLow            = 0x11;
    constexpr uint32_t TransferTableSmu2Dram          = 0x12;
    constexpr uint32_t TransferTableDram2Smu          = 0x13;
    constexpr uint32_t UseDefaultPPTable              = 0x14;
    constexpr uint32_t EnterBaco                  = 0x15;
    constexpr uint32_t ExitBaco                   = 0x16;
    constexpr uint32_t ArmD3                      = 0x17;
    constexpr uint32_t BacoAudioD3PME             = 0x18;
    constexpr uint32_t SetSoftMinByFreq               = 0x19;
    constexpr uint32_t SetSoftMaxByFreq               = 0x1A;
    constexpr uint32_t SetHardMinByFreq               = 0x1B;
    constexpr uint32_t SetHardMaxByFreq               = 0x1C;
    constexpr uint32_t GetMinDpmFreq                  = 0x1D;
    constexpr uint32_t GetMaxDpmFreq                  = 0x1E;
    constexpr uint32_t GetDpmFreqByIndex              = 0x1F;
    constexpr uint32_t SetWorkloadMask                = 0x24;
    constexpr uint32_t GetDcModeMaxDpmFreq            = 0x27;
    constexpr uint32_t AllowGfxOff                    = 0x28;
    constexpr uint32_t DisallowGfxOff                 = 0x29;
    constexpr uint32_t PowerUpVcn                     = 0x2A;
    constexpr uint32_t PowerDownVcn                   = 0x2B;
    constexpr uint32_t PowerUpJpeg                    = 0x2C;
    constexpr uint32_t PowerDownJpeg                  = 0x2D;
    constexpr uint32_t PrepareMp1ForUnload        = 0x2E;
    constexpr uint32_t NotifyPowerSource              = 0x35;
    constexpr uint32_t RunDcBtc                       = 0x36;
    constexpr uint32_t SetExternalClientDfCstateAllow = 0x3B;
}

// Mode-1 reset mailbox opcode on MP1_C2PMSG_92 / C2PMSG_53 / C2PMSG_54.
namespace PPSMCReset {
    constexpr uint32_t Mode1Reset = 0x02;
}

// PPCLK domain indices (smu14_driver_if_v14_0.h).
namespace PPCLK {
    constexpr uint32_t GFXCLK = 0;
    constexpr uint32_t SOCCLK = 1;
    constexpr uint32_t UCLK   = 2;
    constexpr uint32_t FCLK   = 3;
    constexpr uint32_t DCLK_0 = 4;
    constexpr uint32_t VCLK_0 = 5;
    constexpr uint32_t DCLK_1 = 6;
    constexpr uint32_t VCLK_1 = 7;
}

namespace SMUResp {
    constexpr uint32_t OK                = 0x01;
    constexpr uint32_t Failed            = 0xFF;
    constexpr uint32_t UnknownCmd        = 0xFE;
    constexpr uint32_t CmdRejectedPrereq = 0xFD;
    constexpr uint32_t CmdRejectedBusy   = 0xFC;
}

namespace PSPBootloaderCmd {
    constexpr uint32_t LoadKeyDatabase = 0x80000u;
    constexpr uint32_t LoadTosSPLTable = 0x10000000u;
    constexpr uint32_t LoadSysDrv      = 0x10000u;
    constexpr uint32_t LoadSocDrv      = 0xB0000u;
    constexpr uint32_t LoadIntfDrv     = 0xD0000u;
    constexpr uint32_t LoadHADDrv      = 0xC0000u;
    constexpr uint32_t LoadRASDrv      = 0xE0000u;
    constexpr uint32_t LoadIPKeyMgrDrv = 0x0F0000u;
    constexpr uint32_t LoadSOSDrv      = 0x20000u;
}

constexpr uint32_t kPSPBootloaderReadyBit = 0x80000000u;
constexpr uint32_t kPSPFwPriBufSize       = 1024u * 1024u;

namespace BootstrapRegs {
    constexpr uint32_t RCC_CONFIG_MEMSIZE = 0x0DE3u;
    constexpr uint32_t DRIVER_SCRATCH_0   = 0x0094u;
    constexpr uint32_t DRIVER_SCRATCH_1   = 0x0095u;
    constexpr uint32_t DRIVER_SCRATCH_2   = 0x0096u;
    constexpr uint32_t MP0_C2PMSG_33      = 0x16061u;
    constexpr uint32_t kIFWIReadyMask     = 0x80000000u;
    constexpr uint32_t kIFWIReadyValue    = 0x80000000u;
    constexpr uint64_t kIFWITimeoutMs     = 2000u;
    constexpr uint32_t MP0_C2PMSG_81      = 0x0091u;
}

// NBIF v6.3.1 / NBIO v7.11 register dword offsets.
namespace NBIORegs {
    constexpr uint32_t BIF_BX1_PCIE_INDEX2               = 0x000Eu;
    constexpr uint32_t BIF_BX1_PCIE_DATA2                = 0x000Fu;

    constexpr uint32_t BIF_BX_PF0_RSMU_INDEX             = 0x0000u;
    constexpr uint32_t BIF_BX_PF0_RSMU_DATA              = 0x0001u;
    constexpr uint32_t BIF_BX0_PCIE_INDEX                = 0x000Cu;
    constexpr uint32_t BIF_BX0_PCIE_DATA                 = 0x000Du;
    constexpr uint32_t BIF_BX_PF1_RSMU_INDEX             = 0x0000u;
    constexpr uint32_t BIF_BX_PF1_RSMU_DATA              = 0x0001u;

    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL = 0x01CBu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_1_CTRL = 0x01CCu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL = 0x01CDu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL = 0x01CEu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_4_CTRL = 0x01CFu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_5_CTRL = 0x01D0u;

    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL_nbif_4_10 = 0x4F0AEBu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_1_CTRL_nbif_4_10 = 0x4F0AEDu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_nbif_4_10 = 0x4F0AEFu;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_nbif_4_10 = 0x4F0AF1u;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_4_CTRL_nbif_4_10 = 0x4F0AF3u;
    constexpr uint32_t GDC_S2A0_S2A_DOORBELL_ENTRY_5_CTRL_nbif_4_10 = 0x4F0AF5u;

    constexpr uint32_t kS2A_DOORBELL_PORT_ENABLE_SHIFT             = 0x0u;
    constexpr uint32_t kS2A_DOORBELL_PORT_ENABLE_MASK              = 0x00000001u;
    constexpr uint32_t kS2A_DOORBELL_PORT_AWID_SHIFT               = 0x1u;
    constexpr uint32_t kS2A_DOORBELL_PORT_AWID_MASK                = 0x0000003Eu;
    constexpr uint32_t kS2A_DOORBELL_PORT_FENCE_ENABLE_SHIFT       = 0x6u;
    constexpr uint32_t kS2A_DOORBELL_PORT_FENCE_ENABLE_MASK        = 0x00000040u;
    constexpr uint32_t kS2A_DOORBELL_PORT_RANGE_OFFSET_SHIFT       = 0x7u;
    constexpr uint32_t kS2A_DOORBELL_PORT_RANGE_OFFSET_MASK        = 0x0001FF80u;
    constexpr uint32_t kS2A_DOORBELL_PORT_RANGE_SIZE_SHIFT         = 0x11u;
    constexpr uint32_t kS2A_DOORBELL_PORT_RANGE_SIZE_MASK          = 0x01FE0000u;
    constexpr uint32_t kS2A_DOORBELL_PORT_64BIT_SUPPORT_DIS_SHIFT  = 0x19u;
    constexpr uint32_t kS2A_DOORBELL_PORT_64BIT_SUPPORT_DIS_MASK   = 0x02000000u;
    constexpr uint32_t kS2A_DOORBELL_PORT_NEED_DEDUCT_OFFSET_SHIFT = 0x1Au;
    constexpr uint32_t kS2A_DOORBELL_PORT_NEED_DEDUCT_OFFSET_MASK  = 0x04000000u;
    constexpr uint32_t kS2A_DOORBELL_PORT_DROP_EN_SHIFT            = 0x1Bu;
    constexpr uint32_t kS2A_DOORBELL_PORT_DROP_EN_MASK             = 0x08000000u;
    constexpr uint32_t kS2A_DOORBELL_PORT_AWADDR_31_28_VALUE_SHIFT = 0x1Cu;
    constexpr uint32_t kS2A_DOORBELL_PORT_AWADDR_31_28_VALUE_MASK  = 0xF0000000u;

    constexpr uint32_t RCC_DOORBELL_APER_EN              = 0x00C0u;
    constexpr uint32_t kRCC_DOORBELL_APER_EN_BIT         = 0x00000001u;

    constexpr uint32_t INTERRUPT_CNTL                    = 0x00F1u;
    constexpr uint32_t INTERRUPT_CNTL2                   = 0x00F2u;
    constexpr uint32_t kINTERRUPT_CNTL_DUMMY_RD_OVERRIDE_MASK = 0x00000001u;
    constexpr uint32_t kINTERRUPT_CNTL_REQ_NONSNOOP_EN_MASK   = 0x00000008u;

    constexpr uint32_t BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH = 0x00F3u;
    constexpr uint32_t BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW  = 0x00F4u;
    constexpr uint32_t BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL      = 0x00F5u;
    constexpr uint32_t BIF_BX_PF1_DOORBELL_SELFRING_GPA_APER_BASE_HIGH = 0x00F3u;
    constexpr uint32_t BIF_BX_PF1_DOORBELL_SELFRING_GPA_APER_BASE_LOW  = 0x00F4u;
    constexpr uint32_t BIF_BX_PF1_DOORBELL_SELFRING_GPA_APER_CNTL      = 0x00F5u;

    constexpr uint32_t kDOORBELL_SELFRING_GPA_APER_EN_SHIFT   = 0x0u;
    constexpr uint32_t kDOORBELL_SELFRING_GPA_APER_EN_MASK    = 0x00000001u;
    constexpr uint32_t kDOORBELL_SELFRING_GPA_APER_MODE_SHIFT = 0x1u;
    constexpr uint32_t kDOORBELL_SELFRING_GPA_APER_MODE_MASK  = 0x00000002u;
    constexpr uint32_t kDOORBELL_SELFRING_GPA_APER_SIZE_SHIFT = 0x8u;
    constexpr uint32_t kDOORBELL_SELFRING_GPA_APER_SIZE_MASK  = 0x000FFF00u;

    constexpr uint32_t BIF_BX_PF0_HDP_REG_COHERENCY_FLUSH_CNTL            = 0x00F6u;
    constexpr uint32_t BIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL            = 0x00F7u;
    constexpr uint32_t BIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_ONLY_CNTL       = 0x00F9u;
    constexpr uint32_t BIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL  = 0x00FAu;
    constexpr uint32_t BIF_BX_PF0_GPU_HDP_FLUSH_REQ                       = 0x0106u;
    constexpr uint32_t BIF_BX_PF0_GPU_HDP_FLUSH_DONE                      = 0x0107u;

    constexpr uint32_t kGPU_HDP_FLUSH_CP0_MASK                            = (1u << 0);
    constexpr uint32_t kGPU_HDP_FLUSH_CP2_MASK                            = (1u << 2);
    constexpr uint32_t kGPU_HDP_FLUSH_SDMA0_MASK                          = (1u << 10);
    constexpr uint32_t kGPU_HDP_FLUSH_SDMA1_MASK                          = (1u << 11);

    constexpr uint32_t BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL  = 0x012Du;
    constexpr uint32_t BIF_BX0_REMAP_HDP_REG_FLUSH_CNTL  = 0x012Eu;
    constexpr uint32_t v7_11_REMAP_HDP_MEM_FLUSH_CNTL    = 0x8E4Du;
    constexpr uint32_t v7_11_REMAP_HDP_REG_FLUSH_CNTL    = 0x8E4Eu;

    // NBIF 6.3.1 RCC_DEV0_EPF2_STRAP2 (BASE_IDX 5, bit 7 = STRAP_NO_SOFT_RESET_DEV0_F2).
    constexpr uint32_t RCC_DEV0_EPF2_STRAP2              = 0xD102u;
    constexpr uint32_t kSTRAP_NO_SOFT_RESET_DEV0_F2_MASK = 0x00000080u;

    constexpr uint32_t PCIE_MST_CTRL_3                        = 0x4201C6u;
    constexpr uint32_t kSWUS_MAX_READ_REQUEST_SIZE_MODE_MASK  = 0x08000000u;
    constexpr uint32_t kSWUS_MAX_READ_REQUEST_SIZE_MODE_SHIFT = 27u;
    constexpr uint32_t kSWUS_MAX_READ_REQUEST_SIZE_PRIV_MASK  = 0x30000000u;
    constexpr uint32_t kSWUS_MAX_READ_REQUEST_SIZE_PRIV_SHIFT = 28u;

    constexpr uint32_t RCC_DEV0_EPF5_STRAP4              = 0xD284u;
    constexpr uint32_t kRCC_DEV0_EPF5_STRAP4_BIT23       = 0x00800000u;
}

constexpr uint64_t kDiscoveryTMROffset = 0x10000u;
constexpr uint32_t kDiscoveryTMRSize   = 0x10000u;

// Allocation alignment used by shared DMA/VRAM structures (16 KiB preserves
// cross-architecture alignment compatibility with upstream mac-amdgpu).
constexpr uint64_t kASPageSize = 16384u;

constexpr uint32_t kPSPGfxCmdStatusMask   = 0x0000FFFFu;
constexpr uint32_t kPSPGfxCmdResponseMask = 0x80000000u;
constexpr uint32_t kPSPGfxFlagResponse    = 0x80000000u;
constexpr uint32_t kPSPMboxRespFlag       = kPSPGfxFlagResponse;
constexpr uint32_t kPSPMboxRespMask       = kPSPGfxCmdResponseMask | kPSPGfxCmdStatusMask;

constexpr uint32_t kPSPRingTypeKM    = 2u;
constexpr uint32_t kPSPRingTypeUM    = 1u;
constexpr uint32_t kPSPKMRingSize    = 0x1000u;
constexpr uint32_t kPSPKMRingBufSize = 16384u;

// RDNA4 (soc24) BAR2 64-bit doorbell index map (Linux soc24_init_doorbell_index /
// enum AMDGPU_NAVI10_DOORBELL_ASSIGNMENT). Values are 64-bit QWORD slot indices;
// hardware dword index = index << 1.
struct DoorbellIndex {
    uint32_t kiq                 = 0x000u;
    uint32_t mec_ring0           = 0x003u;
    uint32_t mec_ring[8]         = { 0x003u, 0x004u, 0x005u, 0x006u, 0x007u, 0x008u, 0x009u, 0x00Au };
    uint32_t mes_ring0           = 0x00Bu;
    uint32_t mes_ring1           = 0x00Cu;
    uint32_t compute             = 0x00Du;
    uint32_t userqueue_end       = 0x08Au;
    uint32_t gfx_ring0           = 0x08Bu;
    uint32_t gfx_ring1           = 0x08Cu;
    uint32_t gfx_userqueue_start = 0x08Du;
    uint32_t gfx_userqueue_end   = 0x0FFu;
    uint32_t sdma_engine[4]      = { 0x100u, 0x10Au, 0x114u, 0x11Eu };
    uint32_t sdma_doorbell_range = 20u;
    uint32_t mes_aggregated[5]   = { 0x140u, 0x142u, 0x144u, 0x146u, 0x148u };
    uint32_t ih                  = 0x178u;
    uint32_t vcn_ring0_1         = 0x188u;
    uint32_t max_assignment      = 0x190u << 1;
    bool     legacy_map          = false;
};

struct DoorbellState {
    uint64_t      base                 = 0;
    uint64_t      size                 = 0;
    uint32_t      num_kernel_doorbells = 0;
    DoorbellIndex index                = {};
};

} // namespace amdgpu
