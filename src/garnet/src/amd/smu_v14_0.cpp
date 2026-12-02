// PORTED from lemonade-sdk/mac-amdgpu (MIT) dext/amdgpu/smu_v14_0.cpp @ 3bdeed2.
//
//  smu_v14_0.cpp — SMU v14_0_3 (PMFW) mailbox primitives.
//
//  Reference provenance, kept verbatim from the file we ported:
//
//      Source: upstream/linux/drivers/gpu/drm/amd/pm/swsmu/smu_cmn.c
//          smu_cmn_wait_for_response          (line ~125)
//          smu_cmn_send_smc_msg_with_param    (line ~162)
//          smu_cmn_send_smc_msg               (line ~186)
//
//      Note: real Linux path runs through a msg_ctl abstraction
//      (smu_msg_v1_send_msg / smu_msg_v1_wait_response) so different
//      SMU generations can share code. We collapse to direct register
//      pokes here because we only target SMU v14_0_3.
//
//  mac-amdgpu is MIT-licensed (Copyright (c) lemonade-sdk contributors);
//  see NOTICE at the root of this kext. Register semantics cross-checked
//  against Linux amdgpu (GPL-2.0) used as documentation only.
//
//  HARDWARE (RX 9070 XT, 1002:7550, SMU 14.0.3): the MP1 mailbox lives at
//  MP1 BASE_IDX **1** — msg regMP1_SMN_C2PMSG_66 (dword 0x0082), param
//  C2PMSG_82 (0x0092), resp C2PMSG_90 (0x009A); responses 1 OK, 0xFF
//  failed, 0xFE unknown, 0xFD prereq, 0xFC busy. These match the
//  reference and our own regs.hpp/surveySMU() constants exactly — no
//  divergence was found, so nothing here had to be re-derived.
//
// ---------------------------------------------------------------------
//  Deviations from reference
// ---------------------------------------------------------------------
//  1. Platform: kernel kext, not a DriverKit dext. os_log -> IOLog via
//     SMU_LOG (amdgpu_log.h); no <os/log.h> / <DriverKit/IOLib.h>; no
//     "%{public}s"; "%#x" spelled "0x%x" because the kernel's _doprnt is
//     the only printf we get. No dynamic allocation of any kind here.
//  2. smu_smc_hw_setup() takes `uint64_t driver_table_mc` instead of
//     `PSPContext &psp`. The reference bump-allocates the 64 KB driver
//     table out of psp.fwBuf; GarnetDriver has no PSPContext yet (that
//     module is in flight under another owner) and DeviceContext carries
//     no VRAMBumpAllocator, so the default is a FIXED VRAM slot at
//     dev.vramBase + 0x0E00000 (64 KB) — in the free gap below fw_buf (+16 MiB) in the
//     VRAM arena layout, colliding with nothing fixed, but overlapping
//     the first 64 KB of the future bump-allocator arena. Callers that
//     own an allocator pass their own MC address instead.
//     MC address = dev.vramMC(dev.vramBase + 0x0E00000), i.e. the same
//     "VRAM through GMC" path the reference used.
//  3. The fixed slot is zeroed (bar0_memset_vram) before its address is
//     given to PMFW. The reference does not: its slot came from a bump
//     allocator over memory the PSP module had already staged. Ours is
//     raw post-UEFI VRAM, so we make the handoff deterministic. This is
//     a VRAM write at +32 MiB — far above the console framebuffer at
//     [0, 8 MiB) — and is the only VRAM traffic in this file.
//  4. smu_send_msg_with_param() bounds-checks the three mailbox dwords
//     against dev.rmmioSize before poking them. Required here: our
//     RREG32() returns 0xFFFFFFFF for an out-of-range dword, which the
//     "wait for non-zero response" loop would happily mistake for a real
//     (bogus) SMU response. The reference's accessors can't do that.
//  5. Every message logs id + name + param on the way out and response +
//     return value on the way back (project rule 6: on hardware the log
//     is all we get). The reference only logs failures. No extra MMIO.
//  6. Added, with no change to any reference function's name or
//     signature: smu_get_driver_if_version() (the reference inlines that
//     message inside smc_hw_setup), smu_hw_init() (the body of
//     `case BringupStage::SMUInit` from the reference's
//     amdgpu_init.cpp:785, which is not ported yet), and
//     smu_disable_all_features() / smu_set_soft_freq_range() /
//     smu_set_power_state() (ported from the reference's user-client,
//     dext/MacAMDGPU.cpp selectors 33 and 40 — this kext has no user
//     client, so only the PMFW-facing halves come across; message ids,
//     param encoding, order and the MHz table are unchanged).
//  7. Nothing else was left unported. smu_v14_0.cpp has no table
//     staging beyond the driver table, no IODMACommand use, and no
//     sysmem buffers, so amdgpu::SysMem is not needed by this module.
//

#include "amdgpu_smu.h"
#include "amdgpu_log.h"
#include "garnet_s3_driver_pure.h"

#ifdef KERNEL
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
IOService *garnet_driver_service_retained(void);
#endif
#include <kern/clock.h>
#include <kern/thread.h>          // current_thread(): the owner of the shared mailbox lock (0.0.604)
#include <libkern/OSAtomic.h>

namespace amdgpu {

// ---------------------------------------------------------------------------------------------------------------------
//  0.0.604 (shared SMU mailbox lock): ONE lock for the PPSMC mailbox and the DAL mailbox (smu_dal.cpp), so a
//  metrics read, a power-state change, the boot-time init and a DAL experiment step can never interleave. It is RECURSIVE
//  for its owning thread, so multi-message operations hold it across the whole sequence.
// ---------------------------------------------------------------------------------------------------------------------
static IOLock *gSmuLock;
static thread_t gSmuOwner;
static uint32_t gSmuDepth;
static const DeviceContext *gPpsmcPendingDevice;
static const volatile uint32_t *gPpsmcPendingResponse;

bool smu_lock_enter()
{
    if (gSmuLock == nullptr) {
        IOLock *l = IOLockAlloc();
        if (l != nullptr && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gSmuLock)) IOLockFree(l);
    }
    IOLock *l = gSmuLock;
    if (l == nullptr) return false;
    const thread_t me = current_thread();
    if (__atomic_load_n(&gSmuOwner, __ATOMIC_ACQUIRE) == me) { gSmuDepth++; return true; }   // only this thread ever stores `me`
    IOLockLock(l);
    __atomic_store_n(&gSmuOwner, me, __ATOMIC_RELEASE);
    gSmuDepth = 1;
    return true;
}

void smu_lock_exit()
{
    if (gSmuDepth == 0 || gSmuLock == nullptr) return;
    if (--gSmuDepth == 0) {
        __atomic_store_n(&gSmuOwner, (thread_t)nullptr, __ATOMIC_RELEASE);
        IOLockUnlock(gSmuLock);
    }
}

// Message-id -> name, for the log. Diagnostic only; no MMIO.
static const char *smu_msg_name(uint32_t msgId)
{
    switch (msgId) {
    case PPSMC::TestMessage:                return "TestMessage";
    case PPSMC::GetSmuVersion:              return "GetSmuVersion";
    case PPSMC::GetDriverIfVersion:         return "GetDriverIfVersion";
    case PPSMC::SetAllowedFeaturesMaskLow:  return "SetAllowedFeaturesMaskLow";
    case PPSMC::SetAllowedFeaturesMaskHigh: return "SetAllowedFeaturesMaskHigh";
    case PPSMC::EnableAllSmuFeatures:       return "EnableAllSmuFeatures";
    case PPSMC::DisableAllSmuFeatures:      return "DisableAllSmuFeatures";
    case PPSMC::EnableSmuFeaturesLow:       return "EnableSmuFeaturesLow";
    case PPSMC::DisableSmuFeaturesLow:      return "DisableSmuFeaturesLow";
    case PPSMC::GetRunningSmuFeaturesLow:   return "GetRunningSmuFeaturesLow";
    case PPSMC::GetRunningSmuFeaturesHigh:  return "GetRunningSmuFeaturesHigh";
    case PPSMC::SetDriverDramAddrHigh:      return "SetDriverDramAddrHigh";
    case PPSMC::SetDriverDramAddrLow:       return "SetDriverDramAddrLow";
    case PPSMC::SetToolsDramAddrHigh:       return "SetToolsDramAddrHigh";
    case PPSMC::SetToolsDramAddrLow:        return "SetToolsDramAddrLow";
    case PPSMC::TransferTableSmu2Dram:      return "TransferTableSmu2Dram";
    case PPSMC::TransferTableDram2Smu:      return "TransferTableDram2Smu";
    case PPSMC::UseDefaultPPTable:          return "UseDefaultPPTable";
    case PPSMC::EnterBaco:                  return "EnterBaco";
    case PPSMC::ExitBaco:                   return "ExitBaco";
    case PPSMC::ArmD3:                      return "ArmD3";
    case PPSMC::BacoAudioD3PME:             return "BacoAudioD3PME";
    case PPSMC::SetSoftMinByFreq:           return "SetSoftMinByFreq";
    case PPSMC::SetSoftMaxByFreq:           return "SetSoftMaxByFreq";
    case PPSMC::SetHardMinByFreq:           return "SetHardMinByFreq";
    case PPSMC::GetDpmFreqByIndex:          return "GetDpmFreqByIndex";
    case PPSMC::SetWorkloadMask:            return "SetWorkloadMask";
    case PPSMC::AllowGfxOff:                return "AllowGfxOff";
    case PPSMC::DisallowGfxOff:             return "DisallowGfxOff";
    case PPSMC::PowerUpVcn:                 return "PowerUpVcn";
    case PPSMC::PowerDownVcn:               return "PowerDownVcn";
    case PPSMC::SetExternalClientDfCstateAllow: return "SetExternalClientDfCstateAllow";
    case PPSMC::PrepareMp1ForUnload:        return "PrepareMp1ForUnload";
    case PPSMC::NotifyPowerSource:          return "NotifyPowerSource";
    case PPSMC::RunDcBtc:                   return "RunDcBtc";
    default:                                return "?";
    }
}

// Response-code -> name, for the log. SMUResp lives in amdgpu_ip.h.
static const char *smu_resp_name(uint32_t resp)
{
    switch (resp) {
    case SMUResp::OK:                return "OK";
    case SMUResp::Failed:            return "Failed";
    case SMUResp::UnknownCmd:        return "UnknownCmd";
    case SMUResp::CmdRejectedPrereq: return "CmdRejectedPrereq";
    case SMUResp::CmdRejectedBusy:   return "CmdRejectedBusy";
    default:                         return "?";
    }
}

//
// smu_wait_for_response — port of smu_cmn_wait_for_response.
// Polls C2PMSG_90 until non-zero or timeout. Returns the latched
// response value via *outResp (zero on timeout).
//
static bool
smu_wait_for_response(const DeviceContext &dev, uint32_t *outResp)
{
    if (!dev.ip.isResolved(IPBlock::MP1, /*baseIdx=*/1)) {
        if (outResp) *outResp = 0;
        return false;
    }
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1,
                                               MP1Regs::C2PMSG_90);
    // Upstream uses `adev->usec_timeout * 20 = 100 ms * 20 = 2 s` here.
    const uint64_t kBudgetUs = 2 * 1000000;
    uint32_t v = 0;
    bool ok = poll_reg(dev, reg, 0xFFFFFFFFu, 0u, /*invert below*/
                       0, &v);
    (void)ok;
    // poll_reg's mask/expected semantics don't fit "wait for non-zero"
    // — do it explicitly instead.
    // (The vestigial poll_reg call above is retained from the reference
    //  so the MMIO trace matches it read-for-read; with timeout 0 it is
    //  one side-effect-free read of the response register.)
    uint32_t cur = 0;
    uint64_t elapsed = 0;
    const uint64_t kStep = 1000;  // 1 ms
    while (elapsed < kBudgetUs) {
        cur = RREG32(dev, reg);
        if (cur != 0) {
            if (outResp) *outResp = cur;
            return true;
        }
        IOSleep(1);
        elapsed += kStep;
    }
    if (outResp) *outResp = 0;
    return false;
}

