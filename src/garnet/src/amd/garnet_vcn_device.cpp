#include "garnet_vcn_device.h"
#include "amdgpu_init.h"
#include "amdgpu_log.h"
#include "garnet_native_boot_pure.h"
#include "garnet_vcn_ring.h"
#include "nbif_v6_3_1.h"
#include "native_s1c.h"
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>

namespace amdgpu::vcn5 {
namespace {

enum Register : uint32_t {
    DldoConfig = 0, DldoStatus = 1,
    PowerStatus = 0x0002, DpgPause = 0x0014,
    DoorbellControl = 0x0072, RingEnable = 0x0085, RingRead = 0x00ac, RingWrite = 0x00ad,
    MasterInterrupt = 0x0121, RingBaseLo = 0x012a, RingBaseHi = 0x012b, RingSize = 0x012c,
    RingArb = 0x0146, Status = 0x0183, SoftReset = 0x0187, VcpuControl = 0x01d6,
    LmiControl2 = 0x032e, LmiControl = 0x0330, LmiStatus = 0x0331,
};
constexpr uint32_t kTilesOff = 1, kDpgMode = 4, kPowerGate = 1u << 8;
constexpr uint32_t kPauseRequest = 1u << 2, kPauseAck = 1u << 3;
constexpr uint32_t kRing1Enable = 1u << 2, kDoorbellEnable = 1u << 30;
constexpr uint32_t kVcpuReady = 2, kVcpuBusy = 4, kVcpuDisable = 8, kVcpuInterrupt = 2;
constexpr uint32_t kVcpuClockEnable = 1u << 9, kVcpuReset = 1u << 28;
constexpr uint32_t kLmiStallUmc = 1u << 8, kLmiReset = 0x2004;
constexpr uint32_t kLmiCoherency = 0x203100, kLmiClean = 0xf, kUmcClean = 0x240;
constexpr uint32_t kWaitMs = 100, kIdleMs = 1000;
constexpr uint64_t kJobTimeoutNs = RDNA4N_WAIT_CAP_NS;
IOLock *gVideoLock;
constexpr uint64_t kProbeIbVa = 0x200000;
constexpr uint64_t kProbeScratchVa = kProbeIbVa + 4096;
constexpr uint32_t kFirmwareTypes[] = {PSPGfxFwType::VCN, PSPGfxFwType::VCN1};
constexpr uint32_t kSramTypes[] = {PSPGfxFwType::VCN0_RAM, PSPGfxFwType::VCN1_RAM};

uint32_t read(const DeviceContext &dev, const Device::Instance &instance, Register reg) {
    return RREG32(dev, instance.base + reg);
}

void write(const DeviceContext &dev, const Device::Instance &instance, uint32_t reg, uint32_t value) {
    WREG32(dev, instance.base + reg, value);
}

bool update(const DeviceContext &dev, const Device::Instance &instance, Register reg,
            uint32_t mask, uint32_t value) {
    const uint32_t before = read(dev, instance, reg);
    if (before == UINT32_MAX) return false;
    write(dev, instance, reg, (before & ~mask) | value);
    return true;
}

bool wait(const DeviceContext &dev, const Device::Instance &instance, Register reg,
          uint32_t mask, uint32_t value) {
    for (uint32_t elapsed = 0; elapsed <= kWaitMs; ++elapsed) {
        const uint32_t sample = read(dev, instance, reg);
        if (sample == UINT32_MAX) return false;
        if ((sample & mask) == value) return true;
        if (elapsed != kWaitMs) IOSleep(1);
    }
    return false;
}

uint64_t vram_offset(const BringupContext &ctx, uint64_t mc) {
    return mc - ctx.gmc.vram_start;
}

void write_queue_mode(const BringupContext &ctx, const Device::Instance &instance, uint8_t mode) {
    const uint64_t offset = vram_offset(ctx, instance.memory.shared) + offsetof(FwShared, queueMode);
    ctx.dev->bar0[offset] = mode;
    storeFence();
    amdgpu_hdp_flush(*ctx.dev);
}

bool static_pg(const DeviceContext &dev, const Device::Instance &instance, bool on) {
    if (!on && !update(dev, instance, PowerStatus, kTilesOff, kTilesOff)) return false;
    for (uint32_t step = 0; step < kStaticPgSteps; ++step) {
        const auto tile = static_pg_step(on, step);
        write(dev, instance, DldoConfig, tile.config);
        if (!wait(dev, instance, DldoStatus, tile.mask, tile.status)) return false;
    }
    return !on || update(dev, instance, PowerStatus, 0x103, 2 | kPowerGate);
}

kern_return_t stop_instance(BringupContext &ctx, uint32_t index, bool recovering = false) {
    auto &instance = ctx.vcn.instances[index];
    constexpr uint32_t ringMask = kRingBytes / sizeof(uint32_t) - 1;
    instance.idle.cancel();
    if (!instance.powerUnconfirmed) return kIOReturnSuccess;
    if (!recovering && instance.ringEnabled && instance.retired != instance.emitted) return kIOReturnTimeout;
    auto &dev = *ctx.dev;
    if (instance.ringEnabled) write_queue_mode(ctx, instance, kQueueHoldOff);
    if (instance.dpgEnabled) {
        if (!update(dev, instance, DpgPause, kPauseRequest | kPauseAck, 0) ||
            !wait(dev, instance, PowerStatus, kTilesOff, kTilesOff)) return kIOReturnTimeout;
        // A hung ring never drains; Linux stop_dpg_mode ignores this wait too.
        if (!recovering && instance.ringEnabled && !wait(dev, instance, RingRead, ringMask, instance.writePointer))
            return kIOReturnTimeout;
        if (!update(dev, instance, PowerStatus, kDpgMode, 0) ||
            read(dev, instance, Status) == UINT32_MAX) return kIOReturnIOError;
        instance.dpgEnabled = false;
    }
    if (instance.staticPowered) {
        if (!recovering && instance.ringEnabled && (!wait(dev, instance, RingRead, ringMask, instance.writePointer) ||
            !wait(dev, instance, Status, 7, kVcpuReady))) return kIOReturnTimeout;
        if (!wait(dev, instance, LmiStatus, kLmiClean, kLmiClean) ||
            !update(dev, instance, LmiControl2, kLmiStallUmc, kLmiStallUmc) ||
            !wait(dev, instance, LmiStatus, kUmcClean, kUmcClean)) return kIOReturnTimeout;
        if (!update(dev, instance, RingEnable, kRing1Enable, 0) ||
            !update(dev, instance, RingArb, kVcpuDisable, kVcpuDisable) ||
            !update(dev, instance, VcpuControl, kVcpuReset | kVcpuClockEnable, kVcpuReset) ||
            !update(dev, instance, SoftReset, kLmiReset, kLmiReset)) return kIOReturnIOError;
        write(dev, instance, Status, 0);
        if (!static_pg(dev, instance, false)) return kIOReturnTimeout;
        instance.staticPowered = false;
    }
    const auto result = smu_send_msg_with_param(dev, PPSMC::PowerDownVcn, index << 16, nullptr);
    if (result != kIOReturnSuccess) return result;
    instance.powerUnconfirmed = false;
    instance.ringEnabled = false;
    return kIOReturnSuccess;
}

void poll_user(BringupContext &ctx, uint64_t now);

void arm_next_timer(Device &video) {
    if (video.suspended || !video.timer) return;
    if (video.jobDeadline) {
        (void)video.timer->setTimeoutMS(2);
        return;
    }
    uint64_t deadline = 0;
    for (const auto &instance : video.instances) {
        const uint64_t due = instance.idle.deadline();
        if (due && (!deadline || due < deadline)) deadline = due;
    }
    if (deadline) (void)video.timer->wakeAtTime(deadline);
}

void idle_timer(OSObject *, IOTimerEventSource *sender) {
    auto &ctx = *static_cast<BringupContext *>(sender->getRefcon());
    IOLockLock(ctx.vcn.lock);
    if (ctx.vcn.suspended) {
        IOLockUnlock(ctx.vcn.lock);
        return;
    }
    uint64_t now = 0;
    clock_get_uptime(&now);
    poll_user(ctx, now);
    for (uint32_t index = 0; index < 2; ++index) {
        const auto &instance = ctx.vcn.instances[index];
        if (!instance.idle.ready(now, instance.retired, instance.emitted)) continue;
        const auto result = stop_instance(ctx, index);
        AMDGPU_LOG("vcn", "instance %u idle power-down: %#x", index, result);
        if (result != kIOReturnSuccess) __atomic_store_n(&ctx.vcn.probeStatus, 0, __ATOMIC_RELEASE);
    }
    arm_next_timer(ctx.vcn);
    IOLockUnlock(ctx.vcn.lock);
}

kern_return_t prepare_instance(BringupContext &ctx, uint32_t index, bool dpg) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    instance.base = dev.vcnDiscovery.instances[index].ip.bases[1];
    const uint64_t doorbellBytes = uint64_t{nbif_vcn_doorbell(index)} * 4 + 4;
    if (!dev.rmmio || !instance.base || (uint64_t{instance.base} + LmiStatus + 1) * 4 > dev.rmmioSize ||
        !dev.bar2 || doorbellBytes > dev.bar2Size || !ctx.gfx.gb_addr_config_raw) return kIOReturnUnsupported;
    if (!ctx.gmc.vram_alloc.alloc(kVramBytes, kFwSharedBytes, &instance.backing)) return kIOReturnNoMemory;
    if (!make_vram_layout(instance.backing.gpu_va, instance.backing.size, instance.memory) ||
        !bar0_range_ok(dev, vram_offset(ctx, instance.backing.gpu_va), instance.backing.size)) return kIOReturnNoSpace;

