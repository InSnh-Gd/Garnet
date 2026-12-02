// garnet_latch_pure.h: Shared tri-state boot-arg latch constants (0=unset, 1=off, 2=on).
#pragma once

#include <stdint.h>

namespace rdna4latch {

constexpr uint32_t kLatchUnset = 0u;
constexpr uint32_t kLatchOff   = 1u;
constexpr uint32_t kLatchOn    = 2u;

} // namespace rdna4latch