static bool ppsmc_terminal_reply(uint32_t response)
{
    return response == SMUResp::OK ||
           (response >= SMUResp::CmdRejectedBusy && response <= SMUResp::Failed);
}

static __attribute__((noinline)) kern_return_t
smu_send_msg_with_param_body(const DeviceContext &dev,
                             uint32_t msgId, uint32_t param,
                             uint32_t *outReturn)
{
    // SMU mailbox registers `regMP1_SMN_C2PMSG_*` declare BASE_IDX 1 in
    // upstream mp_14_0_2_offset.h — NOT BASE_IDX 0. Using base[0] (the
    // historical default) routes the writes to a completely different
    // physical register and SMU never responds. Confirmed against
    // upstream `smu_v14_0_send_msg_with_param`.
    if (!dev.ip.isResolved(IPBlock::MP1, /*baseIdx=*/1)) {
        SMU_LOG("MP1 BASE_IDX 1 not resolved — SMU mailbox unreachable");
        return kIOReturnNotReady;
    }

    const uint32_t regMsg   = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1,
                                                    MP1Regs::C2PMSG_66);
    const uint32_t regParam = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1,
                                                    MP1Regs::C2PMSG_82);
    const uint32_t regResp  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1,
                                                    MP1Regs::C2PMSG_90);

    // [DEVIATION 4] Our RREG32 answers 0xFFFFFFFF for a dword outside
    // the BAR5 mapping and WREG32 silently drops the write — the wait
    // loop below would then read a non-zero "response" that the SMU
    // never wrote. Refuse up front instead.
    uint32_t highDword = regMsg;
    if (regParam > highDword) highDword = regParam;
    if (regResp  > highDword) highDword = regResp;
    if (!dev.rmmio || ((size_t)highDword * 4 + 4) > dev.rmmioSize) {
        SMU_LOG("mailbox dwords out of BAR5 range (msg 0x%x param 0x%x resp 0x%x, rmmio %llu bytes)",
                regMsg, regParam, regResp, (unsigned long long)dev.rmmioSize);
        return kIOReturnNoDevice;
    }

    if (gPpsmcPendingDevice &&
        (gPpsmcPendingDevice != &dev || gPpsmcPendingResponse != dev.rmmio + regResp ||
         !ppsmc_terminal_reply(RREG32(dev, regResp)))) {
        SMU_LOG("msg=0x%x refused: previous PPSMC command has no terminal reply", msgId);
        return kIOReturnBusy;
    }

    SMU_LOG("send msg=0x%02x (%s) param=0x%08x [regs msg=0x%05x param=0x%05x resp=0x%05x]",
            msgId, smu_msg_name(msgId), param, regMsg, regParam, regResp);

    // 1. Clear any stale response.
    WREG32(dev, regResp, 0);
    // 2. Stage the parameter.
    WREG32(dev, regParam, param);
    // 3. Kick.
    gPpsmcPendingDevice = &dev;
    gPpsmcPendingResponse = dev.rmmio + regResp;
    WREG32(dev, regMsg, msgId);

    // 4. Wait for SMU to write a non-zero response.
    uint32_t resp = 0;
    if (!smu_wait_for_response(dev, &resp)) {
        SMU_LOG("msg=0x%x param=0x%x timeout (no response)", msgId, param);
        return kIOReturnTimeout;
    }
    if (ppsmc_terminal_reply(resp)) gPpsmcPendingDevice = nullptr;

    // 5. Read return value if caller asked. (Only then: the param
    //    register read is part of the reference's MMIO trace exactly
    //    when outReturn != nullptr, so the log below branches rather
    //    than issuing a read of its own.)
    if (outReturn != nullptr) {
        *outReturn = RREG32(dev, regParam);
        SMU_LOG("recv msg=0x%02x (%s) resp=0x%02x (%s) ret=0x%08x",
                msgId, smu_msg_name(msgId), resp, smu_resp_name(resp),
                *outReturn);
    } else {
        SMU_LOG("recv msg=0x%02x (%s) resp=0x%02x (%s)",
                msgId, smu_msg_name(msgId), resp, smu_resp_name(resp));
    }

    if (resp != SMUResp::OK) {
        SMU_LOG("msg=0x%x param=0x%x resp=0x%x (not OK)", msgId, param, resp);
        // Translate to a useful errno-ish thing.
        switch (resp) {
        case SMUResp::Failed:           return kIOReturnError;
        case SMUResp::UnknownCmd:       return kIOReturnUnsupported;
        case SMUResp::CmdRejectedPrereq:return kIOReturnNotReady;
        case SMUResp::CmdRejectedBusy:  return kIOReturnBusy;
        default:                        return kIOReturnInternalError;
        }
    }
    return kIOReturnSuccess;
}

kern_return_t
smu_send_msg_with_param(const DeviceContext &dev,
                        uint32_t msgId, uint32_t param,
                        uint32_t *outReturn)
{
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    return smu_send_msg_with_param_body(dev, msgId, param, outReturn);
}

kern_return_t
smu_send_msg(const DeviceContext &dev, uint32_t msgId)
{
    return smu_send_msg_with_param(dev, msgId, 0, nullptr);
}

kern_return_t
smu_test_message(const DeviceContext &dev, uint32_t *outEcho)
{
    // SMU echoes back param+1.
    const uint32_t param = 0xABCD0001u;
    uint32_t echoed = 0;
    kern_return_t ret = smu_send_msg_with_param(dev, PPSMC::TestMessage,
                                                param, &echoed);
    if (outEcho) *outEcho = echoed;
    if (ret != kIOReturnSuccess) return ret;
    if (echoed != param + 1) {
        SMU_LOG("test_message: bad echo (sent 0x%x got 0x%x)",
                param, echoed);
        return kIOReturnInternalError;
    }
    SMU_LOG("test_message: ok (echo 0x%x)", echoed);
    return kIOReturnSuccess;
}

//
// SMU table-transfer wrappers — see amdgpu_smu.h for shape.
// Linux equivalents live in smu_v14_0.c (smu_v14_0_set_driver_table_location,
// smu_v14_0_set_tool_table_location, smu_v14_0_transfer_table_*).
//
kern_return_t
smu_set_driver_dram_addr(const DeviceContext &dev, uint64_t bus_addr)
{
    kern_return_t r = smu_send_msg_with_param(
        dev, PPSMCTable::SetDriverDramAddrHigh,
        static_cast<uint32_t>(bus_addr >> 32), nullptr);
    if (r != kIOReturnSuccess) return r;
    return smu_send_msg_with_param(
        dev, PPSMCTable::SetDriverDramAddrLow,
        static_cast<uint32_t>(bus_addr & 0xFFFFFFFFu), nullptr);
}

kern_return_t
smu_set_tools_dram_addr(const DeviceContext &dev, uint64_t bus_addr)
{
    kern_return_t r = smu_send_msg_with_param(
        dev, PPSMCTable::SetToolsDramAddrHigh,
        static_cast<uint32_t>(bus_addr >> 32), nullptr);
    if (r != kIOReturnSuccess) return r;
    return smu_send_msg_with_param(
        dev, PPSMCTable::SetToolsDramAddrLow,
        static_cast<uint32_t>(bus_addr & 0xFFFFFFFFu), nullptr);
}

kern_return_t
smu_transfer_table_dram_to_smu(const DeviceContext &dev, uint32_t table_id)
{
    return smu_send_msg_with_param(dev,
                                   PPSMCTable::TransferTableDram2Smu,
                                   table_id, nullptr);
}

kern_return_t
smu_transfer_table_smu_to_dram(const DeviceContext &dev, uint32_t table_id)
{
    return smu_send_msg_with_param(dev,
                                   PPSMCTable::TransferTableSmu2Dram,
                                   table_id, nullptr);
}

kern_return_t
smu_get_version(const DeviceContext &dev, uint32_t *outVer)
{
    uint32_t v = 0;
    kern_return_t ret = smu_send_msg_with_param(dev, PPSMC::GetSmuVersion,
                                                0, &v);
    if (outVer) *outVer = v;
    if (ret == kIOReturnSuccess) {
        SMU_LOG("smu_version: %u.%u.%u.%u",
                (v >> 24) & 0xFF, (v >> 16) & 0xFF,
                (v >>  8) & 0xFF,  v        & 0xFF);
    }
    return ret;
}

// [ADDED] The reference sends this message inline in smc_hw_setup;
// broken out so a read-only probe can ask for it too. Same message,
// same param, same handling (logged, never fatal to the caller unless
// the mailbox itself failed).
kern_return_t
smu_get_driver_if_version(const DeviceContext &dev, uint32_t *outVer)
{
    uint32_t v = 0;
    kern_return_t ret = smu_send_msg_with_param(dev, PPSMC::GetDriverIfVersion,
                                                0, &v);
    if (outVer) *outVer = v;
    if (ret == kIOReturnSuccess) {
        SMU_LOG("driver_if_version: 0x%x", v);
    }
    return ret;
}

//============================================================
// Driver-table VRAM slot. [DEVIATION 2/3] — see the file header
// and amdgpu_smu.h. Fixed offset because DeviceContext has no
// VRAMBumpAllocator and PSPContext does not exist in this kext yet.
//============================================================

uint64_t
smu_driver_table_mc(const DeviceContext &dev)
{
    // Refuse rather than guess when the context has no VRAM geometry —
    // a caller in that position must pass its own MC address.
    if (dev.vramMcBase == 0 || dev.vramLimit == 0) return 0;
    const uint64_t off = dev.vramBase + kSMUDriverTableVRAMOffset;
    if (off + kSMUDriverTableSize > dev.vramLimit) return 0;
    return dev.vramMC(off);
}

//============================================================
// smu_smc_hw_setup — minimal port of upstream smu_smc_hw_setup
// (amdgpu_smu.c:1662). v0.1.20 hypothesis: PMFW must enable DPM
// features for the IMU autoload state machine to fire after
// AUTOLOAD_RLC. PSP-side LOAD_IP_FW for SMU brings PMFW up; this
// function then completes the SMU<->driver handshake.
//
// Sequence (matches upstream order, minimal subset):
//   1. GetDriverIfVersion         — sanity-check IF version.
//   2. SetDriverDramAddrHigh+Low  — point SMU at a 64 KB driver_table
//                                    region (VRAM, reached via GMC).
//   3. RunDcBtc                   — boot-time calibration.
//   4. SetAllowedFeaturesMaskHigh — 0xFFFFFFFF
//      SetAllowedFeaturesMaskLow  — only after High succeeds
//   5. EnableAllSmuFeatures       — master DPM enable.
//   6. GetRunningSmuFeaturesLow+High — log what came up.
//
// Driver-table allocation: the reference bumps 64 KB out of psp.fwBuf
// (VRAM slot allocator also used by ASD + LOAD_IP_FW per-payload
// staging). Here it is the fixed VRAM slot at dev.vramBase +
// kSMUDriverTableVRAMOffset unless the caller supplies its own MC
// address. SMU is on-die and reads via the same GMC PSP uses — the
// VRAM MC address resolves either way.
//============================================================