    const auto header = make_fw_shared();
    bar0_memset_vram(dev, vram_offset(ctx, instance.backing.gpu_va), 0, kVramBytes);
    bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.shared), &header, sizeof(header));
    if (dpg) {
        uint32_t image[kDpgSramBytes / sizeof(uint32_t)] {};
        const size_t dwords = build_dpg_image(instance.base, instance.backing.gpu_va, instance.memory.shared,
                                              ctx.gfx.gb_addr_config_raw, image);
        if (!dwords) return kIOReturnUnsupported;
        instance.sramBytes = static_cast<uint32_t>(dwords * sizeof(uint32_t));
        bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.sram), image, sizeof(image));
    }
    amdgpu_hdp_flush(dev);
    return kIOReturnSuccess;
}

kern_return_t load_firmware(BringupContext &ctx, uint32_t index) {
    uint64_t address = 0;
    uint32_t bytes = 0;
    const uint32_t type = kFirmwareTypes[index];
    const auto staged = fw_loader_make(ctx.fw).get_payload(type, address, bytes);
    if (staged != kIOReturnSuccess) return staged;
    const auto loaded = psp_load_ip_fw(*ctx.dev, ctx.psp, address, bytes, type);
    if (loaded != kIOReturnSuccess) return loaded;
    const uint64_t tmr = ctx.psp.tmr_fw_addr_by_type[type];
    const uint64_t windowBytes = (uint64_t{bytes} + 8 + 4095) & ~4095ull;
    if (!tmr || tmr < ctx.gmc.vram_start || vram_offset(ctx, tmr) >= ctx.dev->vramSizeBytes ||
        windowBytes > UINT32_MAX || windowBytes > ctx.dev->vramSizeBytes - vram_offset(ctx, tmr))
        return kIOReturnIOError;
    ctx.vcn.instances[index].firmwareWindowBytes = static_cast<uint32_t>(windowBytes);
    return kIOReturnSuccess;
}

