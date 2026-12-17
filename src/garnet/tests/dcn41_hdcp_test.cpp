// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan tests for DCN 4.01 HDCP 1.4 / 2.3 protocol state machine
// (dcn41_hdcp_pure.h): DP AUX DPCD & HDMI I2C port 0x74 handshakes, repeater
// topology limits, timeout enforcement, CP_IRQ / Ri' integrity recovery,
// kill-switch, HPD/modeset/S3 teardown, and fail-closed guarantees.

#include "dcn/dcn41_hdcp_pure.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace {

int gPassed = 0;
int gFailed = 0;

void check(bool cond, const char *label) {
    if (cond) {
        ++gPassed;
    } else {
        ++gFailed;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

// Valid 40-bit KSVs with Hamming weight == 20 (exactly twenty 1-bits).
constexpr uint8_t kValidBksv[5]   = { 0x0Fu, 0x0Fu, 0x0Fu, 0x0Fu, 0x0Fu };
constexpr uint8_t kValidAksv[5]   = { 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u };
constexpr uint8_t kValidKsv2[5]   = { 0x55u, 0x55u, 0x55u, 0x55u, 0x55u };
constexpr uint8_t kInvalidKsv[5]  = { 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u }; // 24 ones

// ---- Mock DP AUX & HDMI I2C Sink + PSP TA Crypto Simulator ----

struct MockSinkAndTa {
    // Sink capabilities & transport fault injection
    bool dp_hdcp2_cap           = true;
    bool dp_hdcp14_cap          = true;
    bool hdmi_hdcp2_cap         = true;
    bool is_repeater            = false;
    bool use_stored_km          = false;
    bool aux_fail_all           = false;
    bool i2c_fail_all           = false;
    uint32_t max_aux_chunk_seen = 0u;

    // Timing / readiness gates
    bool cert_ready             = true;
    bool h_prime_ready          = true;
    bool pairing_ready          = true;
    bool l_prime_ready          = true;
    bool l_prime_valid          = true;
    bool repeater_ready         = true;
    bool m_prime_ready          = true;
    bool cert_valid             = true;
    bool h_prime_valid          = true;
    bool v_prime_valid          = true;
    bool m_prime_valid          = true;
    bool r0_valid               = true;
    bool ri_valid               = true;

    // Repeater topology parameters
    uint8_t  hdcp2_depth        = 1u;
    uint8_t  hdcp2_dev_count    = 2u;
    bool     hdcp2_max_devs     = false;
    bool     hdcp2_max_cascade  = false;
    bool     hdcp2_has_hdcp1    = false;
    bool     hdcp2_has_hdcp20   = false;
    uint32_t hdcp2_seq_num_v    = 0u;

    uint8_t  hdcp14_depth       = 1u;
    uint8_t  hdcp14_dev_count   = 5u; // Tests multi-burst (> 3 KSVs) DP FIFO
    bool     hdcp14_max_devs    = false;
    bool     hdcp14_max_cascade = false;
    uint32_t dp_ksv_fifo_cursor = 0u;

    // Live DP / HDMI status latches
    uint8_t  dp_rx_status_extra = 0u;
    uint8_t  dp_bstatus_extra   = 0u;
    uint16_t hdmi_rx_status_extra = 0u;
    uint16_t hdmi_ri_value      = 0xBEEFu;

    // HDMI message staging
    std::vector<uint8_t> hdmi_pending_reply;
    uint8_t last_hdmi_tx_msg_id = 0u;

    // PSP TA state & counters
    bool     ta_ready_flag      = true;
    bool     dtm_ok             = true;
    bool     enc_enable_ok      = true;
    uint32_t next_handle        = 100u;
    uint32_t active_handle      = 0u;
    bool     hw_encrypted       = false;
    uint32_t enc_disable_calls  = 0u;
    uint32_t destroy_calls      = 0u;
    uint32_t dtm_disable_calls  = 0u;
    uint32_t dpcd_ops_count     = 0u;
    uint32_t i2c_ops_count      = 0u;
    uint32_t lc_init_count      = 0u;
    uint32_t fail_lc_first_n    = 0u;

    std::map<uint32_t, uint8_t> dpcd_written;

    void stage_hdmi_cert() {
        hdmi_pending_reply.assign(1u + 522u + 8u + 3u, 0x3Au);
        hdmi_pending_reply[0] = rdna4hdcp::Hdcp2MsgId::AkeSendCert;
        hdmi_pending_reply[1u + 522u + 8u + 0u] = 0x02u; // version
        hdmi_pending_reply[1u + 522u + 8u + 1u] = 0x00u;
        hdmi_pending_reply[1u + 522u + 8u + 2u] = is_repeater ? 0x01u : 0x00u;
    }

    void stage_hdmi_h_prime() {
        hdmi_pending_reply.assign(1u + 32u, 0x77u);
        hdmi_pending_reply[0] = rdna4hdcp::Hdcp2MsgId::AkeSendHPrime;
    }

    void stage_hdmi_pairing() {
        hdmi_pending_reply.assign(1u + 16u, 0x55u);
        hdmi_pending_reply[0] = rdna4hdcp::Hdcp2MsgId::AkeSendPairingInfo;
    }

    void stage_hdmi_l_prime() {
        hdmi_pending_reply.assign(1u + 32u, 0x88u);
        hdmi_pending_reply[0] = rdna4hdcp::Hdcp2MsgId::LcSendLPrime;
    }

    uint16_t encode_hdcp2_rxinfo() const {
        uint16_t w = static_cast<uint16_t>((hdcp2_depth & 0x7u) << 9u) |
                     static_cast<uint16_t>((hdcp2_dev_count & 0x1Fu) << 4u);
        if (hdcp2_max_devs)    w |= 0x0008u;
        if (hdcp2_max_cascade) w |= 0x0004u;
        if (hdcp2_has_hdcp20)  w |= 0x0002u;
        if (hdcp2_has_hdcp1)   w |= 0x0001u;
        return w;
    }

    void stage_hdmi_rx_id_list() {
        const uint32_t list_bytes = static_cast<uint32_t>(hdcp2_dev_count) * 5u;
        hdmi_pending_reply.assign(1u + 2u + 3u + 16u + list_bytes, 0x42u);
        hdmi_pending_reply[0] = rdna4hdcp::Hdcp2MsgId::RepeaterSendReceiverIds;
        const uint16_t rxinfo = encode_hdcp2_rxinfo();
        hdmi_pending_reply[1] = static_cast<uint8_t>((rxinfo >> 8u) & 0xFFu);
        hdmi_pending_reply[2] = static_cast<uint8_t>(rxinfo & 0xFFu);
        hdmi_pending_reply[3] = static_cast<uint8_t>((hdcp2_seq_num_v >> 16u) & 0xFFu);
        hdmi_pending_reply[4] = static_cast<uint8_t>((hdcp2_seq_num_v >> 8u) & 0xFFu);
        hdmi_pending_reply[5] = static_cast<uint8_t>(hdcp2_seq_num_v & 0xFFu);
    }

    void stage_hdmi_m_prime() {
        hdmi_pending_reply.assign(1u + 32u, 0x99u);
        hdmi_pending_reply[0] = rdna4hdcp::Hdcp2MsgId::RepeaterStreamReady;
    }

    static bool dpcd_read_cb(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->dpcd_ops_count += 1u;
        if (len > m->max_aux_chunk_seen) m->max_aux_chunk_seen = len;
        if (m->aux_fail_all || len == 0u || len > rdna4hdcp::kDpAuxMaxChunk) return false;
        std::memset(buf, 0, len);

        using namespace rdna4hdcp;
        if (addr == kDpcdHdcp2RxCaps && len == 3u) {
            if (m->dp_hdcp2_cap) {
                buf[0] = kDpHdcp2RxCapsVersion;
                buf[1] = 0x00u;
                buf[2] = static_cast<uint8_t>(kDpHdcp2RxCapsCapable | (m->is_repeater ? kDpHdcp2RxCapsRepeater : 0u));
            }
            return true;
        }
        if (addr >= kDpcdHdcp2CertRx && addr + len <= kDpcdHdcp2CertRx + kHdcp2CertRxBytes) {
            for (uint32_t i = 0u; i < len; ++i) buf[i] = static_cast<uint8_t>((addr + i) & 0xFFu);
            return true;
        }
        if (addr == kDpcdHdcp2Rrx && len == kHdcp2RrxBytes) {
            std::memset(buf, 0xA5u, len);
            return true;
        }
        if (addr == kDpcdHdcp2RxStatus && len == 1u) {
            uint8_t st = m->dp_rx_status_extra;
            if (m->h_prime_ready)  st |= kDpHdcp2RxStatusHPrime;
            if (m->pairing_ready)  st |= kDpHdcp2RxStatusPairing;
            if (m->repeater_ready) st |= kDpHdcp2RxStatusReady;
            buf[0] = st;
            return true;
        }
        if (addr >= kDpcdHdcp2HPrime && addr + len <= kDpcdHdcp2HPrime + kHdcp2HPrimeBytes) {
            std::memset(buf, 0x77u, len);
            return true;
        }
        if (addr == kDpcdHdcp2EkhKmRead && len == kHdcp2EkhKmBytes) {
            std::memset(buf, 0x55u, len);
            return true;
        }
        if (addr >= kDpcdHdcp2LPrime && addr + len <= kDpcdHdcp2LPrime + kHdcp2LPrimeBytes) {
            std::memset(buf, 0x88u, len);
            return true;
        }
        if (addr == kDpcdHdcp2RxInfo && len == 2u) {
            const uint16_t w = m->encode_hdcp2_rxinfo();
            buf[0] = static_cast<uint8_t>((w >> 8u) & 0xFFu);
            buf[1] = static_cast<uint8_t>(w & 0xFFu);
            return true;
        }
        if (addr == kDpcdHdcp2SeqNumV && len == 3u) {
            buf[0] = static_cast<uint8_t>((m->hdcp2_seq_num_v >> 16u) & 0xFFu);
            buf[1] = static_cast<uint8_t>((m->hdcp2_seq_num_v >> 8u) & 0xFFu);
            buf[2] = static_cast<uint8_t>(m->hdcp2_seq_num_v & 0xFFu);
            return true;
        }
        if (addr == kDpcdHdcp2VPrime && len == kHdcp2VPrimeBytes) {
            std::memset(buf, 0x66u, len);
            return true;
        }
        if (addr >= kDpcdHdcp2ReceiverIdList && addr + len <= kDpcdHdcp2ReceiverIdList + kHdcp2MaxRxIdListBytes) {
            std::memset(buf, 0x44u, len);
            return true;
        }
        if (addr >= kDpcdHdcp2MPrime && addr + len <= kDpcdHdcp2MPrime + kHdcp2MPrimeBytes) {
            std::memset(buf, 0x99u, len);
            return true;
        }
        // HDCP 1.4 DPCD registers
        if (addr == kDpcdHdcp14Bcaps && len == 1u) {
            buf[0] = m->dp_hdcp14_cap
                ? static_cast<uint8_t>(kDpBcapsHdcpCapable | (m->is_repeater ? kDpBcapsRepeater : 0u))
                : 0u;
            return true;
        }
        if (addr == kDpcdHdcp14Bksv && len == 5u) {
            std::memcpy(buf, m->dp_hdcp14_cap ? kValidBksv : kInvalidKsv, 5u);
            return true;
        }
        if (addr == kDpcdHdcp14R0Prime && len == 2u) {
            buf[0] = 0x34u; buf[1] = 0x12u;
            return true;
        }
        if (addr == kDpcdHdcp14Bstatus && len == 1u) {
            uint8_t st = m->dp_bstatus_extra;
            if (m->repeater_ready) st |= kDpBstatusReady;
            buf[0] = st;
            return true;
        }
        if (addr == kDpcdHdcp14Binfo && len == 2u) {
            uint16_t w = static_cast<uint16_t>(m->hdcp14_dev_count & 0x7Fu) |
                         static_cast<uint16_t>((m->hdcp14_depth & 0x7u) << 8u);
            if (m->hdcp14_max_devs)    w |= 0x0080u;
            if (m->hdcp14_max_cascade) w |= 0x0800u;
            buf[0] = static_cast<uint8_t>(w & 0xFFu);
            buf[1] = static_cast<uint8_t>((w >> 8u) & 0xFFu);
            m->dp_ksv_fifo_cursor = 0u;
            return true;
        }
        if (addr == kDpcdHdcp14KsvFifo && len <= kDpcdHdcp14KsvFifoBurst && (len % 5u) == 0u) {
            for (uint32_t off = 0u; off < len; off += 5u) {
                std::memcpy(buf + off, kValidKsv2, 5u);
                m->dp_ksv_fifo_cursor += 5u;
            }
            return true;
        }
        if (addr >= kDpcdHdcp14VPrimeH0 && addr + len <= kDpcdHdcp14VPrimeH0 + kHdcp14VPrimeBytes) {
            std::memset(buf, 0xCCu, len);
            return true;
        }
        return true;
    }

    static bool dpcd_write_cb(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->dpcd_ops_count += 1u;
        if (len > m->max_aux_chunk_seen) m->max_aux_chunk_seen = len;
        if (m->aux_fail_all || len == 0u || len > rdna4hdcp::kDpAuxMaxChunk) return false;
        for (uint32_t i = 0u; i < len; ++i) m->dpcd_written[addr + i] = buf[i];
        return true;
    }

    static bool i2c_read_cb(void *ctx, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->i2c_ops_count += 1u;
        if (m->i2c_fail_all || addr7 != rdna4hdcp::kHdmiHdcpI2cAddr7 || len == 0u) return false;
        std::memset(buf, 0, len);

        using namespace rdna4hdcp;
        if (offset == kHdmiHdcp2Version && len == 1u) {
            buf[0] = m->hdmi_hdcp2_cap ? kHdmiHdcp2VersionCapBit : 0u;
            return true;
        }
        if (offset == kHdmiHdcp2RxStatus && len == 2u) {
            uint16_t st = m->hdmi_rx_status_extra;
            if (!m->hdmi_pending_reply.empty()) {
                st |= static_cast<uint16_t>(m->hdmi_pending_reply.size() & kHdmiRxStatusMsgSizeMask);
            }
            if (m->is_repeater && m->repeater_ready && m->last_hdmi_tx_msg_id == Hdcp2MsgId::SkeSendEks) {
                st |= kHdmiRxStatusReadyBit;
            }
            buf[0] = static_cast<uint8_t>(st & 0xFFu);
            buf[1] = static_cast<uint8_t>((st >> 8u) & 0xFFu);
            return true;
        }
        if (offset == kHdmiHdcp2ReadMessage) {
            if (len > m->hdmi_pending_reply.size()) return false;
            std::memcpy(buf, m->hdmi_pending_reply.data(), len);
            const uint8_t read_id = buf[0];
            m->hdmi_pending_reply.clear();
            // After H' is read for non-stored km, stage pairing info if ready.
            if (read_id == Hdcp2MsgId::AkeSendHPrime && !m->use_stored_km && m->pairing_ready) {
                m->stage_hdmi_pairing();
            }
            return true;
        }
        // HDMI HDCP 1.4 registers
        if (offset == kHdmiHdcp14Bksv && len == 5u) {
            std::memcpy(buf, m->dp_hdcp14_cap ? kValidBksv : kInvalidKsv, 5u);
            return true;
        }
        if (offset == kHdmiHdcp14Bcaps && len == 1u) {
            uint8_t v = 0u;
            if (m->is_repeater)    v |= kHdmiBcapsRepeater;
            if (m->repeater_ready) v |= kHdmiBcapsReady;
            buf[0] = v;
            return true;
        }
        if (offset == kHdmiHdcp14RiPrime && len == 2u) {
            buf[0] = static_cast<uint8_t>(m->hdmi_ri_value & 0xFFu);
            buf[1] = static_cast<uint8_t>((m->hdmi_ri_value >> 8u) & 0xFFu);
            return true;
        }
        if (offset == kHdmiHdcp14Bstatus && len == 2u) {
            uint16_t w = static_cast<uint16_t>(m->hdcp14_dev_count & 0x7Fu) |
                         static_cast<uint16_t>((m->hdcp14_depth & 0x7u) << 8u) | 0x1000u;
            if (m->hdcp14_max_devs)    w |= 0x0080u;
            if (m->hdcp14_max_cascade) w |= 0x0800u;
            buf[0] = static_cast<uint8_t>(w & 0xFFu);
            buf[1] = static_cast<uint8_t>((w >> 8u) & 0xFFu);
            return true;
        }
        if (offset == kHdmiHdcp14KsvFifo) {
            for (uint32_t off = 0u; off + 5u <= len; off += 5u) {
                std::memcpy(buf + off, kValidKsv2, 5u);
            }
            return true;
        }
        if (offset == kHdmiHdcp14VPrimeH0 && len == kHdcp14VPrimeBytes) {
            std::memset(buf, 0xCCu, len);
            return true;
        }
        return true;
    }

    static bool i2c_write_cb(void *ctx, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->i2c_ops_count += 1u;
        if (m->i2c_fail_all || addr7 != rdna4hdcp::kHdmiHdcpI2cAddr7 || len == 0u) return false;

        using namespace rdna4hdcp;
        if (offset == kHdmiHdcp2WriteMessage) {
            const uint8_t msg_id = buf[0];
            m->last_hdmi_tx_msg_id = msg_id;
            m->hdmi_pending_reply.clear();
            if (msg_id == Hdcp2MsgId::AkeInit && m->cert_ready) {
                m->stage_hdmi_cert();
            } else if ((msg_id == Hdcp2MsgId::AkeNoStoredKm || msg_id == Hdcp2MsgId::AkeStoredKm) && m->h_prime_ready) {
                m->stage_hdmi_h_prime();
            } else if (msg_id == Hdcp2MsgId::LcInit && m->l_prime_ready) {
                m->stage_hdmi_l_prime();
            } else if (msg_id == Hdcp2MsgId::SkeSendEks && m->is_repeater && m->repeater_ready) {
                m->stage_hdmi_rx_id_list();
            } else if (msg_id == Hdcp2MsgId::RepeaterStreamManage && m->m_prime_ready) {
                m->stage_hdmi_m_prime();
            }
        }
        return true;
    }

    // PSP TA callbacks
    static bool ta_ready_cb(void *ctx) { return static_cast<MockSinkAndTa *>(ctx)->ta_ready_flag; }
    static bool dtm_cb(void *ctx, const rdna4hdcp::DisplayBinding &, bool enable) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        if (!enable) m->dtm_disable_calls += 1u;
        return m->dtm_ok;
    }
    static bool h2_create_cb(void *ctx, uint32_t, uint32_t *out) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->active_handle = ++m->next_handle;
        *out = m->active_handle;
        return true;
    }
    static bool h2_destroy_cb(void *ctx, uint32_t h) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->destroy_calls += 1u;
        if (m->active_handle == h) m->active_handle = 0u;
        return true;
    }
    static bool h2_ake_init_cb(void *, uint32_t, uint8_t rtx[8], uint8_t txcaps[3]) {
        std::memset(rtx, 0x11u, 8u);
        txcaps[0] = 0x02u; txcaps[1] = 0x00u; txcaps[2] = 0x00u;
        return true;
    }
    static bool h2_cert_km_cb(void *ctx, uint32_t, const uint8_t[522], const uint8_t[8],
                              const uint8_t[3], bool *use_stored,
                              uint8_t ekpub[128], uint8_t ekh[16], uint8_t mval[16]) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        if (!m->cert_valid) return false;
        *use_stored = m->use_stored_km;
        std::memset(ekpub, 0x22u, 128u);
        std::memset(ekh, 0x33u, 16u);
        std::memset(mval, 0x44u, 16u);
        return true;
    }
    static bool h2_hprime_cb(void *ctx, uint32_t, const uint8_t[32]) {
        return static_cast<MockSinkAndTa *>(ctx)->h_prime_valid;
    }
    static bool h2_pairing_cb(void *, uint32_t, const uint8_t[16]) { return true; }
    static bool h2_lc_init_cb(void *ctx, uint32_t, uint8_t rn[8]) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->lc_init_count += 1u;
        std::memset(rn, 0x55u, 8u);
        return true;
    }
    static bool h2_lprime_cb(void *ctx, uint32_t, const uint8_t[32]) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        if (m->lc_init_count <= m->fail_lc_first_n) return false;
        return m->l_prime_valid;
    }
    static bool h2_ske_cb(void *, uint32_t, uint8_t edkey[16], uint8_t riv[8]) {
        std::memset(edkey, 0x66u, 16u);
        std::memset(riv, 0x77u, 8u);
        return true;
    }
    static bool h2_rxid_cb(void *ctx, uint32_t, const uint8_t[2], const uint8_t[3],
                           const uint8_t[16], const uint8_t *, uint32_t, uint8_t v_ack[16]) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        if (!m->v_prime_valid) return false;
        std::memset(v_ack, 0x88u, 16u);
        return true;
    }
    static bool h2_stream_cb(void *, uint32_t, uint8_t content_type,
                             uint8_t seq_m[3], uint8_t k[2], uint8_t sid_type[2]) {
        seq_m[0] = 0u; seq_m[1] = 0u; seq_m[2] = 0u;
        k[0] = 0u; k[1] = 1u;
        sid_type[0] = 0u; sid_type[1] = content_type;
        return true;
    }
    static bool h2_mprime_cb(void *ctx, uint32_t, const uint8_t[32]) {
        return static_cast<MockSinkAndTa *>(ctx)->m_prime_valid;
    }
    static bool h2_enc_cb(void *ctx, uint32_t, bool enable) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        if (enable && !m->enc_enable_ok) return false;
        if (!enable) m->enc_disable_calls += 1u;
        m->hw_encrypted = enable;
        return true;
    }
    static bool h1_create_cb(void *ctx, uint32_t, uint32_t *out, uint8_t an[8], uint8_t aksv[5]) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->active_handle = ++m->next_handle;
        *out = m->active_handle;
        std::memset(an, 0xABu, 8u);
        std::memcpy(aksv, kValidAksv, 5u);
        return true;
    }
    static bool h1_destroy_cb(void *ctx, uint32_t h) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        m->destroy_calls += 1u;
        if (m->active_handle == h) m->active_handle = 0u;
        return true;
    }
    static bool h1_part1_cb(void *ctx, uint32_t, const uint8_t[5], uint8_t, uint16_t) {
        return static_cast<MockSinkAndTa *>(ctx)->r0_valid;
    }
    static bool h1_part2_cb(void *ctx, uint32_t, uint16_t, const uint8_t *, uint32_t, const uint8_t[20]) {
        return static_cast<MockSinkAndTa *>(ctx)->v_prime_valid;
    }
    static bool h1_enc_cb(void *ctx, uint32_t, bool enable) {
        auto *m = static_cast<MockSinkAndTa *>(ctx);
        if (enable && !m->enc_enable_ok) return false;
        if (!enable) m->enc_disable_calls += 1u;
        m->hw_encrypted = enable;
        return true;
    }
    static bool h1_ri_cb(void *ctx, uint32_t, uint16_t) {
        return static_cast<MockSinkAndTa *>(ctx)->ri_valid;
    }

    rdna4hdcp::LinkTransportOps io() {
        return rdna4hdcp::LinkTransportOps{ this, dpcd_read_cb, dpcd_write_cb, i2c_read_cb, i2c_write_cb };
    }

    rdna4hdcp::PspTaCryptoOps psp() {
        rdna4hdcp::PspTaCryptoOps ops {};
        ops.ctx                         = this;
        ops.ta_ready                    = ta_ready_cb;
        ops.dtm_update_topology         = dtm_cb;
        ops.hdcp2_create_session        = h2_create_cb;
        ops.hdcp2_destroy_session       = h2_destroy_cb;
        ops.hdcp2_prepare_ake_init      = h2_ake_init_cb;
        ops.hdcp2_validate_cert_and_km  = h2_cert_km_cb;
        ops.hdcp2_validate_h_prime      = h2_hprime_cb;
        ops.hdcp2_store_pairing_info    = h2_pairing_cb;
        ops.hdcp2_prepare_lc_init       = h2_lc_init_cb;
        ops.hdcp2_validate_l_prime      = h2_lprime_cb;
        ops.hdcp2_prepare_ske           = h2_ske_cb;
        ops.hdcp2_validate_rx_id_list   = h2_rxid_cb;
        ops.hdcp2_prepare_stream_manage = h2_stream_cb;
        ops.hdcp2_validate_m_prime      = h2_mprime_cb;
        ops.hdcp2_set_encryption        = h2_enc_cb;
        ops.hdcp1_create_session        = h1_create_cb;
        ops.hdcp1_destroy_session       = h1_destroy_cb;
        ops.hdcp1_first_part_auth       = h1_part1_cb;
        ops.hdcp1_second_part_auth      = h1_part2_cb;
        ops.hdcp1_set_encryption        = h1_enc_cb;
        ops.hdcp1_verify_ri_prime       = h1_ri_cb;
        return ops;
    }
};

