// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
#ifndef GARNET_DALSHIM_IOKIT_IORETURN_H
#define GARNET_DALSHIM_IOKIT_IORETURN_H

#include <cstdint>

using kern_return_t = int;
using IOReturn = kern_return_t;

namespace garnet_dalshim {
constexpr kern_return_t make_common_err(uint32_t code) noexcept {
    return static_cast<kern_return_t>(0xe0000000u | code);
}
}  // namespace garnet_dalshim

constexpr kern_return_t KERN_SUCCESS = 0;
constexpr IOReturn kIOReturnSuccess = KERN_SUCCESS;
constexpr IOReturn kIOReturnError = garnet_dalshim::make_common_err(0x2bc);
constexpr IOReturn kIOReturnNoMemory = garnet_dalshim::make_common_err(0x2bd);
constexpr IOReturn kIOReturnNoResources = garnet_dalshim::make_common_err(0x2be);
constexpr IOReturn kIOReturnNoDevice = garnet_dalshim::make_common_err(0x2c0);
constexpr IOReturn kIOReturnNotPrivileged = garnet_dalshim::make_common_err(0x2c1);
constexpr IOReturn kIOReturnBadArgument = garnet_dalshim::make_common_err(0x2c2);
constexpr IOReturn kIOReturnExclusiveAccess = garnet_dalshim::make_common_err(0x2c5);
constexpr IOReturn kIOReturnUnsupported = garnet_dalshim::make_common_err(0x2c7);
constexpr IOReturn kIOReturnInternalError = garnet_dalshim::make_common_err(0x2c9);
constexpr IOReturn kIOReturnIOError = garnet_dalshim::make_common_err(0x2ca);
constexpr IOReturn kIOReturnBusy = garnet_dalshim::make_common_err(0x2d5);
constexpr IOReturn kIOReturnTimeout = garnet_dalshim::make_common_err(0x2d6);
constexpr IOReturn kIOReturnNotReady = garnet_dalshim::make_common_err(0x2d8);
#ifndef kIOReturnNotAttached
constexpr IOReturn kIOReturnNotAttached = garnet_dalshim::make_common_err(0x2d9);
#endif
constexpr IOReturn kIOReturnNoSpace = garnet_dalshim::make_common_err(0x2db);
constexpr IOReturn kIOReturnNotPermitted = garnet_dalshim::make_common_err(0x2e2);
constexpr IOReturn kIOReturnUnderrun = garnet_dalshim::make_common_err(0x2e7);
#ifndef kIOReturnDeviceError
constexpr IOReturn kIOReturnDeviceError = garnet_dalshim::make_common_err(0x2e9);
#endif
constexpr IOReturn kIOReturnAborted = garnet_dalshim::make_common_err(0x2eb);
constexpr IOReturn kIOReturnNotFound = garnet_dalshim::make_common_err(0x2f0);

#endif
