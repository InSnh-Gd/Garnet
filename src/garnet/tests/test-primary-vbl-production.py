#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Extract production VBL/UCLK/display-transition methods from decomposed
GarnetPrimaryFb*.cpp and GarnetDriver*.cpp translation units for host tests."""

import argparse
import pathlib
import re
import sys


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("out", type=pathlib.Path)
    ap.add_argument("--fb", nargs="+", type=pathlib.Path, required=True)
    ap.add_argument("--driver", nargs="+", type=pathlib.Path, required=True)
    args = ap.parse_args(argv)

    source = "\n\n".join(p.read_text() for p in args.fb)
    driver = "\n\n".join(p.read_text() for p in args.driver)

    methods = (
        "vblInitialTimeoutUs",
        "onHardwareVbl",
        "onVblTimer",
        "registerForInterruptType",
        "unregisterInterrupt",
        "setInterruptState",
        "acquireUclkWatchLeaseLocked",
        "pinUclkForModesetLocked",
        "updateUclkPolicyLocked",
        "onUclkWatchdog",
        "scheduleUclkWatchdogLocked",
        "syncUclkWatchdog",
        "teardownUclkWatchdog",
        "onSystemWake",
        "drainSystemTransitions",
        "onDriverReady",
        "setDisplayMode",
    )

    definitions: list[str] = []
    helpers = re.search(
        r"^struct UclkDisplayLease \{.*?^constexpr uint8_t kUclkRecoveryLimit = .*?;",
        source,
        re.MULTILINE | re.DOTALL,
    )
    if helpers:
        definitions.append("namespace {\n" + helpers.group() + "\n}")

    admission = re.search(
        r"^bool gSystemDisplayTransitionsBlocked = .*?^\}",
        source,
        re.MULTILINE | re.DOTALL,
    )
    if admission:
        definitions.append("namespace {\n" + admission.group() + "\n}")

    for function in (
        "block_system_transitions",
        "resume_system_transitions",
        "drain_system_transitions",
        "notify_wake",
    ):
        match = re.search(
            rf"^void garnet_primary_fb_{function}\([^{{}}]*\) \{{.*?^\}}",
            source,
            re.MULTILINE | re.DOTALL,
        )
        if match:
            definitions.append(match.group())

    for method in methods:
        pattern = (
            rf"^(?:bool|void|IOReturn|uint32_t|uint64_t) "
            rf"AMDGarnetPrimaryFramebuffer::{method}\([^{{}}]*\)(?: const)? \{{.*?^\}}"
        )
        matches = list(re.finditer(pattern, source, re.MULTILINE | re.DOTALL))
        if len(matches) == 1:
            definitions.append(matches[0].group())

    callback = re.search(
        r"^IOReturn GarnetDriver::sleepWakeCallback\([^{}]*\) \{.*?^\}",
        driver,
        re.MULTILINE | re.DOTALL,
    )
    if callback:
        definitions.append(callback.group())

    args.out.write_text("\n\n".join(definitions) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