kern_return_t
smu_smc_hw_setup(DeviceContext &dev, uint64_t driver_table_mc)
{
    constexpr uint64_t kDriverTableSize  = kSMUDriverTableSize;  // 64 KB
    constexpr uint64_t kFwBufAlign       = 0x1000;               // PAGE_SIZE

    // 1. Sanity-check the SMU driver IF version. Upstream logs but does
    //    NOT abort on version mismatch on most chips — we mirror that.
    {
        uint32_t if_ver = 0;
        kern_return_t r = smu_get_driver_if_version(dev, &if_ver);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: GetDriverIfVersion FAILED kr=0x%x", (unsigned)r);
            return r;
        }
        SMU_LOG("smc_hw_setup: SMC IF version = 0x%x", if_ver);
    }

    // 2. Place the driver_table. SMU stores tool/metric/dpm tables here
    //    when we request transfers. Upstream uses amdgpu_bo_create_kernel;
    //    the reference reused the PSP fwBuf bump allocator. We use the
    //    fixed slot documented in amdgpu_smu.h (and zero it first) unless
    //    the caller passed an address it owns.
    uint64_t slot_sz = (kDriverTableSize + kFwBufAlign - 1) & ~(kFwBufAlign - 1);
    if (driver_table_mc == 0) {
        driver_table_mc = smu_driver_table_mc(dev);
        if (driver_table_mc == 0) {
            SMU_LOG("smc_hw_setup: no VRAM slot for driver_table "
                    "(mcBase=0x%llx base=0x%llx limit=0x%llx)",
                    (unsigned long long)dev.vramMcBase,
                    (unsigned long long)dev.vramBase,
                    (unsigned long long)dev.vramLimit);
            return kIOReturnNoSpace;
        }
        // [DEVIATION 3] deterministic handoff — raw post-UEFI VRAM at
        // +24 MiB inside our region (absolute +32 MiB), far above the
        // console framebuffer.
        if (dev.bar0 != nullptr) {
            bar0_memset_vram(dev, dev.vramBase + kSMUDriverTableVRAMOffset,
                             0u, slot_sz);
            SMU_LOG("smc_hw_setup: driver_table slot zeroed at vram+0x%llx",
                    (unsigned long long)(dev.vramBase + kSMUDriverTableVRAMOffset));
        } else {
            SMU_LOG("smc_hw_setup: BAR0 aperture not mapped — driver_table "
                    "slot at vram+0x%llx left with whatever it held",
                    (unsigned long long)(dev.vramBase + kSMUDriverTableVRAMOffset));
        }
    }

    SMU_LOG("smc_hw_setup: driver_table @ mc=0x%llx size=%llu",
            (unsigned long long)driver_table_mc, (unsigned long long)slot_sz);

    // 3. Send SetDriverDramAddrHigh + Low. Upstream calls these
    //    unconditionally in smu_v14_0_set_driver_table_location (line 641).
    {
        uint32_t hi = static_cast<uint32_t>(driver_table_mc >> 32);
        uint32_t lo = static_cast<uint32_t>(driver_table_mc & 0xFFFFFFFFu);
        kern_return_t r;

        r = smu_send_msg_with_param(dev, PPSMC::SetDriverDramAddrHigh, hi, nullptr);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: SetDriverDramAddrHigh(0x%x) FAILED kr=0x%x", hi, (unsigned)r);
            return r;
        }
        r = smu_send_msg_with_param(dev, PPSMC::SetDriverDramAddrLow, lo, nullptr);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: SetDriverDramAddrLow(0x%x) FAILED kr=0x%x", lo, (unsigned)r);
            return r;
        }
        SMU_LOG("smc_hw_setup: SetDriverDramAddr ok (hi=0x%x lo=0x%x)", hi, lo);
    }

    // 3.5 v0.1.29 — UseDefaultPPTable. The full pptable-from-VBIOS
    //     parser is documented as a follow-up; for now we ask PMFW to
    //     fall back to the IFWI-baked default powerplay table. This is
    //     what populates the fan curve + chip-specific DPM tables that
    //     PMFW otherwise leaves zeroed (which is why the fan defaults
    //     to MAX after EnableAllSmuFeatures).
    //
    //     Best-effort like SetAllowedFeaturesMask{Low,High}: if this
    //     PMFW build doesn't expose the message (UnknownCmd / 0xFE),
    //     log and continue. RunDcBtc still runs; the chip still boots.
    {
        kern_return_t r = smu_send_msg(dev, PPSMC::UseDefaultPPTable);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: UseDefaultPPTable non-fatal kr=0x%x — "
                    "PMFW may already have applied its IFWI default. "
                    "Full VBIOS pptable parse is deferred.", (unsigned)r);
        } else {
            SMU_LOG("smc_hw_setup: UseDefaultPPTable ok — IFWI default "
                    "pptable applied");
        }
    }

    // 4. RunDcBtc — boot-time calibration. Upstream: smu_v14_0.c:1558.
    //    No parameter, no return value parsing (resp=0 == success).
    {
        kern_return_t r = smu_send_msg(dev, PPSMC::RunDcBtc);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: RunDcBtc FAILED kr=0x%x", (unsigned)r);
            return r;
        }
        SMU_LOG("smc_hw_setup: RunDcBtc ok");
    }

    // SMU 14's POWER_SOURCE_AC is 0; 1 selects DC, not "AC present".
    {
        kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::NotifyPowerSource, /*POWER_SOURCE_AC*/ 0, nullptr);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: NotifyPowerSource(AC) non-fatal kr=0x%x", (unsigned)r);
        } else {
            SMU_LOG("smc_hw_setup: NotifyPowerSource(AC) ok");
        }
    }

    // Match smu_v14_0_set_allowed_mask: stage High before Low. If High
    // is rejected, leave the firmware's default mask intact.
    {
        kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::SetAllowedFeaturesMaskHigh, 0xFFFFFFFFu, nullptr);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: SetAllowedFeaturesMaskHigh non-fatal "
                    "kr=0x%x — keeping PMFW default mask", (unsigned)r);
        } else {
            r = smu_send_msg_with_param(
                dev, PPSMC::SetAllowedFeaturesMaskLow, 0xFFFFFFFFu, nullptr);
            if (r != kIOReturnSuccess)
                SMU_LOG("smc_hw_setup: SetAllowedFeaturesMaskLow non-fatal "
                        "kr=0x%x — PMFW did not accept the requested mask", (unsigned)r);
        }
    }

    // 6. EnableAllSmuFeatures — THE master DPM switch.
    //    Upstream calls smu_system_features_control(smu, true), which
    //    sends this message. After this, PMFW starts driving GFX/SOC
    //    clocks out of bootup-idle.
    //
    //    This is the message we MOST want to succeed. If PMFW also
    //    returns UnknownCmd here, we'd know feature control is wholly
    //    PMFW-internal on this chip and the autoload state machine must
    //    be unblocked by some other means.
    //
    //    NOTE (this port): the display is still being scanned out by
    //    firmware when this runs. This is the message that can move
    //    clocks under that scanout and pin the fan to max.
    bool dpmEnabled = false;
    {
        kern_return_t r = smu_send_msg(dev, PPSMC::EnableAllSmuFeatures);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: EnableAllSmuFeatures FAILED kr=0x%x — "
                    "if UnknownCmd, PMFW feature control is autoload-"
                    "internal on this chip", (unsigned)r);
            // Continue to the diagnostic readback — log what features
            // ARE running even though we couldn't toggle them.
        } else {
            dpmEnabled = true;
            SMU_LOG("smc_hw_setup: EnableAllSmuFeatures ok");
        }
    }

    // 7. Read back which features actually came online. Pure diagnostic
    //    — upstream stores into smu->smu_feature.supported_bits, we just
    //    log. Failures here are non-fatal (some old PMFW silently drops
    //    GetRunningSmuFeatures*).
    {
        uint32_t lo = 0, hi = 0;
        kern_return_t r;
        r = smu_send_msg_with_param(dev, PPSMC::GetRunningSmuFeaturesLow,
                                    0, &lo);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: GetRunningSmuFeaturesLow FAILED kr=0x%x — "
                    "(non-fatal)", (unsigned)r);
        }
        r = smu_send_msg_with_param(dev, PPSMC::GetRunningSmuFeaturesHigh,
                                    0, &hi);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: GetRunningSmuFeaturesHigh FAILED kr=0x%x — "
                    "(non-fatal)", (unsigned)r);
        }
        SMU_LOG("smc_hw_setup: running features = 0x%x_0x%x", hi, lo);
    }

    // 7.5 Unconditionally unclamp GFXCLK soft limits (SetSoftMax=65535,
    //     SetSoftMin=0) so a stale idle-dpm Low clamp (200 MHz) left across a
    //     warm reboot never survives into the new boot. Non-fatal if rejected.
    {
        const uint32_t maxParam = (PPCLK::GFXCLK << 16) | 0xFFFFu;
        const uint32_t minParam = (PPCLK::GFXCLK << 16) | 0u;
        const kern_return_t rMax = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, maxParam, nullptr);
        const kern_return_t rMin = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, minParam, nullptr);
        SMU_LOG("smc_hw_setup: unclamp GFXCLK soft-max(65535) kr=0x%x soft-min(0) kr=0x%x",
                (unsigned)rMax, (unsigned)rMin);
        (void)rMax;
        (void)rMin;
    }

    // 8. Pin UCLK to its PMFW-reported top DPM clock (non-fatal).
    //    UEFI GOP hands off 4K@60Hz with a short VBLANK (62 lines, ~460 us)
    //    and a 192 KiB DET0 buffer (~96 us) without DML watermark/SubVP setup,
    //    so GDDR6 UCLK P-state switches overrun VBLANK and underflow OPTC0 at
    //    y=0..~216 (ODM0_OPTC_INPUT_GLOBAL_CONTROL bit 13). Leave FCLK unpinned
    //    so PMFW keeps its lower UCLK-coupled FCLK (~2016 MHz, ~20 W / 0 RPM)
    //    instead of forcing the 2400 MHz FCLK ceiling (+13 W, 1371 MHz SOCCLK).
    //    ponytail: pins UCLK to stock top DPM instead of implementing full
    //    DML2 watermark/SubVP/DET reconfiguration; upgrade path is full DCN41
    //    DML2 bandwidth & watermark programming.
    if (dpmEnabled) {
        const uint32_t clk = PPCLK::UCLK;
        uint32_t countRaw = 0;
        kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::GetDpmFreqByIndex, (clk << 16) | 0xFFu, &countRaw);
        if (r != kIOReturnSuccess) {
            SMU_LOG("smc_hw_setup: pin clk %u: GetDpmFreqByIndex(0xFF) kr=0x%x (non-fatal)",
                    clk, (unsigned)r);
        } else {
            const bool fine = (countRaw & 0x80000000u) != 0u;
            const uint32_t cnt = countRaw & 0x7FFFFFFFu;
            if (!fine && (cnt == 0u || cnt > 32u)) {
                SMU_LOG("smc_hw_setup: pin clk %u: bad DPM count 0x%x (non-fatal)", clk, countRaw);
            } else {
                const uint32_t maxIdx = fine ? 1u : (cnt - 1u);
                uint32_t freqRaw = 0;
                r = smu_send_msg_with_param(
                    dev, PPSMC::GetDpmFreqByIndex, (clk << 16) | maxIdx, &freqRaw);
                const uint32_t maxMhz = freqRaw & 0x7FFFFFFFu;
                if (r != kIOReturnSuccess || maxMhz < 100u || maxMhz > 5000u) {
                    SMU_LOG("smc_hw_setup: pin clk %u: GetDpmFreqByIndex(%u) kr=0x%x mhz=%u (non-fatal)",
                            clk, maxIdx, (unsigned)r, maxMhz);
                } else {
                    const uint32_t param = (clk << 16) | (maxMhz & 0xFFFFu);
                    r = smu_send_msg_with_param(dev, PPSMC::SetHardMinByFreq, param, nullptr);
                    if (r == kIOReturnSuccess) {
                        SMU_LOG("smc_hw_setup: pin clk %u -> %u MHz via SetHardMinByFreq ok (levels=%u%s)",
                                clk, maxMhz, cnt, fine ? " fine" : "");
                    } else {
                        kern_return_t sr = smu_send_msg_with_param(
                            dev, PPSMC::SetSoftMinByFreq, param, nullptr);
                        SMU_LOG("smc_hw_setup: pin clk %u -> %u MHz SetHardMin kr=0x%x, SetSoftMin kr=0x%x",
                                clk, maxMhz, (unsigned)r, (unsigned)sr);
                        (void)sr;
                    }
                }
            }
        }
    }

    SMU_LOG("smc_hw_setup: ok");
    return kIOReturnSuccess;
}