void run_to_authenticated(rdna4hdcp::HdcpSession &s, MockSinkAndTa &m, uint64_t &now_ms) {
    const auto io  = m.io();
    const auto psp = m.psp();
    for (uint32_t i = 0u; i < 20u; ++i) {
        if (s.state == rdna4hdcp::HdcpState::Authenticated ||
            s.state == rdna4hdcp::HdcpState::FailedClosed ||
            s.state == rdna4hdcp::HdcpState::Disabled) {
            break;
        }
        if (s.substep == rdna4hdcp::AuthSubstep::Hdcp2WaitEncDelay) {
            now_ms += rdna4hdcp::kHdcp2SkeToEncDelayMs;
        } else if (s.substep == rdna4hdcp::AuthSubstep::Hdcp14WaitR0) {
            now_ms += rdna4hdcp::kTimeoutHdcp14R0Ms;
        } else {
            now_ms += 2u;
        }
        rdna4hdcp::step(s, io, psp, now_ms);
    }
}

void test_wire_helpers_and_validation() {
    using namespace rdna4hdcp;

    check(ksv_is_valid(kValidBksv) && ksv_is_valid(kValidAksv) && ksv_is_valid(kValidKsv2),
          "ksv_is_valid accepts 40-bit KSVs with exact Hamming weight 20");
    const uint8_t zeroKsv[5] = {};
    const uint8_t onesKsv[5] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu };
    check(!ksv_is_valid(kInvalidKsv) && !ksv_is_valid(zeroKsv) && !ksv_is_valid(onesKsv),
          "ksv_is_valid rejects invalid Hamming weights");

    // RxInfo big-endian decode & Type 1 rules
    const uint8_t rxInfoRaw[2] = { 0x04u, 0x31u }; // depth=2, dev_count=3, HDCP1 downstream=1
    const Hdcp2RxInfo info = parse_hdcp2_rx_info(rxInfoRaw);
    check(info.depth == 2u && info.device_count == 3u && info.hdcp1_device_downstream &&
          !info.max_devs_exceeded && !info.max_cascade_exceeded,
          "parse_hdcp2_rx_info decodes depth, device_count, and flags");
    FailureReason r = FailureReason::None;
    check(validate_hdcp2_topology(info, ContentType::Type0, r),
          "Type 0 content permits HDCP 1.x downstream device");
    check(!validate_hdcp2_topology(info, ContentType::Type1, r) && r == FailureReason::Type1TopologyDenied,
          "Type 1 content rejects HDCP 1.x downstream device fail-closed");

    // seq_num_V monotonicity & rollover
    check(validate_seq_num_v(0u, true, 0u, r), "initial seq_num_V=0 accepted");
    check(!validate_seq_num_v(1u, true, 0u, r) && r == FailureReason::SeqNumVInvalid,
          "non-zero initial seq_num_V rejected");
    check(validate_seq_num_v(2u, false, 1u, r), "strictly increasing seq_num_V accepted");
    check(!validate_seq_num_v(1u, false, 1u, r) && r == FailureReason::SeqNumVRollover,
          "repeated seq_num_V rejected");
    check(!validate_seq_num_v(0u, false, 0xFFFFFFu, r) && r == FailureReason::SeqNumVRollover,
          "seq_num_V 24-bit rollover rejected fail-closed");
}

