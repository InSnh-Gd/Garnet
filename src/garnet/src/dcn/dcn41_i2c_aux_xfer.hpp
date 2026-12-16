// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_i2c_aux_xfer.hpp: DCN 4.1 HDMI DC_I2C and DisplayPort DP_AUX0..3
// transport interface for DDC/CI and general I2C transactions.

#ifndef RDNA4_DCN41_I2C_AUX_XFER_HPP
#define RDNA4_DCN41_I2C_AUX_XFER_HPP

#include <stdint.h>

#include "dcn41_ddc_ci_pure.h"
#include "garnet_display_lease.h"

namespace rdna4dcn {

struct DdcBusTarget {
    bool isDp = false;
    uint8_t ddcLine = 0u;    // 0..3 for HDMI/DVI DC_I2C
    uint8_t auxInst = 0u;    // 0..3 for DP_AUX0..3
    uint8_t hpdInst = 0u;    // 0..3 for HPD0..3
    bool mstActive = false;  // direct AUX DDC/CI is gated to SST
};

void ddc_transport_init();
void ddc_transport_shutdown();

// Modeset and HPD paths bracket AUX / DC_I2C traffic with active=true/false so in-flight
// DDC/CI yields immediately without delaying link training, SCDC, or hotplug.
void ddc_aux_set_modeset_active(uint8_t auxInst, bool active);
void ddc_aux_set_dpms_blanked(uint8_t auxInst, bool blanked);
void ddc_i2c_set_modeset_active(uint8_t ddcLine, bool active);

// Lightweight RAII serializer for the shared DC_I2C controller lock (gDcnI2cLock).
// Callers MUST acquire ScopedI2cBusLock strictly outside any display lease (matching
// ddc_execute_xfer's gDcnI2cLock -> display-lease lock order).
class ScopedI2cBusLock {
public:
    ScopedI2cBusLock();
    ~ScopedI2cBusLock();
    bool held() const { return lock_ != nullptr; }

    ScopedI2cBusLock(const ScopedI2cBusLock &) = delete;
    ScopedI2cBusLock &operator=(const ScopedI2cBusLock &) = delete;

private:
    void *lock_ { nullptr };
};

class ScopedAuxExclusive {
public:
    explicit ScopedAuxExclusive(uint8_t auxInst);
    ~ScopedAuxExclusive();
    bool held() const { return held_; }

    ScopedAuxExclusive(const ScopedAuxExclusive &) = delete;
    ScopedAuxExclusive &operator=(const ScopedAuxExclusive &) = delete;

private:
    GarnetExclusiveDisplayTxn lease_;
    void *lock_ { nullptr };
    bool held_ { false };
};

rdna4ddc::TransportResult ddc_execute_xfer(const DdcBusTarget &target,
                                           const rdna4ddc::TransportReq &req);

rdna4ddc::XferStatus ddc_get_vcp(const DdcBusTarget &target, uint8_t vcp,
                                 rdna4ddc::VcpReply *outReply);
rdna4ddc::XferStatus ddc_set_vcp(const DdcBusTarget &target, uint8_t vcp, uint16_t value);
rdna4ddc::XferStatus ddc_save_settings(const DdcBusTarget &target);

}  // namespace rdna4dcn

#endif  // RDNA4_DCN41_I2C_AUX_XFER_HPP
