// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_pcie_linkloss_pure.h: Lightweight freestanding PCIe 0xFFFFFFFF
// link-loss confirmation, atomic per-device latching, and re-probe state.
//
// A single polled MMIO read returning 0xFFFFFFFF is never treated blindly as a
// link drop because valid registers (bitmasks, scratch, counters) can hold
// 0xFFFFFFFF. Instead, we confirm with a second read against PCI config
// Vendor/Device ID (when wired) and/or an always-on NBIF BAR5 sentinel
// register (RCC_CONFIG_MEMSIZE, 0x0DE3) that is never 0xFFFFFFFF on a live GPU.
// Once confirmed, link_lost stays latched fail-closed until a clean device
// init or S3 resume live re-probe succeeds.

#pragma once

#include <stdint.h>

namespace garnet_pcie {

constexpr uint32_t kMmioAllOnes            = 0xFFFFFFFFu;
constexpr uint16_t kAmdVendorId            = 0x1002u;
constexpr uint32_t kDefaultConfirmRegDword = 0x0DE3u; // RCC_CONFIG_MEMSIZE
constexpr uint64_t kSlowWaitProbeUs        = 50000ull; // 50 ms stalled-wait probe cadence

struct RegProbeResult {
    bool     readable;
    uint32_t val;
};

struct PciProbeResult {
    bool     available;
    uint32_t vidDid;
};

constexpr bool pci_viddid_valid(uint32_t vidDid, uint16_t expectedDeviceId) {
    if (vidDid == kMmioAllOnes || vidDid == 0u) return false;
    if (static_cast<uint16_t>(vidDid & 0xFFFFu) != kAmdVendorId) return false;
    if (expectedDeviceId != 0u &&
        static_cast<uint16_t>((vidDid >> 16) & 0xFFFFu) != expectedDeviceId) {
        return false;
    }
    return true;
}

struct LinkLossState {
    mutable bool     latched        { false };
    mutable uint32_t detectCount    { 0u };
    mutable uint32_t lastTriggerReg { 0u };
    mutable uint32_t lastConfirmVal { 0u };
    mutable uint32_t lastPciVidDid  { 0u };

    bool is_lost() const {
        return __atomic_load_n(&latched, __ATOMIC_ACQUIRE);
    }

    void latch(uint32_t triggerReg, uint32_t confirmVal, uint32_t pciVidDid) const {
        __atomic_store_n(&lastTriggerReg, triggerReg, __ATOMIC_RELAXED);
        __atomic_store_n(&lastConfirmVal, confirmVal, __ATOMIC_RELAXED);
        __atomic_store_n(&lastPciVidDid,  pciVidDid,  __ATOMIC_RELAXED);
        __atomic_fetch_add(&detectCount, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&latched, true, __ATOMIC_RELEASE);
    }

    void reset() const {
        __atomic_store_n(&latched, false, __ATOMIC_RELEASE);
        __atomic_store_n(&lastTriggerReg, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&lastConfirmVal, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&lastPciVidDid,  0u, __ATOMIC_RELAXED);
    }
};

// Confirm whether an observed MMIO read indicates a real PCIe link drop.
// Zero extra reads on the healthy fast path (observedVal != 0xFFFFFFFF and !latched).
template <class ReadConfirmFn, class ReadPciFn>
static inline bool confirm_link_lost(const LinkLossState &st,
                                     uint32_t polledReg,
                                     uint32_t observedVal,
                                     uint16_t expectedDeviceId,
                                     ReadConfirmFn &&readConfirm,
                                     ReadPciFn &&readPci) {
    if (__builtin_expect(st.is_lost(), 0)) return true;
    if (__builtin_expect(observedVal != kMmioAllOnes, 1)) return false;

    const PciProbeResult pci = readPci();
    if (pci.available && !pci_viddid_valid(pci.vidDid, expectedDeviceId)) {
        st.latch(polledReg, kMmioAllOnes, pci.vidDid);
        return true;
    }

    const RegProbeResult reg = readConfirm();
    if (reg.readable) {
        if (reg.val == kMmioAllOnes) {
            st.latch(polledReg, reg.val, pci.available ? pci.vidDid : 0u);
            return true;
        }
        return false;
    }

    // PCI config confirmed valid and BAR5 sentinel is outside mapped mock span.
    if (pci.available) return false;
    return false;
}

// Live re-probe for clean device init or S3/RunPM resume.
// Clears latched link_lost ONLY when hardware responds live; fails closed otherwise.
template <class ReadConfirmFn, class ReadPciFn>
static inline bool probe_link_alive(const LinkLossState &st,
                                    uint32_t confirmReg,
                                    uint16_t expectedDeviceId,
                                    ReadConfirmFn &&readConfirm,
                                    ReadPciFn &&readPci) {
    const PciProbeResult pci = readPci();
    const RegProbeResult reg = readConfirm();
    if (!pci.available && !reg.readable) {
        st.latch(confirmReg, kMmioAllOnes, 0u);
        return false;
    }
    if (pci.available && !pci_viddid_valid(pci.vidDid, expectedDeviceId)) {
        st.latch(confirmReg, reg.readable ? reg.val : kMmioAllOnes, pci.vidDid);
        return false;
    }
    if (reg.readable && reg.val == kMmioAllOnes) {
        st.latch(confirmReg, reg.val, pci.available ? pci.vidDid : 0u);
        return false;
    }
    st.reset();
    return true;
}

} // namespace garnet_pcie