void test_fail_closed_and_kill_switch() {
    using namespace rdna4hdcp;

    // 1. PSP TA unavailable -> immediate fail closed, never authenticated
    {
        MockSinkAndTa m;
        m.ta_ready_flag = false;
        HdcpSession s {};
        const DisplayBinding bind { 2u, 2u, 2u, 2u, 2u, 2u, LinkTransport::DisplayPortAux };
        init(s, bind, HdcpPolicy::from_boot_arg(false, 0u));
        check(!start_auth(s, m.io(), m.psp(), 1000u) &&
              s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::PspTaUnavailable &&
              !s.is_authenticated() && !m.hw_encrypted && m.dpcd_ops_count == 0u,
              "absent PSP TA fails closed with zero DP AUX traffic and zero encryption");
        const auto cap = s.capability_report(false);
        check(!cap.link_hdcp23_capable && !cap.link_hdcp14_capable &&
              !cap.link_authenticated && !cap.fairplay_cdm_capable,
              "capability report reports unauthenticated and fairplay_cdm_capable=false");
    }

    // 2. garnet-hdcp=0 kill-switch -> disabled with zero traffic
    {
        MockSinkAndTa m;
        HdcpSession s {};
        const DisplayBinding bind { 1u, 1u, 1u, 1u, 1u, 1u, LinkTransport::HdmiI2c };
        init(s, bind, HdcpPolicy::from_boot_arg(true, 0u));
        check(!start_auth(s, m.io(), m.psp(), 1000u) &&
              s.state == HdcpState::Disabled &&
              s.last_failure == FailureReason::KillSwitchDisabled &&
              m.i2c_ops_count == 0u && !m.hw_encrypted,
              "garnet-hdcp=0 kill-switch blocks authentication with zero I2C/PSP traffic");
    }

    // 3. Invalid display pipe binding (> 3) fails closed
    {
        MockSinkAndTa m;
        HdcpSession s {};
        const DisplayBinding badBind { 4u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux };
        init(s, badBind, HdcpPolicy::from_boot_arg(false, 0u));
        check(!start_auth(s, m.io(), m.psp(), 1000u) &&
              s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::InvalidBinding,
              "out-of-range DCN 4.01 pipe index fails closed");
    }
}

