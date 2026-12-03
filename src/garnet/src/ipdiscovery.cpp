// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// On-die AMD IP Discovery binary parser derived from AMD's MIT-licensed
// Linux kernel headers (drivers/gpu/drm/amd/include/discovery.h and
// soc15_hw_ip.h; Copyright Advanced Micro Devices, Inc.).

#include "ipdiscovery.hpp"

namespace {

constexpr uint32_t kBinarySig    = 0x28211407u;
constexpr uint32_t kIpdsSig      = 0x53445049u; // "IPDS"
constexpr uint32_t kHarvSig      = 0x56524148u; // "HARV"
constexpr uint32_t kVcnSig       = 0x004E4356u; // "VCN\0"

constexpr size_t   kMinScanBytes = 512;
constexpr uint16_t kMinBinSize   = 20;
constexpr uint16_t kMinIpdsSize  = 80;
constexpr uint16_t kMaxDies      = 16;

constexpr uint16_t kTableHarvestInfo = 2;
constexpr uint16_t kTableVcnInfo     = 3;

constexpr uint16_t kHarvestInfoBytes = 8 + 32 * 4;
constexpr uint16_t kVcnInfoBytes     = 16 + 4 * 16 + 16;

inline bool spanFits(size_t total, size_t off, size_t width) {
    return off <= total && (total - off) >= width;
}

inline uint16_t loadLe16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t loadLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t checksum16(const uint8_t *p, size_t len) {
    uint16_t acc = 0;
    for (size_t i = 0; i < len; ++i) {
        acc = static_cast<uint16_t>(acc + p[i]);
    }
    return acc;
}

inline bool rangesOverlap(uint32_t aOff, uint32_t aLen, uint32_t bOff, uint32_t bLen) {
    return aOff < (bOff + bLen) && bOff < (aOff + aLen);
}

} // namespace

void IpDiscovery::reset() {
    mBuf = nullptr;
    mBinOffset = 0;
    mBinLength = 0;
    mBinVersionMajor = 0;
    mNumTables = 0;
    mDirEnd = 0;
    mIpdsOffset = 0;
    mIpdsSize = 0;
    mIpCount = 0;
    mWideBases = false;
    mValid = false;
}

bool IpDiscovery::init(const uint8_t *buffer, size_t length) {
    reset();
    if (!buffer || length < kMinScanBytes) {
        return false;
    }

    for (size_t off = 0; spanFits(length, off, kMinScanBytes); off += 4) {
        if (loadLe32(buffer + off) != kBinarySig) {
            continue;
        }
        if (tryCandidate(buffer, length, off)) {
            return true;
        }
        reset();
    }
    return false;
}

