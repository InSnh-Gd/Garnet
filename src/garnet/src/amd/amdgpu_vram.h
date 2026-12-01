// VERBATIM from lemonade-sdk/mac-amdgpu (MIT) dext/amdgpu/amdgpu_vram.h @ 3bdeed2 — platform-independent; keep in sync, do not fork.
//
//  amdgpu_vram.h — Allocator for the visible VRAM aperture (BAR0-LOW).
//
//  v0.1.27 upgrade: from "top-down bump, no free" to a first-fit
//  free-list allocator that actually supports free()/coalesce. Used
//  by per-client BO allocation (`MacAMDGPUMethodBOAlloc`) where BOs
//  ship and ship-back across the client lifetime — a no-free bump
//  leaked the whole 232 MB window after the first ~256 BOs were
//  cycled.
//
//  Apple Silicon + TB5 specifics still apply:
//    - On our R9700 setup BAR0 (framebuffer aperture) maps the LOW
//      256 MB of VRAM; allocations from this allocator are guaranteed
//      to live inside that BAR0-mapped window (the allocator is pinned
//      to [vram_start + 24 MB, vram_start + visible_vram_size) by
//      gmc_vram_alloc_init).
//    - PSP-reserved hardcoded slots (fwPri / ring / cmd / fence / TMR /
//      fwBuf) occupy [0..24 MB] of VRAM and are NOT served by this
//      allocator — they're managed at fixed offsets by psp_v14_0.cpp.
//
//  Class name kept as `VRAMBumpAllocator` for source-compat with the
//  pre-existing GMCContext::vram_alloc field and the RLC clear-state
//  setup path (the only in-dext caller pre-v0.1.27). Both the API
//  surface (alloc / free / init / bytes_used / bytes_free) and the
//  return shape (VRAMAllocation { gpu_va, cpu_ptr, size, alignment })
//  are unchanged.
//
//  Algorithm notes:
//    - Singly-linked list of [offset, size) FREE ranges, sorted by
//      offset. The list lives in a fixed-capacity pool of nodes (no
//      kernel allocations in the alloc/free hot path).
//    - First-fit. RDNA4 driver bringup BO sets are tiny (< 1024 BOs)
//      and short-lived; first-fit's O(n) scan is fine.
//    - Coalesce on free: merge with the previous and next free node
//      if adjacent in offset space.
//    - Single-threaded by construction: DriverKit external-method
//      dispatch is serialised per IOService, so a per-client allocator
//      sees no concurrent callers.
//

#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <string.h>
#else
#include <cstdlib>
#include <cstring>
#endif

namespace amdgpu {

struct VRAMAllocation {
    uint64_t gpu_va;     // GPU-side bus address
    void    *cpu_ptr;    // CPU-side pointer (nullptr if BAR2 not mapped in-dext)
    uint64_t size;
    uint64_t alignment;
};

//
// First-fit free-list allocator over a [base, base+size) range.
// Backed by a dynamically grown heap node table with an O(1) intrusive free-slot
// stack so fragmented workloads with 16384+ BOs never exhaust the pool or leak
// ranges on free(), while keeping sizeof(VRAMBumpAllocator) compact for stack
// and embedded contexts.
//
class VRAMBumpAllocator {
public:
    VRAMBumpAllocator() = default;
    ~VRAMBumpAllocator() { destroy(); }
    VRAMBumpAllocator(const VRAMBumpAllocator &) = delete;
    VRAMBumpAllocator &operator=(const VRAMBumpAllocator &) = delete;

    void destroy() {
        if (m_pool != nullptr && m_capacity > 0u) {
            free_nodes(m_pool, static_cast<size_t>(m_capacity) * sizeof(FreeNode));
        }
        m_pool        = nullptr;
        m_capacity    = 0u;
        m_head        = kInvalid;
        m_freeHead    = kInvalid;
        m_inited      = false;
        m_base        = 0;
        m_size        = 0;
        m_bytes_used  = 0;
        m_alloc_count = 0;
        m_cpu_base    = nullptr;
    }

