#pragma once
#include "garnet_submit_pure.h"

namespace rdna4native { namespace s1c {

// Below the first user-mappable VA: users cannot overwrite the kernel-built IB.
constexpr uint64_t kBufferIbVa = 0x1000;
constexpr uint32_t kBufferChunk = 32736; // RADV GFX11+ CP DMA limit, rounded to 32 bytes.
constexpr uint32_t kCpDmaCpSync   = 0x80000000u; // bit 31: CP_SYNC (final packet only)
constexpr uint32_t kCpDmaFillBase = 0x40300000u; // SRC_SEL=DATA (2<<29) | DST_SEL=TC_L2 (3<<20)
constexpr uint32_t kCpDmaCopyBase = 0x60300000u; // SRC_SEL=TC_L2 (3<<29) | DST_SEL=TC_L2 (3<<20)
constexpr uint32_t kCpDmaRawWait  = (1u << 30);  // RAW_WAIT on DW6
// Dedicated kernel clear-PT IB geometry: 64 MiB window fits in 2050 x 32736 B packets
// (14368 dwords = 57472 B <= 64 KiB IB) while aligning to 32 x 2 MiB huge pages.
constexpr uint64_t kClearWindowBytes = 64ull << 20;
constexpr uint32_t kClearIbBytes     = 64u * 1024u;
constexpr uint32_t kClearIbMaxDwords = kClearIbBytes / 4u;

inline bool buffer_address(const VaEnt *maps, uint32_t n, uint32_t handle,
                           uint64_t off, uint64_t len, uint32_t access, uint64_t *va) {
    for (uint32_t i = 0; i < n; ++i) {
        const auto &m = maps[i];
        if (m.handle != handle || (m.flags & access) != access || off < m.off) continue;
        const uint64_t delta = off - m.off;
        if (delta > m.size || len > m.size - delta) continue;
        *va = va_canonicalize(m.start + delta);
        return true;
    }
    return false;
}

inline uint32_t buffer_resolve(const rdna4n_buffer_op &q, bool fill, const VaEnt *maps, uint32_t n,
                               uint64_t srcSize, uint64_t dstSize, uint64_t *src, uint64_t *dst) {
    if (q.flags || q.reserved || !q.length || q.length > RDNA4N_BUFFER_MAX_BYTES ||
        ((q.src_offset | q.dst_offset | q.length) & 3) ||
        q.dst_offset > dstSize || q.length > dstSize - q.dst_offset) return kBadArg;
    if (fill) {
        if (q.src_handle || q.src_offset) return kBadArg;
    } else {
        if (q.pattern || q.src_offset > srcSize || q.length > srcSize - q.src_offset) return kBadArg;
        if (q.src_handle == q.dst_handle &&
            (q.src_offset <= q.dst_offset ? q.dst_offset - q.src_offset : q.src_offset - q.dst_offset) < q.length)
            return kBadArg;
    }
    uint64_t a = 0, b = 0;
    if ((!fill && !buffer_address(maps, n, q.src_handle, q.src_offset, q.length, RDNA4N_VM_PAGE_READABLE, &a)) ||
        !buffer_address(maps, n, q.dst_handle, q.dst_offset, q.length, RDNA4N_VM_PAGE_WRITEABLE, &b)) return kNotPermitted;
    *src = a; *dst = b;
    return kOk;
}

inline uint32_t buffer_build(uint32_t *out, uint32_t cap, uint64_t src, uint64_t dst,
                             uint64_t length, bool fill, uint32_t pattern) {
    if (!length || length > RDNA4N_BUFFER_MAX_BYTES || ((src | dst | length) & 3)) return 0;
    const uint32_t need = 18 + 7 * (uint32_t)((length + kBufferChunk - 1) / kBufferChunk);
    // Pad to eight dwords as required by the native IB parser and CP fetch.
    const uint32_t padded = (need + 7) & ~7u;
    if (cap < padded) return 0;
    uint32_t k = 0;
    auto acquire = [&]() {
        out[k++] = 0xc0065800; out[k++] = 0;
        out[k++] = 0xffffffff; out[k++] = 0xffffff;
        out[k++] = 0; out[k++] = 0; out[k++] = 10;
        out[k++] = 0x1c3f1; // SEQ, GL2 WB/INV, GL1/GLV/GLK/GLM INV/WB, GLI INV.
    };
    acquire();
    for (uint64_t off = 0; off < length;) {
        const uint32_t bytes = length - off > kBufferChunk ? kBufferChunk : (uint32_t)(length - off);
        const bool last = (off + bytes >= length);
        const uint64_t source = fill ? pattern : src + off;
        const uint64_t dest = dst + off;
        out[k++] = 0xc0055000;
        // CP_SYNC only on the final packet; omit RAW_WAIT between disjoint chunks
        // (copies keep RAW_WAIT on the first chunk to guard against prior DMA writes).
        out[k++] = (fill ? kCpDmaFillBase : kCpDmaCopyBase) | (last ? kCpDmaCpSync : 0u);
        out[k++] = (uint32_t)source; out[k++] = (uint32_t)(source >> 32);
        out[k++] = (uint32_t)dest; out[k++] = (uint32_t)(dest >> 32);
        out[k++] = bytes | ((!fill && off == 0) ? kCpDmaRawWait : 0u);
        off += bytes;
    }
    out[k++] = 0xc0004200; out[k++] = 0; // PFP_SYNC_ME after the final CP_SYNC.
    acquire();
    while (k < padded) out[k++] = amdgpu::cp_p3_nop1();
    return k;
}

// Build a large CP_DMA zero-fill IB for up to kClearWindowBytes (64 MiB) in one submit:
// keeps <= 32736 B per packet (GFX11/GFX12 erratum), CP_SYNC on final packet only,
// no RAW_WAIT between non-overlapping fills, followed by PFP_SYNC_ME + GL2 WB/INV.
inline uint32_t buffer_build_zero_ib(uint32_t *out, uint32_t cap, uint64_t dst, uint64_t length) {
    if (!length || length > kClearWindowBytes || ((dst | length) & 3)) return 0;
    const uint32_t packets = (uint32_t)((length + kBufferChunk - 1) / kBufferChunk);
    const uint32_t need = 18u + 7u * packets;
    const uint32_t padded = (need + 7u) & ~7u;
    if (cap < padded || padded > kClearIbMaxDwords) return 0;
    uint32_t k = 0;
    auto acquire = [&]() {
        out[k++] = 0xc0065800u; out[k++] = 0u;
        out[k++] = 0xffffffffu; out[k++] = 0x00ffffffu;
        out[k++] = 0u; out[k++] = 0u; out[k++] = 10u;
        out[k++] = 0x1c3f1u;
    };
    acquire();
    for (uint64_t off = 0; off < length;) {
        const uint32_t bytes = length - off > kBufferChunk ? kBufferChunk : (uint32_t)(length - off);
        const bool last = (off + bytes >= length);
        const uint64_t dest = dst + off;
        out[k++] = 0xc0055000u;
        out[k++] = kCpDmaFillBase | (last ? kCpDmaCpSync : 0u);
        out[k++] = 0u; out[k++] = 0u;
        out[k++] = (uint32_t)dest; out[k++] = (uint32_t)(dest >> 32);
        out[k++] = bytes;
        off += bytes;
    }
    out[k++] = 0xc0004200u; out[k++] = 0u;
    acquire();
    while (k < padded) out[k++] = amdgpu::cp_p3_nop1();
    return k;
}

// Standalone 8-dword ACQUIRE_MEM (SEQ + GL2 WB/INV + GL1/GLV/GLK/GLM/GLI INV) for ReBAR DCC->non-DCC reuse.
inline uint32_t buffer_build_gl2_inv(uint32_t *out, uint32_t cap) {
    if (cap < 8u) return 0u;
    out[0] = 0xc0065800u; out[1] = 0u;
    out[2] = 0xffffffffu; out[3] = 0x00ffffffu;
    out[4] = 0u; out[5] = 0u; out[6] = 10u;
    out[7] = 0x0001c181u; /* GFX12 SEQ_FORWARD|GL2_WB|GL2_INV|GLV_INV|GLK_INV|GLI_INV */
    return 8u;
}

struct BufferBo { uint64_t size; bool live, host; };
struct BufferFlight { uint64_t seq; uint32_t id; };
constexpr bool buffer_reset_loses(BufferFlight flight, uint32_t liveId, uint64_t retired) {
    return flight.id == liveId && liveId != 0 && flight.seq > retired;
}

// Caller holds the session lock throughout; the environment owns only hardware effects.
template <class Env>
uint32_t buffer_run(Env &env, const rdna4n_buffer_op &q, bool fill, uint64_t *seqOut) {
    *seqOut = 0;
    uint32_t rc = env.gate();
    if (rc != kOk) return rc;
    const BufferBo dstBo = env.bo(q.dst_handle);
    const BufferBo srcBo = fill ? BufferBo{0, true, false} : env.bo(q.src_handle);
    if (!dstBo.live || !srcBo.live) return kNotFound;
    if (dstBo.host || srcBo.host) return kNotPermitted;
    uint64_t src = 0, dst = 0;
    rc = buffer_resolve(q, fill, env.maps(), env.map_count(), srcBo.size, dstBo.size, &src, &dst);
    if (rc != kOk) return rc;
    rc = env.idle();
    if (rc != kOk) return rc;
    rc = env.gate();
    if (rc != kOk) return rc;
    rc = env.prepare();
    if (rc != kOk) return rc;
    uint32_t packet[256];
    const uint32_t n = buffer_build(packet, 256, src, dst, q.length, fill, q.pattern);
    if (!n) return kBadArg;
    return env.submit(packet, n, seqOut);
}

} }
