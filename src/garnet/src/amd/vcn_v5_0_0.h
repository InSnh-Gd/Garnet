#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu::vcn5 {

constexpr uint32_t kVcpuStackBytes = 128 * 1024;
constexpr uint32_t kVcpuContextBytes = 512 * 1024;
constexpr uint32_t kFwSharedBytes = 4096;
constexpr uint32_t kDpgSramBytes = 512;
constexpr uint32_t kRingBytes = 16384;
constexpr uint32_t kProbeScratchBytes = 128 * 1024;
constexpr uint32_t kProbePageTableBytes = 4 * 4096;
constexpr uint32_t kVramBytes = kVcpuStackBytes + kVcpuContextBytes + kFwSharedBytes + kRingBytes +
                                2 * 4096 + kProbeScratchBytes + kProbePageTableBytes;
constexpr uint8_t kQueueReset = 1;
constexpr uint8_t kQueueHoldOff = 2;

struct VramLayout {
    uint64_t shared, ring, sram, fence, probeIb, probeScratch, probePageTable;
};

struct FwShared {
    uint32_t present;
    uint8_t reserved[12];
    uint8_t queueEnabled, queueMode;
};

bool make_vram_layout(uint64_t stack, uint64_t bytes, VramLayout &out);
FwShared make_fw_shared();

struct RegisterWrite { uint32_t reg, value; };
struct MemoryWindows { RegisterWrite writes[17]; };
MemoryWindows memory_windows(uint64_t stack, uint64_t shared, uint32_t addrConfig,
                             uint64_t firmware, uint32_t firmwareBytes);

struct StaticPgStep { uint32_t config, mask, status; };
constexpr uint32_t kStaticPgSteps = 4;
StaticPgStep static_pg_step(bool on, uint32_t step);

class IdleGate {
public:
    void arm(uint64_t deadline) { expires = deadline; }
    void cancel() { expires = 0; }
    uint64_t deadline() const { return expires; }
    bool ready(uint64_t now, uint64_t retired, uint64_t emitted) const {
        return expires && now >= expires && retired == emitted;
    }

private:
    uint64_t expires = 0;
};

size_t build_dpg_image(uint32_t videoBaseDword, uint64_t stack, uint64_t shared,
                       uint32_t addrConfig, uint32_t (&image)[kDpgSramBytes / sizeof(uint32_t)]);

} // namespace amdgpu::vcn5