//============================================================
// [ADDED] smu_hw_init — the SMU IP block's hw_init. Body ported from
// `case BringupStage::SMUInit` in the reference's amdgpu_init.cpp:785,
// which is not ported into this kext yet.
//
// Steps 1-3 only poke the mailbox (same traffic GarnetDriver's
// read-only surveySMU() already does on this card). Step 5 is the
// power-state-changing part and is gated by the caller.
//============================================================

kern_return_t
smu_hw_init(DeviceContext &dev, bool runSmcHwSetup)
{
    // 1. Existing alive-check: TestMessage round-trip.
    uint32_t echo = 0;
    kern_return_t r = smu_test_message(dev, &echo);
    if (r != kIOReturnSuccess) {
        SMU_LOG("hw_init: TestMessage failed kr=0x%x — PMFW not answering "
                "(is smu_14_0_3.bin loaded through the PSP yet?)", (unsigned)r);
        return r;
    }

    uint32_t ver = 0;
    (void)smu_get_version(dev, &ver);

    // [ADDED vs the reference stage] also log the SMC interface version
    // here, so a read-only run records it without running smc_hw_setup.
    uint32_t ifver = 0;
    if (smu_get_driver_if_version(dev, &ifver) == kIOReturnSuccess)
        dev.smuDriverIfVersion = ifver;

    dev.smuOnline = true;
    SMU_LOG("hw_init: SMU online (pmfw 0x%08x, if 0x%08x)", ver, ifver);

    if (!runSmcHwSetup) {
        SMU_LOG("hw_init: smc_hw_setup skipped by caller — no clock/power "
                "state was changed");
        return kIOReturnSuccess;
    }

    // 2. v0.1.20: SMU PMFW handshake (smu_smc_hw_setup). Mirrors
    //    upstream amdgpu_smu.c:1662. Hypothesis is that PMFW must
    //    enable DPM features for the IMU autoload state machine to
    //    fire — without this, BOOTLOAD_STATUS stays at 0 even though
    //    PSP returns resp=0 for every command (v0.1.18-0.1.19
    //    symptom). Failures here are NON-FATAL for the SMUInit
    //    stage itself (SMU is still "alive" per TestMessage); we
    //    log and continue so RLCInit's BOOTLOAD_STATUS poll surfaces
    //    the real diagnostic signal.
    kern_return_t hwr = smu_smc_hw_setup(dev, /*driver_table_mc=*/0);
    if (hwr != kIOReturnSuccess) {
        SMU_LOG("hw_init: smc_hw_setup non-fatal failure: 0x%x — "
                "proceeding anyway", (unsigned)hwr);
    }
    return kIOReturnSuccess;
}

//============================================================
// [ADDED] Feature control + GFXCLK clamps, ported from the
// reference's user-client handlers (dext/MacAMDGPU.cpp:1586 and
// :1608). Message ids, param encoding, order and the MHz table are
// unchanged; only the IOUserClient plumbing was dropped.
//============================================================

kern_return_t
smu_disable_all_features(const DeviceContext &dev)
{
    // v0.1.24 — turn DPM off via PMFW. Without a chip-specific
    // fan curve (smu_set_default_dpm_table), PMFW defaults fan to
    // MAX when DPM is enabled. Sending DisableAllSmuFeatures parks
    // it and the fan drops to idle. Reverse by re-running
    // smu_smc_hw_setup (which re-sends EnableAllSmuFeatures).
    if (!dev.smuOnline) return kIOReturnNotReady;
    kern_return_t r = smu_send_msg(dev, PPSMC::DisableAllSmuFeatures);
    SMU_LOG("disable_all_features: kr=0x%x", (unsigned)r);
    return r;
}

kern_return_t
smu_set_soft_freq_range(const DeviceContext &dev, uint32_t clk_id,
                        uint32_t min_mhz, uint32_t max_mhz)
{
    // Encoding per upstream smu_v14_0_set_soft_freq_limited_range
    // (smu_v14_0.c:1099): param = (clk_id << 16) | freq_mhz.
    if (!dev.smuOnline) return kIOReturnNotReady;
    kern_return_t firstErr = kIOReturnSuccess;

    // SetSoftMaxByFreq first (upstream order).
    if (max_mhz != 0) {
        uint32_t param = (clk_id << 16) | (max_mhz & 0xFFFFu);
        kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, param, nullptr);
        SMU_LOG("set_soft_freq_range: SetSoftMaxByFreq(clk %u, %u MHz) kr=0x%x",
                clk_id, max_mhz, (unsigned)r);
        if (r != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = r;
    }
    // Then SetSoftMinByFreq. min_mhz == 0 is a meaningful value here
    // ("unclamp the lower bound"), so the caller decides by passing it;
    // smu_set_power_state() reproduces the reference's exact choices.
    {
        uint32_t param = (clk_id << 16) | (min_mhz & 0xFFFFu);
        kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, param, nullptr);
        SMU_LOG("set_soft_freq_range: SetSoftMinByFreq(clk %u, %u MHz) kr=0x%x",
                clk_id, min_mhz, (unsigned)r);
        if (r != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = r;
    }
    return firstErr;
}

static bool smu_query_max_dpm_mhz(const DeviceContext &dev, uint32_t clkId, uint32_t *outMaxMhz)
{
    if (outMaxMhz) *outMaxMhz = 0u;
    uint32_t countRaw = 0u;
    kern_return_t r = smu_send_msg_with_param(
        dev, PPSMC::GetDpmFreqByIndex, (clkId << 16) | 0xFFu, &countRaw);
    if (r != kIOReturnSuccess) return false;
    const bool fine = (countRaw & 0x80000000u) != 0u;
    const uint32_t cnt = countRaw & 0x7FFFFFFFu;
    if (!fine && (cnt == 0u || cnt > 32u)) return false;
    const uint32_t maxIdx = fine ? 1u : (cnt - 1u);
    uint32_t freqRaw = 0u;
    r = smu_send_msg_with_param(
        dev, PPSMC::GetDpmFreqByIndex, (clkId << 16) | maxIdx, &freqRaw);
    const uint32_t maxMhz = freqRaw & 0x7FFFFFFFu;
    if (r != kIOReturnSuccess || maxMhz < 100u || maxMhz > 5000u) return false;
    if (outMaxMhz) *outMaxMhz = maxMhz;
    return true;
}

kern_return_t
smu_set_power_state(const DeviceContext &dev, uint32_t state)
{
    // v0.1.29 — per-state GFXCLK soft-clamp via PMFW.
    //
    // Maps a coarse "power state" (auto / low / nominal / high / peak)
    // to a pair of SetSoftMin/MaxByFreq PMFW messages on PPCLK_GFXCLK
    // (clk_id=0 on v14).
    if (!dev.smuOnline) return kIOReturnNotReady;

    // Build (min_mhz, max_mhz). Zero means "skip that side".
    // 0xFFFF means "PMFW pick" (passed through unchanged into the
    // low 16 bits of the param).
    uint32_t min_mhz = 0, max_mhz = 0;
    bool sendMin = true;
    switch (state) {
    case SMUPowerState::Auto:
        min_mhz = 0;       // SetSoftMin(0)   → unclamp lower bound
        max_mhz = 0xFFFFu; // SetSoftMax(FFFF)→ PMFW pick
        break;
    case SMUPowerState::Low:
        min_mhz = 0;
        max_mhz = 200;
        break;
    case SMUPowerState::Nominal:
        // Same as auto.
        min_mhz = 0;
        max_mhz = 0xFFFFu;
        break;
    case SMUPowerState::High:
        min_mhz = 1500;
        max_mhz = 0;       // leave max alone
        break;
    case SMUPowerState::Peak: {
        uint32_t peakMhz = 0u;
        if (smu_query_max_dpm_mhz(dev, PPCLK::GFXCLK, &peakMhz)) {
            min_mhz = peakMhz;
            max_mhz = 0xFFFFu;
        } else {
            // Query failed: leave soft max unclamped and skip pinning an unverified min clock.
            min_mhz = 0u;
            max_mhz = 0xFFFFu;
        }
        break;
    }
    default:
        SMU_LOG("set_power_state: bad state=%u", state);
        return kIOReturnBadArgument;
    }
    // Send min when non-zero, or for states that deliberately clear any prior
    // soft-min floor back to zero.
    sendMin = (min_mhz != 0) ||
              (state == SMUPowerState::Auto) ||
              (state == SMUPowerState::Low) ||
              (state == SMUPowerState::Nominal);

    const uint32_t clk_id = PPCLK::GFXCLK;  // 0
    kern_return_t firstErr = kIOReturnSuccess;

    if (max_mhz != 0) {
        uint32_t param = (clk_id << 16) | (max_mhz & 0xFFFFu);
        kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, param, nullptr);
        SMU_LOG("set_power_state: SetSoftMaxByFreq(GFXCLK,%u) kr=0x%x",
                max_mhz, (unsigned)r);
        if (r != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = r;
    }
    if (sendMin) {
        uint32_t param = (clk_id << 16) | (min_mhz & 0xFFFFu);
        kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, param, nullptr);
        SMU_LOG("set_power_state: SetSoftMinByFreq(GFXCLK,%u) kr=0x%x",
                min_mhz, (unsigned)r);
        if (r != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = r;
    }

    SMU_LOG("set_power_state: state=%u min=%u max=%u kr=0x%x",
            state, min_mhz, max_mhz, (unsigned)firstErr);
    return firstErr;
}

kern_return_t
smu_set_workload_mask(const DeviceContext &dev, uint32_t mask)
{
    return compute_power_send_video_mask(dev, mask);
}

kern_return_t
smu_set_external_client_df_cstate_allow(const DeviceContext &dev, bool allow)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    const uint32_t param = allow ? 1u : 0u;
    return smu_send_msg_with_param(dev, PPSMC::SetExternalClientDfCstateAllow, param, nullptr);
}

bool
smu_query_dpm_max_mhz(const DeviceContext &dev, uint32_t clkId, uint32_t *outMaxMhz)
{
    if (outMaxMhz) *outMaxMhz = 0u;
    if (!dev.smuOnline) return false;
    return smu_query_max_dpm_mhz(dev, clkId, outMaxMhz);
}

