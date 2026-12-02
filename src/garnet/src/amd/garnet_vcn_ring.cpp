#include "garnet_vcn_ring.h"
#include "GarnetNativeABI.h"
#include "amdgpu_field_defs.h"
#include "garnet_native_boot_pure.h"
#include "vcn_v5_0_0.h"

#ifdef KERNEL
#include "amdgpu_log.h"
#define VCN_STAGE_LOG(...) AMDGPU_LOG("vcn-stage", __VA_ARGS__)
#else
#define VCN_STAGE_LOG(...) ((void)0)
#endif

namespace amdgpu::vcn5 {
namespace {

enum Command : uint32_t { End = 1, IndirectBuffer = 2, Fence = 3, Trap = 4, RegWrite = 0xb, RegWait = 0xc };
constexpr uint32_t kEngineInfo = 0x30000001;
constexpr uint32_t kSignature = 0x30000002;
constexpr size_t kFrameHeaderWords = 4;

} // namespace

bool RingPackets::append(const uint32_t *packet, size_t dwords) {
    if (dwords > capacity - used) return false;
    for (size_t index = 0; index < dwords; ++index) buffer[used + index] = packet[index];
    used += dwords;
    return true;
}

bool RingPackets::regWrite(uint32_t reg, uint32_t value) {
    if (reg > UINT32_MAX / 4) return false;
    const uint32_t packet[] = {RegWrite, reg * 4, value};
    return append(packet, 3);
}

bool RingPackets::regWait(uint32_t reg, uint32_t mask, uint32_t value) {
    if (reg > UINT32_MAX / 4) return false;
    const uint32_t packet[] = {RegWait, reg * 4, mask, value};
    return append(packet, 4);
}

bool RingPackets::indirectBuffer(uint32_t vmid, uint64_t address, uint32_t dwords) {
    if ((vmid != 0 && vmid < 8) || vmid > 15 || !address || (address & 3u) || !dwords)
        return false;
    const uint32_t packet[] = {IndirectBuffer, vmid, static_cast<uint32_t>(address),
                               static_cast<uint32_t>(address >> 32), dwords};
    return append(packet, 5);
}

bool RingPackets::fence(uint64_t address, uint32_t value) {
    if (!address || (address & 3u)) return false;
    const uint32_t packet[] = {Fence, static_cast<uint32_t>(address),
                               static_cast<uint32_t>(address >> 32), value, Trap};
    return append(packet, 5);
}

bool RingPackets::end() {
    const uint32_t packet = End;
    return append(&packet, 1);
}

uint64_t retire_fence(uint64_t retired, uint64_t emitted, uint32_t sample) {
    if (emitted < retired || emitted - retired >= (1ull << 31)) return retired;
    const uint32_t advance = sample - static_cast<uint32_t>(retired);
    return advance <= emitted - retired ? retired + advance : retired;
}

bool reserve_fetch_block(uint32_t read, uint32_t write, uint32_t ringDwords, uint32_t &offset) {
    if (read == UINT32_MAX || ringDwords <= kRingFetchDwords || (ringDwords & (ringDwords - 1)) ||
        (write & (kRingFetchDwords - 1))) return false;
    const uint32_t mask = ringDwords - 1;
    if (((read - write - 1) & mask) < kRingFetchDwords) return false;
    offset = write & mask;
    return true;
}

bool build_fence_probe(uint64_t fence, uint32_t sequence, uint32_t (&probe)[kRingFetchDwords]) {
    RingPackets packets(probe, kRingFetchDwords);
    if (!packets.fence(fence, sequence) || !packets.end()) return false;
    for (size_t index = packets.size(); index < kRingFetchDwords; ++index) probe[index] = 0;
    return true;
}

size_t build_vcn_vm_prefix(uint32_t vmid, uint64_t rootPa, uint32_t contextControl,
                           const VcnVmRegs &regs, uint32_t (&prefix)[40]) {
    using namespace rdna4native;
    if (!vmid_ok(vmid) || !rootPa || (rootPa & ~kPdeAddrMask) || contextControl == UINT32_MAX) return 0;

    RingPackets packets(prefix, sizeof(prefix) / sizeof(prefix[0]));
    constexpr uint64_t lastPfn = kMaxPfn - 1;
    const uint64_t root = pde_encode(rootPa);
    const uint32_t vmidBit = 1u << vmid;
    const uint32_t request = vmidBit | MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PTES_MASK |
        MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE0_MASK | MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE1_MASK |
        MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE2_MASK | MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L1_PTES_MASK;
    if (!packets.regWait(regs.invalidateSemaphore, 1, 1) ||
        !packets.regWrite(regs.contextControl, cntl_native(contextControl)) ||
        !packets.regWrite(regs.baseLo, static_cast<uint32_t>(root)) ||
        !packets.regWrite(regs.baseHi, static_cast<uint32_t>(root >> 32)) ||
        !packets.regWrite(regs.startLo, 0) || !packets.regWrite(regs.startHi, 0) ||
        !packets.regWrite(regs.endLo, static_cast<uint32_t>(lastPfn)) ||
        !packets.regWrite(regs.endHi, static_cast<uint32_t>(lastPfn >> 32)) ||
        !packets.regWrite(regs.invalidateRequest, request) ||
        !packets.regWait(regs.invalidateAck, vmidBit, vmidBit) ||
        !packets.regWrite(regs.invalidateSemaphore, 0) ||
        !packets.regWait(regs.baseLo, UINT32_MAX, static_cast<uint32_t>(root))) return 0;
    return packets.size();
}

size_t build_vcn_vm_prefix_trimmed(uint32_t vmid, uint64_t rootPa,
                                   const VcnVmRegs &regs, uint32_t (&prefix)[40]) {
    using namespace rdna4native;
    if (!vmid_ok(vmid) || !rootPa || (rootPa & ~kPdeAddrMask)) return 0;

    RingPackets packets(prefix, sizeof(prefix) / sizeof(prefix[0]));
    const uint64_t root = pde_encode(rootPa);
    const uint32_t vmidBit = 1u << vmid;
    const uint32_t request = vmidBit | MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PTES_MASK |
        MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE0_MASK | MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE1_MASK |
        MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE2_MASK | MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L1_PTES_MASK;
    if (!packets.regWait(regs.invalidateSemaphore, 1, 1) ||
        !packets.regWrite(regs.baseLo, static_cast<uint32_t>(root)) ||
        !packets.regWrite(regs.baseHi, static_cast<uint32_t>(root >> 32)) ||
        !packets.regWrite(regs.invalidateRequest, request) ||
        !packets.regWait(regs.invalidateAck, vmidBit, vmidBit) ||
        !packets.regWrite(regs.invalidateSemaphore, 0) ||
        !packets.regWait(regs.baseLo, UINT32_MAX, static_cast<uint32_t>(root))) return 0;
    return packets.size();
}

bool validate_ib_frames(const uint32_t *words, size_t count, uint32_t engineMask) {
    if (!words || !count) return false;
    while (count >= kFrameHeaderWords) {
        const bool signedFrame = words[1] == kSignature;
        uint32_t checksum = 0, signedWords = 0;
        if (signedFrame) {
            if (words[0] != 16 || count < 2 * kFrameHeaderWords) return false;
            checksum = words[2];
            signedWords = words[3];
            words += kFrameHeaderWords;
            count -= kFrameHeaderWords;
        }
        if (words[0] != 16 || words[1] != kEngineInfo || words[2] < 1 || words[2] > 3 ||
            !(engineMask & (1u << words[2])) || (words[3] & 3)) return false;
        const size_t frameWords = words[3] / sizeof(uint32_t);
        if (frameWords < kFrameHeaderWords + 2 || frameWords > count) return false;
        if (signedFrame) {
            if (signedWords != frameWords) return false;
            uint32_t sum = 0;
            for (size_t word = 0; word < frameWords; ++word) sum += words[word];
            if (sum != checksum) return false;
        }

        size_t offset = kFrameHeaderWords;
        while (offset < frameWords) {
            const uint32_t bytes = words[offset];
            if (bytes < 8 || (bytes & 3) || bytes / sizeof(uint32_t) > frameWords - offset) return false;
            const uint32_t opcode = words[offset + 1];
            if (opcode == kEngineInfo || opcode == kSignature) return false;
            offset += bytes / sizeof(uint32_t);
        }
        words += frameWords;
        count -= frameWords;
    }
    return count == 0;
}

bool validate_common_ib(const uint32_t *words, size_t count, CheckWrite checkWrite, void *context) {
    if (!validate_ib_frames(words, count, 1u << 1)) return false;
    while (count) {
        if (words[1] != kEngineInfo) return false;
        const size_t frameWords = words[3] / sizeof(uint32_t);
        for (size_t offset = kFrameHeaderWords; offset < frameWords;) {
            const uint32_t bytes = words[offset];
            const uint32_t opcode = words[offset + 1];
            const uint32_t writeBytes = opcode == 0x33000001 && bytes == 20 ? 4 :
                                        opcode == 0x31000001 && bytes == 16 ? 8 : 0;
            if (!writeBytes) return false;
            const uint64_t address = uint64_t{words[offset + 2]} | (uint64_t{words[offset + 3]} << 32);
            if ((address & (writeBytes - 1)) || !checkWrite(context, address, writeBytes)) return false;
            offset += bytes / sizeof(uint32_t);
        }
        words += frameWords;
        count -= frameWords;
    }
    return true;
}

static bool validate_slice_header(const uint32_t *packet, uint32_t bytes, uint32_t standard) {
    if (bytes != 200) return false;
    bool ended = false;
    uint32_t copiedBits = 0;
    for (size_t i = 0; i < 16; ++i) {
        const uint32_t inst = packet[18 + 2 * i];
        const uint32_t bits = packet[19 + 2 * i];
        if (ended) {
            if (inst || bits) return false;
            continue;
        }
        if (inst == 0) {
            if (bits) return false;
            ended = true;
        } else if (inst == 1) {
            if (!bits || bits > 512 - copiedBits) return false;
            copiedBits += bits;
        } else if (standard == 0 && inst >= 0x00010000u && inst <= 0x00010007u) {
            if (bits) return false;
        } else if (standard == 1 && inst >= 0x00020000u && inst <= 0x00020001u) {
            if (bits) return false;
        } else {
            return false;
        }
    }
    return ended;
}

static bool validate_av1_bs_instructions(const uint32_t *packet, uint32_t bytes) {
    const size_t totalWords = bytes / sizeof(uint32_t);
    if (totalWords < 4) return false;
    bool ended = false;
    for (size_t sub = 2; sub < totalWords;) {
        if (ended || totalWords - sub < 2) return false;
        const uint32_t subBytes = packet[sub];
        const uint32_t inst = packet[sub + 1];
        if (subBytes < 8 || (subBytes & 3u) || subBytes / sizeof(uint32_t) > totalWords - sub) return false;
        if (inst == 0) {
            if (subBytes != 8) return false;
            ended = true;
        } else if (inst == 1) {
            if (subBytes < 12) return false;
            const uint32_t bits = packet[sub + 2];
            if (!bits || bits > 4096 || subBytes != 12u + ((bits + 31u) / 32u) * 4u) return false;
        } else if (inst == 2) {
            if (subBytes != 12 || packet[sub + 2] < 1 || packet[sub + 2] > 3) return false;
        } else if (inst >= 3 && inst <= 0xe) {
            if (subBytes != 8) return false;
        } else {
            return false;
        }
        sub += subBytes / sizeof(uint32_t);
    }
    return ended;
}

static bool validate_encode_ib(const uint32_t *words, size_t count, const IbMappings &mappings, uint32_t &codecs) {
    constexpr size_t firstCommand = 15;
    constexpr uint32_t kMaxRecon = 34;
    constexpr uint32_t kAv1SdbBytes = 947200;
    constexpr uint32_t kAv1CdfDefaultBytes = 81920;
    constexpr uint32_t kAv1CdfCtxBytes = 22528;
    constexpr uint32_t kAv1CdefCtxBytes = 64 * 8 * 3;
    constexpr uint32_t kMetaBaseBytes = 1024;
    constexpr uint32_t kFeedbackDataBytes = 14 * sizeof(uint32_t);
    constexpr uint32_t kStatsBytes = 14 * sizeof(uint32_t);

    if (count < firstCommand + 2 || words[3] != count * sizeof(uint32_t) || !validate_ib_frames(words, count, 1u << 2) ||
        words[4] != 24 || words[5] != 1 || words[6] != 0x1000a || words[9] ||
        words[10] != 20 || words[11] != 2 || words[12] != (count - 10) * sizeof(uint32_t) || words[14] > 1) {
        VCN_STAGE_LOG("encode: header rejected count %zu w6 %#x w14 %u", count, count > 6 ? words[6] : 0u,
                      count > 14 ? words[14] : 0u);
        return false;
    }
    const uint32_t feedbackAllowed = words[14];
    const uint64_t sessionVa = (uint64_t{words[7]} << 32) | words[8];
    if ((sessionVa & 255u) || !mappings.readWrite(mappings.context, sessionVa, 128 * 1024)) {
        VCN_STAGE_LOG("encode: session va %#llx rejected", (unsigned long long)sessionVa);
        return false;
    }

    bool seenSessionInit = false, hasEncodeOp = false;
    uint32_t standard = 0, codedW = 0, codedH = 0, padW = 0, padH = 0;

    bool seenInputFmt = false, inputIsRgb = false;
    uint32_t inputBitDepth = 0;
    bool seenOutputFmt = false;
    uint32_t outputBitDepth = 0;

    bool seenEncParams = false;
    uint32_t encPicType = 0, allowedMaxBs = 0, inLumaPitch = 0, inChromaPitch = 0, reconIdx = 0;
    uint64_t inLumaVa = 0, inChromaVa = 0;

    bool seenCodecParams = false;
    bool seenH264SpecMisc = false;
    uint32_t h264BPicEnabled = 0;
    bool hevcHasL1List = false;
    uint32_t hevcNumL0 = 0, hevcNumL1 = 0, hevcLsmIdx = 0;
    uint32_t hevcLsmList[2] {}, hevcLsmEntry[2] {};
    uint32_t h264NumL0 = 0, h264NumL1 = 0;
    uint32_t h264LsmList[2] {}, h264LsmIdx[2] {};
    uint32_t av1RefFrames[7] {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    uint32_t av1Lsm[2] {UINT32_MAX, UINT32_MAX};
    uint64_t requiredRefMask = 0;

    const uint32_t *ctxPacket = nullptr;
    bool seenBitstream = false;
    uint64_t bsVa = 0;
    uint32_t bsSize = 0;

    bool seenFeedback = false;
    uint64_t fbVa = 0;
    bool seenStats = false;
    uint64_t statsVa = 0;

    bool seenQpMap = false;
    uint64_t qpMapVa = 0;

    bool seenCdfDefault = false;
    uint64_t cdfDefaultVa = 0;

    for (size_t offset = firstCommand; offset < count;) {
        const auto *packet = words + offset;
        const uint32_t bytes = packet[0];
        const uint32_t op = packet[1];
        switch (op) {
        case 0x03: {
            if (bytes != 48 || packet[2] > 2 || !packet[3] || !packet[4] ||
                packet[3] > (packet[2] == 1 ? 4096u : 8192u) || packet[4] > (packet[2] == 1 ? 4096u : 4352u) ||
                packet[5] >= packet[3] || packet[6] >= packet[4]) return false;
            for (size_t word = 7; word < 12; ++word)
                if (packet[word]) return false;
            if (seenSessionInit) return false;
            seenSessionInit = true;
            standard = packet[2];
            codedW = packet[3];
            codedH = packet[4];
            padW = packet[5];
            padH = packet[6];
            constexpr uint32_t standards[] = {RDNA4N_VIDEO_DISABLE_HEVC, RDNA4N_VIDEO_DISABLE_AVC, RDNA4N_VIDEO_DISABLE_AV1};
            codecs |= standards[standard];
            break;
        }
        case 0x04:
            if (bytes != 16 || !packet[2] || packet[2] > 4 || packet[2] != packet[3]) return false;
            break;
        case 0x05:
            if (bytes != 12 || packet[2] >= 4) return false;
            break;
        case 0x06:
            if (bytes != 16 || (packet[2] != 0 && packet[2] != 2 && packet[2] != 3) || packet[3] > 64) return false;
            break;
        case 0x07:
            if (bytes != 40 || !packet[4] || !packet[5]) return false;
            break;
        case 0x08:
            if (bytes != 72 || packet[17] != UINT32_MAX || packet[14] > 1 || packet[15] > 1 || packet[16] > 1) return false;
            for (size_t word = 2; word < 11; ++word)
                if (packet[word] > 255) return false;
            break;
        case 0x09:
            if (bytes != 28 || packet[2] || packet[3] || packet[4] || packet[5] || packet[6]) return false;
            break;
        case 0x0b:
            if (!seenSessionInit || standard > 1 || !validate_slice_header(packet, bytes, standard)) return false;
            break;
        case 0x0c: {
            if (bytes != 36 || seenInputFmt) return false;
            const uint32_t vol = packet[2], space = packet[3], range = packet[4], sub = packet[5], loc = packet[6];
            const uint32_t depth = packet[7], pack = packet[8];
            if ((vol != 0 && vol != 514) || space > 1 || range != 0 || sub > 1 || loc != 0 || depth > 1) return false;
            if (space == 0) {
                if (sub != 0 || (depth == 0 ? pack != 0 : pack != 1)) return false;
            } else {
                if (sub != 1) return false;
                if (depth == 0 ? (pack != 4 && pack != 7) : (pack != 5 && pack != 8)) return false;
            }
            seenInputFmt = true;
            inputIsRgb = (space == 1);
            inputBitDepth = depth;
            break;
        }
        case 0x0d: {
            if (bytes != 28 || seenOutputFmt) return false;
            const uint32_t vol = packet[2], range = packet[3], sub = packet[4], loc = packet[5], depth = packet[6];
            if ((vol != 0 && vol != 514) || range > 1 || sub != 0 || loc > 1 || depth > 1) return false;
            if (seenSessionInit && standard == 1 && depth != 0) return false;
            seenOutputFmt = true;
            outputBitDepth = depth;
            break;
        }
        case 0x0f: {
            if (bytes != 48 || seenEncParams || packet[2] > 3 || !packet[3] || packet[10] > 4 || packet[11] >= kMaxRecon)
                return false;
            seenEncParams = true;
            encPicType = packet[2];
            allowedMaxBs = packet[3];
            inLumaVa = (uint64_t{packet[4]} << 32) | packet[5];
            inChromaVa = (uint64_t{packet[6]} << 32) | packet[7];
            inLumaPitch = packet[8];
            inChromaPitch = packet[9];
            reconIdx = packet[11];
            break;
        }
        case 0x10:
            if (bytes != 20 || packet[2] > 2 || (packet[2] == 0 && (packet[3] || packet[4]))) return false;
            break;
        case 0x11:
            if (bytes != 4124 || ctxPacket) return false;
            ctxPacket = packet;
            break;
        case 0x12:
            if (bytes != 28 || seenBitstream || packet[2] != 0 || !packet[5] || packet[6] != 0) return false;
            seenBitstream = true;
            bsVa = (uint64_t{packet[3]} << 32) | packet[4];
            bsSize = packet[5];
            break;
        case 0x14: {
            if (bytes != 24 || seenQpMap) return false;
            const uint32_t mode = packet[2];
            const uint64_t va = (uint64_t{packet[3]} << 32) | packet[4];
            if (mode == 0) {
                if (va || packet[5]) return false;
            } else if (mode == 1) {
                if (packet[5]) return false;
                if (va) qpMapVa = va;
            } else {
                return false;
            }
            seenQpMap = true;
            break;
        }
        case 0x15:
            if (bytes != 28 || seenFeedback || packet[2] != 0 || packet[5] != 16 || packet[6] != kFeedbackDataBytes)
                return false;
            seenFeedback = true;
            fbVa = (uint64_t{packet[3]} << 32) | packet[4];
            break;
        case 0x18:
            if (bytes != 12 || (packet[2] != 0 && packet[2] != 1000)) return false;
            break;
        case 0x19:
            if (bytes != 20 || !seenSessionInit || standard != 2 || seenCdfDefault || packet[2] > 1) return false;
            seenCdfDefault = true;
            cdfDefaultVa = (uint64_t{packet[3]} << 32) | packet[4];
            break;
        case 0x1a:
            if (bytes != 20 || seenStats || packet[2] != 1) return false;
            seenStats = true;
            statsVa = (uint64_t{packet[3]} << 32) | packet[4];
            break;
        case 0x00100001:
            if (!seenSessionInit || standard != 0 || bytes != 20 || (packet[2] != 0 && packet[2] != 2) ||
                !packet[3] || !packet[4]) return false;
            break;
        case 0x00100002:
            if (!seenSessionInit || standard != 0 || bytes != 48 || packet[2] > 3 || packet[3] > 1 ||
                packet[4] > 1 || packet[5] > 1 || packet[6] > 1 || packet[7] != 1 || packet[8] != 1 ||
                packet[9] > 1 || packet[10] != 0 || packet[11] > 1) return false;
            break;
        case 0x00100003:
            if (!seenSessionInit || standard != 0 || bytes != 36 || packet[2] > 1 || packet[3] > 1 || packet[8] > 1)
                return false;
            break;
        case 0x00100004: {
            if (!seenSessionInit || standard != 0 || seenCodecParams) return false;
            if (bytes == 76) {
                if (packet[17] > 15 || packet[18] > 15) return false;
                for (uint32_t i = 0; i < packet[17]; ++i) {
                    if (packet[2 + i] >= kMaxRecon) return false;
                    requiredRefMask |= 1ull << packet[2 + i];
                }
                hevcHasL1List = false;
                hevcNumL0 = packet[17];
                hevcNumL1 = 0;
                hevcLsmIdx = packet[18];
            } else if (bytes == 152) {
                if (packet[17] > 15 || packet[33] > 15 ||
                    packet[34] > 1 || packet[35] >= 15 || packet[36] > 1 || packet[37] >= 15) {
                    return false;
                }
                for (uint32_t i = 0; i < packet[17]; ++i) {
                    if (packet[2 + i] >= kMaxRecon) return false;
                    requiredRefMask |= 1ull << packet[2 + i];
                }
                for (uint32_t i = 0; i < packet[33]; ++i) {
                    if (packet[18 + i] >= kMaxRecon) return false;
                    requiredRefMask |= 1ull << packet[18 + i];
                }
                hevcHasL1List = true;
                hevcNumL0 = packet[17];
                hevcNumL1 = packet[33];
                hevcLsmList[0] = packet[34];
                hevcLsmEntry[0] = packet[35];
                hevcLsmList[1] = packet[36];
                hevcLsmEntry[1] = packet[37];
            } else {
                return false;
            }
            seenCodecParams = true;
            break;
        }
        case 0x00100005: {
            if (!seenSessionInit || standard != 0 || bytes < 20) return false;
            const uint32_t n = packet[2];
            if (!n || n > 32 || bytes != (3u + 2u * n) * sizeof(uint32_t)) return false;
            for (uint32_t i = 0; i < n; ++i)
                if (packet[4 + 2 * i] > 1) return false;
            break;
        }
        case 0x00200001:
            if (!seenSessionInit || standard != 1 || bytes != 16 || (packet[2] != 0 && packet[2] != 2) || !packet[3])
                return false;
            break;
        case 0x00200002:
            if (!seenSessionInit || standard != 1 || bytes != 48 || packet[2] > 1 || packet[3] > 1 || packet[4] > 2 ||
                packet[5] > 1 || packet[6] != 1 || packet[7] != 1 || packet[10] > 1 || packet[11] > 2) return false;
            seenH264SpecMisc = true;
            h264BPicEnabled = packet[10];
            break;
        case 0x00200003: {
            if (!seenSessionInit || standard != 1 || bytes != 308 || seenCodecParams ||
                packet[2] != 0 || packet[4] > 1 || packet[5] > 1 || packet[6] != 0 ||
                packet[39] > 32 || packet[72] > 32 ||
                packet[73] > 1 || packet[74] > 31 || packet[75] > 1 || packet[76] > 31) return false;
            for (uint32_t i = 0; i < packet[39]; ++i) {
                if (packet[7 + i] >= kMaxRecon) return false;
                requiredRefMask |= 1ull << packet[7 + i];
            }
            for (uint32_t i = 0; i < packet[72]; ++i) {
                if (packet[40 + i] >= kMaxRecon) return false;
                requiredRefMask |= 1ull << packet[40 + i];
            }
            h264NumL0 = packet[39];
            h264NumL1 = packet[72];
            h264LsmList[0] = packet[73];
            h264LsmIdx[0] = packet[74];
            h264LsmList[1] = packet[75];
            h264LsmIdx[1] = packet[76];
            seenCodecParams = true;
            break;
        }
        case 0x00200004:
            if (!seenSessionInit || standard != 1 || bytes != 28 || packet[2] > 2) return false;
            break;
        case 0x00200005: {
            if (!seenSessionInit || standard != 1 || bytes < 16) return false;
            const uint32_t n = packet[2];
            if (!n || n > 32 || bytes != (3u + n) * sizeof(uint32_t)) return false;
            break;
        }
        case 0x00300001:
            if (!seenSessionInit || standard != 2 || bytes != 200 || packet[2] > 1 ||
                (packet[3] != 0 && packet[3] != 0x10 && packet[3] != 0x30) || packet[4] > 1 ||
                packet[39] != 0 || packet[40] > 1 || packet[41] > 1 || packet[42] > 1 ||
                packet[48] != 0 || packet[49] != 0) return false;
            break;
        case 0x00300002: {
            if (!seenSessionInit || standard != 2 || bytes != 360) return false;
            const uint32_t cols = packet[2], rows = packet[3], ngroups = packet[22];
            if (!cols || cols > 2 || !rows || rows > 16 || !ngroups || ngroups > 32 ||
                (packet[87] != 1 && packet[87] != 2) || packet[88] >= cols * rows || packet[89] > 3) return false;
            break;
        }
        case 0x00300003:
            if (!seenSessionInit || standard != 2 || !validate_av1_bs_instructions(packet, bytes)) return false;
            break;
        case 0x00300004: {
            if (!seenSessionInit || standard != 2 || bytes != 48 || seenCodecParams) return false;
            for (uint32_t i = 0; i < 7; ++i) {
                av1RefFrames[i] = packet[2 + i];
                if (packet[2 + i] != UINT32_MAX) {
                    if (packet[2 + i] >= kMaxRecon) return false;
                    requiredRefMask |= 1ull << packet[2 + i];
                }
            }
            if ((packet[9] != UINT32_MAX && packet[9] >= 7) || (packet[10] != UINT32_MAX && packet[10] >= 7))
                return false;
            av1Lsm[0] = packet[9];
            av1Lsm[1] = packet[10];
            seenCodecParams = true;
            break;
        }
        case 0x01000003:
            if (bytes != 8 || hasEncodeOp) return false;
            hasEncodeOp = true;
            break;
        case 0x01000001:
        case 0x01000002:
        case 0x01000004:
        case 0x01000005:
        case 0x01000006:
        case 0x01000007:
        case 0x01000008:
        case 0x01000009:
            if (bytes != 8) return false;
            break;
        default:
            VCN_STAGE_LOG("encode: unknown opcode %#x bytes %u", op, bytes);
            return false;
        }
        offset += bytes / sizeof(uint32_t);
    }

    if (!hasEncodeOp) {
        if (feedbackAllowed || seenEncParams || seenCodecParams || ctxPacket || seenBitstream ||
            seenFeedback || seenStats || seenQpMap || seenCdfDefault || seenInputFmt || seenOutputFmt)
            return false;
        return true;
    }

    if (!seenSessionInit || !seenEncParams || !seenCodecParams || !ctxPacket || !seenBitstream ||
        !seenFeedback || !seenInputFmt || !seenOutputFmt || (standard == 2 && !seenCdfDefault) ||
        feedbackAllowed != 1 || !mappings.read || !mappings.write) {
        VCN_STAGE_LOG("encode: missing frame pkt si=%d ep=%d cp=%d ctx=%d bs=%d fb=%d if=%d of=%d cdf=%d fba=%u",
                      (int)seenSessionInit, (int)seenEncParams, (int)seenCodecParams, ctxPacket != nullptr,
                      (int)seenBitstream, (int)seenFeedback, (int)seenInputFmt, (int)seenOutputFmt,
                      (int)seenCdfDefault, feedbackAllowed);
        return false;
    }

    // Picture-type / reference-list / B-slice consistency checks across HEVC, H.264, and AV1.
    const bool reconAliasesRef = (requiredRefMask & (1ull << reconIdx)) != 0ull;
    if (standard == 0) {
        if (hevcHasL1List) {
            for (uint32_t k = 0; k < 2; ++k) {
                const uint32_t listCount = (hevcLsmList[k] == 0u) ? hevcNumL0 : hevcNumL1;
                if (hevcLsmEntry[k] != 0u && hevcLsmEntry[k] >= listCount) return false;
            }
        }
        if (encPicType == 0u) {
            if (!hevcHasL1List || hevcNumL0 < 1u || hevcNumL1 < 1u || reconAliasesRef ||
                hevcLsmList[0] == hevcLsmList[1]) {
                VCN_STAGE_LOG("encode: HEVC B-slice rejected hasL1=%d l0=%u l1=%u alias=%d",
                              (int)hevcHasL1List, hevcNumL0, hevcNumL1, (int)reconAliasesRef);
                return false;
            }
            for (uint32_t k = 0; k < 2; ++k) {
                const uint32_t listCount = (hevcLsmList[k] == 0u) ? hevcNumL0 : hevcNumL1;
                if (hevcLsmEntry[k] >= listCount) return false;
            }
        } else if (encPicType == 2u) {
            if (hevcNumL0 != 0u || hevcNumL1 != 0u) return false;
            if (!hevcHasL1List && hevcLsmIdx != 0u) return false;
            if (hevcHasL1List && (hevcLsmEntry[0] != 0u || hevcLsmEntry[1] != 0u)) return false;
        } else {
            if (hevcNumL0 < 1u || hevcNumL1 != 0u || reconAliasesRef) return false;
            if (!hevcHasL1List && hevcLsmIdx >= hevcNumL0) return false;
            if (hevcHasL1List && (hevcLsmList[0] != 0u || hevcLsmEntry[0] >= hevcNumL0)) return false;
        }
    } else if (standard == 1) {
        for (uint32_t k = 0; k < 2; ++k) {
            const uint32_t listCount = (h264LsmList[k] == 0u) ? h264NumL0 : h264NumL1;
            if (h264LsmIdx[k] != 0u && h264LsmIdx[k] >= listCount) return false;
        }
        if (encPicType == 0u) {
            if (!seenH264SpecMisc || h264BPicEnabled != 1u || h264NumL0 < 1u || h264NumL1 < 1u || reconAliasesRef) {
                VCN_STAGE_LOG("encode: H.264 B-slice rejected spec=%d ben=%u l0=%u l1=%u alias=%d",
                              (int)seenH264SpecMisc, h264BPicEnabled, h264NumL0, h264NumL1, (int)reconAliasesRef);
                return false;
            }
        } else if (encPicType == 2u) {
            if (h264NumL0 != 0u || h264NumL1 != 0u) return false;
        } else {
            if (h264NumL0 < 1u || h264NumL1 != 0u || reconAliasesRef) return false;
        }
    } else {
        for (uint32_t k = 0; k < 2; ++k) {
            if (av1Lsm[k] != UINT32_MAX && av1RefFrames[av1Lsm[k]] == UINT32_MAX) return false;
        }
        if (encPicType == 0u) {
            if (av1Lsm[0] == UINT32_MAX || av1Lsm[1] == UINT32_MAX || av1Lsm[0] == av1Lsm[1] || reconAliasesRef) {
                VCN_STAGE_LOG("encode: AV1 compound/B frame rejected lsm=%u/%u alias=%d",
                              av1Lsm[0], av1Lsm[1], (int)reconAliasesRef);
                return false;
            }
        } else if (encPicType == 2u) {
            if (av1Lsm[0] != UINT32_MAX || av1Lsm[1] != UINT32_MAX || requiredRefMask != 0ull) return false;
        } else {
            if (av1Lsm[0] == UINT32_MAX || av1Lsm[1] != UINT32_MAX || reconAliasesRef) return false;
        }
    }

    const uint32_t picW = codedW - padW;
    const uint32_t picH = codedH - padH;

    // Bitstream, feedback, optional stats, optional AV1 CDF, optional QP map
    if (!bsVa || (bsVa & 3u) || allowedMaxBs > bsSize || !mappings.write(mappings.context, bsVa, bsSize)) {
        VCN_STAGE_LOG("encode: bitstream va %#llx size %u max %u rejected", (unsigned long long)bsVa, bsSize, allowedMaxBs);
        return false;
    }
    if (!fbVa || (fbVa & 3u) || !mappings.write(mappings.context, fbVa, kFeedbackDataBytes)) {
        VCN_STAGE_LOG("encode: feedback va %#llx rejected", (unsigned long long)fbVa);
        return false;
    }
    if (seenStats && (!statsVa || (statsVa & 3u) || !mappings.write(mappings.context, statsVa, kStatsBytes))) {
        VCN_STAGE_LOG("encode: stats va %#llx rejected", (unsigned long long)statsVa);
        return false;
    }
    if (seenCdfDefault && (!cdfDefaultVa || (cdfDefaultVa & 255u) ||
                           !mappings.read(mappings.context, cdfDefaultVa, kAv1CdfDefaultBytes))) {
        VCN_STAGE_LOG("encode: av1 cdf va %#llx rejected", (unsigned long long)cdfDefaultVa);
        return false;
    }
    if (qpMapVa) {
        const uint32_t unit = (standard == 1) ? 16u : 64u;
        const uint32_t mw = (((codedW + unit - 1u) / unit) + 1u) & ~1u;
        const uint32_t mh = (codedH + unit - 1u) / unit;
        const uint64_t qpBytes = uint64_t{mw} * mh * sizeof(int16_t);
        if ((qpMapVa & 3u) || !qpBytes || qpBytes > UINT32_MAX ||
            !mappings.read(mappings.context, qpMapVa, static_cast<uint32_t>(qpBytes))) {
            VCN_STAGE_LOG("encode: qpmap va %#llx bytes %llu rejected", (unsigned long long)qpMapVa,
                          (unsigned long long)qpBytes);
            return false;
        }
    }

    // Input picture planes
    const uint32_t inSampleBytes = inputBitDepth ? 2u : 1u;
    const uint32_t inLumaElem = inputIsRgb ? 4u : inSampleBytes;
    if (!inLumaVa || (inLumaVa & 3u) || inLumaPitch < picW || inLumaPitch > 65536) return false;
    const uint64_t inLumaBytes = uint64_t{inLumaPitch} * picH * inLumaElem;
    if (inLumaBytes > UINT32_MAX || !mappings.read(mappings.context, inLumaVa, static_cast<uint32_t>(inLumaBytes))) {
        VCN_STAGE_LOG("encode: input luma va %#llx pitch %u h %u bytes %llu rejected",
                      (unsigned long long)inLumaVa, inLumaPitch, picH, (unsigned long long)inLumaBytes);
        return false;
    }
    if (inputIsRgb) {
        if (inChromaVa || inChromaPitch) return false;
    } else {
        if (!inChromaVa || (inChromaVa & 3u) || inChromaPitch < (picW + 1u) / 2u || inChromaPitch > 32768)
            return false;
        const uint64_t inChromaBytes = uint64_t{inChromaPitch} * 2u * ((picH + 1u) / 2u) * inSampleBytes;
        if (inChromaBytes > UINT32_MAX ||
            !mappings.read(mappings.context, inChromaVa, static_cast<uint32_t>(inChromaBytes))) {
            VCN_STAGE_LOG("encode: input chroma va %#llx pitch %u h %u bytes %llu rejected",
                          (unsigned long long)inChromaVa, inChromaPitch, picH, (unsigned long long)inChromaBytes);
            return false;
        }
    }

    // VCN 5 encode context buffer (DPB reconstructed slots + optional AV1 SDB context)
    const uint64_t ctxVa = (uint64_t{ctxPacket[2]} << 32) | ctxPacket[3];
    const uint32_t numRecon = ctxPacket[4];
    if (!numRecon || numRecon > kMaxRecon) return false;
    if (standard == 2) {
        if (!ctxVa || (ctxVa & 255u) || !mappings.readWrite(mappings.context, ctxVa, kAv1SdbBytes)) {
            VCN_STAGE_LOG("encode: av1 ctx va %#llx rejected", (unsigned long long)ctxVa);
            return false;
        }
    } else if (ctxVa) {
        return false;
    }
    // Pre-encode slots (34 * 15 dwords) and trailing 6 reserved dwords must be zero
    for (size_t w = 5 + kMaxRecon * 15; w < 1031; ++w)
        if (ctxPacket[w]) return false;

    const uint32_t dpbSampleBytes = outputBitDepth ? 2u : 1u;
    const uint32_t dpbAlignedW = (picW + 63u) & ~63u;
    const uint32_t dpbAlignedH = (picH + 63u) & ~63u;
    const uint32_t minDpbPitch = (dpbAlignedW + 255u) & ~255u;
    const uint32_t minDpbH = dpbAlignedH < 256u ? 256u : dpbAlignedH;
    uint32_t minMetaRaw = kMetaBaseBytes;
    if (standard == 1) {
        const uint32_t collocBytes = ((((dpbAlignedW / 16u) + 63u) & ~63u) / 2u) * (dpbAlignedH / 16u);
        minMetaRaw += collocBytes;
    } else if (standard == 2) {
        minMetaRaw += kAv1CdfCtxBytes + kAv1CdefCtxBytes;
    }
    const uint32_t minMetaBytes = (minMetaRaw + 255u) & ~255u;

    uint64_t boundReconMask = 0;
    for (uint32_t i = 0; i < kMaxRecon; ++i) {
        const uint32_t *s = ctxPacket + 5 + i * 15;
        bool allZero = true;
        for (size_t k = 0; k < 15; ++k)
            if (s[k]) { allZero = false; break; }
        if (allZero) continue;
        if (i >= numRecon) return false;
        if (s[6] || s[7] || s[8] || s[9] != 1u ||
            s[12] != kMetaBaseBytes || s[13] != kMetaBaseBytes + kAv1CdfCtxBytes || s[14] != 0)
            return false;
        const uint64_t lumaVa = (uint64_t{s[0]} << 32) | s[1];
        const uint32_t lumaPitch = s[2];
        const uint64_t chromaVa = (uint64_t{s[3]} << 32) | s[4];
        const uint32_t chromaPitch = s[5];
        const uint64_t fcbVa = (uint64_t{s[10]} << 32) | s[11];
        if (!lumaVa || (lumaVa & 255u) || !chromaVa || (chromaVa & 255u) || !fcbVa || (fcbVa & 255u) ||
            lumaPitch < minDpbPitch || (lumaPitch & 255u) || lumaPitch > 65536 || chromaPitch != lumaPitch / 2u ||
            chromaVa <= lumaVa || fcbVa <= chromaVa)
            return false;
        const uint64_t baseLuma = ((uint64_t{lumaPitch} * minDpbH) + 255ull) & ~255ull;
        const uint64_t baseChroma = ((baseLuma / 2ull) + 255ull) & ~255ull;
        const uint64_t minLumaBytes = baseLuma * dpbSampleBytes;
        const uint64_t minChromaBytes = baseChroma * dpbSampleBytes;
        const uint64_t actualLuma = chromaVa - lumaVa;
        const uint64_t actualChroma = fcbVa - chromaVa;
        if (actualLuma < minLumaBytes || actualLuma > (256ull << 20) ||
            actualChroma < minChromaBytes || actualChroma > (256ull << 20) ||
            !mappings.readWrite(mappings.context, lumaVa, static_cast<uint32_t>(actualLuma)) ||
            !mappings.readWrite(mappings.context, chromaVa, static_cast<uint32_t>(actualChroma)) ||
            !mappings.readWrite(mappings.context, fcbVa, minMetaBytes)) {
            VCN_STAGE_LOG("encode: dpb slot %u va %#llx/%#llx/%#llx bytes %llu/%llu/%u rejected",
                          i, (unsigned long long)lumaVa, (unsigned long long)chromaVa, (unsigned long long)fcbVa,
                          (unsigned long long)actualLuma, (unsigned long long)actualChroma, minMetaBytes);
            return false;
        }
        boundReconMask |= 1ull << i;
    }

    const uint64_t neededSlots = requiredRefMask | (1ull << reconIdx);
    if ((neededSlots & ~boundReconMask) != 0) {
        VCN_STAGE_LOG("encode: unbound dpb slots need %#llx bound %#llx",
                      (unsigned long long)neededSlots, (unsigned long long)boundReconMask);
        return false;
    }
    return true;
}

constexpr uint32_t kDecodeSessionFlag = 0x100000;
constexpr uint32_t kDecodeScalingFrame = kDecodeSessionFlag | 0xa0d;
constexpr uint32_t kDecodeProbabilityFrame = kDecodeSessionFlag | 0x180d;
constexpr uint32_t kDecodeAv1Tier3Frame = kDecodeProbabilityFrame | 0x200000;
constexpr uint32_t kAvcMessageBytes = 1552, kHevcMessageBytes = 724, kVp9MessageBytes = 548, kAv1MessageBytes = 4012;
constexpr uint32_t kAv1Tier3MessageBytes = kAv1MessageBytes - 184;
constexpr uint32_t kAv1TableBytes = 20736;
constexpr uint32_t kAv1ContextBytes = 36688896;
constexpr uint32_t kAv1SkipReferenceUpdate = 1u << 30;

static uint32_t decode_codec_bit(uint32_t streamType) {
    switch (streamType) {
    case 7: return RDNA4N_VIDEO_DISABLE_AVC;
    case 0x10: return RDNA4N_VIDEO_DISABLE_HEVC;
    case 0x11: return RDNA4N_VIDEO_DISABLE_VP9;
    case 0x13: return RDNA4N_VIDEO_DISABLE_AV1;
    default: return 0;
    }
}

static bool validate_av1_tiles(const uint32_t *codec, uint32_t bitstreamBytes, uint32_t width, uint32_t height) {
    const auto *fields = reinterpret_cast<const uint8_t *>(codec);
    const uint32_t cols = fields[45], rows = fields[46];
    const uint32_t tiles = cols * rows;
    const uint32_t superblock = fields[17] ? 128 : 64;
    if (!cols || !rows || cols > 64 || rows > 64 || tiles > 256 || codec[52 / 4] != 0xff ||
        codec[56 / 4] >= tiles) return false;
    const auto validateAxis = [superblock](const uint32_t *starts, uint32_t count, uint32_t extent) {
        if (starts[0] || starts[count] != (extent + superblock - 1) / superblock) return false;
        for (uint32_t index = 0; index < count; ++index)
            if (starts[index] >= starts[index + 1]) return false;
        return true;
    };
    if (!validateAxis(codec + 60 / 4, cols, width) || !validateAxis(codec + 320 / 4, rows, height)) return false;
    const auto *tileInfo = codec + 1528 / 4;
    uint32_t end = codec[1172 / 4];
    for (uint32_t index = 0; index < tiles; ++index) {
        const uint32_t offset = tileInfo[2 * index], size = tileInfo[2 * index + 1];
        if (offset < end || offset > bitstreamBytes || !size || size > bitstreamBytes - offset) return false;
        end = offset + size;
    }
    for (uint32_t index = tiles; index < 256; ++index)
        if (tileInfo[2 * index] || tileInfo[2 * index + 1]) return false;
    return true;
}

static bool validate_av1_grain(const uint8_t *grain, uint32_t bitDepth) {
    if (!grain[0]) return true;
    if (grain[0] != 1 || grain[72] < 8 || grain[72] > 11 || grain[73] > 3 || grain[148] < 6 || grain[148] > 9 ||
        grain[158] > 1 || grain[159] > 1 || grain[160] != bitDepth || grain[161] > 1 || grain[162] > 3) return false;
    const auto validatePoints = [](const uint8_t *points, uint32_t limit) {
        const uint32_t count = points[2 * limit];
        if (count > limit) return false;
        for (uint32_t index = 1; index < count; ++index)
            if (points[2 * index] <= points[2 * (index - 1)]) return false;
        return true;
    };
    return validatePoints(grain + 1, 14) && validatePoints(grain + 30, 10) && validatePoints(grain + 51, 10);
}

static bool validate_av1_codec(const uint32_t *codec, const uint32_t *decode) {
    const auto *fields = reinterpret_cast<const uint8_t *>(codec);
    const uint32_t bitDepth = fields[658], denominator = fields[600];
    const uint32_t maxWidth = codec[580 / 4], maxHeight = codec[584 / 4];
    const uint32_t width = decode[2], height = decode[3], scaledWidth = codec[588 / 4];
    if (fields[12] != (bitDepth == 4 ? 2 : 0) || fields[13] || fields[14] > 3 || fields[15] > 7 ||
        fields[17] > 1 || (codec[0] & 0x40u) || fields[49] != 1 || fields[601] > 8 ||
        (bitDepth != 0 && bitDepth != 2 && bitDepth != 4) || fields[659] != bitDepth ||
        fields[996] != (bitDepth != 0) || fields[997] != (bitDepth != 0) || fields[998] || fields[999] ||
        maxWidth < width || maxWidth > 8192 || maxHeight < height || maxHeight > 4352 ||
        codec[592 / 4] != height || codec[596 / 4] != width || denominator < 8 || denominator > 16 ||
        scaledWidth != (width * 8 + denominator / 2) / denominator || !scaledWidth ||
        fields[925] > 3 || fields[1000] > 1 || fields[1001] > 7 || fields[1003] > 1 || codec[3580 / 4]) return false;
    for (uint32_t index = 0; index < 8; ++index) {
        if (codec[612 / 4 + index] || codec[1176 / 4 + index * 11] > 3) return false;
    }
    for (uint32_t index = 0; index < 3; ++index)
        if (fields[990 + index] > 3 || fields[993 + index] > 3) return false;
    return validate_av1_tiles(codec, decode[4], scaledWidth, height) && validate_av1_grain(fields + 1004, bitDepth);
}

static bool validate_av1_tier3(const uint32_t *frame, size_t frameWords, uint32_t currentSlot,
                               uint32_t sampleBytes, const uint32_t *codec, const uint32_t *decode,
                               const IbMappings &mappings,
                               uint32_t &mappedSlots) {
    constexpr size_t headerWords = 43, referenceWords = 16;
    if (frameWords < headerWords || frame[40] != 0xc || frame[39] != (frameWords - 39) * sizeof(uint32_t) ||
        frame[41] != frame[39] - 8 || frame[42] > 9 || frameWords != headerWords + frame[42] * referenceWords)
        return false;
    const auto *refs = frame + headerWords;
    if (frame[42] && (decode[18] != refs[1] || decode[19] != refs[2] || decode[41] != refs[6])) return false;
    for (uint32_t index = 0; index < frame[42]; ++index) {
        const uint32_t *ref = refs + index * referenceWords;
        if (ref[0] > 8 || (mappedSlots & (1u << ref[0]))) return false;
        for (size_t word = 11; word < referenceWords; ++word)
            if (ref[word]) return false;
        const uint64_t lumaVa = (uint64_t{ref[4]} << 32) | ref[5];
        const uint64_t chromaVa = (uint64_t{ref[9]} << 32) | ref[10];
        const uint32_t width = codec[580 / 4], height = codec[584 / 4];
        if (ref[1] < width || ref[1] > 65536 || ref[1] % 16 ||
            ref[2] < height || ref[2] % (16 / sampleBytes) ||
            ref[6] < (width + 1) / 2 || ref[6] > 32768 || ref[6] % (16 / sampleBytes) ||
            ref[7] < (height + 1) / 2 || ref[7] % 8 ||
            uint64_t{ref[1]} * ref[2] * sampleBytes != ref[3] ||
            uint64_t{ref[6]} * ref[7] * (2 * sampleBytes) != ref[8] ||
            (lumaVa & 255u) || (chromaVa & 255u) ||
            (lumaVa <= chromaVa ? chromaVa - lumaVa < ref[3] : lumaVa - chromaVa < ref[8])) return false;
        const auto checkPlane = ref[0] == currentSlot ? mappings.readWrite : mappings.read;
        if (!checkPlane(mappings.context, lumaVa, ref[3]) || !checkPlane(mappings.context, chromaVa, ref[8])) return false;
        mappedSlots |= 1u << ref[0];
    }
    return true;
}

static bool validate_tier2_dpb(const uint32_t *dpb, const uint32_t *decode, uint32_t sampleBytes,
                               uint32_t referenceCount, const uint8_t *referenceSlots, bool probability,
                               bool hevc, const IbMappings &mappings) {
    const uint32_t width = decode[2], height = decode[3];
    if (dpb[0] || dpb[1] != decode[18] || dpb[2] != decode[19] || dpb[4] != decode[41] ||
        dpb[1] < width || dpb[1] > 65536 || dpb[2] < height || dpb[4] < (width + 1) / 2 || dpb[4] > 32768 ||
        dpb[5] < (height + 1) / 2 || uint64_t{dpb[1]} * dpb[2] * sampleBytes > dpb[3] ||
        uint64_t{dpb[4]} * 2 * dpb[5] * sampleBytes > dpb[6] || dpb[3] > UINT32_MAX - dpb[6]) return false;
    const uint32_t dpbBytes = dpb[3] + dpb[6];
    const uint64_t current = (uint64_t{dpb[9]} << 32) | dpb[8];
    if ((current & 255u) || !mappings.readWrite(mappings.context, current, dpbBytes)) return false;
    for (size_t index = 0; index < 16; ++index) {
        const uint64_t reference = (uint64_t{dpb[26 + index]} << 32) | dpb[10 + index];
        const bool required = index < referenceCount &&
            (probability ? reference != 0 : !hevc || referenceSlots[index] != 0x7f);
        if (required) {
            if (!reference || (reference & 255u) || !mappings.read(mappings.context, reference, dpbBytes)) return false;
        } else if (reference) {
            return false;
        }
    }
    return true;
}

static bool stage_decode_frame(uint32_t *frame, size_t frameWords, uint32_t *message, uint32_t messageBytes,
                               size_t descriptorBytes, uint64_t sealedAddress, const IbMappings &mappings,
                               uint32_t &codecs, Vp9ProbStaging *vp9Prob) {
    const uint32_t frameFlags = frame[6];
    const bool tier3 = frameFlags == kDecodeAv1Tier3Frame;
    const bool probability = tier3 || frameFlags == kDecodeProbabilityFrame;
    const size_t tableAddressWord = probability ? 23 : 27;
    if (frame[0] != 16 || frame[4] != 140 || frame[5] != 1 || (!probability && frameFlags != kDecodeScalingFrame) ||
        (!tier3 && frameWords != 39)) {
        VCN_STAGE_LOG("decode: header rejected %#x %#x %#x %#x", frame[0], frame[4], frame[5], frame[6]);
        return false;
    }
    for (size_t word = 9; word < 39; word += 2)
        if (word != 11 && word != 13 && word != 15 && word != 17 && word != tableAddressWord && (frame[word] || frame[word + 1])) {
            VCN_STAGE_LOG("decode: address word %zu nonzero %#x %#x", word, frame[word], frame[word + 1]);
            return false;
        }
    const auto address = [frame](size_t word) { return (uint64_t{frame[word]} << 32) | frame[word + 1]; };
    const uint64_t messageVa = address(7);
    if (tier3 ? messageBytes != kAv1Tier3MessageBytes :
        probability ? messageBytes != kVp9MessageBytes && messageBytes != kAv1MessageBytes :
                      messageBytes != kAvcMessageBytes && messageBytes != kHevcMessageBytes)
        return false;
    const bool av1 = tier3 || messageBytes == kAv1MessageBytes, vp9 = messageBytes == kVp9MessageBytes;
    const bool hevc = messageBytes == kHevcMessageBytes;
    if (vp9 && (!vp9Prob || !vp9Prob->words || (vp9Prob->va & 255u) || vp9Prob->used)) return false;
    const uint32_t tableOffset = (messageBytes + 255u) & ~255u;
    const uint32_t tableBytes = av1 ? kAv1TableBytes : vp9 ? static_cast<uint32_t>(kVp9TableBytes) : hevc ? 992 : 224;
    if ((vp9 ? messageBytes : tableOffset + tableBytes) > descriptorBytes) return false;
    if (!mappings.readMessage(mappings.context, messageVa, messageBytes, message) ||
        message[0] != 40 || message[1] != messageBytes || message[2] != (tier3 ? 2u : 3u) ||
        message[3] != 1 || !message[4] || message[5]) {
        VCN_STAGE_LOG("decode: message header %#x %#x %#x %#x %#x %#x rejected", message[0], message[1], message[2],
                      message[3], message[4], message[5]);
        return false;
    }
    const uint32_t decodeOffset = tier3 ? 56 : 72, codecOffset = tier3 ? 244 : 428;
    const uint32_t indices[] = {2, decodeOffset, 188, 0, av1 ? 0x11u : vp9 ? 0xeu : hevc ? 0xdu : 6u,
                                codecOffset, messageBytes - codecOffset, 0, 0x10, 260, 168, 0};
    for (size_t index = 0; index < (tier3 ? 8u : 12u); ++index)
        if (message[6 + index] != indices[index]) {
            VCN_STAGE_LOG("decode: message index %zu %#x != %#x", index, message[6 + index], indices[index]);
            return false;
        }

    const uint32_t *decode = message + decodeOffset / 4;
    const uint32_t *dpb = message + 260 / 4;
    const uint32_t *codecWords = message + codecOffset / 4;
    const auto *codec = reinterpret_cast<const uint8_t *>(codecWords);
    const uint32_t width = decode[2], height = decode[3];
    if (decode[0] != (av1 ? 0x13u : vp9 ? 0x11u : hevc ? 0x10u : 7u) ||
        (decode[1] & ~0x80u) != (tier3 ? 0x200u : 1u) ||
        !width || width > (messageBytes == kAvcMessageBytes ? 4096u : 8192u) ||
        !height || height > (messageBytes == kAvcMessageBytes ? 4096u : 4352u) ||
        decode[10] != kProbeScratchBytes || decode[17] != (frameFlags & ~kDecodeSessionFlag) ||
        decode[21] > 4u || decode[22] != 3 || decode[28] > 4u ||
        decode[29] != 3 || decode[40] != 1) {
        VCN_STAGE_LOG("decode: hdr %#x %#x %ux%u | d10 %#x d17 %#x d21 %#x d22 %#x d28 %#x d29 %#x d40 %#x",
                      decode[0], decode[1], decode[2], decode[3], decode[10], decode[17], decode[21], decode[22],
                      decode[28], decode[29], decode[40]);
        VCN_STAGE_LOG("decode: fields %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x",
                      decode[4], decode[5], decode[6], decode[7], decode[8], decode[9], decode[11], decode[12],
                      decode[18], decode[19], decode[20], decode[23], decode[24], decode[25], decode[26], decode[36]);
        return false;
    }
    constexpr uint32_t maxReferences = 16;
    const bool tenBit = (hevc && codec[9] == 2) || (vp9 && codec[98] == 2);
    const uint32_t sampleBytes = tenBit || (av1 && codec[658]) ? 2 : 1;
    // Mesa ac_vcn_dec.c sets dynamic_dpb_t2.dpbArraySize (dpb[7]) to the codec's DPB array bound:
    //   VP9 / AV1 Tier-2: 8
    //   HEVC:             min(sps_max_dec_pic_buffering_minus1 + 1, 15)  (H265_MAX_NUM_REF_PICS)
    //   AVC:              min(max_num_ref_frames, 16)                    (codec[22] = num_ref_frames)
    // For AVC, curr_pic_ref_frame_num (codecWords[468/4]) is the current frame's active reference count
    // (0 on IDR frames, or < num_ref_frames while the DPB fills), not dpbArraySize.
    const uint32_t hevcSlots = uint32_t{codec[12]} + 1;
    const uint32_t dpbArraySize = probability ? 8u
                                : hevc ? (hevcSlots < 15u ? hevcSlots : 15u)
                                       : uint32_t{codec[22]};
    const uint32_t referenceCount = probability || hevc ? dpbArraySize : codecWords[468 / 4];
    const uint32_t currentSlot = av1 ? codec[16] : vp9 ? codec[6] : hevc ? codec[118] : codecWords[464 / 4];
    if ((!tier3 && dpb[7] != dpbArraySize) || dpbArraySize > maxReferences ||
        (hevc && hevcSlots > maxReferences) || referenceCount > dpbArraySize ||
        currentSlot > (probability ? 8u : maxReferences)) {
        VCN_STAGE_LOG("decode: refs %u dpb7 %u expect %u current %u rejected",
                      referenceCount, dpb[7], dpbArraySize, currentSlot);
        return false;
    }
    const uint8_t *referenceSlots = codec + (av1 ? 602 : vp9 ? 83 : hevc ? 124 : 472);

    uint32_t slots = probability ? referenceCount : hevc ? hevcSlots : uint32_t{codec[22]} + 1;
    uint32_t mappedSlots = 0;
    if (vp9) {
        const uint32_t frameOffset = codecWords[104 / 4], compressed = codecWords[108 / 4], uncompressed = codecWords[112 / 4];
        if (codec[82] != 1 || codec[98] != (tenBit ? 2 : 0) || codec[99] != codec[98] || codec[100] != tenBit ||
            codec[101] != tenBit || codec[102] || codec[103] || codec[4] > 3 || codec[5] > 3 || codec[7] > 4 ||
            codec[8] > 63 || codec[9] > 7 || codec[78] > 6 || codec[79] > 2 || codec[80] > 4 || codec[81] > 2 ||
            (codecWords[0] & ~0xfffeu) || !!(codecWords[0] & 0x8000u) != (frameOffset != 0) ||
            uint64_t{frameOffset} + compressed + uncompressed > decode[4] || codecWords[116 / 4]) return false;
        for (size_t field = 10; field < 74; ++field)
            if (codec[field] > 63) return false;
    } else if (av1) {
        if (!validate_av1_codec(codecWords, decode)) return false;
    }
    if (probability) {
        if (tier3 && (codec[658] == 4 ||
            !validate_av1_tier3(frame, frameWords, currentSlot, sampleBytes, codecWords, decode, mappings, mappedSlots))) return false;
        uint32_t slotsUsed = 1u << currentSlot;
        for (uint32_t index = 0; index < referenceCount; ++index) {
            const uint32_t slot = referenceSlots[index];
            if (slot > 8 || (slotsUsed & (1u << slot))) return false;
            slotsUsed |= 1u << slot;
            if (!tier3 && (dpb[10 + index] || dpb[26 + index])) mappedSlots |= 1u << slot;
        }
        if (tier3 && (mappedSlots & ~slotsUsed)) return false;
        for (size_t field = av1 ? 644 : 91, end = av1 ? 651 : 94; field < end; ++field) {
            if (codec[field] == 0x7f) continue;
            const uint32_t namedSlot = codec[field];
            if (namedSlot > 8 || namedSlot == currentSlot || !(mappedSlots & (1u << namedSlot))) return false;
        }
    } else if (hevc) {
        if (codec[8] != 1 || codec[9] != (tenBit ? 2 : 0) || codec[9] != codec[10] ||
            codec[13] > 3 || codec[14] > 3 - codec[13] || codec[33] > 19 || codec[34] > 21 ||
            codec[238] != tenBit || codec[239] != tenBit || codec[240] || codec[241]) return false;
        for (size_t entry = 204; entry < 228; ++entry) {
            const uint32_t ref = codec[entry];
            if (ref != 0xff && (ref >= referenceCount || referenceSlots[ref] == 0x7f)) return false;
        }
    } else {
        if (codec[16] != 1 || codec[17] || codec[18] || codec[22] > maxReferences || referenceCount > codec[22])
            return false;
        // Inactive AVC DPB entries inside [referenceCount, dpbArraySize) must carry the invalid-slot
        // sentinel (0xff) and cleared reference/non-existing flags so firmware never aliases a NULL VA.
        for (uint32_t index = referenceCount; index < dpbArraySize; ++index)
            if (referenceSlots[index] != 0xff) return false;
        if (referenceCount < maxReferences &&
            ((codecWords[1120 / 4] >> (2 * referenceCount)) != 0 ||
             ((codecWords[1116 / 4] & 0xffffu) >> referenceCount) != 0))
            return false;
    }
    if (slots <= currentSlot) slots = currentSlot + 1;
    for (uint32_t index = 0; index < referenceCount; ++index) {
        const uint32_t slot = probability || hevc ? referenceSlots[index] : referenceSlots[index] & 0x7fu;
        if (hevc && slot == 0x7f) continue;
        if (slot > maxReferences) return false;
        if (slots <= slot) slots = slot + 1;
    }
    const uint32_t widthInMb = (width + 15) / 16, heightInMb = (height + 15) / 16;
    uint32_t contextBytes;
    if (av1) {
        contextBytes = kAv1ContextBytes;
    } else if (vp9) {
        contextBytes = 2304 * 5 + (32 + 9 * 64) * 2 * 128 * 68 + 8 * 2 * 2 * 8192;
        if (tenBit) contextBytes += 8 * 2 * 4096;
    } else if (tenBit) {
        const uint32_t widthInCtb = (widthInMb + 3) / 4, heightInCtb = (heightInMb + 3) / 4;
        const uint32_t leftTileBytes = 4096 / 16 * 96 + 2 * (((heightInMb + 15) / 16) * 4096 + 1024);
        contextBytes = slots * widthInCtb * heightInCtb * 256 + leftTileBytes;
    } else if (hevc) {
        contextBytes = slots * (widthInMb + 15) * (heightInMb + 15) * 16 + 52 * 1024;
    } else {
        const uint32_t evenHeightInMb = (heightInMb + 1) & ~1u;
        const uint32_t contextPerSlot = (widthInMb * evenHeightInMb * 192 + 255) & ~255u;
        contextBytes = slots * contextPerSlot;
    }
    if (decode[9] < contextBytes) {
        VCN_STAGE_LOG("decode: context %u < %u", decode[9], contextBytes);
        return false;
    }
    for (size_t word = 5; word < 47; ++word) {
        switch (word) {
        case 6: case 9: case 10: case 17: case 18: case 19: case 21: case 22:
        case 25: case 26: case 28: case 29: case 36: case 40: case 41:
            break;
        default:
            if (decode[word]) {
                VCN_STAGE_LOG("decode: reserved word %zu %#x", word, decode[word]);
                return false;
            }
        }
    }
    const uint32_t yPitch = decode[25], uvPitch = decode[26], chromaOffset = decode[36];
    const bool retainsTarget = tier3 && !(mappedSlots & (1u << currentSlot)) &&
                               !(codecWords[0] & kAv1SkipReferenceUpdate);
    const uint32_t targetWidth = retainsTarget ? codecWords[580 / 4] : width;
    const uint32_t targetHeight = retainsTarget ? codecWords[584 / 4] : height;
    const uint32_t yRows = tier3 ? (targetHeight + 16 / sampleBytes - 1) & ~(16 / sampleBytes - 1) : targetHeight;
    const uint32_t uvRows = tier3 ? ((targetHeight + 1) / 2 + 7) & ~7u : (targetHeight + 1) / 2;
    const uint64_t targetChroma = uint64_t{uvPitch} * 2 * uvRows * sampleBytes;
    if (tier3 && !frame[42]) {
        const uint32_t dbHeight = decode[19];
        if (decode[18] != yPitch || decode[41] != uvPitch || dbHeight < yRows || dbHeight % (16 / sampleBytes) ||
            uint64_t{yPitch} * dbHeight * sampleBytes > chromaOffset) return false;
    }
    const auto checkTarget = retainsTarget ? mappings.readWrite : mappings.write;
    /* VCN 5.0 VP9 firmware writes compressed-header prob deltas into PROB_TBL_BUFFER[0..2303]
     * during decode, so stage VP9's table in the kernel-owned writable page instead of the RO arena. */
    uint32_t *table = vp9 ? vp9Prob->words : message + tableOffset / sizeof(uint32_t);
    if (yPitch < targetWidth || yPitch > 65536 || uvPitch < (targetWidth + 1) / 2 || uvPitch > 32768 ||
        (tier3 && (yPitch % 16 || uvPitch % (16 / sampleBytes) || ((address(11) | chromaOffset) & 255u))) ||
        chromaOffset < uint64_t{yPitch} * yRows * sampleBytes || chromaOffset > decode[6] ||
        targetChroma > decode[6] - chromaOffset || !checkTarget(mappings.context, address(11), decode[6]) ||
        !decode[4] || !mappings.read(mappings.context, address(15), decode[4]) ||
        (address(13) & 255u) || !mappings.readWrite(mappings.context, address(13), kProbeScratchBytes) ||
        address(17) != address(13) + kProbeScratchBytes || !decode[9] ||
        !mappings.readWrite(mappings.context, address(17), decode[9]) ||
        (address(tableAddressWord) & 255u) ||
        !mappings.readMessage(mappings.context, address(tableAddressWord), tableBytes, table)) {
        VCN_STAGE_LOG("decode: target w %u h %u pitch %u/%u chroma %u size %u dst %#llx ctx %#llx table %#llx",
                      width, height, yPitch, uvPitch, chromaOffset, decode[6], (unsigned long long)address(11),
                      (unsigned long long)address(13), (unsigned long long)address(tableAddressWord));
        return false;
    }
    if (vp9 && (codecWords[0] & 0x80u)) {
        const auto *segmentation = reinterpret_cast<const uint8_t *>(table) + 2304;
        if (segmentation[42] > 1) return false;
        for (size_t index = 0; index < 8; ++index)
            if (segmentation[43 + index] & ~0xfu) return false;
    }

    if (!tier3 && !validate_tier2_dpb(dpb, decode, sampleBytes, referenceCount, referenceSlots,
                                    probability, hevc, mappings)) return false;
    frame[7] = static_cast<uint32_t>(sealedAddress >> 32);
    frame[8] = static_cast<uint32_t>(sealedAddress);
    const uint64_t tableAddress = vp9 ? vp9Prob->va : sealedAddress + tableOffset;
    frame[tableAddressWord] = static_cast<uint32_t>(tableAddress >> 32);
    frame[tableAddressWord + 1] = static_cast<uint32_t>(tableAddress);
    if (vp9) vp9Prob->used = true;
    codecs |= decode_codec_bit(decode[0]);
    return true;
}

bool supports_batch(BatchUsage usage, uint32_t directionDisableMask, uint32_t codecDisableMask) {
    return !((usage.engines & (1u << 2)) && (directionDisableMask & kEncodeDisabled)) &&
           !((usage.engines & (1u << 3)) && (directionDisableMask & kDecodeDisabled)) &&
           !(usage.codecs & codecDisableMask);
}

size_t stage_video_ibs(const IbRange *ranges, size_t rangeCount, uint32_t *words, size_t capacity,
                       uint64_t sealedVa, uint32_t engineMask, const IbMappings &mappings, BatchUsage &usage,
                       size_t *tailWordOut, Vp9ProbStaging *vp9Prob) {
    constexpr size_t descriptorAlignWords = 256 / sizeof(uint32_t);
    size_t used = 0;
    usage = {};
    if (tailWordOut) *tailWordOut = capacity;
    if (vp9Prob) vp9Prob->used = false;
    Vp9ProbStaging stagedVp9 = vp9Prob ? *vp9Prob : Vp9ProbStaging {};
    BatchUsage staged {};
    for (size_t index = 0; index < rangeCount; ++index) {
        const auto &range = ranges[index];
        const size_t count = range.bytes / sizeof(uint32_t);
        uint32_t *ib = words + used;
        if ((range.address & 255u) || (range.bytes & 3u) || count < kFrameHeaderWords || count > capacity - used ||
            !mappings.readIb(mappings.context, range.address, range.bytes, ib)) {
            VCN_STAGE_LOG("range %zu va %#llx bytes %#x count %zu rejected (align/read)", index,
                          (unsigned long long)range.address, range.bytes, count);
            return 0;
        }
        for (size_t offset = 0; offset < count;) {
            uint32_t *frame = ib + offset;
            if (count - offset < kFrameHeaderWords || frame[1] != kEngineInfo || frame[2] < 1 || frame[2] > 3 ||
                !(engineMask & (1u << frame[2])) || (frame[3] & 3u)) {
                VCN_STAGE_LOG("range %zu off %zu header %#x %#x %#x %#x rejected", index, offset,
                              frame[0], frame[1], frame[2], frame[3]);
                return 0;
            }
            const size_t frameWords = frame[3] / sizeof(uint32_t);
            if (frameWords < kFrameHeaderWords + 2 || frameWords > count - offset) {
                VCN_STAGE_LOG("range %zu off %zu words %zu of %zu rejected", index, offset, frameWords, count - offset);
                return 0;
            }
            if (frame[2] == 1) {
                if (!validate_common_ib(frame, frameWords, mappings.write, mappings.context)) {
                    VCN_STAGE_LOG("common frame words %zu rejected", frameWords);
                    return 0;
                }
            } else if (frame[2] == 2) {
                if (!validate_encode_ib(frame, frameWords, mappings, staged.codecs)) {
                    VCN_STAGE_LOG("encode frame words %zu rejected", frameWords);
                    return 0;
                }
            } else if (frameWords >= 39 && frame[6] != 0x100001) {
                uint32_t header[6];
                const uint64_t messageVa = (uint64_t{frame[7]} << 32) | frame[8];
                if (!mappings.read || (messageVa & 255u) ||
                    !mappings.readMessage(mappings.context, messageVa, sizeof(header), header)) return 0;
                const bool av1 = header[1] == kAv1MessageBytes || header[1] == kAv1Tier3MessageBytes;
                const bool vp9 = frame[6] == kDecodeProbabilityFrame && header[1] == kVp9MessageBytes;
                const size_t messageWords = av1 ?
                    (((header[1] + 255u) & ~255u) + kAv1TableBytes) / sizeof(uint32_t) :
                    vp9 ? ((header[1] + 255u) & ~255u) / sizeof(uint32_t) :
                    (frame[6] == kDecodeProbabilityFrame ? 16 : 8) * descriptorAlignWords;
                if (capacity - used - count < messageWords) return 0;
                capacity = (capacity - messageWords) & ~(descriptorAlignWords - 1);
                if (capacity < used + count ||
                    !stage_decode_frame(frame, frameWords, words + capacity, header[1], messageWords * sizeof(uint32_t),
                                        sealedVa + capacity * sizeof(uint32_t), mappings, staged.codecs,
                                        vp9Prob ? &stagedVp9 : nullptr)) {
                    VCN_STAGE_LOG("decode frame flags %#x msg %u words %zu rejected", frame[6], header[1], frameWords);
                    return 0;
                }
            } else {
                if (capacity - used - count < descriptorAlignWords) return 0;
                capacity = (capacity - descriptorAlignWords) & ~(descriptorAlignWords - 1);
                if (capacity < used + count) return 0;
                uint32_t message[kProbeMessageDwords];
                if (!stage_decode_session(frame, frameWords, message, sealedVa + capacity * sizeof(uint32_t),
                                          mappings.readMessage, mappings.readWrite, mappings.context)) {
                    VCN_STAGE_LOG("session frame flags %#x words %zu rejected", frame[6], frameWords);
                    return 0;
                }
                if (message[3] == 0) staged.codecs |= decode_codec_bit(message[10]);
                for (size_t word = 0; word < kProbeMessageDwords; ++word) words[capacity + word] = message[word];
            }
            staged.engines |= 1u << frame[2];
            offset += frameWords;
        }
        used += count;
    }
    usage = staged;
    if (vp9Prob) vp9Prob->used = stagedVp9.used;
    if (tailWordOut) *tailWordOut = capacity;
    return used;
}

bool stage_decode_session(uint32_t *ib, size_t count, uint32_t (&message)[kProbeMessageDwords], uint64_t sealedAddress,
                          ReadIb readMessage, CheckWrite checkContext, void *context) {
    constexpr uint32_t messageAndSession = 0x100001;
    constexpr size_t decodeWords = 39;
    if (count != decodeWords || !validate_ib_frames(ib, count, 1u << 3) ||
        ib[3] != count * sizeof(uint32_t) || ib[4] != 140 || ib[5] != 1 || ib[6] != messageAndSession) {
        VCN_STAGE_LOG("session: header count %zu ib %#x %#x %#x %#x %#x %#x %#x", count, ib[0], ib[1], ib[2], ib[3],
                      ib[4], ib[5], ib[6]);
        return false;
    }
    for (size_t word = 9; word < count; ++word)
        if (word != 13 && word != 14 && ib[word]) {
            VCN_STAGE_LOG("session: word %zu nonzero %#x", word, ib[word]);
            return false;
        }

    const uint64_t messageVa = (uint64_t{ib[7]} << 32) | ib[8];
    const uint64_t sessionVa = (uint64_t{ib[13]} << 32) | ib[14];
    const bool contextOk = checkContext(context, sessionVa, kProbeScratchBytes);
    const bool messageOk = readMessage(context, messageVa, sizeof(message), message);
    if ((messageVa & 255u) || (sessionVa & 255u) || !contextOk || !messageOk) {
        VCN_STAGE_LOG("session: address/read rejected");
        return false;
    }
    if (message[0] != 40 || !message[4] || message[5]) {
        VCN_STAGE_LOG("session: message header %#x %#x %#x %#x %#x %#x rejected", message[0], message[1],
                      message[2], message[3], message[4], message[5]);
        return false;
    }
    if (message[3] == 0) {
        if (message[1] != sizeof(message) || message[2] != 1 || message[6] != 1 || message[7] != 40 ||
            message[8] != 16 || message[9] != 0 || message[11] != 0) {
            VCN_STAGE_LOG("session: create index rejected");
            return false;
        }
        const uint32_t codec = message[10];
        if (!decode_codec_bit(codec)) {
            VCN_STAGE_LOG("session: codec %u rejected", codec);
            return false;
        }
        if (!message[12] || !message[13] || message[12] > (codec == 7 ? 4096u : 8192u) ||
            message[13] > (codec == 7 ? 4096u : 4352u)) {
            VCN_STAGE_LOG("session: dims %ux%u rejected", message[12], message[13]);
            return false;
        }
    } else if (message[3] == 2) {
        if (message[1] != 24 || message[2] != 0) {
            VCN_STAGE_LOG("session: destroy rejected");
            return false;
        }
        for (size_t word = 6; word < kProbeMessageDwords; ++word) message[word] = 0;
    } else {
        return false;
    }
    ib[7] = static_cast<uint32_t>(sealedAddress >> 32);
    ib[8] = static_cast<uint32_t>(sealedAddress);
    return true;
}

bool validate_session_probe(bool encode, bool close, uint64_t scratch, size_t scratchBytes,
                            const uint32_t *ib, size_t count, const uint32_t (&message)[kProbeMessageDwords]) {
    if ((scratch & 4095u) || !scratch || scratch >= (1ull << 48) || scratchBytes < kProbeScratchBytes ||
        count != (encode ? 21u : 43u) || !validate_ib_frames(ib, count, 1u << (encode ? 2 : 3)) ||
        ib[1] != kSignature || ib[3] != count - kFrameHeaderWords) return false;
    if (encode) {
        const uint64_t contextVa = (uint64_t{ib[11]} << 32) | ib[12];
        return ib[8] == 24 && ib[9] == 1 && ib[10] == 1 && contextVa == scratch && ib[13] == 0 &&
               ib[14] == 20 && ib[15] == 2 && ib[16] == 28 && ib[17] == 0 && ib[18] == 0 &&
               ib[19] == 8 && ib[20] == (close ? 0x08000002u : 0x08000001u);
    }
    const uint64_t messageVa = (uint64_t{ib[11]} << 32) | ib[12];
    if (ib[8] != 140 || ib[9] != 1 || ib[10] != 1 || messageVa != scratch) return false;
    for (size_t word = 13; word < count; ++word)
        if (ib[word]) return false;
    if (message[0] != 40 || message[4] != 1 || message[5] != 0) return false;
    if (close) return message[1] == 24 && message[2] == 0 && message[3] == 2;
    return message[1] == sizeof(message) && message[2] == 1 && message[3] == 0 &&
           message[6] == 1 && message[7] == 40 && message[8] == 16 && message[9] == 0 &&
           message[10] == 7 && message[11] == 0 && message[12] == 1920 && message[13] == 1088;
}

size_t build_session_probe(bool encode, bool close, uint64_t scratch,
                           uint32_t (&ib)[kProbeIbDwords], uint32_t (&message)[kProbeMessageDwords]) {
    if (!scratch || (scratch & 0xfffu) || scratch >= (1ull << 48)) return 0;
    for (auto &word : ib) word = 0;
    for (auto &word : message) word = 0;
    constexpr uint32_t handle = 1;
    const auto addressHi = static_cast<uint32_t>(scratch >> 32);
    const auto addressLo = static_cast<uint32_t>(scratch);
    uint32_t payloadWords;
    if (encode) {
        const uint32_t packets[] = {24, 1, handle, addressHi, addressLo, 0,
                                    20, 2, 28, 0, 0, 8, close ? 0x08000002u : 0x08000001u};
        payloadWords = sizeof(packets) / sizeof(uint32_t);
        for (size_t index = 0; index < payloadWords; ++index) ib[8 + index] = packets[index];
    } else {
        constexpr size_t decodeBufferWords = 33;
        payloadWords = 2 + decodeBufferWords;
        ib[8] = payloadWords * sizeof(uint32_t);
        ib[9] = 1;
        ib[10] = 1;
        ib[11] = addressHi;
        ib[12] = addressLo;
        const uint32_t create[kProbeMessageDwords] = {40, 56, 1, 0, handle, 0, 1, 40, 16, 0, 7, 0, 1920, 1088};
        const uint32_t destroy[kProbeMessageDwords] = {40, 24, 0, 2, handle, 0};
        for (size_t index = 0; index < kProbeMessageDwords; ++index)
            message[index] = close ? destroy[index] : create[index];
    }
    ib[0] = 16;
    ib[1] = kSignature;
    ib[3] = 4 + payloadWords;
    ib[4] = 16;
    ib[5] = kEngineInfo;
    ib[6] = encode ? 2 : 3;
    ib[7] = ib[3] * sizeof(uint32_t);
    const size_t used = 8 + payloadWords;
    for (size_t index = 4; index < used; ++index) ib[2] += ib[index];
    return used;
}

} // namespace amdgpu::vcn5
