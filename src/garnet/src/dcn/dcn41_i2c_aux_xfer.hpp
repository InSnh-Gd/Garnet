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

// Lock-serialized HDCP 1.4 / 2.3 hardware transport helpers.
// - DP AUX: native DPCD 0x68000..0x6803B and 0x69000..0x6951F in <= 16 B chunks.
// - HDMI I2C: DDC port 0x74 (addr7 0x3A) serialized under gDcnI2cLock with EDID/SCDC/DDC-CI,
//   supporting multi-chunk FIFO reads > 128 B (e.g. 534 B AKE_Send_Cert, 635 B KSV FIFO).
bool hdcp_dpcd_read(const DdcBusTarget &target, uint32_t dpcdAddr, uint8_t *buf, uint32_t len);
bool hdcp_dpcd_write(const DdcBusTarget &target, uint32_t dpcdAddr, const uint8_t *buf, uint32_t len);
bool hdcp_i2c_read(uint8_t ddcLine, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len);
bool hdcp_i2c_write(uint8_t ddcLine, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len);

}  // namespace rdna4dcn

#endif  // RDNA4_DCN41_I2C_AUX_XFER_HPP
