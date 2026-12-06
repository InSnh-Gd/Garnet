// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// MES 12.1 User-Mode Queue (UMQ) manager with per-session exclusive 4 KiB
// BAR2 doorbell pages (pageIdx >= 1). BAR2 Page 0 is strictly never mapped.

#include "mes_umq.hpp"
#include "amdgpu_log.h"

#ifdef KERNEL
#include "amdgpu_smu.h"
#include <IOKit/IOLib.h>
#include <string.h>
#else
#include <cstring>
#endif

namespace amdgpu {
namespace mes_umq {

namespace {

kern_return_t pure_rc_to_kr(uint32_t rc) {
    switch (rc) {
    case GARNET_UMQ_OK:            return kIOReturnSuccess;
    case GARNET_UMQ_ERR_NO_MEMORY: return kIOReturnNoMemory;
    case GARNET_UMQ_ERR_NO_RES:    return kUmqKrNoResources;
    case GARNET_UMQ_ERR_BAD_ARG:   return kIOReturnBadArgument;
    case GARNET_UMQ_ERR_UNSUPP:    return kIOReturnUnsupported;
    case GARNET_UMQ_ERR_BUSY:      return kUmqKrBusy;
    case GARNET_UMQ_ERR_NOT_READY: return kIOReturnNotReady;
    case GARNET_UMQ_ERR_NOT_PERM:  return kUmqKrNotPermitted;
    case GARNET_UMQ_ERR_ABORTED:   return kUmqKrAborted;
    case GARNET_UMQ_ERR_NOT_FOUND: return kIOReturnNotFound;
    default:                       return kIOReturnBadArgument;
    }
}

uint32_t mes_queue_type_for(uint32_t abiType) {
    return (abiType == RDNA4N_UMQ_TYPE_COMPUTE) ? kMESQueueType_COMPUTE : kMESQueueType_GFX;
}

} // namespace

kern_return_t MesUmqManager::init(const DeviceContext &dev, const MESContext &mes) {
    if (inited_) return kIOReturnSuccess;
    if (!hwOps_.addQueue && (!mes.pipe[0].inited || !mes.pipe[0].enabled)) {
        return kIOReturnNotReady;
    }
    if (garnet_umq_max_pages_for_bar2(dev.bar2Size) == 0u) {
        return kIOReturnUnsupported;
    }
    lock_ = IOLockAlloc();
    if (!lock_) return kIOReturnNoMemory;

    bar2Size_ = dev.bar2Size;
    garnet_umq_table_init(&table_, bar2Size_);
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_SLOTS; ++i) {
        backing_[i]    = UmqSlotBacking{};
        savedMesIn_[i] = MESAddQueueInput{};
        gfxOffHeld_[i] = false;
    }
    syncActiveCountLocked();
    inited_ = true;
    return kIOReturnSuccess;
}

void MesUmqManager::shutdown(const DeviceContext &dev, GMCContext &gmc, MESContext &mes) {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    const bool retain = table_.quarantined;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_SLOTS; ++i) {
        if (!table_.slots[i].active) continue;
        const uint32_t qType = mes_queue_type_for(table_.slots[i].queue_type);
        const uint32_t dbOff = table_.slots[i].doorbell_dword_offset;
        const bool wasMapped = table_.slots[i].hw_mapped;
        const bool hadGfxOff = gfxOffHeld_[i];
        UmqSlotBacking b = backing_[i];
        backing_[i]    = UmqSlotBacking{};
        savedMesIn_[i] = MESAddQueueInput{};
        gfxOffHeld_[i] = false;
        garnet_umq_release_slot(&table_, i);
        syncActiveCountLocked();
        IOLockUnlock(lock_);

        bool keepDma = retain;
        if (wasMapped && !retain) {
            if (callRemoveQueue(dev, mes, qType, dbOff) != kIOReturnSuccess) {
                keepDma = true;
            }
        }
        if (hadGfxOff) {
            bool ignored = false;
            (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
        }
        freeBacking(gmc, b, keepDma);
        IOLockLock(lock_);
    }
    inited_ = false;
    syncActiveCountLocked();
    IOLockUnlock(lock_);
    IOLockFree(lock_);
    lock_ = nullptr;
}

bool MesUmqManager::isReady() const {
    return inited_ && !table_.quarantined && !table_.s3_quiesced && table_.max_pages > 0u;
}

bool MesUmqManager::isQuarantined() const {
    return table_.quarantined;
}

uint32_t MesUmqManager::activeCount() const {
    return __atomic_load_n(&activeCountAtomic_, __ATOMIC_ACQUIRE);
}

void MesUmqManager::syncActiveCountLocked() {
    __atomic_store_n(&activeCountAtomic_, table_.active_count, __ATOMIC_RELEASE);
}

kern_return_t MesUmqManager::callGfxOffCtrl(const DeviceContext &dev, bool allow, bool *didAct) {
    if (didAct) *didAct = false;
    if (hwOps_.gfxOffCtrl) {
        if (didAct) *didAct = true;
        return hwOps_.gfxOffCtrl(hwOps_.ctx, allow);
    }
#ifdef KERNEL
    if (SMUContext *smu = gfx_off_active_context()) {
        if (didAct) *didAct = true;
        return gfx_off_ctrl(dev, *smu, allow);
    }
#else
    (void)dev;
    (void)allow;
#endif
    return kIOReturnSuccess;
}

kern_return_t MesUmqManager::callAddQueue(const DeviceContext &dev, MESContext &mes,
                                          const MESAddQueueInput &in) {
    if (hwOps_.addQueue) {
        return hwOps_.addQueue(hwOps_.ctx, in);
    }
    return mes_add_hw_queue(dev, mes, in);
}

kern_return_t MesUmqManager::callRemoveQueue(const DeviceContext &dev, MESContext &mes,
                                             uint32_t queueType, uint32_t doorbellOffset) {
    if (hwOps_.removeQueue) {
        return hwOps_.removeQueue(hwOps_.ctx, queueType, 0u, 0u, doorbellOffset, 0u);
    }
    return mes_remove_hw_queue_flags(dev, mes, queueType, 0u, 0u, doorbellOffset, 0u);
}

bool MesUmqManager::allocBacking(const DeviceContext &dev, GMCContext &gmc, UmqSlotBacking &b) {
    b = UmqSlotBacking{};
    if (!gmc.vram_alloc.is_inited()) return false;
    if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
    const bool ok = gmc.vram_alloc.alloc(kUmqBackingBytes, 4096ull, &b.mqd);
    if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    if (!ok) return false;
    const uint64_t off = b.mqd.gpu_va - gmc.vram_start;
    if (dev.bar0 && bar0_range_ok(dev, off, kUmqBackingBytes)) {
        bar0_memset_vram(dev, off, 0u, kUmqBackingBytes);
        storeFence();
        (void)gmc_hdp_flush(dev);
    }
    b.allocated = true;
    return true;
}

void MesUmqManager::populateMqdVramLocked(const DeviceContext &dev, const GMCContext &gmc,
                                          const GarnetUmqEntry &entry, const UmqSlotBacking &b) {
    if (!b.allocated || b.mqd.size < kUmqBackingBytes) return;
    if (entry.queue_type == RDNA4N_UMQ_TYPE_COMPUTE) {
        garnet_umq_build_gfx12_compute_mqd(
            mqdScratch_, b.mqd.gpu_va, entry.ring_gpu_va, entry.ring_size_bytes,
            entry.rptr_gpu_va, entry.wptr_gpu_va, entry.eop_gpu_va,
            entry.doorbell_dword_offset);
    } else {
        garnet_umq_build_gfx12_gfx_mqd(
            mqdScratch_, b.mqd.gpu_va, entry.ring_gpu_va, entry.ring_size_bytes,
            entry.rptr_gpu_va, entry.wptr_gpu_va, entry.eop_gpu_va,
            entry.doorbell_dword_offset);
    }
    const uint64_t off = b.mqd.gpu_va - gmc.vram_start;
    if (dev.bar0 && bar0_range_ok(dev, off, GARNET_UMQ_PAGE_BYTES)) {
        bar0_memcpy_to_vram(dev, off, mqdScratch_, GARNET_UMQ_PAGE_BYTES);
        storeFence();
        (void)gmc_hdp_flush(dev);
    }
}

void MesUmqManager::freeBacking(GMCContext &gmc, UmqSlotBacking &b, bool retain) {
    if (!b.allocated) return;
    if (!retain && gmc.vram_alloc.is_inited()) {
        if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
        gmc.vram_alloc.free(b.mqd);
        if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    }
    b = UmqSlotBacking{};
}

kern_return_t MesUmqManager::createQueue(const DeviceContext &dev,
                                         GMCContext &gmc,
                                         MESContext &mes,
                                         uint32_t sessionSlot,
                                         uint64_t sessionToken,
                                         uint32_t processId,
                                         uint64_t rootPa,
                                         const rdna4n_umq_create_in &in,
                                         rdna4n_umq_create_out *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_ || !lock_) {
        out->status = GARNET_UMQ_ERR_NOT_READY;
        return kIOReturnNotReady;
    }
    if (rootPa == 0ull || (rootPa & 0xFFFull) != 0ull) {
        out->status = GARNET_UMQ_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }

    uint32_t slot = GARNET_UMQ_SLOT_NONE;
    uint32_t qid = 0u, pageIdx = 0u, dbDw = 0u;
    uint64_t dbByte = 0ull;

    IOLockLock(lock_);
    const uint32_t rrc = garnet_umq_reserve(&table_, sessionSlot, sessionToken, &in, &slot);
    if (rrc != GARNET_UMQ_OK) {
        IOLockUnlock(lock_);
        out->status = rrc;
        return pure_rc_to_kr(rrc);
    }
    syncActiveCountLocked();
    qid     = table_.slots[slot].queue_id;
    pageIdx = table_.slots[slot].page_idx;
    dbDw    = table_.slots[slot].doorbell_dword_offset;
    dbByte  = table_.slots[slot].doorbell_byte_offset;
    IOLockUnlock(lock_);

    // Allocate 12 KiB VRAM backing (MQD + process_ctx + gang_ctx) outside manager lock.
    UmqSlotBacking b {};
    if (!allocBacking(dev, gmc, b)) {
        IOLockLock(lock_);
        if (table_.slots[slot].active && table_.slots[slot].queue_id == qid) {
            garnet_umq_release_slot(&table_, slot);
            syncActiveCountLocked();
        }
        IOLockUnlock(lock_);
        out->status = GARNET_UMQ_ERR_NO_MEMORY;
        return kIOReturnNoMemory;
    }