bool IpDiscovery::tryCandidate(const uint8_t *buffer, size_t length, size_t base) {
    const uint8_t *bin = buffer + base;
    const size_t avail = length - base;

    const uint16_t verMajor = loadLe16(bin + 4);
    if (verMajor != 1 && verMajor != 2) {
        return false;
    }

    const uint16_t declaredCsum = loadLe16(bin + 8);
    const uint16_t binSize = loadLe16(bin + 10);
    if (binSize < kMinBinSize || static_cast<size_t>(binSize) > avail) {
        return false;
    }

    if (checksum16(bin + 10, static_cast<size_t>(binSize) - 10) != declaredCsum) {
        return false;
    }

    uint16_t dirStart = 12;
    uint16_t numTables = 4;
    if (verMajor == 2) {
        dirStart = 16;
        numTables = loadLe16(bin + 12);
        if (numTables == 0 || numTables > static_cast<uint16_t>((binSize - 16) / 8)) {
            return false;
        }
    } else {
        // Legacy v1 carries a fixed 4-entry directory; at minimum entry 0 must fit.
        if (binSize < 20) {
            return false;
        }
        const uint16_t maxLegacy = static_cast<uint16_t>((binSize - 12) / 8);
        if (maxLegacy < numTables) {
            numTables = maxLegacy;
        }
    }

    const uint16_t dirEnd = static_cast<uint16_t>(dirStart + numTables * 8);

    const uint16_t ipdOff = loadLe16(bin + dirStart);
    const uint16_t ipdCsum = loadLe16(bin + dirStart + 2);
    const uint16_t ipdSize = loadLe16(bin + dirStart + 4);
    if (ipdOff < dirEnd || ipdSize < kMinIpdsSize ||
        !spanFits(binSize, ipdOff, ipdSize)) {
        return false;
    }

    if (checksum16(bin + ipdOff, ipdSize) != ipdCsum) {
        return false;
    }

    const uint8_t *ipd = bin + ipdOff;
    if (loadLe32(ipd) != kIpdsSig) {
        return false;
    }

    const uint16_t ipdVer = loadLe16(ipd + 4);
    if (ipdVer < 1 || ipdVer > 4) {
        return false;
    }

    const uint16_t innerSize = loadLe16(ipd + 6);
    if (innerSize < kMinIpdsSize || innerSize > ipdSize) {
        return false;
    }

    const uint16_t numDies = loadLe16(ipd + 12);
    if (numDies < 1 || numDies > kMaxDies) {
        return false;
    }

    uint16_t die0Off = 0;
    unsigned die0Count = 0;
    for (uint16_t i = 0; i < numDies; ++i) {
        const size_t entryOff = 14 + static_cast<size_t>(i) * 4;
        const uint16_t dieId = loadLe16(ipd + entryOff);
        const uint16_t dOff = loadLe16(ipd + entryOff + 2);
        if (dieId == 0) {
            die0Off = dOff;
            ++die0Count;
        }
    }
    if (die0Count != 1) {
        return false;
    }

    const uint32_t ipdEnd = static_cast<uint32_t>(ipdOff) + static_cast<uint32_t>(innerSize);
    if (static_cast<uint32_t>(die0Off) < static_cast<uint32_t>(ipdOff) + kMinIpdsSize ||
        static_cast<uint32_t>(die0Off) + 4u > ipdEnd) {
        return false;
    }

    uint32_t dieLimit = ipdEnd;
    for (uint16_t i = 0; i < numDies; ++i) {
        const size_t entryOff = 14 + static_cast<size_t>(i) * 4;
        const uint16_t otherOff = loadLe16(ipd + entryOff + 2);
        if (otherOff > die0Off && static_cast<uint32_t>(otherOff) < dieLimit) {
            dieLimit = otherOff;
        }
    }

    const uint16_t hdrDieId = loadLe16(bin + die0Off);
    const uint16_t numIps = loadLe16(bin + die0Off + 2);
    if (hdrDieId != 0 || numIps < 1 || numIps > kMaxIps) {
        return false;
    }

    const bool wideBases = (ipdVer == 4) && ((ipd[78] & 0x1u) != 0u);
    const uint32_t baseStride = wideBases ? 8u : 4u;

    uint32_t cursor = static_cast<uint32_t>(die0Off) + 4u;
    for (uint16_t i = 0; i < numIps; ++i) {
        if (!spanFits(dieLimit, cursor, 8u)) {
            return false;
        }
        mRecordOffsets[i] = static_cast<uint16_t>(cursor);
        const uint32_t nBases = bin[cursor + 3];
        const uint32_t payload = nBases * baseStride;
        cursor += 8u;
        if (!spanFits(dieLimit, cursor, payload)) {
            return false;
        }
        cursor += payload;
    }

    mBuf = buffer;
    mBinOffset = base;
    mBinLength = binSize;
    mBinVersionMajor = verMajor;
    mNumTables = numTables;
    mDirEnd = dirEnd;
    mIpdsOffset = ipdOff;
    mIpdsSize = ipdSize;
    mIpCount = numIps;
    mWideBases = wideBases;
    mValid = true;
    return true;
}