    void reset() { destroy(); }

    void init(uint64_t base, uint64_t size, void *cpu_base = nullptr) {
        if (size == 0) {
            destroy();
            m_base     = base;
            m_cpu_base = static_cast<uint8_t *>(cpu_base);
            return;
        }
        m_base        = base;
        m_size        = size;
        m_cpu_base    = static_cast<uint8_t *>(cpu_base);
        m_bytes_used  = 0;
        m_alloc_count = 0;
        m_head        = kInvalid;
        m_inited      = false;
        if (m_pool == nullptr && !grow_pool()) return;
        for (uint32_t i = 0; i < m_capacity; i++) {
            m_pool[i].offset = 0;
            m_pool[i].length = 0;
            m_pool[i].next   = (i + 1u < m_capacity) ? (i + 1u) : kInvalid;
            m_pool[i]._pad   = 0;
        }
        m_freeHead = 0u;
        // Single initial free range covering the whole allocator.
        const uint32_t root = pool_take();
        if (root == kInvalid) return;
        m_pool[root].offset = 0;
        m_pool[root].length = size;
        m_pool[root].next   = kInvalid;
        m_head   = root;
        m_inited = true;
    }

    bool is_inited() const { return m_inited; }
    uint64_t base() const { return m_base; }
    uint64_t size() const { return m_size; }
    uint64_t bytes_used() const { return m_bytes_used; }
    uint64_t bytes_free() const { return m_size - m_bytes_used; }
    uint32_t alloc_count() const { return m_alloc_count; }
    uint32_t node_capacity() const { return m_capacity; }

    // Allocate. alignment must be a power of two (we coerce up to
    // 16 KiB to keep page granularity consistent across exports).
    bool alloc(uint64_t bytes, uint64_t alignment, VRAMAllocation *out) {
        if (!m_inited || bytes == 0 || out == nullptr) return false;
        if (alignment < 16384) alignment = 16384;
        // Round size up to alignment to keep neighbouring allocs aligned
        // too. Free coalesce will eat the slop on release.
        if (bytes > ~0ull - (alignment - 1)) return false;
        const uint64_t rounded = (bytes + alignment - 1) & ~(alignment - 1);

        // First-fit walk (re-index m_pool after pool_take in case grow_pool reallocates).
        uint32_t prev = kInvalid;
        uint32_t cur  = m_head;
        while (cur != kInvalid) {
            const uint64_t nOffset = m_pool[cur].offset;
            const uint64_t nLength = m_pool[cur].length;
            const uint32_t nNext   = m_pool[cur].next;
            const uint64_t start_abs = m_base + nOffset;
            if (start_abs > ~0ull - (alignment - 1)) return false;
            const uint64_t aligned_abs = (start_abs + alignment - 1) &
                                         ~(alignment - 1);
            const uint64_t pad = aligned_abs - start_abs;
            if (nLength >= pad && nLength - pad >= rounded) {
                const uint64_t alloc_offset = nOffset + pad;
                if (pad == 0 && nLength == rounded) {
                    if (prev == kInvalid) m_head = nNext;
                    else m_pool[prev].next = nNext;
                    pool_release(cur);
                } else if (pad == 0) {
                    m_pool[cur].offset = nOffset + rounded;
                    m_pool[cur].length = nLength - rounded;
                } else if (nLength == pad + rounded) {
                    m_pool[cur].length = pad;
                } else {
                    const uint32_t tail = pool_take();
                    if (tail == kInvalid) return false;
                    m_pool[tail].offset = alloc_offset + rounded;
                    m_pool[tail].length = nLength - pad - rounded;
                    m_pool[tail].next   = nNext;
                    m_pool[cur].length  = pad;
                    m_pool[cur].next    = tail;
                }
                m_bytes_used += rounded;
                m_alloc_count++;

                out->gpu_va    = m_base + alloc_offset;
                out->size      = rounded;
                out->alignment = alignment;
                out->cpu_ptr   = (m_cpu_base != nullptr)
                                    ? (m_cpu_base + alloc_offset)
                                    : nullptr;
                return true;
            }
            prev = cur;
            cur  = nNext;
        }
        return false;  // OOM
    }

