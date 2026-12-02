// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
#ifndef GARNET_DALSHIM_LIBKERN_OSATOMIC_H
#define GARNET_DALSHIM_LIBKERN_OSATOMIC_H

#include <cstdint>

using UInt32 = std::uint32_t;

extern "C" {
bool OSCompareAndSwap(UInt32 expected, UInt32 desired, volatile UInt32 *target);
bool OSCompareAndSwapPtr(void *expected, void *desired, void *volatile *target);
}

#endif
