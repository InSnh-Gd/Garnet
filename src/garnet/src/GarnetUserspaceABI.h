// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Read-only userspace G-ABI descriptor contract shared between Garnet.kext,
// GarnetAccel.kext, and GarnetMetal.bundle/Contents/Resources/garnet-abi.
// Must remain byte-identical across src/garnet/src/ and src/garnet-accel/src/.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace garnet_uabi {

// Little-endian ASCII 'GRNA' (bytes: 'G', 'R', 'N', 'A').
constexpr uint32_t kGarnetUabiMagic       = 0x414E5247u;
constexpr uint16_t kGarnetUabiFormat      = 1u;
constexpr uint32_t kGarnetUabiRecordBytes = 32u;

// Expected kernel/userspace ABI constants (static_assert verified in Garnet.kext
// against GarnetUserClientABI.h and GarnetNativeABI.h).
constexpr uint32_t kGarnetUabiExpectedUc  = 6u;
constexpr uint16_t kGarnetUabiNativeMajor = 2u;
constexpr uint16_t kGarnetUabiNativeMinor = 1u;

constexpr char kGarnetUabiPath[] =
    "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/garnet-abi";

struct __attribute__((packed)) GarnetUserspaceAbiRecord {
    uint32_t magic;
    uint16_t fmt;
    uint16_t flags;
    uint32_t ucAbi;
    uint16_t nativeMajor;
    uint16_t nativeMinMinor;
    uint8_t  buildUuid[16];
};

static_assert(sizeof(GarnetUserspaceAbiRecord) == kGarnetUabiRecordBytes,
              "GarnetUserspaceAbiRecord must be exactly 32 bytes");

enum class GarnetUabiVerdict : uint8_t {
    kOk = 0,
    kMissing,
    kBadFormat,
    kMismatch,
};

struct GarnetUabiDetail {
    uint32_t ucAbi          { 0u };
    uint16_t nativeMajor    { 0u };
    uint16_t nativeMinMinor { 0u };
};

inline uint16_t uabi_read_le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t uabi_read_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

inline const char *verdict_name(GarnetUabiVerdict v) {
    switch (v) {
    case GarnetUabiVerdict::kOk:        return "ok";
    case GarnetUabiVerdict::kMissing:   return "missing";
    case GarnetUabiVerdict::kBadFormat: return "bad-format";
    case GarnetUabiVerdict::kMismatch:  return "mismatch";
    }
    return "unknown";
}

// Validate a 32-byte userspace G-ABI descriptor against the kernel's expected
// user-client ABI, native ABI major, and supported native ABI minor floor.
inline GarnetUabiVerdict garnet_uabi_check(const uint8_t *buf, size_t len,
                                           uint32_t expectUc,
                                           uint16_t expectMajor,
                                           uint16_t kernelMinor,
                                           GarnetUabiDetail *detailOut = nullptr) {
    if (detailOut) *detailOut = GarnetUabiDetail {};
    if (!buf && len == 0u) return GarnetUabiVerdict::kMissing;
    if (!buf || len != kGarnetUabiRecordBytes) return GarnetUabiVerdict::kBadFormat;

    const uint32_t magic          = uabi_read_le32(buf + 0u);
    const uint16_t fmt            = uabi_read_le16(buf + 4u);
    const uint16_t flags          = uabi_read_le16(buf + 6u);
    const uint32_t ucAbi          = uabi_read_le32(buf + 8u);
    const uint16_t nativeMajor    = uabi_read_le16(buf + 12u);
    const uint16_t nativeMinMinor = uabi_read_le16(buf + 14u);

    if (magic != kGarnetUabiMagic || fmt != kGarnetUabiFormat || flags != 0u) {
        return GarnetUabiVerdict::kBadFormat;
    }
    if (detailOut) {
        detailOut->ucAbi          = ucAbi;
        detailOut->nativeMajor    = nativeMajor;
        detailOut->nativeMinMinor = nativeMinMinor;
    }
    if (ucAbi != expectUc || nativeMajor != expectMajor || nativeMinMinor > kernelMinor) {
        return GarnetUabiVerdict::kMismatch;
    }
    return GarnetUabiVerdict::kOk;
}

} // namespace garnet_uabi