    // Carve an exact [gpu_va, gpu_va + bytes) range if wholly free (16 KiB aligned).
    // Fails closed if any byte is already allocated, out of bounds, or overflows.
    bool alloc_at(uint64_t gpu_va, uint64_t bytes, VRAMAllocation *out) {
        if (!m_inited || bytes == 0 || out == nullptr) return false;
        if ((gpu_va & 16383ull) != 0 || (bytes & 16383ull) != 0) return false;
        if (gpu_va < m_base) return false;
        const uint64_t off = gpu_va - m_base;
        if (off > m_size || bytes > m_size - off) return false;

        uint32_t prev = kInvalid;
        uint32_t cur  = m_head;
        while (cur != kInvalid) {
            const uint64_t nOffset = m_pool[cur].offset;
            const uint64_t nLength = m_pool[cur].length;
            const uint32_t nNext   = m_pool[cur].next;
            if (off >= nOffset && (off - nOffset) <= nLength && bytes <= nLength - (off - nOffset)) {
                const uint64_t pad = off - nOffset;
                if (pad == 0 && nLength == bytes) {
                    if (prev == kInvalid) m_head = nNext;
                    else m_pool[prev].next = nNext;
                    pool_release(cur);
                } else if (pad == 0) {
                    m_pool[cur].offset = nOffset + bytes;
                    m_pool[cur].length = nLength - bytes;
                } else if (nLength - pad == bytes) {
                    m_pool[cur].length = pad;
                } else {
                    const uint32_t tail = pool_take();
                    if (tail == kInvalid) return false;
                    m_pool[tail].offset = off + bytes;
                    m_pool[tail].length = nLength - pad - bytes;
                    m_pool[tail].next   = nNext;
                    m_pool[cur].length  = pad;
                    m_pool[cur].next    = tail;
                }
                m_bytes_used += bytes;
                m_alloc_count++;
                out->gpu_va    = gpu_va;
                out->size      = bytes;
                out->alignment = 16384ull;
                out->cpu_ptr   = (m_cpu_base != nullptr) ? (m_cpu_base + off) : nullptr;
                return true;
            }
            if (nOffset > off) break;
            prev = cur;
            cur  = nNext;
        }
        return false;
    }

    // Free and coalesce with adjacent free ranges; dynamically grows the node pool if needed.
    void free(const VRAMAllocation &a) {
        if (!m_inited || a.size == 0) return;
        if (a.gpu_va < m_base || a.gpu_va - m_base > m_size || a.size > m_size - (a.gpu_va - m_base)) {
            return;  // not ours
        }
        const uint64_t offset = a.gpu_va - m_base;
        const uint64_t length = a.size;
        uint32_t prev = kInvalid;
        uint32_t cur  = m_head;
        while (cur != kInvalid && m_pool[cur].offset < offset) {
            prev = cur;
            cur  = m_pool[cur].next;
        }
        bool merged_prev = false;
        if (prev != kInvalid &&
            m_pool[prev].offset + m_pool[prev].length == offset) {
            m_pool[prev].length += length;
            merged_prev = true;
        }
        if (cur != kInvalid &&
            offset + length == m_pool[cur].offset) {
            if (merged_prev) {
                m_pool[prev].length += m_pool[cur].length;
                m_pool[prev].next    = m_pool[cur].next;
                pool_release(cur);
            } else {
                m_pool[cur].offset = offset;
                m_pool[cur].length += length;
            }
        } else if (!merged_prev) {
            const uint32_t fresh = pool_take();
            if (fresh == kInvalid) return;
            m_pool[fresh].offset = offset;
            m_pool[fresh].length = length;
            m_pool[fresh].next   = cur;
            if (prev == kInvalid) m_head = fresh;
            else                  m_pool[prev].next = fresh;
        }
        m_bytes_used = (m_bytes_used >= length) ? (m_bytes_used - length) : 0ull;
        if (m_alloc_count > 0) m_alloc_count--;
    }

private:
    static constexpr uint32_t kInitialCapacity = 256u;
    static constexpr uint32_t kMaxCapacity     = 65536u;
    static constexpr uint32_t kInvalid         = 0xFFFFFFFFu;