kern_return_t start_instance(BringupContext &ctx, uint32_t index, bool dpg) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    auto result = nbif_v6_3_1_vcn_doorbell_range(dev, index, true);
    if (result != kIOReturnSuccess) return result;
    instance.routed = true;
    instance.powerUnconfirmed = true;
    result = smu_send_msg_with_param(dev, PPSMC::PowerUpVcn, index << 16, nullptr);
    if (result != kIOReturnSuccess) return result;
    if (dpg) {
        if (!update(dev, instance, PowerStatus, kTilesOff | kDpgMode | kPowerGate,
                    kTilesOff | kDpgMode | kPowerGate)) return kIOReturnIOError;
        instance.dpgEnabled = true;
        result = psp_load_ip_fw(dev, ctx.psp, instance.memory.sram, instance.sramBytes, kSramTypes[index]);
        if (result != kIOReturnSuccess) return result;
    } else {
        instance.staticPowered = true;
        if (!static_pg(dev, instance, true)) return kIOReturnTimeout;
        if (!update(dev, instance, Status, kVcpuBusy, kVcpuBusy) ||
            !update(dev, instance, VcpuControl, kVcpuClockEnable, kVcpuClockEnable) ||
            !update(dev, instance, MasterInterrupt, kVcpuInterrupt, 0) ||
            !update(dev, instance, LmiControl2, kLmiStallUmc, 0) ||
            !update(dev, instance, SoftReset, kLmiReset, 0) ||
            !update(dev, instance, LmiControl, kLmiCoherency, kLmiCoherency)) return kIOReturnIOError;
        const auto windows = memory_windows(instance.backing.gpu_va, instance.memory.shared,
                                            ctx.gfx.gb_addr_config_raw, ctx.psp.tmr_fw_addr_by_type[kFirmwareTypes[index]],
                                            instance.firmwareWindowBytes);
        for (const auto &window : windows.writes) write(dev, instance, window.reg, window.value);
        if (!update(dev, instance, RingArb, kVcpuDisable, 0) ||
            !update(dev, instance, VcpuControl, kVcpuReset, 0)) return kIOReturnIOError;
        if (!wait(dev, instance, Status, kVcpuReady, kVcpuReady)) return kIOReturnTimeout;
        if (!update(dev, instance, MasterInterrupt, kVcpuInterrupt, kVcpuInterrupt) ||
            !update(dev, instance, Status, kVcpuBusy, 0)) return kIOReturnIOError;
    }

    const uint64_t ring = instance.memory.ring;
    write(dev, instance, RingBaseLo, static_cast<uint32_t>(ring));
    write(dev, instance, RingBaseHi, static_cast<uint32_t>(ring >> 32));
    write(dev, instance, RingSize, kRingBytes / 4);
    if (!update(dev, instance, RingEnable, kRing1Enable, 0)) return kIOReturnIOError;
    write_queue_mode(ctx, instance, kQueueReset | kQueueHoldOff);
    write(dev, instance, RingRead, 0);
    write(dev, instance, RingWrite, 0);
    if (read(dev, instance, RingRead) != 0 || read(dev, instance, RingWrite) != 0) return kIOReturnIOError;
    instance.writePointer = 0;
    instance.ringEnabled = true;
    if (!update(dev, instance, RingEnable, kRing1Enable, kRing1Enable)) return kIOReturnIOError;
    write_queue_mode(ctx, instance, 0);
    write(dev, instance, DoorbellControl, (nbif_vcn_doorbell(index) << 2) | kDoorbellEnable);
    return read(dev, instance, Status) != UINT32_MAX ? kIOReturnSuccess : kIOReturnIOError;
}

bool vmid_reached(void *context, uint32_t domain, uint64_t seq) {
    const auto &video = static_cast<const BringupContext *>(context)->vcn;
    return domain <= rdna4vmid::kDomainVcn1 && video.instances[domain].retired >= seq;
}