static kern_return_t uclk_wait_pending_reply(const DeviceContext &dev)
{
    if (!gPpsmcPendingDevice) return kIOReturnSuccess;
    if (gPpsmcPendingDevice != &dev || !dev.ip.isResolved(IPBlock::MP1, 1))
        return kIOReturnNotReady;
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1, MP1Regs::C2PMSG_90);
    if (!dev.rmmio || reg >= dev.rmmioSize / sizeof(uint32_t) ||
        gPpsmcPendingResponse != dev.rmmio + reg) return kIOReturnNoDevice;
    uint32_t response = 0u;
    if (!smu_wait_for_response(dev, &response)) return kIOReturnTimeout;
    return ppsmc_terminal_reply(response) ? kIOReturnSuccess : kIOReturnBusy;
}

kern_return_t
smu_set_uclk_hard_min(const DeviceContext &dev, uint32_t mhz)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    const uint32_t param = (PPCLK::UCLK << 16) | (mhz & 0xFFFFu);
    if (mhz == 0u) {
        const kern_return_t soft = smu_send_msg_with_param(dev, PPSMC::SetSoftMinByFreq, param, nullptr);
        if (soft != kIOReturnSuccess) return soft;
    }
    const kern_return_t hard = smu_send_msg_with_param(dev, PPSMC::SetHardMinByFreq, param, nullptr);
    SMU_LOG("uclk: SetHardMin(%u MHz) kr=0x%x", mhz, (unsigned)hard);
    return hard;
}

kern_return_t
smu_pin_uclk_top(const DeviceContext &dev, uint32_t *outTopMhz)
{
    if (outTopMhz) *outTopMhz = 0u;
    if (!dev.smuOnline) return kIOReturnNotReady;
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    const auto drained = uclk_wait_pending_reply(dev);
    if (drained != kIOReturnSuccess) return drained;
    uint32_t countRaw = 0u;
    kern_return_t r = smu_send_msg_with_param(
        dev, PPSMC::GetDpmFreqByIndex, (PPCLK::UCLK << 16) | 0xFFu, &countRaw);
    if (r != kIOReturnSuccess) return r;
    const bool fine = (countRaw & 0x80000000u) != 0u;
    const uint32_t cnt = countRaw & 0x7FFFFFFFu;
    if (!fine && (cnt == 0u || cnt > 32u)) return kIOReturnError;
    const uint32_t maxIdx = fine ? 1u : (cnt - 1u);
    uint32_t freqRaw = 0u;
    r = smu_send_msg_with_param(
        dev, PPSMC::GetDpmFreqByIndex, (PPCLK::UCLK << 16) | maxIdx, &freqRaw);
    const uint32_t maxMhz = freqRaw & 0x7FFFFFFFu;
    if (r != kIOReturnSuccess || maxMhz < 100u || maxMhz > 5000u) return kIOReturnError;
    const kern_return_t pinned = smu_set_uclk_hard_min(dev, maxMhz);
    if (pinned == kIOReturnSuccess && outTopMhz) *outTopMhz = maxMhz;
    return pinned;
}

kern_return_t
smu_unclamp_gfxclk(const DeviceContext &dev)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    const uint32_t maxParam = (PPCLK::GFXCLK << 16) | 0xFFFFu;
    const uint32_t minParam = (PPCLK::GFXCLK << 16) | 0u;
    kern_return_t firstErr = kIOReturnSuccess;
    const kern_return_t rMax = smu_send_msg_with_param(
        dev, PPSMC::SetSoftMaxByFreq, maxParam, nullptr);
    SMU_LOG("unclamp_gfxclk: SetSoftMaxByFreq(GFXCLK,65535) kr=0x%x", (unsigned)rMax);
    if (rMax != kIOReturnSuccess) firstErr = rMax;
    const kern_return_t rMin = smu_send_msg_with_param(
        dev, PPSMC::SetSoftMinByFreq, minParam, nullptr);
    SMU_LOG("unclamp_gfxclk: SetSoftMinByFreq(GFXCLK,0) kr=0x%x", (unsigned)rMin);
    if (rMin != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = rMin;
    return firstErr;
}

kern_return_t
smu_teardown_unclamp_gfxclk(const DeviceContext &dev, SMUContext &smu)
{
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    if (!dev.smuOnline || dev.graphicsPowerQuarantined() ||
        smu.sleepPending || smu.wakeUnverified) {
        return kIOReturnNotReady;
    }
    const kern_return_t r = smu_unclamp_gfxclk(dev);
    if (r == kIOReturnSuccess) {
        smu.idleDpm.currentState = rdna4pwr::IdleDpmGovernor::kStateAuto;
    }
    smu.idleDpm.lowProbePending = false;
    SMU_LOG("teardown: unclamp GFXCLK kr=0x%x", (unsigned)r);
    return r;
}

bool smu_display_wake_pin_allowed(const SMUContext &smu)
{
    DisplayWakePhase phase;
    __atomic_load(&smu.displayWakePhase, &phase, __ATOMIC_ACQUIRE);
    return phase == DisplayWakePhase::PoweredOn;
}

kern_return_t smu_repin_uclk_after_wake(const DeviceContext &dev, SMUContext &smu, uint32_t expectedVersion)
{
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    if (smu.displayWakeDev != &dev || !smu_display_wake_pin_allowed(smu) || !dev.smuOnline ||
        !expectedVersion || expectedVersion == UINT32_MAX ||
        !dev.smuDriverIfVersion || dev.smuDriverIfVersion == UINT32_MAX)
        return kIOReturnNotReady;
    kern_return_t result = uclk_wait_pending_reply(dev);
    if (result != kIOReturnSuccess) return result;
    result = smu_test_message(dev, nullptr);
    if (result != kIOReturnSuccess) return result;
    uint32_t version = 0;
    result = smu_get_version(dev, &version);
    if (result != kIOReturnSuccess) return result;
    if (version != expectedVersion) return kIOReturnUnsupported;
    uint32_t driverIf = 0;
    result = smu_get_driver_if_version(dev, &driverIf);
    if (result != kIOReturnSuccess) return result;
    if (driverIf != dev.smuDriverIfVersion) return kIOReturnUnsupported;
    return smu_pin_uclk_top(dev);
}

kern_return_t
smu_set_gfx_off(const DeviceContext &dev, bool allow)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    const uint32_t msg = allow ? PPSMC::AllowGfxOff : PPSMC::DisallowGfxOff;
    kern_return_t r = smu_send_msg(dev, msg);
    SMU_LOG("gfxoff(%s): kr=0x%x", allow ? "allow" : "disallow", (unsigned)r);
    return r;
}

static SMUContext *gActiveSmuContext { nullptr };

void gfx_off_register_context(SMUContext *smu)
{
    __atomic_store_n(&gActiveSmuContext, smu, __ATOMIC_RELEASE);
}

SMUContext *gfx_off_active_context()
{
    return __atomic_load_n(&gActiveSmuContext, __ATOMIC_ACQUIRE);
}

#ifdef KERNEL
// Lock order (strictly acyclic):
//   gGfxOffTimerLock -> gGfxOffWorkLoop gate -> SmuSeq
// Never acquire gGfxOffTimerLock inside gfx_off_idle_timer_cb, and never hold
// SmuSeq across IOTimerEventSource::setTimeoutMS()/cancelTimeout().
static IOLock             *gGfxOffTimerLock { nullptr };
static IOWorkLoop         *gGfxOffWorkLoop  { nullptr };
static IOTimerEventSource *gGfxOffTimer     { nullptr };
static SMUContext         *gGfxOffTimerSmu  { nullptr };

static IOLock *gfx_off_timer_lock()
{
    IOLock *l = __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
    if (l != nullptr) return l;
    IOLock *fresh = IOLockAlloc();
    if (fresh != nullptr &&
        !OSCompareAndSwapPtr(nullptr, fresh, (void *volatile *)&gGfxOffTimerLock)) {
        IOLockFree(fresh);
    }
    return __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
}

static void gfx_off_idle_timer_cb(OSObject *, IOTimerEventSource *)
{
    SmuSeq seq;
    if (!seq.held) return;
    SMUContext *smu = gGfxOffTimerSmu;
    if (smu == nullptr) return;
    const DeviceContext *dev = smu->gfxoffDev;
    const bool smuReady = (dev != nullptr && dev->smuOnline);
    uint64_t now = 0;
    clock_get_uptime(&now);
    const auto act = smu->gfxoff.on_idle_timer(smuReady, now);
    if (act == rdna4gfxoff::Action::SendAllow) {
        const kern_return_t r = smu_set_gfx_off(*dev, true);
        smu->gfxoff.commit(act, r == kIOReturnSuccess);
    }
}

static void gfx_off_sync_timer(SMUContext &smu)
{
    IOLock *l = __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
    if (l == nullptr) return;
    IOLockLock(l);
    if (gGfxOffTimer != nullptr) {
        bool wantArm = false;
        {
            SmuSeq seq;
            if (seq.held && gGfxOffTimerSmu == &smu) {
                wantArm = smu.gfxoff.hw_enabled && !smu.gfxoff.faulted &&
                          smu.gfxoff.pending_allow && smu.gfxoff.disallow_count == 0u &&
                          !smu.sleepPending && !smu.wakeUnverified &&
                          smu.gfxoffDev != nullptr && smu.gfxoffDev->smuOnline;
            }
        }
        if (wantArm) {
            (void)gGfxOffTimer->setTimeoutMS(rdna4gfxoff::kGfxOffIdleDelayMs);
        } else {
            gGfxOffTimer->cancelTimeout();
        }
    }
    IOLockUnlock(l);
}
#endif

kern_return_t
gfx_off_boot_init(const DeviceContext &dev, SMUContext &smu,
                  bool bootArgPresent, uint32_t bootArgValue,
                  bool *outAllowed)
{
    if (outAllowed) *outAllowed = false;
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;
        if (smu.inited) return smu.gfxoff.faulted ? kIOReturnNotReady : kIOReturnSuccess;
        smu.gfxoff.configure(bootArgPresent, bootArgValue, /*hysteresis=*/true);
        smu.gfxoffDev = &dev;
        smu.inited = true;
        gfx_off_register_context(&smu);
        if (smu.gfxoff.kill_switch) {
            SMU_LOG("gfxoff: disabled by boot-arg garnet-gfxoff=0");
            return kIOReturnSuccess;
        }
        if (!rdna4gfxoff::gfxoff_hw_opt_in(bootArgPresent, bootArgValue)) {
            return kIOReturnSuccess;
        }
        if (smu.sleepPending || smu.wakeUnverified) return kIOReturnNotReady;
        if (!dev.smuOnline) return kIOReturnNotReady;
    }
#ifdef KERNEL
    IOLock *tl = gfx_off_timer_lock();
    if (tl == nullptr) return kIOReturnNoResources;
    IOWorkLoop *wl = IOWorkLoop::workLoop();
    if (wl == nullptr) return kIOReturnNoResources;
    IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(wl, &gfx_off_idle_timer_cb);
    if (timer == nullptr || wl->addEventSource(timer) != kIOReturnSuccess) {
        if (timer != nullptr) timer->release();
        wl->release();
        return kIOReturnNoResources;
    }
    timer->enable();

    bool armed = false;
    IOLockLock(tl);
    {
        SmuSeq seq;
        if (seq.held && smu.gfxoffDev == &dev && !smu.sleepPending &&
            !smu.wakeUnverified && dev.smuOnline && gGfxOffTimer == nullptr &&
            gGfxOffWorkLoop == nullptr && smu.gfxoff.arm_while_awake()) {
            smu.powerEpochManaged = true;
            gGfxOffTimerSmu = &smu;
            gGfxOffWorkLoop = wl;
            gGfxOffTimer = timer;
            armed = true;
        }
    }
    IOLockUnlock(tl);
    if (!armed) {
        timer->disable();
        timer->cancelTimeout();
        wl->removeEventSource(timer);
        timer->release();
        wl->release();
        return kIOReturnBusy;
    }