IpDiscovery::SlotState IpDiscovery::probeTableSlot(uint16_t tableIndex, uint16_t expectedMinSize,
                                                   bool exactSize, TableSlot &out) const {
    out = TableSlot {};
    if (!mValid) {
        return SlotState::Invalid;
    }
    if (tableIndex >= mNumTables) {
        return SlotState::Absent;
    }

    const uint8_t *bin = mBuf + mBinOffset;
    const uint16_t dirStart = (mBinVersionMajor == 2) ? 16u : 12u;
    const size_t entOff = static_cast<size_t>(dirStart) + static_cast<size_t>(tableIndex) * 8u;
    if (!spanFits(mBinLength, entOff, 8u)) {
        return SlotState::Invalid;
    }

    const uint16_t tOff = loadLe16(bin + entOff);
    const uint16_t tCsum = loadLe16(bin + entOff + 2);
    const uint16_t tSize = loadLe16(bin + entOff + 4);
    if (tOff == 0u) {
        return (tCsum == 0u) ? SlotState::Absent : SlotState::Invalid;
    }
    if (exactSize ? (tSize != expectedMinSize) : (tSize < expectedMinSize)) {
        return SlotState::Invalid;
    }
    if (tOff < mDirEnd || !spanFits(mBinLength, tOff, tSize)) {
        return SlotState::Invalid;
    }
    if (rangesOverlap(tOff, tSize, mIpdsOffset, mIpdsSize)) {
        return SlotState::Invalid;
    }
    if (checksum16(bin + tOff, tSize) != tCsum) {
        return SlotState::Invalid;
    }

    out.offset = tOff;
    out.size = tSize;
    return SlotState::Present;
}

bool IpDiscovery::decodeRecord(uint16_t recordRelOffset, IpEntry &out,
                               uint8_t *rawRevision) const {
    const uint8_t *rec = mBuf + mBinOffset + recordRelOffset;
    out.hwId = loadLe16(rec);
    out.instance = rec[2];
    const uint8_t rawBases = rec[3];
    out.major = rec[4];
    out.minor = rec[5];
    out.revision = rec[6];
    if (rawRevision) {
        *rawRevision = rec[6];
    }

    const uint8_t count = rawBases <= MaxBases ? rawBases : static_cast<uint8_t>(MaxBases);
    out.numBases = count;
    const size_t stride = mWideBases ? 8u : 4u;
    for (size_t b = 0; b < MaxBases; ++b) {
        if (b < count) {
            uint32_t addr = loadLe32(rec + 8 + b * stride);
            if (mWideBases) {
                addr &= 0x3FFFFFFFu;
            }
            out.bases[b] = addr;
        } else {
            out.bases[b] = 0;
        }
    }
    return true;
}

bool IpDiscovery::ipAt(uint16_t index, IpEntry &out) const {
    if (!mValid || index >= mIpCount) {
        return false;
    }
    return decodeRecord(mRecordOffsets[index], out, nullptr);
}

bool IpDiscovery::findIp(uint16_t hwId, uint8_t instance, IpEntry &out) const {
    if (!mValid) {
        return false;
    }
    const uint8_t *bin = mBuf + mBinOffset;
    for (uint16_t i = 0; i < mIpCount; ++i) {
        const uint8_t *rec = bin + mRecordOffsets[i];
        if (loadLe16(rec) == hwId && rec[2] == instance) {
            return decodeRecord(mRecordOffsets[i], out, nullptr);
        }
    }
    return false;
}

bool IpDiscovery::regByteOffset(uint16_t hwId, uint8_t instance, uint8_t segment,
                                uint32_t regDwordOffset, uint32_t &byteOffset) const {
    IpEntry ip {};
    if (!findIp(hwId, instance, ip) || segment >= ip.numBases) {
        return false;
    }

    const uint64_t dwordAddr = static_cast<uint64_t>(ip.bases[segment]) +
                               static_cast<uint64_t>(regDwordOffset);
    if (dwordAddr > (static_cast<uint64_t>(UINT32_MAX) / 4ull)) {
        return false;
    }

    byteOffset = static_cast<uint32_t>(dwordAddr * 4ull);
    return true;
}

