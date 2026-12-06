// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// MES 12.1 User-Mode Queue (UMQ) manager with per-session exclusive 4 KiB
// BAR2 doorbell pages (pageIdx >= 1; BAR2 Page 0 strictly forbidden).

#pragma once

#include <stdint.h>

#include "../GarnetNativeABI.h"
#include "amdgpu_gmc.h"
#include "amdgpu_mes.h"
#include "amdgpu_regs.h"
#include "amdgpu_vram.h"
#include "mes_umq_pure.h"

namespace amdgpu {
namespace mes_umq {

#ifdef KERNEL
inline constexpr kern_return_t kUmqKrNoResources  = kIOReturnNoResources;
inline constexpr kern_return_t kUmqKrNotPermitted = kIOReturnNotPermitted;
inline constexpr kern_return_t kUmqKrBusy         = kIOReturnBusy;
inline constexpr kern_return_t kUmqKrAborted      = kIOReturnAborted;
#else
inline constexpr kern_return_t kUmqKrNoResources  = static_cast<kern_return_t>(GARNET_UMQ_ERR_NO_RES);
inline constexpr kern_return_t kUmqKrNotPermitted = static_cast<kern_return_t>(GARNET_UMQ_ERR_NOT_PERM);
inline constexpr kern_return_t kUmqKrBusy         = static_cast<kern_return_t>(GARNET_UMQ_ERR_BUSY);
inline constexpr kern_return_t kUmqKrAborted      = static_cast<kern_return_t>(GARNET_UMQ_ERR_ABORTED);
#endif

// Optional hardware/test hooks (kernel uses mes_add_hw_queue / mes_remove_hw_queue_flags
// and VRAM MQD/context allocation; host tests inject mocks to verify MES packets & teardown).
struct MesUmqHwOps {
    kern_return_t (*addQueue)(void *ctx, const MESAddQueueInput &in) { nullptr };
    kern_return_t (*removeQueue)(void *ctx, uint32_t queueType, uint32_t pipeId,
                                 uint32_t queueId, uint32_t doorbellOffset,
                                 uint32_t flags) { nullptr };
    kern_return_t (*gfxOffCtrl)(void *ctx, bool allow) { nullptr };
    void *ctx { nullptr };
};

// Optional VRAM lock hooks (lock order: MesUmqManager::lock_ -> vramLock).
struct MesUmqVramHooks {
    void (*lock)(void *ctx) { nullptr };
    void (*unlock)(void *ctx) { nullptr };
    void *ctx { nullptr };
};

struct UmqSlotBacking {
    VRAMAllocation mqd {};       // 4 KiB MQD + 4 KiB process_ctx + 4 KiB gang_ctx = 12 KiB
    bool           allocated { false };
};

class MesUmqManager {
public:
    MesUmqManager() = default;

    void setHwOps(const MesUmqHwOps &ops) { hwOps_ = ops; }
    void setVramHooks(const MesUmqVramHooks &hooks) { vramHooks_ = hooks; }

    kern_return_t init(const DeviceContext &dev, const MESContext &mes);
    void shutdown(const DeviceContext &dev, GMCContext &gmc, MESContext &mes);

    bool isReady() const;
    bool isQuarantined() const;
    uint32_t activeCount() const;

    kern_return_t createQueue(const DeviceContext &dev,
                              GMCContext &gmc,
                              MESContext &mes,
                              uint32_t sessionSlot,
                              uint64_t sessionToken,
                              uint32_t processId,
                              uint64_t rootPa,
                              const rdna4n_umq_create_in &in,
                              rdna4n_umq_create_out *out);

    kern_return_t destroyQueue(const DeviceContext &dev,
                               GMCContext &gmc,
                               MESContext &mes,
                               uint64_t sessionToken,
                               uint32_t queueId);

    // Resolves THIS session's exclusive 4 KiB BAR2 doorbell page (>= Page 1) for clientMemoryForType.
    // Fails closed if the session has no active UMQ or if offset/len fail BAR2 Page 0 guard.
    kern_return_t lookupSessionDoorbellPage(uint64_t sessionToken,
                                            uint64_t *outBar2ByteOffset,
                                            uint64_t *outBytes) const;

    // Called from n1c_close(): unmaps any active UMQ via MES_REMOVE_QUEUE and frees backing.
    // Returns true if all active queues were cleanly unmapped from MES/CP; false if MES_REMOVE_QUEUE
    // failed (caller MUST set mustLeak = true and retain session page tables / BOs!).
    bool releaseSession(const DeviceContext &dev,
                        GMCContext &gmc,
                        MESContext &mes,
                        uint64_t sessionToken,
                        bool forceLeak = false);

    void s3Quiesce(const DeviceContext &dev, MESContext &mes);
    void s3Resume(const DeviceContext &dev, GMCContext &gmc, MESContext &mes);
    void quarantineOnHang();

    const GarnetUmqTable &tableState() const { return table_; }

private:
    static constexpr uint64_t kUmqBackingBytes = 3ull * 4096ull; // MQD + proc_ctx + gang_ctx

    kern_return_t callAddQueue(const DeviceContext &dev, MESContext &mes,
                               const MESAddQueueInput &in);
    kern_return_t callRemoveQueue(const DeviceContext &dev, MESContext &mes,
                                  uint32_t queueType, uint32_t doorbellOffset);
    kern_return_t callGfxOffCtrl(const DeviceContext &dev, bool allow, bool *didAct);
    void syncActiveCountLocked();
    bool allocBacking(const DeviceContext &dev, GMCContext &gmc, UmqSlotBacking &b);
    void populateMqdVramLocked(const DeviceContext &dev, const GMCContext &gmc,
                               const GarnetUmqEntry &entry, const UmqSlotBacking &b);
    void freeBacking(GMCContext &gmc, UmqSlotBacking &b, bool retain);

    IOLock          *lock_ { nullptr };
    bool             inited_ { false };
    uint64_t         bar2Size_ { 0ull };
    volatile uint32_t activeCountAtomic_ { 0u };
    MesUmqHwOps      hwOps_ {};
    MesUmqVramHooks  vramHooks_ {};
    GarnetUmqTable   table_ {};
    UmqSlotBacking   backing_[GARNET_UMQ_MAX_SLOTS] {};
    MESAddQueueInput savedMesIn_[GARNET_UMQ_MAX_SLOTS] {};
    bool             gfxOffHeld_[GARNET_UMQ_MAX_SLOTS] {};
    uint32_t         mqdScratch_[1024] {};
};

} // namespace mes_umq
} // namespace amdgpu