#else
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;
        if (!smu.gfxoff.arm_while_awake()) return kIOReturnBusy;
        smu.powerEpochManaged = true;
    }
#endif
    if (outAllowed) *outAllowed = true;
    return kIOReturnSuccess;
}

static void gfx_off_publish_faulted()
{
#ifdef KERNEL
    if (IOService *svc = garnet_driver_service_retained()) {
        svc->setProperty("Garnet,GfxOff", "faulted");
        svc->release();
    }
#endif
}

kern_return_t
gfx_off_power_event(DeviceContext &dev, SMUContext &smu, GfxOffPowerEvent event)
{
    kern_return_t result = kIOReturnSuccess;
    bool newlyFaulted = false;
#ifdef KERNEL
    bool syncTimer = false;
#endif
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;
        if ((smu.inited && smu.gfxoffDev != &dev) || (smu.displayWakeDev && smu.displayWakeDev != &dev))
            return kIOReturnNotReady;
        DisplayWakePhase next = DisplayWakePhase::Idle;
        switch (event) {
        case GfxOffPowerEvent::WillSleep:
            smu.displayWakeDev = &dev;
            next = DisplayWakePhase::Sleeping;
            break;
        case GfxOffPowerEvent::WillPowerOn:
            if (smu.displayWakePhase == DisplayWakePhase::Sleeping || smu.displayWakePhase == DisplayWakePhase::Waking)
                next = DisplayWakePhase::Waking;
            break;
        case GfxOffPowerEvent::HasPoweredOn:
            if (smu.displayWakePhase == DisplayWakePhase::Waking || smu.displayWakePhase == DisplayWakePhase::PoweredOn)
                next = DisplayWakePhase::PoweredOn;
            break;
        case GfxOffPowerEvent::Shutdown:
        case GfxOffPowerEvent::WillNotSleep:
            break;
        }
        __atomic_store(&smu.displayWakePhase, &next, __ATOMIC_RELEASE);
        if (event == GfxOffPowerEvent::WillNotSleep) {
            if (smu.sleepPending && !smu.wakeUnverified && smu.gfxoff.hw_disallowed) {
                smu.sleepPending = false;
                __atomic_store_n(&dev.gfxoffPowerQuarantined, false, __ATOMIC_RELEASE);
            }
            return (smu.sleepPending || smu.wakeUnverified) ? kIOReturnNotReady : kIOReturnSuccess;
        }
        if (event != GfxOffPowerEvent::WillSleep && event != GfxOffPowerEvent::Shutdown) {
            compute_power_on_resume();
            if (!smu.sleepPending && !smu.powerEpochManaged) return kIOReturnSuccess;
            smu.wakeUnverified = true;
            if (smu.powerEpochManaged) {
                __atomic_store_n(&dev.gfxoffPowerQuarantined, true, __ATOMIC_RELEASE);
                (void)smu.gfxoff.disable_hw();
#ifdef KERNEL
                syncTimer = true;
#endif
            }
            result = kIOReturnNotReady;
        } else if (smu.wakeUnverified || smu.sleepPending) {
            return kIOReturnNotReady;
        } else {
            compute_power_stop(false);
            smu.sleepPending = true;
            if (!smu.powerEpochManaged) return kIOReturnSuccess;
            __atomic_store_n(&dev.gfxoffPowerQuarantined, true, __ATOMIC_RELEASE);
            const auto act = smu.gfxoff.disable_hw();
#ifdef KERNEL
            syncTimer = true;
#endif
            if (act != rdna4gfxoff::Action::None) {
                const bool wasFaulted = smu.gfxoff.faulted;
                result = smu_set_gfx_off(dev, false);
                smu.gfxoff.finish_disable(result == kIOReturnSuccess);
                newlyFaulted = !wasFaulted && smu.gfxoff.faulted;
            }
        }
    }
    if (newlyFaulted) gfx_off_publish_faulted();
#ifdef KERNEL
    if (syncTimer) gfx_off_sync_timer(smu);
#endif
    return result;
}

kern_return_t
gfx_off_teardown(const DeviceContext &dev, SMUContext &smu)
{
    kern_return_t result = kIOReturnSuccess;
    {
        SmuSeq seq;
        if (!seq.held) return smu.inited ? kIOReturnNoResources : kIOReturnSuccess;
        DisplayWakePhase idle = DisplayWakePhase::Idle;
        __atomic_store(&smu.displayWakePhase, &idle, __ATOMIC_RELEASE);
        smu.displayWakeDev = nullptr;
        if (dev.graphicsPowerQuarantined()) {
            result = kIOReturnNotReady;
        } else if (smu.gfxoff.disable_hw() == rdna4gfxoff::Action::SendDisallow) {
            result = smu_set_gfx_off(dev, false);
            smu.gfxoff.finish_disable(result == kIOReturnSuccess);
        }
        if (result == kIOReturnSuccess && smu.gfxoff.disallow_count != 0u) result = kIOReturnBusy;
#ifdef KERNEL
        if (gGfxOffTimerSmu == &smu) gGfxOffTimerSmu = nullptr;
#endif
        smu.gfxoffDev = nullptr;
        if (result == kIOReturnSuccess) gfx_off_register_context(nullptr);
    }
#ifdef KERNEL
    IOTimerEventSource *timer = nullptr;
    IOWorkLoop         *wl    = nullptr;
    IOLock *tl = __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
    if (tl != nullptr) IOLockLock(tl);
    timer = gGfxOffTimer;    gGfxOffTimer    = nullptr;
    wl    = gGfxOffWorkLoop; gGfxOffWorkLoop = nullptr;
    if (tl != nullptr) IOLockUnlock(tl);

    if (timer != nullptr) {
        timer->disable();
        timer->cancelTimeout();
        if (wl != nullptr) wl->removeEventSource(timer);
        timer->release();
    }
    if (wl != nullptr) wl->release();
#endif
    return result;
}

kern_return_t
gfx_off_ctrl(const DeviceContext &dev, SMUContext &smu, bool allow)
{
    kern_return_t result = kIOReturnSuccess;
    bool newlyFaulted = false;
#ifdef KERNEL
    bool syncTimer = false;
#endif
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;
        if (!allow && (smu.gfxoffDev != &dev || dev.graphicsPowerQuarantined()))
            return kIOReturnNotReady;
#ifdef KERNEL
        const bool pending = smu.gfxoff.pending_allow;
#endif
        const rdna4gfxoff::Action act = smu.gfxoff.request(allow, dev.smuOnline);
        switch (act) {
        case rdna4gfxoff::Action::None:
#ifdef KERNEL
            if (pending && !smu.gfxoff.pending_allow) syncTimer = true;
#endif
            result = kIOReturnSuccess;
            break;
        case rdna4gfxoff::Action::Underflow:
            SMU_LOG("gfx_off_ctrl: underflow on allow() (count=0, total_underflows=%u)",
                    smu.gfxoff.underflow_count);
            return kIOReturnUnderrun;
        case rdna4gfxoff::Action::Faulted:
            SMU_LOG("gfx_off_ctrl: refusing GC access in faulted/offline GFXOFF state (smuOnline=%u)",
                    dev.smuOnline ? 1u : 0u);
            return kIOReturnNotReady;
        case rdna4gfxoff::Action::ScheduleAllow: {
#ifdef KERNEL
            uint64_t interval = 0;
            nanoseconds_to_absolutetime(
                static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ULL,
                &interval);
            clock_absolutetime_interval_to_deadline(interval, &smu.gfxoff.allow_deadline);
            syncTimer = true;
#endif
            result = kIOReturnSuccess;
            break;
        }
        case rdna4gfxoff::Action::SendDisallow: {
            const bool wasFaulted = smu.gfxoff.faulted;
            result = smu_set_gfx_off(dev, false);
            smu.gfxoff.commit(act, result == kIOReturnSuccess);
            newlyFaulted = !wasFaulted && smu.gfxoff.faulted;
            if (result != kIOReturnSuccess) {
                SMU_LOG("gfx_off_ctrl: DisallowGfxOff FAILED (kr=0x%x) — latching fail-safe",
                        (unsigned)result);
            }
            break;
        }
        case rdna4gfxoff::Action::SendAllow: {
            result = smu_set_gfx_off(dev, true);
            smu.gfxoff.commit(act, result == kIOReturnSuccess);
            if (result != kIOReturnSuccess) {
                SMU_LOG("gfx_off_ctrl: AllowGfxOff unconfirmed (kr=0x%x); Disallow required before GC access",
                        (unsigned)result);
            }
            break;
        }
        default:
            return kIOReturnInternalError;
        }
    }
    if (newlyFaulted) gfx_off_publish_faulted();
#ifdef KERNEL
    if (syncTimer) gfx_off_sync_timer(smu);
#endif
    return result;
}

//=====================================================================
//  Activity-driven SMU GFXCLK idle governor (`garnet-idle-dpm`)
//
//  Lock ordering (strictly acyclic):
//    gIdleDpmCtlLock -> gIdleDpmWorkLoop gate -> SmuSeq
//  Never acquire gIdleDpmCtlLock inside the timer callback, and never hold
//  SmuSeq across IOTimerEventSource::setTimeoutMS().
//=====================================================================
static constexpr uint32_t kIdleDpmPollMs = 250u;

static IOLock             *gIdleDpmCtlLock   { nullptr };
#ifdef KERNEL
static IOWorkLoop         *gIdleDpmWorkLoop  { nullptr };
static IOTimerEventSource *gIdleDpmTimer     { nullptr };
#endif
static DeviceContext      *gIdleDpmDev       { nullptr };
static SMUContext         *gIdleDpmSmu       { nullptr };
static IdleDpmBusyFn       gIdleDpmBusyFn    { nullptr };
static void               *gIdleDpmBusyCtx   { nullptr };
static volatile uint32_t   gIdleDpmInLow         { 0u };
static volatile uint32_t   gIdleDpmWantBoost     { 0u };
static volatile uint32_t   gIdleDpmLightSubmits  { 0u };
static volatile uint32_t   gIdleDpmLowProbeArmed { 0u };
static volatile uint32_t   gIdleDpmTimerArmed    { 0u };
static volatile uint32_t   gIdleDpmInCb          { 0u };
static volatile uint32_t   gIdleDpmStopping      { 1u };
static volatile uint64_t   gIdleDpmLastActNs     { 0ull };

