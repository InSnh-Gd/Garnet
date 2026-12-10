#pragma once
#include <stdint.h>

namespace garnetboot {

// Default-ON boot-arg policy: enabled when absent or nonzero; explicit "=0" disables.
constexpr bool on_unless_zero(bool present, uint32_t v) { return !present || v != 0u; }

// Opt-in boot-arg policy: disabled when absent or zero; explicit nonzero enables.
constexpr bool on_if_nonzero(bool present, uint32_t v) { return present && v != 0u; }

} // namespace garnetboot
