#ifndef RDNA4_SPARSE_PT_PURE_H
#define RDNA4_SPARSE_PT_PURE_H

#include <stdint.h>

namespace rdna4sparsept {

constexpr uint64_t kPageSize = 4096u;
constexpr uint32_t kPtesPerPt = 512u;
constexpr uint32_t kMaxPtSegments = 64u;

struct PtOps {
    void *cookie = nullptr;
    bool (*ensurePtPage)(void *, uint32_t, uint64_t *, bool *) = nullptr;
    bool (*writePte)(void *, uint32_t, uint32_t, uint64_t) = nullptr;
    bool (*syncPtPage)(void *, uint32_t, uint64_t) = nullptr;
    void (*freePtPage)(void *, uint32_t, uint64_t) = nullptr;
};

struct SegmentTx {
    uint32_t ptSlot = 0;
    uint64_t ptPa = 0;
    uint32_t startPte = 0, pteCount = 0, writtenCount = 0;
    bool newlyAllocated = false, synced = false;
};

struct TxState {
    uint64_t rootPa = 0;
    uint32_t segmentCount = 0;
    SegmentTx segments[kMaxPtSegments] {};
    bool rolledBack = false, anyHardwareSync = false;
};

struct MapResult {
    bool ok = false, rangeRejected = false, syncFailed = false, tlbSeqBumpNeeded = false;
    uint32_t failedSegment = 0;
};

inline bool validate_range(uint64_t va, uint64_t pageCount, uint64_t maxPfn) {
    if ((va & (kPageSize - 1u)) || !pageCount || !maxPfn) return false;
    const uint64_t firstPfn = va / kPageSize;
    return firstPfn < maxPfn && pageCount <= maxPfn - firstPfn;
}

inline void rollback(const PtOps &ops, TxState &tx) {
    if (tx.rolledBack) return;
    tx.rolledBack = true;
    for (uint32_t n = tx.segmentCount; n; --n) {
        SegmentTx &seg = tx.segments[n - 1u];
        if (ops.writePte) {
            for (uint32_t i = seg.writtenCount; i; --i)
                (void)ops.writePte(ops.cookie, seg.ptSlot, seg.startPte + i - 1u, 0u);
        }
        if (seg.newlyAllocated && ops.freePtPage)
            ops.freePtPage(ops.cookie, seg.ptSlot, seg.ptPa);
    }
}

inline MapResult map_sparse_pages(const PtOps &ops, uint64_t rootPa, uint64_t va,
                                  uint64_t pageCount, uint64_t maxPfn,
                                  const uint64_t *pteValues, TxState &tx) {
    tx = TxState {};
    tx.rootPa = rootPa;
    MapResult result {};
    if (!rootPa || !pteValues || !ops.ensurePtPage || !ops.writePte || !ops.syncPtPage ||
        !validate_range(va, pageCount, maxPfn)) {
        result.rangeRejected = true;
        return result;
    }
    const uint64_t firstPfn = va / kPageSize;
    const uint64_t lastPfn = firstPfn + pageCount - 1u;
    const uint64_t firstSlot = firstPfn / kPtesPerPt;
    const uint64_t lastSlot = lastPfn / kPtesPerPt;
    if (lastSlot - firstSlot + 1u > kMaxPtSegments || lastSlot > UINT32_MAX) {
        result.rangeRejected = true;
        return result;
    }

    uint64_t valueIndex = 0;
    for (uint64_t slot = firstSlot; slot <= lastSlot; ++slot) {
        const uint32_t start = slot == firstSlot ? static_cast<uint32_t>(firstPfn % kPtesPerPt) : 0u;
        const uint32_t count = static_cast<uint32_t>((slot == lastSlot ? lastPfn % kPtesPerPt : kPtesPerPt - 1u) - start + 1u);
        uint64_t pa = 0;
        bool newlyAllocated = false;
        if (!ops.ensurePtPage(ops.cookie, static_cast<uint32_t>(slot), &pa, &newlyAllocated) || !pa) {
            result.failedSegment = tx.segmentCount;
            result.tlbSeqBumpNeeded = tx.anyHardwareSync;
            rollback(ops, tx);
            return result;
        }
        SegmentTx &seg = tx.segments[tx.segmentCount++];
        seg.ptSlot = static_cast<uint32_t>(slot);
        seg.ptPa = pa;
        seg.startPte = start;
        seg.pteCount = count;
        seg.newlyAllocated = newlyAllocated;
        for (uint32_t i = 0; i < count; ++i) {
            if (!ops.writePte(ops.cookie, seg.ptSlot, start + i, pteValues[valueIndex])) {
                result.failedSegment = tx.segmentCount - 1u;
                result.tlbSeqBumpNeeded = tx.anyHardwareSync;
                rollback(ops, tx);
                return result;
            }
            ++seg.writtenCount;
            ++valueIndex;
        }
        if (!ops.syncPtPage(ops.cookie, seg.ptSlot, seg.ptPa)) {
            result.failedSegment = tx.segmentCount - 1u;
            result.syncFailed = true;
            tx.anyHardwareSync = true;
            result.tlbSeqBumpNeeded = true;
            rollback(ops, tx);
            return result;
        }
        seg.synced = true;
        tx.anyHardwareSync = true;
    }
    result.ok = true;
    result.tlbSeqBumpNeeded = true;
    return result;
}

}

#endif