    struct FreeNode {
        uint64_t offset;
        uint64_t length;
        uint32_t next;
        uint32_t _pad;
    };

    static FreeNode *alloc_nodes(size_t bytes) {
#ifdef KERNEL
        return static_cast<FreeNode *>(IOMalloc(static_cast<vm_size_t>(bytes)));
#else
        return static_cast<FreeNode *>(std::malloc(bytes));
#endif
    }

    static void free_nodes(FreeNode *p, size_t bytes) {
#ifdef KERNEL
        IOFree(p, static_cast<vm_size_t>(bytes));
#else
        (void)bytes;
        std::free(p);
#endif
    }

    bool grow_pool() {
        const uint32_t newCap = (m_capacity == 0u) ? kInitialCapacity
                              : (m_capacity < kMaxCapacity ? m_capacity * 2u : 0u);
        if (newCap == 0u || newCap > kMaxCapacity) return false;
        const size_t newBytes = static_cast<size_t>(newCap) * sizeof(FreeNode);
        FreeNode *nextPool = alloc_nodes(newBytes);
        if (nextPool == nullptr) return false;
        if (m_pool != nullptr && m_capacity > 0u) {
#ifdef KERNEL
            memcpy(nextPool, m_pool, static_cast<size_t>(m_capacity) * sizeof(FreeNode));
#else
            std::memcpy(nextPool, m_pool, static_cast<size_t>(m_capacity) * sizeof(FreeNode));
#endif
            free_nodes(m_pool, static_cast<size_t>(m_capacity) * sizeof(FreeNode));
        }
        for (uint32_t i = m_capacity; i + 1u < newCap; i++) {
            nextPool[i].offset = 0;
            nextPool[i].length = 0;
            nextPool[i].next   = i + 1u;
            nextPool[i]._pad   = 0;
        }
        nextPool[newCap - 1u].offset = 0;
        nextPool[newCap - 1u].length = 0;
        nextPool[newCap - 1u].next   = m_freeHead;
        nextPool[newCap - 1u]._pad   = 0;
        m_freeHead = m_capacity;
        m_pool     = nextPool;
        m_capacity = newCap;
        return true;
    }

    uint32_t pool_take() {
        if (m_freeHead == kInvalid && !grow_pool()) return kInvalid;
        const uint32_t idx = m_freeHead;
        m_freeHead = m_pool[idx].next;
        m_pool[idx].next   = kInvalid;
        m_pool[idx].offset = 0;
        m_pool[idx].length = 0;
        return idx;
    }

    void pool_release(uint32_t idx) {
        if (idx >= m_capacity) return;
        m_pool[idx].offset = 0;
        m_pool[idx].length = 0;
        m_pool[idx].next   = m_freeHead;
        m_freeHead = idx;
    }

    uint64_t  m_base        = 0;
    uint64_t  m_size        = 0;
    uint64_t  m_bytes_used  = 0;
    uint8_t  *m_cpu_base    = nullptr;
    FreeNode *m_pool        = nullptr;
    uint32_t  m_alloc_count = 0;
    uint32_t  m_head        = kInvalid;
    uint32_t  m_freeHead    = kInvalid;
    uint32_t  m_capacity    = 0u;
    bool      m_inited      = false;
};

static_assert(sizeof(VRAMBumpAllocator) < 128, "VRAMBumpAllocator must stay compact for stack and embedded use");

} // namespace amdgpu
