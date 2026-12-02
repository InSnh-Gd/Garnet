// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Binary diagnostic capture ring ('N4CR') for Garnet.kext.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kRdna4CapMagic     = 0x5243344Eu; // 'N4CR' little-endian
constexpr uint32_t kRdna4CapRingBytes = 256u * 1024u;

struct Rdna4CapRecordHeader {
    uint32_t magic;
    uint16_t type;
    uint16_t payloadBytes;
    uint64_t timestampNs;
};

void     rdna4_cap_init();
void     rdna4_cap_fini();
void     rdna4_cap_reset();
void     rdna4_cap_emit(uint16_t type, const void *payload, uint16_t payloadBytes);
uint32_t rdna4_cap_read(uint32_t offset, void *dst, uint32_t maxBytes,
                        uint64_t *outTotalWritten = nullptr,
                        uint64_t *outDropped = nullptr);
uint32_t rdna4_cap_consume(void *dst, uint32_t maxBytes,
                           uint64_t *outRemaining = nullptr,
                           uint64_t *outDropped = nullptr);

} // namespace amdgpu
