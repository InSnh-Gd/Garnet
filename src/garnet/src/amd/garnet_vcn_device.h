#pragma once

#include "amdgpu_vram.h"
#include "rdna4_vmid_pool.h"
#include "vcn_v5_0_0.h"
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>

class IOTimerEventSource;
class IOWorkLoop;

namespace amdgpu {

struct BringupContext;

namespace vcn5 {

constexpr uint32_t kProbeDpg = 1u << 8;

struct Device {
    struct Instance {
        VRAMAllocation backing {};
        VramLayout memory {};
        IdleGate idle;
        uint32_t base = 0;
        uint32_t writePointer = 0;
        uint32_t sramBytes = 0;
        uint32_t firmwareWindowBytes = 0;
        uint32_t probeVmid = 0;
        uint64_t emitted = 0;
        uint64_t retired = 0;
        bool routed = false;
        bool powerUnconfirmed = false;
        bool ringEnabled = false;
        bool dpgEnabled = false;
        bool staticPowered = false;
    } instances[2];

    IOWorkLoop *workLoop = nullptr;
    IOTimerEventSource *timer = nullptr;
    IOLock *lock = nullptr;
    rdna4vmid::Pool vmids;
    uint32_t probeStatus = 0;
    uint32_t pendingIndex = 0;
    uint64_t userEmitted = 0;
    uint64_t userRetired = 0;
    uint64_t *pendingFault = nullptr;
    uint32_t pendingVmid = 0;
    uint64_t jobDeadline = 0;
    uint64_t pendingAppKey = 0;
    bool suspended = false;
};

struct VcnVmRegs;
struct BatchUsage;
struct UserIb { uint64_t va; uint32_t dwords; };
uint32_t submit_mask(const BringupContext &ctx);
kern_return_t submit_user(BringupContext &ctx, uintptr_t owner, uint64_t appKey, uint64_t root,
                          const UserIb &ib, BatchUsage usage, uint32_t &instanceMask, uint64_t &sequence, uint64_t &fault);
kern_return_t wait_user(BringupContext &ctx, uint64_t seq, const uint64_t &fault, uint64_t timeoutNs, uint64_t out[3]);
kern_return_t release_user_vmid(BringupContext &ctx, uintptr_t owner);
kern_return_t mmhub_vmid_regs(const BringupContext &ctx, uint32_t vmid, VcnVmRegs &regs);
kern_return_t boot_probe(BringupContext &ctx, bool dpg);
kern_return_t quiesce(BringupContext &ctx);
void resume(BringupContext &ctx);
kern_return_t teardown(BringupContext &ctx);

} // namespace vcn5
} // namespace amdgpu