bool IpDiscovery::readVcn5(VcnInfo &out) const {
    out = VcnInfo {};
    if (!mValid) {
        return false;
    }

    VcnInfo assembled {};
    uint8_t presentMask = 0;

    for (uint16_t i = 0; i < mIpCount; ++i) {
        IpEntry ip {};
        uint8_t rawRev = 0;
        decodeRecord(mRecordOffsets[i], ip, &rawRev);
        if (ip.hwId != HwVcn) {
            continue;
        }
        if (ip.instance >= VcnInfo::MaxInstances || ip.numBases < 2 ||
            ip.major != 5 || ip.minor != 0 || (rawRev & 0x3Fu) != 0u) {
            return false;
        }
        const uint8_t bit = static_cast<uint8_t>(1u << ip.instance);
        if ((presentMask & bit) != 0u) {
            return false;
        }
        presentMask |= bit;
        ip.revision = static_cast<uint8_t>(rawRev & 0x3Fu);
        assembled.instances[ip.instance].ip = ip;
        assembled.instances[ip.instance].directionDisableMask =
            static_cast<uint8_t>(rawRev & 0xC0u);
    }

    if (presentMask == 0u) {
        return false;
    }

    TableSlot harvSlot {};
    TableSlot vcnSlot {};
    const SlotState harvState = probeTableSlot(kTableHarvestInfo, kHarvestInfoBytes, true, harvSlot);
    const SlotState vcnState = probeTableSlot(kTableVcnInfo, kVcnInfoBytes, true, vcnSlot);
    if (harvState == SlotState::Invalid || vcnState == SlotState::Invalid) {
        return false;
    }
    if (harvState == SlotState::Present && vcnState == SlotState::Present &&
        rangesOverlap(harvSlot.offset, harvSlot.size, vcnSlot.offset, vcnSlot.size)) {
        return false;
    }

    const uint8_t *bin = mBuf + mBinOffset;
    uint8_t harvestMask = 0;
    if (harvState == SlotState::Present) {
        const uint8_t *harv = bin + harvSlot.offset;
        if (loadLe32(harv) != kHarvSig) {
            return false;
        }
        for (unsigned i = 0; i < 32; ++i) {
            const uint8_t *ent = harv + 8 + static_cast<size_t>(i) * 4u;
            const uint16_t hid = loadLe16(ent);
            if (hid == 0u) {
                break;
            }
            if (hid != HwVcn) {
                continue;
            }
            const uint8_t inst = ent[2];
            if (inst >= VcnInfo::MaxInstances) {
                return false;
            }
            const uint8_t bit = static_cast<uint8_t>(1u << inst);
            if ((presentMask & bit) == 0u || (harvestMask & bit) != 0u) {
                return false;
            }
            harvestMask |= bit;
        }
    }

    if (vcnState == SlotState::Present) {
        const uint8_t *vcn = bin + vcnSlot.offset;
        if (loadLe32(vcn) != kVcnSig ||
            loadLe16(vcn + 4) != 1u ||
            loadLe16(vcn + 6) != 0u ||
            loadLe32(vcn + 8) != kVcnInfoBytes) {
            return false;
        }
        const uint32_t fuseCount = loadLe32(vcn + 12);
        if (fuseCount > VcnInfo::MaxInstances) {
            return false;
        }

        uint8_t fusedMask = 0;
        for (uint32_t i = 0; i < fuseCount; ++i) {
            const uint8_t *rec = vcn + 16 + static_cast<size_t>(i) * 16u;
            const uint32_t inst = loadLe32(rec);
            const uint32_t disableMask = loadLe32(rec + 4);
            if (inst >= VcnInfo::MaxInstances) {
                return false;
            }
            const uint8_t bit = static_cast<uint8_t>(1u << inst);
            if ((presentMask & bit) == 0u || (fusedMask & bit) != 0u) {
                return false;
            }
            fusedMask |= bit;
            assembled.instances[inst].codecDisableMask = disableMask;
        }
        if (fusedMask != presentMask) {
            return false;
        }
    }

    const uint8_t activeMask = static_cast<uint8_t>(presentMask & ~harvestMask);
    uint8_t activeCount = 0;
    for (unsigned i = 0; i < VcnInfo::MaxInstances; ++i) {
        if ((activeMask & (1u << i)) != 0u) {
            ++activeCount;
        }
    }

    assembled.harvestMask = harvestMask;
    assembled.activeMask = activeMask;
    assembled.numInstances = activeCount;
    out = assembled;
    return true;
}