static inline uint64_t smu_now_ns()
{
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

static void smu_idle_dpm_arm_timer_ms(uint32_t ms)
{
#ifdef KERNEL
    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (l == nullptr) return;
    IOLockLock(l);
    if (gIdleDpmTimer != nullptr && __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        if (gIdleDpmTimer->setTimeoutMS(ms) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(l);
#else
    (void)ms;
#endif
}

// Non-blocking workloop kick for n1c_submit(): skips setTimeoutMS while the timer callback
// holds the workloop gate across SMU RPCs (Dekker-paired with the callback exit re-check).
static void smu_idle_dpm_kick_async_ms(uint32_t ms, bool overrideArmed)
{
    if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gIdleDpmInCb, __ATOMIC_SEQ_CST) != 0u) return;
    if (!overrideArmed && __atomic_load_n(&gIdleDpmTimerArmed, __ATOMIC_SEQ_CST) != 0u) return;
#ifdef KERNEL
    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (l == nullptr) return;
    if (!IOLockTryLock(l)) return;
    if (gIdleDpmTimer != nullptr &&
        __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&gIdleDpmInCb, __ATOMIC_SEQ_CST) == 0u &&
        (overrideArmed || __atomic_load_n(&gIdleDpmTimerArmed, __ATOMIC_SEQ_CST) == 0u)) {
        __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        if (gIdleDpmTimer->setTimeoutMS(ms) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(l);
#else
    (void)ms;
#endif
}

#ifdef KERNEL
static void smu_idle_dpm_timer_cb(OSObject *, IOTimerEventSource *sender)
{
    if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        return;
    }

    __atomic_store_n(&gIdleDpmInCb, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);

    const bool hwBusy = (gIdleDpmBusyFn != nullptr) && gIdleDpmBusyFn(gIdleDpmBusyCtx);
    uint32_t nextTimerMs = 0u;
    bool activeGate = false;
    {
        SmuSeq seq;
        if (seq.held && __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
            DeviceContext *dev = gIdleDpmDev;
            SMUContext    *smu = gIdleDpmSmu;
            if (dev != nullptr && smu != nullptr && dev->smuOnline &&
                !dev->graphicsPowerQuarantined() && !smu->wakeUnverified) {
                if (smu->sleepPending) {
                    nextTimerMs = kIdleDpmPollMs;
                } else {
                    activeGate = true;
                    rdna4pwr::IdleDpmGovernor &gov = smu->idleDpm;
                    const uint64_t lastAtom = __atomic_load_n(&gIdleDpmLastActNs, __ATOMIC_ACQUIRE);
                    if (lastAtom > gov.lastActiveNs) gov.lastActiveNs = lastAtom;

                    const bool wantBoost = (__atomic_exchange_n(&gIdleDpmWantBoost, 0u, __ATOMIC_ACQ_REL) != 0u);
                    const uint64_t nowNs = smu_now_ns();
                    rdna4pwr::IdleDpmAction act = rdna4pwr::IdleDpmAction::None;
                    bool resetLowWin = false;

                    if (wantBoost) {
                        act = gov.on_activity(nowNs);
                        resetLowWin = true;
                    } else if (gov.is_low()) {
                        const uint32_t cnt = __atomic_load_n(&gIdleDpmLightSubmits, __ATOMIC_ACQUIRE);
                        act = gov.on_low_probe(nowNs, hwBusy, cnt, &nextTimerMs, &resetLowWin);
                    } else {
                        const uint32_t sampled = __atomic_exchange_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_ACQ_REL);
                        act = gov.on_tick(nowNs, hwBusy, sampled);
                    }

                    if (act == rdna4pwr::IdleDpmAction::SetAuto) {
                        const kern_return_t r = smu_set_power_state(*dev, SMUPowerState::Auto);
                        gov.commit(act, r == kIOReturnSuccess);
                        if (r == kIOReturnSuccess) {
                            __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                            SMU_LOG("idle-dpm: GFXCLK Low -> Auto (boost #%u)", gov.boostCount);
                        }
                    } else if (act == rdna4pwr::IdleDpmAction::SetLow) {
                        const kern_return_t r = smu_set_power_state(*dev, SMUPowerState::Low);
                        gov.commit(act, r == kIOReturnSuccess);
                        if (r == kIOReturnSuccess) {
                            __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                            SMU_LOG("idle-dpm: GFXCLK Auto -> Low after idle quiet window (drop #%u)",
                                    gov.idleDropCount);
                        }
                    } else if (resetLowWin) {
                        __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                        __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                        // Catch a submit that arrived right as the 250 ms Low rate window closed.
                        if (nextTimerMs == 0u && gov.active() && gov.is_low() &&
                            __atomic_load_n(&gIdleDpmLightSubmits, __ATOMIC_ACQUIRE) > 0u &&
                            __atomic_exchange_n(&gIdleDpmLowProbeArmed, 1u, __ATOMIC_ACQ_REL) == 0u) {
                            nextTimerMs = rdna4pwr::kIdleDpmBusyProbeMs;
                        }
                    }

                    const bool isLow = gov.active() && gov.is_low();
                    __atomic_store_n(&gIdleDpmInLow, isLow ? 1u : 0u, __ATOMIC_RELEASE);
                    compute_power_tick(nowNs);
                    if ((gov.active() && !gov.is_low()) || compute_power_needs_poll()) {
                        if (nextTimerMs == 0u || nextTimerMs > kIdleDpmPollMs) {
                            nextTimerMs = kIdleDpmPollMs;
                        }
                    }
                }
            }
        }
    }

    if (nextTimerMs == 0u) {
        __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (activeGate && __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
        if (__atomic_load_n(&gIdleDpmWantBoost, __ATOMIC_SEQ_CST) != 0u ||
            compute_power_needs_immediate_tick()) {
            nextTimerMs = 1u;
            __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        } else if (nextTimerMs == 0u &&
                   __atomic_load_n(&gIdleDpmLowProbeArmed, __ATOMIC_SEQ_CST) != 0u &&
                   __atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) != 0u) {
            nextTimerMs = rdna4pwr::kIdleDpmBusyProbeMs;
            __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        } else if (nextTimerMs == 0u && compute_power_needs_poll()) {
            nextTimerMs = kIdleDpmPollMs;
            __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        }
    }

    if (nextTimerMs > 0u && sender != nullptr &&
        __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
        if (sender->setTimeoutMS(nextTimerMs) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
}
#endif

void
smu_idle_dpm_start(DeviceContext &dev, SMUContext &smu,
                   bool dpmEnabled, bool idleClamp,
                   IdleDpmBusyFn hwBusyFn, void *hwBusyCtx,
                   IdleDpmBusyFn kcqBusyFn, void *kcqBusyCtx)
{
    smu_idle_dpm_stop(/*unclampGfxclk=*/false);

    if (__atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE) == nullptr) {
        IOLock *l = IOLockAlloc();
        if (l != nullptr &&
            !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gIdleDpmCtlLock)) {
            IOLockFree(l);
        }
    }

    const uint64_t nowNs = smu_now_ns();
    {
        SmuSeq seq;
        if (!seq.held) return;
        smu.idleDpm.init(dpmEnabled, idleClamp, nowNs);
        gIdleDpmDev     = &dev;
        gIdleDpmSmu     = &smu;
        gIdleDpmBusyFn  = hwBusyFn;
        gIdleDpmBusyCtx = hwBusyCtx;
        __atomic_store_n(&gIdleDpmLastActNs, nowNs, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmWantBoost, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
    }

    compute_power_init(dev, smu, kcqBusyFn, kcqBusyCtx);
    const bool idleActive = smu.idleDpm.active();

#ifdef KERNEL
    IOWorkLoop *wl = IOWorkLoop::workLoop();
    if (wl == nullptr) {
        SMU_LOG("idle-dpm: IOWorkLoop alloc failed — staying in Auto");
        return;
    }
    IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(wl, &smu_idle_dpm_timer_cb);
    if (timer == nullptr || wl->addEventSource(timer) != kIOReturnSuccess) {
        if (timer != nullptr) timer->release();
        wl->release();
        SMU_LOG("idle-dpm: IOTimerEventSource setup failed — staying in Auto");
        return;
    }
    timer->enable();

    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (l != nullptr) IOLockLock(l);
    gIdleDpmWorkLoop = wl;
    gIdleDpmTimer    = timer;
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmStopping, 0u, __ATOMIC_RELEASE);
    if (idleActive) {
        __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        if (timer->setTimeoutMS(kIdleDpmPollMs) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
    if (l != nullptr) IOLockUnlock(l);
#else
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmStopping, 0u, __ATOMIC_RELEASE);
#endif

    if (!idleActive) {
        SMU_LOG("idle-dpm: inactive (enabled=%u idleClamp=%u)",
                dpmEnabled ? 1u : 0u, idleClamp ? 1u : 0u);
        return;
    }
    SMU_LOG("idle-dpm: started (1000 ms quiet -> Low; light <24 Hz stays Low, >=32 Hz / heavy / 50 ms busy -> Auto; garnet-idle-dpm=0 disables)");
}

void
smu_idle_dpm_stop(bool unclampGfxclk)
{
    __atomic_store_n(&gIdleDpmStopping, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmWantBoost, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);

#ifdef KERNEL
    IOTimerEventSource *timer = nullptr;
    IOWorkLoop         *wl    = nullptr;
    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (l != nullptr) IOLockLock(l);
    timer = gIdleDpmTimer;    gIdleDpmTimer    = nullptr;
    wl    = gIdleDpmWorkLoop; gIdleDpmWorkLoop = nullptr;
    if (l != nullptr) IOLockUnlock(l);

    if (timer != nullptr) {
        timer->cancelTimeout();
        timer->disable();
        if (wl != nullptr) wl->removeEventSource(timer);
        timer->release();
    }
    if (wl != nullptr) wl->release();
#endif
    __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_RELEASE);

    compute_power_stop(true);
    SmuSeq seq;
    if (seq.held) {
        if (unclampGfxclk && gIdleDpmDev != nullptr && gIdleDpmSmu != nullptr) {
            (void)smu_teardown_unclamp_gfxclk(*gIdleDpmDev, *gIdleDpmSmu);
        } else if (gIdleDpmSmu != nullptr) {
            gIdleDpmSmu->idleDpm.lowProbePending = false;
        }
        gIdleDpmDev     = nullptr;
        gIdleDpmSmu     = nullptr;
        gIdleDpmBusyFn  = nullptr;
        gIdleDpmBusyCtx = nullptr;
    }
}

bool smu_idle_dpm_is_low()
{
    return __atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) != 0u;
}

void smu_idle_dpm_arm_poll()
{
    smu_idle_dpm_arm_timer_ms(kIdleDpmPollMs);
}

void smu_idle_dpm_kick_async(bool immediate)
{
    smu_idle_dpm_kick_async_ms(immediate ? 0u : kIdleDpmPollMs, immediate);
}

void
smu_idle_dpm_note_activity(bool canBlock, bool heavy)
{
    if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) return;

    if (!heavy) {
        const uint32_t cnt = __atomic_add_fetch(&gIdleDpmLightSubmits, 1u, __ATOMIC_ACQ_REL);
        // Hot path while in Auto: zero lock, zero SMU traffic; 250 ms timer evaluates rate.
        if (__atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) == 0u) return;
        // While in Low: stay in Low for light desktop frames (< 8 submits / 250 ms) and arm
        // a single 50 ms hwBusy probe to catch any long-running single command buffer.
        if (cnt < rdna4pwr::kIdleDpmBoostSubmits) {
            if (__atomic_exchange_n(&gIdleDpmLowProbeArmed, 1u, __ATOMIC_SEQ_CST) == 0u) {
                smu_idle_dpm_kick_async_ms(rdna4pwr::kIdleDpmBusyProbeMs, /*overrideArmed=*/false);
            }
            return;
        }
    }

    const uint64_t nowNs = smu_now_ns();
    __atomic_store_n(&gIdleDpmLastActNs, nowNs, __ATOMIC_RELEASE);

    // Hot path: already in Auto (or bypassed) -> zero lock, zero SMU traffic.
    if (__atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) == 0u) return;

    if (!canBlock) {
        if (__atomic_exchange_n(&gIdleDpmWantBoost, 1u, __ATOMIC_SEQ_CST) == 0u) {
            smu_idle_dpm_kick_async_ms(0u, /*overrideArmed=*/true);
        }
        return;
    }

    bool needRearm = false;
    {
        SmuSeq seq;
        if (!seq.held) return;
        if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) return;
        DeviceContext *dev = gIdleDpmDev;
        SMUContext    *smu = gIdleDpmSmu;
        if (dev == nullptr || smu == nullptr || !dev->smuOnline ||
            dev->graphicsPowerQuarantined() || smu->sleepPending || smu->wakeUnverified) return;
        rdna4pwr::IdleDpmGovernor &gov = smu->idleDpm;
        const rdna4pwr::IdleDpmAction act = gov.on_activity(nowNs);
        if (act == rdna4pwr::IdleDpmAction::SetAuto) {
            const kern_return_t r = smu_set_power_state(*dev, SMUPowerState::Auto);
            gov.commit(act, r == kIOReturnSuccess);
            if (r == kIOReturnSuccess) {
                __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
                needRearm = true;
                SMU_LOG("idle-dpm: GFXCLK Low -> Auto on %s submit (boost #%u)",
                        heavy ? "heavy" : "burst", gov.boostCount);
            }
        } else if (!gov.active() || !gov.is_low()) {
            __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
            needRearm = gov.active();
        }
    }
    if (needRearm) smu_idle_dpm_arm_timer_ms(kIdleDpmPollMs);
}