    const uint64_t mqdVa     = b.mqd.gpu_va;
    const uint64_t procCtxVa = mqdVa + 4096ull;
    const uint64_t gangCtxVa = mqdVa + 8192ull;

    // Populate the real GFX12 GFX/Compute MQD page in VRAM before MES_ADD_QUEUE.
    IOLockLock(lock_);
    if (!table_.slots[slot].active || table_.slots[slot].queue_id != qid || table_.quarantined) {
        IOLockUnlock(lock_);
        freeBacking(gmc, b, /*retain=*/false);
        out->status = GARNET_UMQ_ERR_ABORTED;
        return kUmqKrAborted;
    }
    populateMqdVramLocked(dev, gmc, table_.slots[slot], b);
    IOLockUnlock(lock_);

    // Hold GFXOFF disallowed across the entire live lifetime of a mapped userspace UMQ
    // so autonomous GFXOFF cannot power-gate GC while userspace rings BAR2 doorbells.
    bool gfxOffHeld = false;
    {
        bool acted = false;
        const kern_return_t gkr = callGfxOffCtrl(dev, /*allow=*/false, &acted);
        if (gkr != kIOReturnSuccess) {
            freeBacking(gmc, b, /*retain=*/false);
            IOLockLock(lock_);
            if (table_.slots[slot].active && table_.slots[slot].queue_id == qid) {
                garnet_umq_release_slot(&table_, slot);
                syncActiveCountLocked();
            }
            IOLockUnlock(lock_);
            out->status = GARNET_UMQ_ERR_ABORTED;
            return gkr;
        }
        gfxOffHeld = acted;
    }