void test_dp_hdcp23_direct_and_repeater() {
    using namespace rdna4hdcp;

    // 1. Direct DP HDCP 2.3 sink (no stored km -> pairing -> LC -> SKE -> 200ms settle -> Auth)
    {
        MockSinkAndTa m;
        HdcpSession s {};
        const DisplayBinding bind { 0u, 1u, 1u, 1u, 1u, 0u, LinkTransport::DisplayPortAux };
        init(s, bind, HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 1000u;
        check(start_auth(s, m.io(), m.psp(), now), "DP HDCP 2.3 start_auth enters CapProbe");
        run_to_authenticated(s, m, now);
        check(s.state == HdcpState::Authenticated && s.is_authenticated() &&
              s.active_version == HdcpVersion::Hdcp23 && m.hw_encrypted &&
              m.max_aux_chunk_seen <= kDpAuxMaxChunk,
              "DP HDCP 2.3 direct sink authenticates end-to-end with <=16B AUX bursts");

        const auto cap = s.capability_report(true);
        check(cap.link_authenticated && cap.active_version == HdcpVersion::Hdcp23 &&
              !cap.fairplay_cdm_capable,
              "authenticated link-layer HDCP 2.3 still reports fairplay_cdm_capable=false");

        // PSP TA vanishes mid-session -> immediate fail-closed teardown
        m.ta_ready_flag = false;
        check(!step(s, m.io(), m.psp(), now + 10u) &&
              s.state == HdcpState::FailedClosed && !s.is_authenticated() && !m.hw_encrypted,
              "PSP TA loss while authenticated immediately disables encryption and fails closed");
    }

    // 2. DP HDCP 2.3 repeater + dynamic CP_IRQ topology update + rollover rejection
    {
        MockSinkAndTa m;
        m.is_repeater     = true;
        m.use_stored_km   = true;
        m.hdcp2_depth     = 2u;
        m.hdcp2_dev_count = 3u;
        m.hdcp2_seq_num_v = 0u;

        HdcpSession s {};
        const DisplayBinding bind { 3u, 3u, 3u, 3u, 3u, 3u, LinkTransport::DisplayPortAux };
        init(s, bind, HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 2000u;
        check(start_auth(s, m.io(), m.psp(), now), "DP HDCP 2.3 repeater starts");
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && s.active_version == HdcpVersion::Hdcp23 &&
              s.initial_topo_done && s.last_seq_num_v == 0u,
              "DP HDCP 2.3 repeater authenticates with seq_num_V=0 and stream manage");

        // Dynamic downstream hotplug signaled via CP_IRQ with seq_num_V = 1
        m.hdcp2_seq_num_v = 1u;
        m.hdcp2_dev_count = 4u;
        check(on_cp_irq(s, m.io(), m.psp(), now + 50u) &&
              s.state == HdcpState::RepeaterTopology,
              "CP_IRQ READY on authenticated repeater enters RepeaterTopology");
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && s.last_seq_num_v == 1u,
              "dynamic repeater topology update with seq_num_V=1 stays authenticated");

        // Rollover / replay seq_num_V=1 must fail closed and drop encryption
        check(on_cp_irq(s, m.io(), m.psp(), now + 100u) &&
              s.state == HdcpState::RepeaterTopology,
              "second CP_IRQ READY enters RepeaterTopology");
        check(!step(s, m.io(), m.psp(), now + 105u) &&
              s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::SeqNumVRollover &&
              !m.hw_encrypted && !s.is_authenticated(),
              "replayed seq_num_V fails closed and disables encryption immediately");
    }
}