void
smu_idle_dpm_manual_override(uint32_t state)
{
    SmuSeq seq;
    if (!seq.held) return;
    SMUContext *smu = gIdleDpmSmu;
    if (smu != nullptr) {
        smu->idleDpm.on_manual_override(state);
    }
    __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmWantBoost, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
    SMU_LOG("idle-dpm: locked out by manual power state %u override", state);
}


//=====================================================================
//  smu_read_metrics — TransferTableSmu2Dram(TABLE_SMU_METRICS) + copy
//=====================================================================
kern_return_t
smu_read_metrics(const DeviceContext &dev, SmuMetricsResult *out)
{
    if (out == nullptr) return kIOReturnBadArgument;
    *out = SmuMetricsResult{};

    kern_return_t r = smu_get_driver_if_version(dev, &out->if_version);
    if (r != kIOReturnSuccess) {
        SMU_LOG("read_metrics: GetDriverIfVersion failed %#x", r);
        return r;
    }
    out->layout_verified = smu_driver_if_verified(out->if_version, smu_version_from_device(dev));

    const uint64_t table_mc = smu_driver_table_mc(dev);
    if (table_mc == 0) {
        SMU_LOG("read_metrics: no driver table slot (VRAM geometry unset)");
        return kIOReturnNotReady;
    }

    r = smu_transfer_table_smu_to_dram(dev, kSMUTableMetrics);
    if (r != kIOReturnSuccess) {
        SMU_LOG("read_metrics: TransferTableSmu2Dram(%u) failed %#x",
                kSMUTableMetrics, r);
        return r;
    }

    // The SMU DMAs into VRAM; read it back through the GPU's own view so we
    // are not trusting a stale CPU mapping of the aperture.
    const uint64_t off = dev.vramBase + kSMUDriverTableVRAMOffset;
    auto *dst = reinterpret_cast<uint32_t *>(&out->metrics);
    for (uint32_t i = 0; i < sizeof(SmuMetrics) / 4; i++)
        dst[i] = RVRAM32_via_mm(dev, off + i * 4);

    out->values_plausible = smu_metrics_plausible(out->metrics);
    return kIOReturnSuccess;
}

void
smu_log_metrics(const SmuMetricsResult &res)
{
    const SmuMetrics &m = res.metrics;
    if (!res.layout_verified) {
        SMU_LOG("metrics: PMFW driver-IF version %#x is outside verified range (14.0.2: %#x..%#x, 14.0.3: %#x..%#x) "
                "— treat decode below as UNVERIFIED. Plausibility check: %s.",
                res.if_version,
                kSMUDriverIfVersion_14_0_2, kSMUDriverIfVersion_14_0_2_MaxVerified,
                kSMUDriverIfVersion_14_0_3, kSMUDriverIfVersion_14_0_3_MaxVerified,
                res.values_plausible ? "passed" : "FAILED");
    }
    SMU_LOG("metrics: gfx %u MHz, soc %u MHz, mem %u MHz, fclk %u MHz (counter %u)",
            smu_effective_gfxclk_mhz(m), m.CurrClock[SMUClk::SOCCLK],
            m.CurrClock[SMUClk::UCLK],   m.CurrClock[SMUClk::FCLK],
            m.MetricsCounter);
    SMU_LOG("metrics: temps edge %u C, hotspot %u C, mem %u C | fan %u rpm (%u%% pwm)",
            m.AvgTemperature[SMUTemp::EDGE], m.AvgTemperature[SMUTemp::HOTSPOT],
            m.AvgTemperature[SMUTemp::MEM], m.AvgFanRpm, m.AvgFanPwm);
    SMU_LOG("metrics: socket %u W, board %u W, gfx busy %u%%, mem busy %u%%, PCIe gen %u x%u",
            m.AverageSocketPower, m.AverageTotalBoardPower,
            m.AverageGfxActivity, m.AverageUclkActivity,
            m.PcieRate, m.PcieWidth);

    // Raw dump so the layout can be re-derived by eye against a known state.
    const uint32_t *w = reinterpret_cast<const uint32_t *>(&m);
    for (uint32_t i = 0; i < 32; i += 8) {
        SMU_LOG("metrics raw[%02u..%02u]: %08x %08x %08x %08x %08x %08x %08x %08x",
                i, i + 7, w[i], w[i+1], w[i+2], w[i+3], w[i+4], w[i+5], w[i+6], w[i+7]);
    }
}

//=====================================================================
//  S3 sleep, aborted-S3 Mode 1 reset, and runtime D3hot/BACO/BAMACO
//=====================================================================
kern_return_t
smu_send_debug_msg(const DeviceContext &dev, uint32_t msgId,
                   uint32_t param, bool waitResp)
{
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    if (!dev.ip.isResolved(IPBlock::MP1, /*baseIdx=*/1)) {
        SMU_LOG("debug_msg: MP1 BASE_IDX 1 unresolved");
        return kIOReturnNotReady;
    }
    const uint32_t regMsg   = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1, MP1Regs::C2PMSG_75);
    const uint32_t regParam = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1, MP1Regs::C2PMSG_53);
    const uint32_t regResp  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1, MP1Regs::C2PMSG_54);
    uint32_t highDword = regMsg;
    if (regParam > highDword) highDword = regParam;
    if (regResp  > highDword) highDword = regResp;
    if (dev.rmmio == nullptr || static_cast<uint64_t>(highDword) * 4ull + 4ull > dev.rmmioSize) {
        SMU_LOG("debug_msg: mailbox out of BAR5 range (max dword 0x%x)", highDword);
        return kIOReturnNotReady;
    }

    WREG32(dev, regResp, 0u);
    WREG32(dev, regParam, param);
    WREG32(dev, regMsg, msgId);
    if (!waitResp) {
        SMU_LOG("debug_msg: sent id=0x%x param=0x%x (no-wait)", msgId, param);
        return kIOReturnSuccess;
    }

    uint32_t resp = 0u;
    for (uint32_t ms = 0; ms < 2000u; ++ms) {
        resp = RREG32(dev, regResp);
        if (resp != 0u) break;
        IOSleep(1);
    }
    if (resp == 0u) {
        SMU_LOG("debug_msg: id=0x%x timeout", msgId);
        return kIOReturnTimeout;
    }
    if (resp != SMUResp::OK) {
        SMU_LOG("debug_msg: id=0x%x resp=0x%x (%s)", msgId, resp, smu_resp_name(resp));
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

kern_return_t
smu_mode1_reset(const DeviceContext &dev)
{
    SMU_LOG("mode1_reset: issuing DEBUGSMC_MSG_Mode1Reset (0x%x)", DebugSMC::Mode1Reset);
    kern_return_t r = smu_send_debug_msg(dev, DebugSMC::Mode1Reset, 0u, /*waitResp=*/false);
    if (r != kIOReturnSuccess) return r;
    // ASIC tears down internal fabrics during Mode 1 reset; avoid MMIO for 1000 ms.
    IOSleep(1000);
    return kIOReturnSuccess;
}

kern_return_t
smu_prepare_mp1_for_unload(const DeviceContext &dev)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    return smu_send_msg(dev, PPSMC::PrepareMp1ForUnload);
}

kern_return_t
smu_read_platform_caps(const DeviceContext &dev, uint32_t *outCaps)
{
    if (!outCaps) return kIOReturnBadArgument;
    *outCaps = 0u;
    if (!dev.smuOnline) return kIOReturnNotReady;

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    const uint64_t tableMc = smu_driver_table_mc(dev);
    if (tableMc == 0ull) return kIOReturnNotReady;

    kern_return_t r = smu_transfer_table_smu_to_dram(dev, kSMUTableComboPPTable);
    if (r != kIOReturnSuccess) {
        SMU_LOG("read_platform_caps: TransferTableSmu2Dram(%u) failed 0x%x",
                kSMUTableComboPPTable, (unsigned)r);
        return r;
    }

    uint8_t hdr[garnets3::kPptableMinHeaderBytes] = {};
    const uint64_t off = dev.vramBase + kSMUDriverTableVRAMOffset;
    for (uint32_t i = 0; i < garnets3::kPptableMinHeaderBytes / 4u; ++i) {
        const uint32_t w = RVRAM32_via_mm(dev, off + static_cast<uint64_t>(i) * 4ull);
        hdr[i * 4u + 0u] = static_cast<uint8_t>(w & 0xFFu);
        hdr[i * 4u + 1u] = static_cast<uint8_t>((w >> 8) & 0xFFu);
        hdr[i * 4u + 2u] = static_cast<uint8_t>((w >> 16) & 0xFFu);
        hdr[i * 4u + 3u] = static_cast<uint8_t>((w >> 24) & 0xFFu);
    }

    if (!garnets3::parse_pptable_platform_caps(hdr, sizeof(hdr), outCaps)) {
        return kIOReturnError;
    }
    SMU_LOG("read_platform_caps: platform_caps=0x%x (BACO=%u MACO=%u)",
            *outCaps,
            (*outCaps & garnets3::kPlatformCapBaco) ? 1u : 0u,
            (*outCaps & garnets3::kPlatformCapMaco) ? 1u : 0u);
    return kIOReturnSuccess;
}

kern_return_t
smu_baco_enter(const DeviceContext &dev, bool bamaco, bool useArmD3)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    const uint32_t seq = bamaco ? D3HotSeq::Bamaco : D3HotSeq::Baco;
    const uint32_t msg = useArmD3 ? PPSMC::ArmD3 : PPSMC::EnterBaco;
    return smu_send_msg_with_param(dev, msg, seq, nullptr);
}

kern_return_t
smu_baco_exit(const DeviceContext &dev, bool useArmD3)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    if (useArmD3) {
        IOSleep(10);
        return smu_send_msg_with_param(dev, PPSMC::ArmD3, D3HotSeq::Ulps, nullptr);
    }
    return smu_send_msg(dev, PPSMC::ExitBaco);
}

kern_return_t
smu_baco_audio_d3_pme(const DeviceContext &dev)
{
    if (!dev.smuOnline) return kIOReturnNotReady;
    return smu_send_msg(dev, PPSMC::BacoAudioD3PME);
}

void
gfx_off_reset_for_s3_resume(DeviceContext &dev, SMUContext &smu)
{
    SmuSeq seq;
    if (!seq.held) return;
    smu.sleepPending   = false;
    smu.wakeUnverified = false;
    DisplayWakePhase idle = DisplayWakePhase::Idle;
    __atomic_store(&smu.displayWakePhase, &idle, __ATOMIC_RELEASE);
    __atomic_store_n(&dev.gfxoffPowerQuarantined, false, __ATOMIC_RELEASE);
    smu.gfxoff = rdna4gfxoff::GuardState{};
}

} // namespace amdgpu