kern_return_t emit(BringupContext &ctx, uint32_t index, uint32_t vmid, const uint32_t (&packets)[kRingFetchDwords]) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    const auto ringDwords = kRingBytes / sizeof(uint32_t);
    uint32_t offset = 0;
    if (instance.retired != instance.emitted ||
        !reserve_fetch_block(read(dev, instance, RingRead), instance.writePointer, ringDwords, offset))
        return kIOReturnNotReady;
    bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.ring) + offset * sizeof(uint32_t),
                       packets, sizeof(packets));
    amdgpu_hdp_flush(dev);
    instance.writePointer = (instance.writePointer + kRingFetchDwords) & (ringDwords - 1);
    ++instance.emitted;
    if (vmid) ctx.vcn.vmids.noteSubmit(vmid, rdna4vmid::kDomainVcn0 + index, instance.emitted);
    WDOORBELL32(dev, uint64_t{nbif_vcn_doorbell(index)} * 4, instance.writePointer);
    return kIOReturnSuccess;
}

bool is_retired(BringupContext &ctx, Device::Instance &instance) {
    if (instance.retired == instance.emitted) return true;
    const auto fence = vram_offset(ctx, instance.memory.fence);
    instance.retired = retire_fence(instance.retired, instance.emitted, RBAR0_32(*ctx.dev, fence));
    return instance.retired == instance.emitted;
}

kern_return_t detach_vmid(BringupContext &ctx, uint32_t vmid);
kern_return_t probe_fence(BringupContext &ctx, uint32_t index);

void poll_user(BringupContext &ctx, uint64_t now) {
    auto &video = ctx.vcn;
    if (video.userEmitted == video.userRetired) return;
    auto &instance = video.instances[video.pendingIndex];
    if (!is_retired(ctx, instance)) {
        if (!video.jobDeadline || now < video.jobDeadline) return;
        video.jobDeadline = 0;
        __atomic_store_n(video.pendingFault, video.userEmitted, __ATOMIC_RELEASE);
        video.pendingFault = nullptr;
        n1c_video_strike(video.pendingAppKey);
        AMDGPU_LOG("vcn", "user timeout: idx %u rptr %#x wptr %#x host %#x fence %#x expect %#x retired %llu emitted %llu",
                   video.pendingIndex, read(*ctx.dev, instance, RingRead), read(*ctx.dev, instance, RingWrite),
                   instance.writePointer, RBAR0_32(*ctx.dev, vram_offset(ctx, instance.memory.fence)),
                   static_cast<uint32_t>(instance.emitted), instance.retired, instance.emitted);
        const auto status = __atomic_exchange_n(&video.probeStatus, 0, __ATOMIC_ACQ_REL);
        auto reset = stop_instance(ctx, video.pendingIndex, true);
        if (reset == kIOReturnSuccess) {
            instance.retired = instance.emitted;
            WBAR0_32(*ctx.dev, vram_offset(ctx, instance.memory.fence), static_cast<uint32_t>(instance.retired));
            amdgpu_hdp_flush(*ctx.dev);
            video.userRetired = video.userEmitted;
            reset = detach_vmid(ctx, video.pendingVmid);
            if (reset == kIOReturnSuccess && !video.suspended && (status & (1u << video.pendingIndex))) {
                reset = start_instance(ctx, video.pendingIndex, (status & kProbeDpg) != 0);
                if (reset == kIOReturnSuccess) reset = probe_fence(ctx, video.pendingIndex);
                if (reset == kIOReturnSuccess) __atomic_store_n(&video.probeStatus, status, __ATOMIC_RELEASE);
            }
        }
        AMDGPU_LOG("vcn", "instance %u timeout reset: %#x", video.pendingIndex, reset);
        n1c_irq_notify();
        if (instance.retired != instance.emitted) return;
    }
    video.userRetired = video.userEmitted;
    video.jobDeadline = 0;
    video.pendingFault = nullptr;
    if (!video.suspended && instance.ringEnabled) {
        uint64_t idleDeadline = 0;
        clock_interval_to_deadline(kIdleMs, kMillisecondScale, &idleDeadline);
        instance.idle.arm(idleDeadline);
    }
}

bool wait_fence(BringupContext &ctx, Device::Instance &instance, uint64_t deadlineNs) {
    const bool irqOn = n1c_irq_wait_enabled(&ctx);
    uint64_t start = 0;
    clock_get_uptime(&start);
    for (;;) {
        const uint64_t epoch = n1c_irq_epoch();
        if (is_retired(ctx, instance)) return true;
        uint64_t now = 0, elapsedNs = 0;
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now - start, &elapsedNs);
        if (elapsedNs >= deadlineNs) return false;
        n1c_irq_relax(irqOn, elapsedNs, deadlineNs - elapsedNs, epoch);
    }
}

kern_return_t submit_probe(BringupContext &ctx, uint32_t index, const uint32_t (&packets)[kRingFetchDwords]) {
    auto &instance = ctx.vcn.instances[index];
    const auto result = emit(ctx, index, instance.probeVmid, packets);
    if (result != kIOReturnSuccess) return result;
    return wait_fence(ctx, instance, uint64_t{kWaitMs} * 1000000) ? kIOReturnSuccess : kIOReturnTimeout;
}

kern_return_t probe_fence(BringupContext &ctx, uint32_t index) {
    const auto &instance = ctx.vcn.instances[index];
    uint32_t probe[kRingFetchDwords];
    if (!build_fence_probe(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1), probe))
        return kIOReturnBadArgument;
    return submit_probe(ctx, index, probe);
}

