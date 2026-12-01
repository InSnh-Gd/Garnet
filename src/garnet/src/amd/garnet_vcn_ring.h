#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu::vcn5 {

class RingPackets {
public:
    RingPackets(uint32_t *buffer, size_t capacity) : buffer(buffer), capacity(capacity) {}

    size_t size() const { return used; }
    bool regWrite(uint32_t reg, uint32_t value);
    bool regWait(uint32_t reg, uint32_t mask, uint32_t value);
    bool indirectBuffer(uint32_t vmid, uint64_t address, uint32_t dwords);
    bool fence(uint64_t address, uint32_t value);
    bool end();

private:
    bool append(const uint32_t *packet, size_t dwords);

    uint32_t *buffer;
    size_t capacity;
    size_t used = 0;
};

uint64_t retire_fence(uint64_t retired, uint64_t emitted, uint32_t sample);
constexpr size_t kRingFetchDwords = 64;
bool reserve_fetch_block(uint32_t read, uint32_t write, uint32_t ringDwords, uint32_t &offset);
bool build_fence_probe(uint64_t fence, uint32_t sequence, uint32_t (&probe)[kRingFetchDwords]);
struct VcnVmRegs {
    uint32_t contextControl, baseLo, baseHi, startLo, startHi, endLo, endHi;
    uint32_t invalidateSemaphore, invalidateRequest, invalidateAck;
};
size_t build_vcn_vm_prefix(uint32_t vmid, uint64_t rootPa, uint32_t contextControl,
                           const VcnVmRegs &regs, uint32_t (&prefix)[40]);
size_t build_vcn_vm_prefix_trimmed(uint32_t vmid, uint64_t rootPa,
                                   const VcnVmRegs &regs, uint32_t (&prefix)[40]);
bool validate_ib_frames(const uint32_t *words, size_t count, uint32_t engineMask);
using CheckWrite = bool (*)(void *, uint64_t, uint32_t);
bool validate_common_ib(const uint32_t *words, size_t count, CheckWrite checkWrite, void *context);
struct IbRange { uint64_t address; uint32_t bytes; };
struct BatchUsage { uint32_t engines, codecs; };
constexpr uint8_t kDecodeDisabled = 0x40, kEncodeDisabled = 0x80;
bool supports_batch(BatchUsage usage, uint32_t directionDisableMask, uint32_t codecDisableMask);
using ReadIb = bool (*)(void *, uint64_t, uint32_t, uint32_t *);
struct IbMappings {
    ReadIb readIb, readMessage;
    CheckWrite write, readWrite;
    void *context;
    CheckWrite read = nullptr;
};
constexpr uint32_t kValidatedUserEngines = (1u << 1) | (1u << 2) | (1u << 3);
constexpr uint32_t user_submit_mask(uint32_t probedInstances, uint32_t validatedEngines) {
    constexpr uint32_t commonEngine = 1u << 1;
    constexpr uint32_t codecEngines = (1u << 2) | (1u << 3);
    return (validatedEngines & commonEngine) && (validatedEngines & codecEngines) ? probedInstances : 0;
}
constexpr size_t kVp9TableBytes = 2560;
constexpr size_t kVp9TableWords = kVp9TableBytes / sizeof(uint32_t);
struct Vp9ProbStaging {
    uint32_t *words;
    uint64_t va;
    bool used;
};
size_t stage_video_ibs(const IbRange *ranges, size_t rangeCount, uint32_t *words, size_t capacity,
                       uint64_t sealedVa, uint32_t engineMask, const IbMappings &mappings, BatchUsage &usage,
                       size_t *tailWordOut = nullptr, Vp9ProbStaging *vp9Prob = nullptr);
constexpr size_t kProbeIbDwords = 64;
constexpr size_t kProbeMessageDwords = 14;
bool stage_decode_session(uint32_t *ib, size_t count, uint32_t (&message)[kProbeMessageDwords], uint64_t sealedAddress,
                          ReadIb readMessage, CheckWrite checkContext, void *context);
bool validate_session_probe(bool encode, bool close, uint64_t scratch, size_t scratchBytes,
                            const uint32_t *ib, size_t count, const uint32_t (&message)[kProbeMessageDwords]);
size_t build_session_probe(bool encode, bool close, uint64_t scratch,
                           uint32_t (&ib)[kProbeIbDwords], uint32_t (&message)[kProbeMessageDwords]);

} // namespace amdgpu::vcn5
