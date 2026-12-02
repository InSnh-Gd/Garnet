// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
#ifndef GARNET_DALSHIM_KERN_CLOCK_H
#define GARNET_DALSHIM_KERN_CLOCK_H

#include <cstdint>

extern "C" {
void clock_get_uptime(std::uint64_t *ticks_out);
void absolutetime_to_nanoseconds(std::uint64_t ticks, std::uint64_t *ns_out);
}

#endif