    MESAddQueueInput mesIn {};
    mesIn.process_id                 = processId ? processId : (sessionSlot + 1u);
    mesIn.mqd_addr                   = mqdVa;
    mesIn.wptr_addr                  = in.wptr_gpu_va;
    mesIn.doorbell_offset            = dbDw;
    mesIn.queue_type                 = mes_queue_type_for(in.queue_type);
    mesIn.pipe_id                    = 0u;
    mesIn.queue_id                   = 0u;
    mesIn.inprocess_gang_priority    = 0u;
    mesIn.gang_global_priority_level = 2u; // Normal
    mesIn.gang_context_addr          = gangCtxVa;
    mesIn.process_context_addr       = procCtxVa;
    // MES firmware writes page_table_base_addr directly into GCVM CONTEXTn_PAGE_TABLE_BASE_ADDR.
    mesIn.page_table_base_addr       = rootPa | PTEFlags::VALID;
    mesIn.flags                      = 0u; // Native UMQ (NOT map_legacy_kq)
    mesIn.process_va_start           = 0ull;
    mesIn.process_va_end             = GARNET_UMQ_PROCESS_VA_END_PFN;
    mesIn.process_quantum            = GARNET_UMQ_PROCESS_QUANTUM_US;
    mesIn.gang_quantum               = GARNET_UMQ_GANG_QUANTUM_US;
    mesIn.vm_context_cntl            = GARNET_UMQ_VM_CONTEXT_CNTL;

