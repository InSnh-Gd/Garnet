// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Spin-locked 2 MiB circular diagnostic log ring for Garnet.kext.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kRdna4LogRingBytes = 2u * 1024u * 1024u;

void     rdna4_log_init();
void     rdna4_log_fini();
void     rdna4_log_reset();
void     rdna4_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint32_t rdna4_log_read(uint32_t offset, void *dst, uint32_t maxBytes,
                        uint64_t *outTotalWritten = nullptr,
                        uint64_t *outDropped = nullptr);
uint32_t rdna4_log_consume(void *dst, uint32_t maxBytes,
                           uint64_t *outRemaining = nullptr,
                           uint64_t *outDropped = nullptr);

} // namespace amdgpu

#ifndef RDNA4LOG
#define RDNA4LOG(fmt, ...) ::amdgpu::rdna4_logf("Garnet: " fmt, ##__VA_ARGS__)
#endif