void test_hdmi_hdcp23_direct_and_repeater() {
    using namespace rdna4hdcp;

    // 1. HDMI port 0x74 direct sink HDCP 2.3
    {
        MockSinkAndTa m;
        HdcpSession s {};
        const DisplayBinding bind { 1u, 2u, 2u, 2u, 2u, 1u, LinkTransport::HdmiI2c };
        init(s, bind, HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 5000u;
        check(start_auth(s, m.io(), m.psp(), now), "HDMI HDCP 2.3 start_auth");
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && s.active_version == HdcpVersion::Hdcp23 && m.hw_encrypted,
              "HDMI port 0x74 HDCP 2.3 direct sink authenticates end-to-end");
    }

    // 2. HDMI port 0x74 repeater HDCP 2.3
    {
        MockSinkAndTa m;
        m.is_repeater     = true;
        m.hdcp2_depth     = 2u;
        m.hdcp2_dev_count = 4u;
        HdcpSession s {};
        const DisplayBinding bind { 2u, 0u, 0u, 0u, 0u, 2u, LinkTransport::HdmiI2c };
        init(s, bind, HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 6000u;
        check(start_auth(s, m.io(), m.psp(), now), "HDMI HDCP 2.3 repeater start_auth");
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && s.active_version == HdcpVersion::Hdcp23 && m.hw_encrypted,
              "HDMI port 0x74 HDCP 2.3 repeater authenticates end-to-end");
    }
}

