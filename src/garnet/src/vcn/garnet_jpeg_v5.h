#pragma once

#include <stddef.h>
#include <stdint.h>

#include "garnet_vcn_ring.h"
#include "garnet_jpeg_v5_pure.h"

namespace amdgpu::jpeg5 {

struct JpegIbSummary {
    uint64_t bitstreamVa;
    uint32_t bitstreamBytes;
    uint64_t outputVa;
    uint32_t lumaOffset;
    uint32_t chromaOffset;
    uint32_t chromaVOffset;
    uint32_t pitchBytes;
    uint32_t uvPitchBytes;
    bool fcEnabled;
    bool cropEnabled;
};

class JpegRingPackets {
public:
    JpegRingPackets(uint32_t *buffer, size_t capacity) : buffer_(buffer), capacity_(capacity) {}

    size_t size() const { return used_; }
    bool regWrite(uint32_t reg, uint32_t value);
    bool regWait(uint32_t reg, uint32_t mask);
    bool nop();
    bool fence(uint32_t lmiExtRegLo, uint32_t lmiExtRegHi, uint32_t fenceReg,
               uint32_t trapReg, uint64_t fenceVa, uint32_t seq);

private:
    bool append2(uint32_t w0, uint32_t w1);

    uint32_t *buffer_;
    size_t capacity_;
    size_t used_ = 0;
};

/*
 * Validate a VCN 5.0 (RDECODE_JPEG_VER_3) JRBC decode IB fail-closed.
 * Enforces strict register allowlist, soft-reset bracketing, bitstream/output
 * DMA mapping bounds, valid tiling/ROI parameters, completion polls, and stop.
 */
bool validate_jpeg5_ib(const uint32_t *words, size_t count,
                       const amdgpu::vcn5::IbMappings &mappings,
                       JpegIbSummary *summaryOut = nullptr);

/*
 * Copy a user JPEG 5.0 IB into a kernel-private buffer and validate it before
 * hardware dispatch. Returns staged dword count, or 0 on rejection.
 */
size_t stage_jpeg5_ib(const amdgpu::vcn5::IbRange &range,
                      uint32_t *dstWords, size_t capacity,
                      const amdgpu::vcn5::IbMappings &mappings,
                      JpegIbSummary *summaryOut = nullptr);

} // namespace amdgpu::jpeg5
