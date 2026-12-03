// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Binary structures and hardware IP identifiers follow AMD's MIT-licensed
// Linux kernel headers (drivers/gpu/drm/amd/include/discovery.h and
// soc15_hw_ip.h; Copyright Advanced Micro Devices, Inc.).

#pragma once

#include <stddef.h>
#include <stdint.h>

class IpDiscovery {
public:
    enum HwId : uint16_t {
        HwMp1    = 1,
        HwGc     = 11,
        HwVcn    = 12,
        HwThm    = 15,
        HwMmhub  = 34,
        HwOsssys = 40,
        HwHdp    = 41,
        HwSdma0  = 42,
        HwNbif   = 108,
        HwUmc    = 150,
        HwMp0    = 255,
        HwDmu    = 271,
    };

    static constexpr size_t MaxBases = 16;

    struct IpEntry {
        uint16_t hwId;
        uint8_t  instance;
        uint8_t  major;
        uint8_t  minor;
        uint8_t  revision;
        uint8_t  numBases;
        uint32_t bases[MaxBases];
    };

    struct VcnInstance {
        IpEntry  ip;
        uint32_t codecDisableMask;
        uint8_t  directionDisableMask;
    };

    struct VcnInfo {
        static constexpr unsigned MaxInstances = 4;
        VcnInstance instances[MaxInstances];
        uint8_t     activeMask;
        uint8_t     harvestMask;
        uint8_t     numInstances;
    };

    bool           init(const uint8_t *buffer, size_t length);
    bool           isValid() const { return mValid; }
    size_t         binaryOffset() const { return mBinOffset; }
    const uint8_t *binary() const { return mValid ? (mBuf + mBinOffset) : nullptr; }
    size_t         binaryLength() const { return mValid ? mBinLength : 0; }
    uint16_t       ipCount() const { return mValid ? mIpCount : 0; }

    bool ipAt(uint16_t index, IpEntry &out) const;
    bool findIp(uint16_t hwId, uint8_t instance, IpEntry &out) const;
    bool readVcn5(VcnInfo &out) const;
    bool regByteOffset(uint16_t hwId, uint8_t instance, uint8_t segment,
                       uint32_t regDwordOffset, uint32_t &byteOffset) const;

private:
    static constexpr uint16_t kMaxIps = 256;

    enum class SlotState : uint8_t {
        Absent = 0,
        Present,
        Invalid,
    };

    struct TableSlot {
        uint16_t offset;
        uint16_t size;
    };

    void reset();
    bool tryCandidate(const uint8_t *buffer, size_t length, size_t base);
    SlotState probeTableSlot(uint16_t tableIndex, uint16_t expectedMinSize,
                             bool exactSize, TableSlot &out) const;
    bool decodeRecord(uint16_t recordRelOffset, IpEntry &out, uint8_t *rawRevision) const;

    const uint8_t *mBuf { nullptr };
    size_t         mBinOffset { 0 };
    uint16_t       mBinLength { 0 };
    uint16_t       mBinVersionMajor { 0 };
    uint16_t       mNumTables { 0 };
    uint16_t       mDirEnd { 0 };
    uint16_t       mIpdsOffset { 0 };
    uint16_t       mIpdsSize { 0 };
    uint16_t       mIpCount { 0 };
    bool           mWideBases { false };
    bool           mValid { false };
    uint16_t       mRecordOffsets[kMaxIps] {};
};