void test_hdcp14_fallback_and_type1_denial() {
    using namespace rdna4hdcp;

    // 1. DP sink supports only HDCP 1.4 (repeater with 5 KSVs -> multi-burst FIFO) under Type 0
    {
        MockSinkAndTa m;
        m.dp_hdcp2_cap     = false;
        m.dp_hdcp14_cap    = true;
        m.is_repeater      = true;
        m.hdcp14_dev_count = 5u;
        HdcpSession s {};
        const DisplayBinding bind { 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux };
        init(s, bind, HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 1000u;
        check(start_auth(s, m.io(), m.psp(), now), "DP HDCP 1.4 fallback start_auth");
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && s.active_version == HdcpVersion::Hdcp14 &&
              m.hw_encrypted && m.dp_ksv_fifo_cursor == 25u,
              "DP HDCP 1.4 repeater fallback completes with multi-burst KSV FIFO");
    }

    // 2. HDMI sink supports only HDCP 1.4 under Type 0
    {
        MockSinkAndTa m;
        m.hdmi_hdcp2_cap = false;
        m.dp_hdcp14_cap  = true;
        HdcpSession s {};
        const DisplayBinding bind { 1u, 1u, 1u, 1u, 1u, 1u, LinkTransport::HdmiI2c };
        init(s, bind, HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 1000u;
        check(start_auth(s, m.io(), m.psp(), now), "HDMI HDCP 1.4 fallback start_auth");
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && s.active_version == HdcpVersion::Hdcp14 && m.hw_encrypted,
              "HDMI HDCP 1.4 direct sink fallback authenticates");
    }

    // 3. Type 1 content forbids fallback to HDCP 1.4
    {
        MockSinkAndTa m;
        m.dp_hdcp2_cap  = false;
        m.dp_hdcp14_cap = true;
        HdcpPolicy pol = HdcpPolicy::from_boot_arg(false, 0u);
        pol.content_type = ContentType::Type1;
        HdcpSession s {};
        const DisplayBinding bind { 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux };
        init(s, bind, pol);
        check(start_auth(s, m.io(), m.psp(), 1000u), "Type 1 probe starts");
        check(!step(s, m.io(), m.psp(), 1001u) &&
              s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::Type1RequiresHdcp23 &&
              !m.hw_encrypted,
              "Type 1 content fails closed instead of falling back to HDCP 1.4");
    }
}