kern_return_t probe_vm(BringupContext &ctx, const Device::Instance &instance, uint64_t &root) {
    using namespace rdna4native;
    const auto &dev = *ctx.dev;
    const uint64_t tableOffset = vram_offset(ctx, instance.memory.probePageTable);
    const uint64_t ibOffset = vram_offset(ctx, instance.memory.probeIb);
    root = ctx.gmc.vram_base_offset + tableOffset;
    const uint64_t data = ctx.gmc.vram_base_offset + ibOffset;
    constexpr uint64_t pageBytes = 4096;
    constexpr uint64_t pages = 1 + kProbeScratchBytes / pageBytes;
    if (!root || !data || (root & ~kPdeAddrMask) || (data & ~kPtePaMask) ||
        root > kPdeAddrMask - 3 * pageBytes || data > kPtePaMask - (pages - 1) * pageBytes ||
        !bar0_range_ok(dev, tableOffset, kProbePageTableBytes) ||
        !bar0_range_ok(dev, ibOffset, pages * pageBytes)) return kIOReturnNoSpace;

    static_assert(idx_ptb(kProbeIbVa) + pages <= 512);
    const uint32_t indices[] = {idx_pdb2(kProbeIbVa), idx_pdb1(kProbeIbVa), idx_pdb0(kProbeIbVa)};
    for (uint32_t level = 0; level < 3; ++level) {
        const uint64_t entry = pde_encode(root + (level + 1) * pageBytes);
        bar0_memcpy_to_vram(dev, tableOffset + level * pageBytes + indices[level] * sizeof(entry), &entry, sizeof(entry));
    }
    for (uint32_t page = 0; page < pages; ++page) {
        // Decode firmware writes back into the message page like encode does into its context.
        const uint64_t flags = page ? kPteValid | kPteRead | kPteWrite : kPteFlagsRwx & ~kPteWrite;
        const uint64_t entry = pte_encode(data + page * pageBytes, flags);
        const uint64_t offset = tableOffset + 3 * pageBytes + (idx_ptb(kProbeIbVa) + page) * sizeof(entry);
        bar0_memcpy_to_vram(dev, offset, &entry, sizeof(entry));
    }
    return kIOReturnSuccess;
}

kern_return_t detach_vmid(BringupContext &ctx, uint32_t vmid) {
    auto &dev = *ctx.dev;
    VcnVmRegs regs {};
    const auto mapped = mmhub_vmid_regs(ctx, vmid, regs);
    if (mapped != kIOReturnSuccess) return mapped;
    const uint32_t control = RREG32(dev, regs.contextControl);
    if (control == UINT32_MAX) return kIOReturnIOError;
    const uint32_t disabled = control & ~rdna4native::kCntlEnableMask;
    WREG32(dev, regs.contextControl, disabled);
    if (RREG32(dev, regs.contextControl) != disabled) return kIOReturnIOError;
    WREG32(dev, regs.baseLo, 0);
    WREG32(dev, regs.baseHi, 0);
    if (RREG32(dev, regs.baseLo) || RREG32(dev, regs.baseHi)) return kIOReturnIOError;
    return gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, vmid, 0);
}

bool detach_victim(void *context, uint32_t vmid) {
    return detach_vmid(*static_cast<BringupContext *>(context), vmid) == kIOReturnSuccess;
}

kern_return_t detach_all_vmids(BringupContext &ctx) {
    auto &pool = ctx.vcn.vmids;
    for (uint32_t vmid = 8; vmid <= rdna4vmid::kLast; ++vmid) {
        if (!pool.ownerOf(vmid) && !pool.isQuarantined(vmid)) continue;
        if (!pool.idle(vmid)) return kIOReturnBusy;
        const auto detached = detach_vmid(ctx, vmid);
        if (detached != kIOReturnSuccess) return detached;
    }
    pool.unbindAll();
    return kIOReturnSuccess;
}

// detach_vmid clears ENABLE; a disabled context bypasses translation without faulting, so the host
// re-enables it before every submit instead of trusting the in-ring CNTL write.
uint32_t enable_vmid(const DeviceContext &dev, const VcnVmRegs &regs) {
    const uint32_t control = RREG32(dev, regs.contextControl);
    if (control == UINT32_MAX) return control;
    WREG32(dev, regs.contextControl, rdna4native::cntl_native(control));
    return RREG32(dev, regs.contextControl);
}

kern_return_t release_vmid(BringupContext &ctx, uintptr_t owner, uint32_t vmid) {
    if (!vmid) return kIOReturnSuccess;
    auto &pool = ctx.vcn.vmids;
    if (!pool.idle(vmid)) return kIOReturnBusy;
    const auto detached = detach_vmid(ctx, vmid);
    if (detached != kIOReturnSuccess) return detached;
    uint32_t released = 0;
    if (!pool.forget(owner, false, released)) return kIOReturnBusy;
    return kIOReturnSuccess;
}

kern_return_t release_probe_vmid(BringupContext &ctx, Device::Instance &instance) {
    const auto result = release_vmid(ctx, reinterpret_cast<uintptr_t>(&instance), instance.probeVmid);
    if (result == kIOReturnSuccess) instance.probeVmid = 0;
    return result;
}

