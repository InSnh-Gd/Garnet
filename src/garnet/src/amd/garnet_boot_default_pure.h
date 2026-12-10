#pragma once
#include <stdint.h>

namespace garnetboot {

// Default-ON boot-arg policy: enabled when absent or nonzero; explicit "=0" disables.
constexpr bool on_unless_zero(bool present, uint32_t v) { return !present || v != 0u; }

} // namespace garnetboot