void test_repeater_limits_and_timeouts() {
    using namespace rdna4hdcp;

    // 1. HDCP 2.3 MAX_DEVS_EXCEEDED fails closed
    {
        MockSinkAndTa m;
        m.is_repeater    = true;
        m.hdcp2_max_devs = true;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 100u;
        start_auth(s, m.io(), m.psp(), now);
        run_to_authenticated(s, m, now);
        check(s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::MaxDevsExceeded &&
              !m.hw_encrypted,
              "HDCP 2.3 repeater MAX_DEVS_EXCEEDED rejected fail-closed");
    }

    // 2. HDCP 2.3 MAX_CASCADE_EXCEEDED fails closed
    {
        MockSinkAndTa m;
        m.is_repeater       = true;
        m.hdcp2_max_cascade = true;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::HdmiI2c },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 100u;
        start_auth(s, m.io(), m.psp(), now);
        run_to_authenticated(s, m, now);
        check(s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::MaxCascadeExceeded &&
              !m.hw_encrypted,
              "HDCP 2.3 HDMI repeater MAX_CASCADE_EXCEEDED rejected fail-closed");
    }

    // 3. HDCP 1.4 MAX_DEVS_EXCEEDED fails closed
    {
        MockSinkAndTa m;
        m.dp_hdcp2_cap    = false;
        m.is_repeater     = true;
        m.hdcp14_max_devs = true;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 100u;
        start_auth(s, m.io(), m.psp(), now);
        run_to_authenticated(s, m, now);
        check(s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::MaxDevsExceeded &&
              !m.hw_encrypted,
              "HDCP 1.4 repeater MAX_DEVS_EXCEEDED rejected fail-closed");
    }

    // 4. 100 ms H' timeout
    {
        MockSinkAndTa m;
        m.h_prime_ready = false;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 1000u;
        start_auth(s, m.io(), m.psp(), now);
        step(s, m.io(), m.psp(), now); // CapProbe -> Auth23
        step(s, m.io(), m.psp(), now); // SendAkeInit -> WaitCert
        step(s, m.io(), m.psp(), now); // WaitCert -> WaitHPrime (deadline = 1100)
        check(s.substep == AuthSubstep::Hdcp2WaitHPrime && step(s, m.io(), m.psp(), 1099u),
              "H' polling stays active at 99 ms");
        check(!step(s, m.io(), m.psp(), 1101u) &&
              s.state == HdcpState::Reauth && s.last_failure == FailureReason::TimeoutHPrime,
              "H' exceeding 100 ms triggers TimeoutHPrime -> Reauth");
    }

    // 5. 7 ms DP L' locality timeout (and retry exhaustion)
    {
        MockSinkAndTa m;
        m.use_stored_km = true;
        HdcpPolicy pol = HdcpPolicy::from_boot_arg(false, 0u);
        pol.max_lc_retries = 2u;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux }, pol);
        uint64_t now = 2000u;
        start_auth(s, m.io(), m.psp(), now);
        step(s, m.io(), m.psp(), now); // CapProbe -> Auth23
        step(s, m.io(), m.psp(), now); // SendAkeInit
        step(s, m.io(), m.psp(), now); // WaitCert
        step(s, m.io(), m.psp(), now); // WaitHPrime -> LocalityCheck
        step(s, m.io(), m.psp(), now); // SendLcInit (deadline = 2007)
        check(s.state == HdcpState::LocalityCheck && s.substep == AuthSubstep::Hdcp2WaitLPrime,
              "entered LocalityCheck WaitLPrime");
        // Miss 7 ms window on attempt 1 -> retries SendLcInit
        check(step(s, m.io(), m.psp(), 2008u) && s.substep == AuthSubstep::Hdcp2SendLcInit,
              "L' > 7 ms triggers bounded LC retry");
        step(s, m.io(), m.psp(), 2010u); // SendLcInit attempt 2 (deadline = 2017)
        check(!step(s, m.io(), m.psp(), 2018u) &&
              s.state == HdcpState::Reauth && s.last_failure == FailureReason::TimeoutLPrime,
              "exhausting LC retries on 7 ms timeout enters Reauth (TimeoutLPrime)");
    }

    // 6. 200 ms E_kh(km) pairing timeout
    {
        MockSinkAndTa m;
        m.pairing_ready = false;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 3000u;
        start_auth(s, m.io(), m.psp(), now);
        step(s, m.io(), m.psp(), now); // CapProbe
        step(s, m.io(), m.psp(), now); // AkeInit
        step(s, m.io(), m.psp(), now); // WaitCert
        step(s, m.io(), m.psp(), now); // WaitHPrime -> WaitPairing (deadline = 3200)
        check(s.substep == AuthSubstep::Hdcp2WaitPairing && step(s, m.io(), m.psp(), 3200u),
              "E_kh(km) pairing waits up to exact 200 ms deadline");
        check(!step(s, m.io(), m.psp(), 3201u) &&
              s.state == HdcpState::Reauth && s.last_failure == FailureReason::TimeoutPairing,
              "E_kh(km) exceeding 200 ms triggers TimeoutPairing");
    }

    // 7. 3 s repeater topology timeout
    {
        MockSinkAndTa m;
        m.is_repeater    = true;
        m.use_stored_km  = true;
        m.repeater_ready = false;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 4000u;
        start_auth(s, m.io(), m.psp(), now);
        for (int i = 0; i < 8; ++i) step(s, m.io(), m.psp(), now);
        check(s.state == HdcpState::RepeaterTopology &&
              step(s, m.io(), m.psp(), 7000u),
              "repeater topology stays pending up to 3000 ms");
        check(!step(s, m.io(), m.psp(), 7001u) &&
              s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::TimeoutRepeaterTopology &&
              !m.hw_encrypted,
              "repeater topology exceeding 3 s fails closed");
    }
}