kern_return_t run_session_probe(BringupContext &ctx, uint32_t index, bool encode) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    VcnVmRegs regs {};
    uint64_t root = 0;
    const auto prepared = probe_vm(ctx, instance, root);
    if (prepared != kIOReturnSuccess) return prepared;
    const auto owner = reinterpret_cast<uintptr_t>(&instance);
    rdna4vmid::Grant grant {};
    if (ctx.vcn.vmids.grab(owner, root, 1, grant) != rdna4vmid::Result::Ok) return kIOReturnNoResources;
    instance.probeVmid = grant.vmid;
    const auto mapped = mmhub_vmid_regs(ctx, grant.vmid, regs);
    if (mapped != kIOReturnSuccess) return mapped;
    const uint32_t initialControl = enable_vmid(dev, regs);
    if (initialControl == UINT32_MAX || !(initialControl & rdna4native::kCntlEnableMask)) return kIOReturnIOError;
    for (unsigned close = 0; close < 2; ++close) {
        uint32_t ib[kProbeIbDwords], message[kProbeMessageDwords];
        const size_t words = build_session_probe(encode, close != 0, kProbeScratchVa, ib, message);
        uint32_t prefix[40];
        const size_t prefixWords = build_vcn_vm_prefix(grant.vmid, root, initialControl, regs, prefix);
        if (!prefixWords) return kIOReturnUnsupported;
        uint32_t probe[kRingFetchDwords] {};
        for (size_t word = 0; word < prefixWords; ++word) probe[word] = prefix[word];
        RingPackets packets(probe + prefixWords, kRingFetchDwords - prefixWords);
        if (!validate_session_probe(encode, close != 0, kProbeScratchVa, kProbeScratchBytes, ib, words, message) ||
            !packets.indirectBuffer(grant.vmid, kProbeIbVa, static_cast<uint32_t>(words)) ||
            !packets.fence(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1)) ||
            !packets.end()) return kIOReturnBadArgument;

        if (!encode) {
            // Linux zeroes the whole 4 KiB message page; the encode probe left its session context here.
            bar0_memset_vram(dev, vram_offset(ctx, instance.memory.probeScratch), 0, 4096);
            bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.probeScratch), message, sizeof(message));
        }
        bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.probeIb), ib, sizeof(ib));
        const auto result = submit_probe(ctx, index, probe);
        if (result != kIOReturnSuccess) {
            gmc_log_vm_faults(dev, ctx.gmc);
            AMDGPU_LOG("vcn", "probe timeout: CNTL %#x base %#x:%#x rptr %#x wptr %#x status %#x",
                       RREG32(dev, regs.contextControl), RREG32(dev, regs.baseHi), RREG32(dev, regs.baseLo),
                       read(dev, instance, RingRead), instance.writePointer, read(dev, instance, Status));
            return result;
        }
    }
    return release_probe_vmid(ctx, instance);
}

} // namespace

uint32_t submit_mask(const BringupContext &ctx) {
    return user_submit_mask(__atomic_load_n(&ctx.vcn.probeStatus, __ATOMIC_ACQUIRE) & 3u, kValidatedUserEngines);
}