    const kern_return_t mkr = callAddQueue(dev, mes, mesIn);
    if (mkr != kIOReturnSuccess) {
        if (gfxOffHeld) {
            bool ignored = false;
            (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
        }
        freeBacking(gmc, b, /*retain=*/false);
        IOLockLock(lock_);
        if (table_.slots[slot].active && table_.slots[slot].queue_id == qid) {
            garnet_umq_release_slot(&table_, slot);
            syncActiveCountLocked();
        }
        IOLockUnlock(lock_);
        out->status = static_cast<uint32_t>(mkr);
        return mkr;
    }

    IOLockLock(lock_);
    if (!table_.slots[slot].active || table_.slots[slot].queue_id != qid || table_.quarantined) {
        IOLockUnlock(lock_);
        const bool keepDma = (callRemoveQueue(dev, mes, mesIn.queue_type, dbDw) != kIOReturnSuccess);
        if (gfxOffHeld) {
            bool ignored = false;
            (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
        }
        freeBacking(gmc, b, keepDma);
        out->status = GARNET_UMQ_ERR_ABORTED;
        return kUmqKrAborted;
    }
    table_.slots[slot].hw_mapped       = true;
    table_.slots[slot].mqd_gpu_va      = mqdVa;
    table_.slots[slot].proc_ctx_gpu_va = procCtxVa;
    table_.slots[slot].gang_ctx_gpu_va = gangCtxVa;
    backing_[slot]                     = b;
    savedMesIn_[slot]                  = mesIn;
    gfxOffHeld_[slot]                  = gfxOffHeld;
    IOLockUnlock(lock_);

    out->queue_id                  = qid;
    out->status                    = GARNET_UMQ_OK;
    out->doorbell_page_index       = pageIdx;
    out->doorbell_dword_offset     = dbDw;
    out->doorbell_bar2_byte_offset = dbByte;
    out->doorbell_in_page_offset   = 0u;
    out->map_handle                = RDNA4N_MEM_UMQ_DOORBELL_PAGE;
    return kIOReturnSuccess;
}

kern_return_t MesUmqManager::destroyQueue(const DeviceContext &dev,
                                          GMCContext &gmc,
                                          MESContext &mes,
                                          uint64_t sessionToken,
                                          uint32_t queueId) {
    if (!inited_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    const uint32_t slot = garnet_umq_find_by_id(&table_, sessionToken, queueId);
    if (slot == GARNET_UMQ_SLOT_NONE) {
        IOLockUnlock(lock_);
        return kIOReturnNotFound;
    }
    const uint32_t qType = mes_queue_type_for(table_.slots[slot].queue_type);
    const uint32_t dbOff = table_.slots[slot].doorbell_dword_offset;
    const bool wasMapped = table_.slots[slot].hw_mapped;
    const bool hung      = table_.quarantined;
    const bool hadGfxOff = gfxOffHeld_[slot];
    UmqSlotBacking b     = backing_[slot];
    backing_[slot]       = UmqSlotBacking{};
    savedMesIn_[slot]    = MESAddQueueInput{};
    gfxOffHeld_[slot]    = false;
    garnet_umq_release_slot(&table_, slot);
    syncActiveCountLocked();
    IOLockUnlock(lock_);

    bool keepDma = hung;
    kern_return_t rkr = kIOReturnSuccess;
    if (wasMapped && !hung) {
        rkr = callRemoveQueue(dev, mes, qType, dbOff);
        if (rkr != kIOReturnSuccess) keepDma = true;
    }
    if (hadGfxOff) {
        bool ignored = false;
        (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
    }
    freeBacking(gmc, b, keepDma);
    return rkr;
}

kern_return_t MesUmqManager::lookupSessionDoorbellPage(uint64_t sessionToken,
                                                       uint64_t *outBar2ByteOffset,
                                                       uint64_t *outBytes) const {
    if (!outBar2ByteOffset || !outBytes) return kIOReturnBadArgument;
    *outBar2ByteOffset = 0ull;
    *outBytes          = 0ull;
    if (!inited_ || !lock_) return kIOReturnNotReady;

    IOLockLock(lock_);
    if (table_.quarantined) {
        IOLockUnlock(lock_);
        return kUmqKrAborted;
    }
    const uint32_t slot = garnet_umq_find_by_session(&table_, sessionToken);
    if (slot == GARNET_UMQ_SLOT_NONE || !table_.slots[slot].hw_mapped) {
        IOLockUnlock(lock_);
        return kUmqKrNotPermitted;
    }
    const uint64_t byteOff = table_.slots[slot].doorbell_byte_offset;
    const uint64_t b2Size  = table_.bar2_size;
    IOLockUnlock(lock_);

    if (!garnet_umq_bar2_subrange_safe(byteOff, GARNET_UMQ_PAGE_BYTES, b2Size)) {
        return kUmqKrNotPermitted;
    }
    *outBar2ByteOffset = byteOff;
    *outBytes          = GARNET_UMQ_PAGE_BYTES;
    return kIOReturnSuccess;
}

bool MesUmqManager::releaseSession(const DeviceContext &dev,
                                   GMCContext &gmc,
                                   MESContext &mes,
                                   uint64_t sessionToken,
                                   bool forceLeak) {
    if (!inited_ || !lock_ || sessionToken == 0ull) return true;
    IOLockLock(lock_);
    const uint32_t slot = garnet_umq_find_by_session(&table_, sessionToken);
    if (slot == GARNET_UMQ_SLOT_NONE) {
        IOLockUnlock(lock_);
        return true;
    }
    const uint32_t qType = mes_queue_type_for(table_.slots[slot].queue_type);
    const uint32_t dbOff = table_.slots[slot].doorbell_dword_offset;
    const bool wasMapped = table_.slots[slot].hw_mapped;
    const bool hung      = table_.quarantined || forceLeak;
    const bool hadGfxOff = gfxOffHeld_[slot];
    UmqSlotBacking b     = backing_[slot];
    backing_[slot]       = UmqSlotBacking{};
    savedMesIn_[slot]    = MESAddQueueInput{};
    gfxOffHeld_[slot]    = false;
    garnet_umq_release_slot(&table_, slot);
    syncActiveCountLocked();
    IOLockUnlock(lock_);

    bool keepDma = hung;
    if (wasMapped && !hung) {
        if (callRemoveQueue(dev, mes, qType, dbOff) != kIOReturnSuccess) {
            keepDma = true;
        }
    }
    if (hadGfxOff) {
        bool ignored = false;
        (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
    }
    freeBacking(gmc, b, keepDma);
    return !keepDma;
}

void MesUmqManager::s3Quiesce(const DeviceContext &dev, MESContext &mes) {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    table_.s3_quiesced = true;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_SLOTS; ++i) {
        if (!table_.slots[i].active || !table_.slots[i].hw_mapped) continue;
        const uint32_t qType = mes_queue_type_for(table_.slots[i].queue_type);
        const uint32_t dbOff = table_.slots[i].doorbell_dword_offset;
        const bool hadGfxOff = gfxOffHeld_[i];
        table_.slots[i].hw_mapped = false;
        gfxOffHeld_[i] = false;
        IOLockUnlock(lock_);
        (void)callRemoveQueue(dev, mes, qType, dbOff);
        if (hadGfxOff) {
            bool ignored = false;
            (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
        }
        IOLockLock(lock_);
    }
    IOLockUnlock(lock_);
}

void MesUmqManager::s3Resume(const DeviceContext &dev, GMCContext &gmc, MESContext &mes) {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    if (table_.quarantined) {
        IOLockUnlock(lock_);
        return;
    }
    table_.s3_quiesced = false;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_SLOTS; ++i) {
        if (!table_.slots[i].active || table_.slots[i].hw_mapped) continue;
        const uint32_t qid = table_.slots[i].queue_id;
        const MESAddQueueInput mesIn = savedMesIn_[i];
        populateMqdVramLocked(dev, gmc, table_.slots[i], backing_[i]);
        IOLockUnlock(lock_);

        bool gfxOffHeld = false;
        bool acted = false;
        kern_return_t mkr = callGfxOffCtrl(dev, /*allow=*/false, &acted);
        if (mkr == kIOReturnSuccess) {
            gfxOffHeld = acted;
            mkr = callAddQueue(dev, mes, mesIn);
        }

        IOLockLock(lock_);
        if (!table_.slots[i].active || table_.slots[i].queue_id != qid) {
            // Closed concurrently during resume: remove if we re-added it.
            IOLockUnlock(lock_);
            if (mkr == kIOReturnSuccess) {
                (void)callRemoveQueue(dev, mes, mesIn.queue_type, mesIn.doorbell_offset);
            }
            if (gfxOffHeld) {
                bool ignored = false;
                (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
            }
            IOLockLock(lock_);
            continue;
        }
        if (mkr == kIOReturnSuccess && !table_.quarantined) {
            table_.slots[i].hw_mapped = true;
            gfxOffHeld_[i] = gfxOffHeld;
        } else {
            // Re-add failed: cleanly release the slot so the session is never permanently wedged.
            UmqSlotBacking b = backing_[i];
            backing_[i]    = UmqSlotBacking{};
            savedMesIn_[i] = MESAddQueueInput{};
            gfxOffHeld_[i] = false;
            garnet_umq_release_slot(&table_, i);
            syncActiveCountLocked();
            IOLockUnlock(lock_);
            if (gfxOffHeld) {
                bool ignored = false;
                (void)callGfxOffCtrl(dev, /*allow=*/true, &ignored);
            }
            freeBacking(gmc, b, /*retain=*/false);
            IOLockLock(lock_);
        }
    }
    IOLockUnlock(lock_);
}

void MesUmqManager::quarantineOnHang() {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    table_.quarantined = true;
    IOLockUnlock(lock_);
}

} // namespace mes_umq
} // namespace amdgpu