void test_cp_irq_ri_integrity_and_teardown() {
    using namespace rdna4hdcp;

    // 1. DP CP_IRQ LINK_INTEGRITY_FAILURE -> disables encryption -> Reauth -> re-authenticates
    {
        MockSinkAndTa m;
        m.use_stored_km = true;
        HdcpSession s {};
        init(s, DisplayBinding{ 0u, 0u, 0u, 0u, 0u, 0u, LinkTransport::DisplayPortAux },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 1000u;
        start_auth(s, m.io(), m.psp(), now);
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && m.hw_encrypted, "DP HDCP 2.3 initially authenticated");

        m.dp_rx_status_extra = kDpHdcp2RxStatusLinkFail;
        check(!on_cp_irq(s, m.io(), m.psp(), now + 10u) &&
              s.state == HdcpState::Reauth &&
              s.last_failure == FailureReason::LinkIntegrityFailure &&
              !m.hw_encrypted && !s.is_authenticated(),
              "CP_IRQ LINK_INTEGRITY_FAILURE immediately drops encryption and enters Reauth");

        m.dp_rx_status_extra = 0u;
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && m.hw_encrypted && s.reauth_count == 1u,
              "Reauth recovers cleanly to Authenticated after transient link failure");
    }

    // 2. HDMI HDCP 1.4 Ri' integrity polling & reauth budget exhaustion
    {
        MockSinkAndTa m;
        m.hdmi_hdcp2_cap = false;
        m.dp_hdcp14_cap  = true;
        HdcpPolicy pol = HdcpPolicy::from_boot_arg(false, 0u);
        pol.max_reauth_attempts = 1u;
        HdcpSession s {};
        init(s, DisplayBinding{ 2u, 2u, 2u, 2u, 2u, 2u, LinkTransport::HdmiI2c }, pol);
        uint64_t now = 1000u;
        start_auth(s, m.io(), m.psp(), now);
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && s.active_version == HdcpVersion::Hdcp14,
              "HDMI HDCP 1.4 authenticated");

        // Good Ri' poll at +2000 ms stays authenticated
        now += kLinkIntegrityPollMs;
        check(step(s, m.io(), m.psp(), now) && s.is_authenticated() && s.poll_pass_count == 1u,
              "HDMI HDCP 1.4 Ri' integrity poll succeeds");

        // Mismatched Ri' drops encryption -> Reauth -> exhausts budget -> FailedClosed
        m.ri_valid = false;
        now += kLinkIntegrityPollMs;
        check(!step(s, m.io(), m.psp(), now) &&
              s.state == HdcpState::Reauth &&
              s.last_failure == FailureReason::RiPrimeMismatch &&
              !m.hw_encrypted,
              "HDMI HDCP 1.4 Ri' mismatch drops encryption and enters Reauth");
        // Reauth attempt 1 succeeds auth, then fails Ri' again -> attempt 2 > budget(1) -> FailedClosed
        run_to_authenticated(s, m, now);
        check(s.is_authenticated(), "first Reauth recovers to Authenticated");
        now += kLinkIntegrityPollMs;
        check(!step(s, m.io(), m.psp(), now) && s.state == HdcpState::Reauth,
              "second Ri' mismatch enters Reauth");
        check(!step(s, m.io(), m.psp(), now + 5u) &&
              s.state == HdcpState::FailedClosed &&
              s.last_failure == FailureReason::ReauthBudgetExhausted &&
              !m.hw_encrypted,
              "exceeding max_reauth_attempts fails closed");
    }

    // 3. Immediate HPD unplug, modeset, and S3 suspend teardown scrub all session state
    for (int kind = 0; kind < 3; ++kind) {
        MockSinkAndTa m;
        HdcpSession s {};
        init(s, DisplayBinding{ 1u, 1u, 1u, 1u, 1u, 1u, LinkTransport::DisplayPortAux },
             HdcpPolicy::from_boot_arg(false, 0u));
        uint64_t now = 1000u;
        start_auth(s, m.io(), m.psp(), now);
        run_to_authenticated(s, m, now);
        check(s.is_authenticated() && m.hw_encrypted && m.active_handle != 0u,
              "authenticated before teardown event");

        if (kind == 0) {
            on_hpd_unplug(s, m.psp());
            check(s.last_failure == FailureReason::HpdUnplugged, "HPD unplug records reason");
        } else if (kind == 1) {
            on_modeset_begin(s, m.psp());
            check(s.last_failure == FailureReason::ModesetReset, "modeset records reason");
        } else {
            on_s3_suspend(s, m.psp());
            check(s.last_failure == FailureReason::S3Suspend, "S3 suspend records reason");
        }

        bool secretsZeroed = true;
        for (uint8_t b : s.cert_rx) { if (b != 0u) secretsZeroed = false; }
        check(s.state == HdcpState::Disabled && !s.is_authenticated() && !s.encrypted &&
              s.psp_session_handle == 0u && !m.hw_encrypted && m.active_handle == 0u &&
              m.enc_disable_calls == 1u && m.destroy_calls == 1u && m.dtm_disable_calls == 1u &&
              secretsZeroed,
              "teardown immediately disables encryption, destroys PSP session, drops DTM, and scrubs secrets");
    }
}

} // namespace

int main() {
    test_wire_helpers_and_validation();
    test_fail_closed_and_kill_switch();
    test_dp_hdcp23_direct_and_repeater();
    test_hdmi_hdcp23_direct_and_repeater();
    test_hdcp14_fallback_and_type1_denial();
    test_repeater_limits_and_timeouts();
    test_cp_irq_ri_integrity_and_teardown();

    std::printf("dcn41_hdcp_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed == 0 ? 0 : 1;
}