kern_return_t submit_user(BringupContext &ctx, uintptr_t owner, uint64_t appKey, uint64_t root,
                          const UserIb &ib, BatchUsage usage, uint32_t &instanceMask, uint64_t &sequence, uint64_t &fault) {
    auto &video = ctx.vcn;
    if (!submit_mask(ctx)) return kIOReturnNotReady;
    IOLockLock(video.lock);
    const auto result = [&]() -> kern_return_t {
        const uint32_t status = __atomic_load_n(&video.probeStatus, __ATOMIC_ACQUIRE);
        if (video.suspended || !(status & 3) || ctx.psp.ringUnconfirmed) return kIOReturnNotReady;
        uint64_t now = 0;
        clock_get_uptime(&now);
        poll_user(ctx, now);
        if (__atomic_load_n(&fault, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
        if (video.userEmitted != video.userRetired) return kIOReturnBusy;
        if (!submit_mask(ctx) || ctx.psp.ringUnconfirmed) return kIOReturnNotReady;
        if (video.userEmitted >= RDNA4N_SEQ_RING_VCN - 1) return kIOReturnNoResources;

        const uint32_t eligible = instanceMask ? status & instanceMask : status;
        uint32_t index = 0;
        for (; index < 2; ++index) {
            if (!(eligible & (1u << index))) continue;
            const auto &fuses = ctx.dev->vcnDiscovery.instances[index];
            if (!supports_batch(usage, fuses.directionDisableMask, fuses.codecDisableMask)) continue;
            break;
        }
        if (index == 2) return kIOReturnUnsupported;
        auto &instance = video.instances[index];
        rdna4vmid::Grant grant {};
        if (video.vmids.grab(owner, root, 1, grant) != rdna4vmid::Result::Ok) return kIOReturnBusy;
        VcnVmRegs regs {};
        auto rc = mmhub_vmid_regs(ctx, grant.vmid, regs);
        if (rc != kIOReturnSuccess) return rc;
        if (!instance.ringEnabled) {
            rc = start_instance(ctx, index, (status & kProbeDpg) != 0);
            if (rc != kIOReturnSuccess) {
                __atomic_store_n(&video.probeStatus, 0, __ATOMIC_RELEASE);
                return rc;
            }
        }
        uint32_t block[kRingFetchDwords] {};
        uint32_t prefix[40];
        const size_t prefixWords = build_vcn_vm_prefix(grant.vmid, root, enable_vmid(*ctx.dev, regs), regs, prefix);
        if (!prefixWords) return kIOReturnIOError;
        for (size_t word = 0; word < prefixWords; ++word) block[word] = prefix[word];
        RingPackets packets(block + prefixWords, kRingFetchDwords - prefixWords);
        if (!packets.indirectBuffer(grant.vmid, ib.va, ib.dwords) ||
            !packets.fence(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1)) ||
            !packets.end()) return kIOReturnBadArgument;
        rc = video.timer->setTimeoutMS(2);
        if (rc != kIOReturnSuccess) return rc;
        rc = emit(ctx, index, grant.vmid, block);
        if (rc != kIOReturnSuccess) return rc;

        if (usage.engines & ((1u << 2) | (1u << 3))) instanceMask = 1u << index;
        instance.idle.cancel();
        video.pendingIndex = index;
        video.pendingAppKey = appKey;
        video.pendingFault = &fault;
        video.pendingVmid = grant.vmid;
        clock_interval_to_deadline(static_cast<uint32_t>(kJobTimeoutNs / 1000000), kMillisecondScale, &video.jobDeadline);
        sequence = ++video.userEmitted;
        return kIOReturnSuccess;
    }();
    IOLockUnlock(video.lock);
    return result;
}

kern_return_t wait_user(BringupContext &ctx, uint64_t seq, const uint64_t &fault, uint64_t timeoutNs, uint64_t out[3]) {
    auto &video = ctx.vcn;
    if (!video.lock) return kIOReturnNotReady;
    const bool irqOn = n1c_irq_wait_enabled(&ctx);
    uint64_t start = 0;
    clock_get_uptime(&start);
    for (;;) {
        const uint64_t epoch = n1c_irq_epoch();
        uint64_t now = 0, elapsedNs = 0;
        clock_get_uptime(&now);
        IOLockLock(video.lock);
        if (!video.suspended) {
            const uint64_t previous = video.userRetired;
            poll_user(ctx, now);
            if (video.userRetired != previous) arm_next_timer(video);
        }
        const uint64_t retired = video.userRetired;
        const uint64_t emitted = video.userEmitted;
        const uint64_t failed = __atomic_load_n(&fault, __ATOMIC_ACQUIRE);
        IOLockUnlock(video.lock);
        if (seq > emitted) return kIOReturnBadArgument;
        out[1] = retired | RDNA4N_SEQ_RING_VCN;
        out[2] = emitted | RDNA4N_SEQ_RING_VCN;
        if (seq && seq == failed) return kIOReturnAborted;
        absolutetime_to_nanoseconds(now - start, &elapsedNs);
        const bool busy = seq > retired;
        if (!busy || elapsedNs >= timeoutNs) {
            out[0] = busy;
            return kIOReturnSuccess;
        }
        n1c_irq_relax(irqOn, elapsedNs, timeoutNs - elapsedNs, epoch);
    }
}

kern_return_t release_user_vmid(BringupContext &ctx, uintptr_t owner) {
    auto &video = ctx.vcn;
    if (!video.lock) return kIOReturnSuccess;
    IOLockLock(video.lock);
    const uint32_t vmid = video.vmids.vmidOf(owner);
    const auto result = vmid && video.suspended ? kIOReturnNotReady : release_vmid(ctx, owner, vmid);
    if (result != kIOReturnSuccess) (void)video.vmids.quarantine(owner, vmid);
    IOLockUnlock(video.lock);
    return result;
}

kern_return_t boot_probe(BringupContext &ctx, bool dpg) {
    if (!ctx.fw.vcnVersion || !ctx.dev->smuOnline || !ctx.doorbellPathReady ||
        ctx.psp.ringUnconfirmed || !ctx.dev->vcnDiscovery.activeMask) return kIOReturnNotReady;
    auto &video = ctx.vcn;
    if (!gVideoLock) gVideoLock = IOLockAlloc();
    video.lock = gVideoLock;
    video.workLoop = IOWorkLoop::workLoop();
    if (!video.lock || !video.workLoop) return kIOReturnNoResources;
    video.timer = IOTimerEventSource::timerEventSource(video.workLoop, &idle_timer);
    if (!video.timer) return kIOReturnNoResources;
    video.timer->setRefcon(&ctx);
    const auto added = video.workLoop->addEventSource(video.timer);
    if (added != kIOReturnSuccess) {
        video.timer->release();
        video.timer = nullptr;
        return added;
    }
    video.timer->enable();

    IOLockLock(video.lock);
    video.vmids.init(&vmid_reached, &ctx, rdna4vmid::kMmhubReserved, &detach_victim);
    kern_return_t result = kIOReturnSuccess;
    for (uint32_t index = 0; index < 2; ++index) {
        if (!(ctx.dev->vcnDiscovery.activeMask & (1u << index))) continue;
        result = prepare_instance(ctx, index, dpg);
        if (result == kIOReturnSuccess) result = load_firmware(ctx, index);
        if (result == kIOReturnSuccess) result = start_instance(ctx, index, dpg);
        if (result == kIOReturnSuccess) {
            result = probe_fence(ctx, index);
            AMDGPU_LOG("vcn", "instance %u boot fence: %#x", index, result);
        }
        const auto disabled = ctx.dev->vcnDiscovery.instances[index].directionDisableMask;
        if (result == kIOReturnSuccess && !(disabled & kEncodeDisabled)) {
            result = run_session_probe(ctx, index, true);
            AMDGPU_LOG("vcn", "instance %u encode IB: %#x", index, result);
        }
        if (result == kIOReturnSuccess && !(disabled & kDecodeDisabled)) {
            result = run_session_probe(ctx, index, false);
            AMDGPU_LOG("vcn", "instance %u decode IB: %#x", index, result);
        }
        if (result != kIOReturnSuccess) {
            // A hung probe never retires its fence, so teardown's release_probe_vmid would stay Busy.
            auto &instance = video.instances[index];
            const auto reset = stop_instance(ctx, index, true);
            if (reset == kIOReturnSuccess) {
                instance.retired = instance.emitted;
                (void)release_probe_vmid(ctx, instance);
            }
            AMDGPU_LOG("vcn", "instance %u probe reset: %#x", index, reset);
            break;
        }
    }
    uint64_t deadline = 0;
    if (result == kIOReturnSuccess) {
        clock_interval_to_deadline(kIdleMs, kMillisecondScale, &deadline);
        for (auto &instance : video.instances)
            if (instance.ringEnabled) instance.idle.arm(deadline);
    }
    IOLockUnlock(video.lock);
    if (result == kIOReturnSuccess) result = video.timer->wakeAtTime(deadline);
    if (result == kIOReturnSuccess) {
        const uint32_t status = ctx.dev->vcnDiscovery.activeMask | (dpg ? kProbeDpg : 0);
        __atomic_store_n(&video.probeStatus, status, __ATOMIC_RELEASE);
    }
    return result;
}

kern_return_t quiesce(BringupContext &ctx) {
    auto &video = ctx.vcn;
    if (!video.timer) return kIOReturnSuccess;
    IOLockLock(video.lock);
    video.suspended = true;
    if (video.userEmitted != video.userRetired) {
        auto &instance = video.instances[video.pendingIndex];
        (void)wait_fence(ctx, instance, kJobTimeoutNs);
        uint64_t now = 0;
        clock_get_uptime(&now);
        poll_user(ctx, now);
    }
    kern_return_t result = kIOReturnSuccess;
    for (uint32_t index = 0; index < 2; ++index) {
        const auto stopped = stop_instance(ctx, index);
        if (stopped != kIOReturnSuccess) result = stopped;
    }
    if (result == kIOReturnSuccess) result = detach_all_vmids(ctx);
    if (result != kIOReturnSuccess) __atomic_store_n(&video.probeStatus, 0, __ATOMIC_RELEASE);
    IOLockUnlock(video.lock);
    video.timer->cancelTimeout();
    return result;
}

void resume(BringupContext &ctx) {
    if (!ctx.vcn.lock) return;
    IOLockLock(ctx.vcn.lock);
    ctx.vcn.suspended = false;
    arm_next_timer(ctx.vcn);
    IOLockUnlock(ctx.vcn.lock);
}

kern_return_t teardown(BringupContext &ctx) {
    auto &video = ctx.vcn;
    if (video.lock) IOLockLock(video.lock);
    __atomic_store_n(&video.probeStatus, 0, __ATOMIC_RELEASE);
    video.suspended = true;
    if (video.lock) IOLockUnlock(video.lock);
    if (video.timer) {
        video.timer->disable();
        video.timer->cancelTimeout();
        video.workLoop->removeEventSource(video.timer);
        video.timer->release();
        video.timer = nullptr;
    }
    if (video.workLoop) { video.workLoop->release(); video.workLoop = nullptr; }
    if (video.lock) IOLockLock(video.lock);
    const auto result = [&]() -> kern_return_t {
        if (ctx.psp.ringUnconfirmed && (video.instances[0].backing.size || video.instances[1].backing.size))
            return kIOReturnTimeout;
        if (video.userEmitted != video.userRetired) return kIOReturnBusy;

        kern_return_t stoppedResult = kIOReturnSuccess;
        for (uint32_t index = 0; index < 2; ++index) {
            auto &instance = video.instances[index];
            auto stopped = release_probe_vmid(ctx, instance);
            if (stopped == kIOReturnSuccess) stopped = stop_instance(ctx, index);
            if (stopped == kIOReturnSuccess && instance.routed) {
                stopped = nbif_v6_3_1_vcn_doorbell_range(*ctx.dev, index, false);
                if (stopped == kIOReturnSuccess) instance.routed = false;
            }
            if (stopped == kIOReturnSuccess && instance.backing.size) {
                ctx.gmc.vram_alloc.free(instance.backing);
                instance = {};
            }
            if (stopped != kIOReturnSuccess) stoppedResult = stopped;
        }
        return stoppedResult == kIOReturnSuccess ? detach_all_vmids(ctx) : stoppedResult;
    }();
    if (video.lock) IOLockUnlock(video.lock);
    return result;
}

} // namespace amdgpu::vcn5
