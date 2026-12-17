// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Freestanding DCN 4.01 HDCP 1.4 and HDCP 2.2/2.3 link-layer protocol state machine,
// DisplayPort AUX DPCD (0x68000..0x6803B, 0x69000..0x6951F) and HDMI I2C port 0x74
// register/message helpers, repeater topology verification, timeout enforcement,
// and fail-closed teardown policy.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rdna4hdcp {

// ---- Boot-Arg Policy (garnet-hdcp=0 explicit kill-switch) ----

constexpr bool boot_arg_enabled(bool arg_present, uint32_t arg_value) {
    return !arg_present || arg_value != 0u;
}

// ---- DisplayPort AUX DPCD HDCP 1.4 Register Map (0x68000..0x6803B) ----

constexpr uint32_t kDpAuxMaxChunk            = 16u;
constexpr uint32_t kDpcdDeviceServiceIrq     = 0x00201u;
constexpr uint8_t  kDpcdIrqCpBit             = 0x04u;

constexpr uint32_t kDpcdHdcp14Bksv           = 0x68000u; // 5 B RO
constexpr uint32_t kDpcdHdcp14R0Prime        = 0x68005u; // 2 B RO
constexpr uint32_t kDpcdHdcp14Aksv           = 0x68007u; // 5 B WO
constexpr uint32_t kDpcdHdcp14An             = 0x6800Cu; // 8 B WO
constexpr uint32_t kDpcdHdcp14VPrimeH0       = 0x68014u; // 4 B RO
constexpr uint32_t kDpcdHdcp14VPrimeH1       = 0x68018u; // 4 B RO
constexpr uint32_t kDpcdHdcp14VPrimeH2       = 0x6801Cu; // 4 B RO
constexpr uint32_t kDpcdHdcp14VPrimeH3       = 0x68020u; // 4 B RO
constexpr uint32_t kDpcdHdcp14VPrimeH4       = 0x68024u; // 4 B RO
constexpr uint32_t kDpcdHdcp14Bcaps          = 0x68028u; // 1 B RO
constexpr uint32_t kDpcdHdcp14Bstatus        = 0x68029u; // 1 B RO
constexpr uint32_t kDpcdHdcp14Binfo          = 0x6802Au; // 2 B RO
constexpr uint32_t kDpcdHdcp14KsvFifo        = 0x6802Cu; // 15 B RO (3 KSVs per burst)
constexpr uint32_t kDpcdHdcp14Ainfo          = 0x6803Bu; // 1 B RW

constexpr uint32_t kHdcp14KsvBytes           = 5u;
constexpr uint32_t kHdcp14AnBytes            = 8u;
constexpr uint32_t kHdcp14VPrimeBytes        = 20u;
constexpr uint32_t kDpcdHdcp14KsvFifoBurst   = 15u;
constexpr uint32_t kHdcp14MaxDevices         = 127u;
constexpr uint32_t kHdcp14MaxDepth           = 7u;

constexpr uint8_t  kDpBcapsHdcpCapable       = 0x01u;
constexpr uint8_t  kDpBcapsRepeater          = 0x02u;

constexpr uint8_t  kDpBstatusReady           = 0x01u;
constexpr uint8_t  kDpBstatusR0Avail         = 0x02u;
constexpr uint8_t  kDpBstatusLinkIntegrity   = 0x04u;
constexpr uint8_t  kDpBstatusReauthReq       = 0x08u;

constexpr uint8_t  kDpAinfoReauthEnableIrq   = 0x01u;

// ---- DisplayPort AUX DPCD HDCP 2.2/2.3 Register Map (0x69000..0x6951F) ----

constexpr uint32_t kDpcdHdcp2Rtx             = 0x69000u; // 8 B WO
constexpr uint32_t kDpcdHdcp2TxCaps          = 0x69008u; // 3 B WO
constexpr uint32_t kDpcdHdcp2CertRx          = 0x6900Bu; // 522 B RO
constexpr uint32_t kDpcdHdcp2Rrx             = 0x69215u; // 8 B RO
constexpr uint32_t kDpcdHdcp2RxCaps          = 0x6921Du; // 3 B RO
constexpr uint32_t kDpcdHdcp2EkpubKm         = 0x69220u; // 128 B WO
constexpr uint32_t kDpcdHdcp2EkhKmWrite      = 0x692A0u; // 16 B WO
constexpr uint32_t kDpcdHdcp2MWrite          = 0x692B0u; // 16 B WO
constexpr uint32_t kDpcdHdcp2HPrime          = 0x692C0u; // 32 B RO
constexpr uint32_t kDpcdHdcp2EkhKmRead       = 0x692E0u; // 16 B RO
constexpr uint32_t kDpcdHdcp2Rn              = 0x692F0u; // 8 B WO
constexpr uint32_t kDpcdHdcp2LPrime          = 0x692F8u; // 32 B RO
constexpr uint32_t kDpcdHdcp2EdkeyKs         = 0x69318u; // 16 B WO
constexpr uint32_t kDpcdHdcp2Riv             = 0x69328u; // 8 B WO
constexpr uint32_t kDpcdHdcp2RxInfo          = 0x69330u; // 2 B RO
constexpr uint32_t kDpcdHdcp2SeqNumV         = 0x69332u; // 3 B RO
constexpr uint32_t kDpcdHdcp2VPrime          = 0x69335u; // 16 B RO
constexpr uint32_t kDpcdHdcp2ReceiverIdList  = 0x69345u; // 155 B RO (up to 31 * 5 B)
constexpr uint32_t kDpcdHdcp2V               = 0x693E0u; // 16 B WO
constexpr uint32_t kDpcdHdcp2SeqNumM         = 0x693F0u; // 3 B WO
constexpr uint32_t kDpcdHdcp2K               = 0x693F3u; // 2 B WO
constexpr uint32_t kDpcdHdcp2StreamIdType    = 0x693F5u; // 126 B WO
constexpr uint32_t kDpcdHdcp2MPrime          = 0x69473u; // 32 B RO
constexpr uint32_t kDpcdHdcp2RxStatus        = 0x69493u; // 1 B RO
constexpr uint32_t kDpcdHdcp2Type            = 0x69494u; // 1 B WO
constexpr uint32_t kDpcdHdcp2RangeEnd        = 0x6951Fu;

constexpr uint32_t kHdcp2RtxBytes            = 8u;
constexpr uint32_t kHdcp2TxCapsBytes         = 3u;
constexpr uint32_t kHdcp2CertRxBytes         = 522u;
constexpr uint32_t kHdcp2RrxBytes            = 8u;
constexpr uint32_t kHdcp2RxCapsBytes         = 3u;
constexpr uint32_t kHdcp2EkpubKmBytes        = 128u;
constexpr uint32_t kHdcp2EkhKmBytes          = 16u;
constexpr uint32_t kHdcp2MBytes              = 16u;
constexpr uint32_t kHdcp2HPrimeBytes         = 32u;
constexpr uint32_t kHdcp2RnBytes             = 8u;
constexpr uint32_t kHdcp2LPrimeBytes         = 32u;
constexpr uint32_t kHdcp2EdkeyKsBytes        = 16u;
constexpr uint32_t kHdcp2RivBytes            = 8u;
constexpr uint32_t kHdcp2RxInfoBytes         = 2u;
constexpr uint32_t kHdcp2SeqNumBytes         = 3u;
constexpr uint32_t kHdcp2VPrimeBytes         = 16u;
constexpr uint32_t kHdcp2VAckBytes           = 16u;
constexpr uint32_t kHdcp2MPrimeBytes         = 32u;
constexpr uint32_t kHdcp2ReceiverIdBytes     = 5u;
constexpr uint32_t kHdcp2MaxDevices          = 31u;
constexpr uint32_t kHdcp2MaxDepth            = 4u;
constexpr uint32_t kHdcp2MaxRxIdListBytes    = kHdcp2MaxDevices * kHdcp2ReceiverIdBytes; // 155 B

static_assert(kDpcdHdcp14KsvFifo + kDpcdHdcp14KsvFifoBurst == kDpcdHdcp14Ainfo,
              "DPCD HDCP 1.4 KSV FIFO must end right before Ainfo (0x6803B)");
static_assert(kDpcdHdcp2CertRx + kHdcp2CertRxBytes == kDpcdHdcp2Rrx,
              "DPCD HDCP 2.x cert_rx must end right before rrx (0x69215)");
static_assert(kDpcdHdcp2ReceiverIdList + kHdcp2MaxRxIdListBytes == kDpcdHdcp2V,
              "DPCD HDCP 2.x ReceiverIDList must end right before V (0x693E0)");

constexpr uint8_t  kDpHdcp2RxCapsVersion     = 0x02u;
constexpr uint8_t  kDpHdcp2RxCapsRepeater    = 0x01u;
constexpr uint8_t  kDpHdcp2RxCapsCapable     = 0x02u;

constexpr uint8_t  kDpHdcp2RxStatusReady     = 0x01u;
constexpr uint8_t  kDpHdcp2RxStatusHPrime    = 0x02u;
constexpr uint8_t  kDpHdcp2RxStatusPairing   = 0x04u;
constexpr uint8_t  kDpHdcp2RxStatusReauthReq = 0x08u;
constexpr uint8_t  kDpHdcp2RxStatusLinkFail  = 0x10u;

// ---- HDMI I2C DDC Port 0x74 Register Map (HDCP 1.4 & 2.2/2.3) ----

constexpr uint8_t  kHdmiHdcpI2cAddr7         = 0x3Au; // 7-bit address for 8-bit port 0x74/0x75
constexpr uint8_t  kHdmiHdcpI2cAddr8Write    = 0x74u;
constexpr uint8_t  kHdmiHdcpI2cAddr8Read     = 0x75u;

// HDMI HDCP 1.4 offsets on port 0x74
constexpr uint8_t  kHdmiHdcp14Bksv           = 0x00u; // 5 B RO
constexpr uint8_t  kHdmiHdcp14RiPrime        = 0x08u; // 2 B RO
constexpr uint8_t  kHdmiHdcp14PjPrime        = 0x0Au; // 1 B RO
constexpr uint8_t  kHdmiHdcp14Aksv           = 0x10u; // 5 B WO
constexpr uint8_t  kHdmiHdcp14Ainfo          = 0x15u; // 1 B WO
constexpr uint8_t  kHdmiHdcp14An             = 0x18u; // 8 B WO
constexpr uint8_t  kHdmiHdcp14VPrimeH0       = 0x20u; // 20 B RO (0x20..0x33)
constexpr uint8_t  kHdmiHdcp14Bcaps          = 0x40u; // 1 B RO
constexpr uint8_t  kHdmiHdcp14Bstatus        = 0x41u; // 2 B RO
constexpr uint8_t  kHdmiHdcp14KsvFifo        = 0x43u; // N * 5 B RO

constexpr uint8_t  kHdmiBcapsRepeater        = 0x40u;
constexpr uint8_t  kHdmiBcapsReady           = 0x20u;
constexpr uint8_t  kHdmiBcapsFast            = 0x10u;
constexpr uint8_t  kHdmiBcaps11Features      = 0x02u;

// HDMI HDCP 2.2/2.3 offsets on port 0x74
constexpr uint8_t  kHdmiHdcp2Version         = 0x50u; // 1 B RO (bit 2 = HDCP 2.2/2.3 capable)
constexpr uint8_t  kHdmiHdcp2WriteMessage    = 0x60u; // WO
constexpr uint8_t  kHdmiHdcp2RxStatus        = 0x70u; // 2 B RO (LE)
constexpr uint8_t  kHdmiHdcp2ReadMessage     = 0x80u; // RO

constexpr uint8_t  kHdmiHdcp2VersionCapBit   = 0x04u;
constexpr uint16_t kHdmiRxStatusMsgSizeMask  = 0x03FFu;
constexpr uint16_t kHdmiRxStatusReadyBit     = 0x0400u;
constexpr uint16_t kHdmiRxStatusReauthBit    = 0x0800u;

constexpr uint32_t kHdmiMaxMsgBytes          = 544u; // >= AKE_Send_Cert (534 B)

// HDCP 2.2/2.3 Message IDs (Table 2.2)
namespace Hdcp2MsgId {
    constexpr uint8_t AkeInit                  = 2u;
    constexpr uint8_t AkeSendCert              = 3u;
    constexpr uint8_t AkeNoStoredKm            = 4u;
    constexpr uint8_t AkeStoredKm              = 5u;
    constexpr uint8_t AkeSendHPrime            = 7u;
    constexpr uint8_t AkeSendPairingInfo       = 8u;
    constexpr uint8_t LcInit                   = 9u;
    constexpr uint8_t LcSendLPrime             = 10u;
    constexpr uint8_t SkeSendEks               = 11u;
    constexpr uint8_t RepeaterSendReceiverIds  = 12u;
    constexpr uint8_t RepeaterSendAck          = 15u;
    constexpr uint8_t RepeaterStreamManage     = 16u;
    constexpr uint8_t RepeaterStreamReady      = 17u;
}

// ---- Spec-Mandated Timeout & Cadence Constants (ms) ----

constexpr uint32_t kTimeoutCertRxMs          = 100u;
constexpr uint32_t kTimeoutHPrimeMs          = 100u;  // 100 ms H' deadline
constexpr uint32_t kTimeoutLPrimeDpMs        = 7u;    // 7 ms DP L' locality deadline
constexpr uint32_t kTimeoutLPrimeHdmiMs      = 20u;   // 20 ms HDMI L' locality deadline
constexpr uint32_t kTimeoutPairingEkhKmMs    = 200u;  // 200 ms E_kh(km) pairing deadline
constexpr uint32_t kTimeoutRepeaterTopoMs    = 3000u; // 3 s HDCP 2.2/2.3 repeater topology deadline
constexpr uint32_t kTimeoutStreamReadyMs     = 100u;  // 100 ms M' stream-ready deadline
constexpr uint32_t kHdcp2SkeToEncDelayMs     = 200u;  // 200 ms minimum settle after SKE_Send_Eks
constexpr uint32_t kTimeoutHdcp14R0Ms        = 100u;  // 100 ms R0' compute wait
constexpr uint32_t kTimeoutHdcp14RepeaterMs  = 5000u; // 5 s HDCP 1.4 repeater READY deadline
constexpr uint32_t kLinkIntegrityPollMs      = 2000u; // 2 s Ri' / status poll interval
constexpr uint32_t kDefaultMaxLcRetries      = 16u;
constexpr uint32_t kDefaultMaxReauthAttempts = 3u;

// ---- Core Enums & Structs ----

enum class LinkTransport : uint8_t {
    DisplayPortAux = 0u,
    HdmiI2c        = 1u,
};

enum class HdcpVersion : uint8_t {
    None   = 0u,
    Hdcp14 = 1u,
    Hdcp23 = 2u,
};

enum class ContentType : uint8_t {
    Type0 = 0u, // Permits HDCP 2.3/2.2 or fallback to HDCP 1.4
    Type1 = 1u, // Strictly requires HDCP 2.2/2.3 end-to-end (no 1.4 or 2.0 repeater)
};

enum class HdcpState : uint8_t {
    Disabled = 0u,
    CapProbe,
    Auth23,
    FallbackAuth14,
    Authenticated,
    LocalityCheck,
    RepeaterTopology,
    LinkIntegrityPoll,
    Reauth,
    FailedClosed,
};

enum class AuthSubstep : uint8_t {
    None = 0u,
    // HDCP 2.2/2.3
    Hdcp2SendAkeInit,
    Hdcp2WaitCert,
    Hdcp2WaitHPrime,
    Hdcp2WaitPairing,
    Hdcp2SendLcInit,
    Hdcp2WaitLPrime,
    Hdcp2SendSke,
    Hdcp2WaitEncDelay,
    Hdcp2WaitRepeaterReady,
    Hdcp2SendStreamManage,
    Hdcp2WaitMPrime,
    // HDCP 1.4
    Hdcp14Start,
    Hdcp14WaitR0,
    Hdcp14WaitRepeaterReady,
};

enum class FailureReason : uint8_t {
    None = 0u,
    KillSwitchDisabled,
    InvalidBinding,
    PspTaUnavailable,
    DtmTopologyFailed,
    TransportError,
    SinkNotCapable,
    Type1RequiresHdcp23,
    SessionCreateFailed,
    CertValidationFailed,
    TimeoutCertRx,
    TimeoutHPrime,
    HPrimeMismatch,
    TimeoutPairing,
    PairingStoreFailed,
    TimeoutLPrime,
    LPrimeMismatch,
    SkePrepareFailed,
    TimeoutRepeaterTopology,
    MaxDevsExceeded,
    MaxCascadeExceeded,
    Type1TopologyDenied,
    SeqNumVInvalid,
    SeqNumVRollover,
    RepeaterAuthFailed,
    TimeoutStreamReady,
    MPrimeMismatch,
    InvalidKsv,
    R0Mismatch,
    EncryptionEnableFailed,
    LinkIntegrityFailure,
    RiPrimeMismatch,
    ReauthRequested,
    ReauthBudgetExhausted,
    HpdUnplugged,
    ModesetReset,
    S3Suspend,
};

struct DisplayBinding {
    uint32_t      otg        = 0u;
    uint32_t      dig        = 0u;
    uint32_t      link       = 0u;
    uint32_t      hpd        = 0u;
    uint32_t      aux_or_ddc = 0u;
    uint32_t      display_id = 0u;
    LinkTransport transport  = LinkTransport::DisplayPortAux;
};

constexpr bool binding_valid(const DisplayBinding &b) {
    return b.otg < 4u && b.dig < 4u && b.link < 4u && b.hpd < 4u && b.aux_or_ddc < 4u;
}

struct HdcpPolicy {
    bool        enabled                = true;  // Default-ON; garnet-hdcp=0 disables
    bool        allow_hdcp23           = true;
    bool        allow_hdcp14_fallback  = true;
    ContentType content_type           = ContentType::Type0;
    uint32_t    max_lc_retries         = kDefaultMaxLcRetries;
    uint32_t    max_reauth_attempts    = kDefaultMaxReauthAttempts;

    static constexpr HdcpPolicy from_boot_arg(bool arg_present, uint32_t arg_value) {
        HdcpPolicy p {};
        p.enabled = boot_arg_enabled(arg_present, arg_value);
        return p;
    }
};

struct HdcpTimeouts {
    uint32_t cert_rx_ms          = kTimeoutCertRxMs;
    uint32_t h_prime_ms          = kTimeoutHPrimeMs;
    uint32_t l_prime_dp_ms       = kTimeoutLPrimeDpMs;
    uint32_t l_prime_hdmi_ms     = kTimeoutLPrimeHdmiMs;
    uint32_t pairing_ekh_km_ms   = kTimeoutPairingEkhKmMs;
    uint32_t repeater_topo_ms    = kTimeoutRepeaterTopoMs;
    uint32_t stream_ready_ms     = kTimeoutStreamReadyMs;
    uint32_t ske_to_enc_delay_ms = kHdcp2SkeToEncDelayMs;
    uint32_t hdcp14_r0_ms        = kTimeoutHdcp14R0Ms;
    uint32_t hdcp14_repeater_ms  = kTimeoutHdcp14RepeaterMs;
    uint32_t link_poll_ms        = kLinkIntegrityPollMs;

    constexpr uint32_t l_prime_ms(LinkTransport t) const {
        return (t == LinkTransport::DisplayPortAux) ? l_prime_dp_ms : l_prime_hdmi_ms;
    }
};

// Explicit capability boundary between link-layer HDCP and macOS FairPlay CDM.
struct HdcpCapabilityReport {
    bool        policy_enabled       = false;
    bool        psp_ta_ready         = false;
    bool        sink_hdcp14_capable  = false;
    bool        sink_hdcp23_capable  = false;
    bool        link_hdcp14_capable  = false;
    bool        link_hdcp23_capable  = false;
    bool        link_authenticated   = false;
    bool        fairplay_cdm_capable = false; // Always false: requires Apple-signed FairPlay CDM/entitlements
    HdcpVersion active_version       = HdcpVersion::None;
    HdcpState   state                = HdcpState::Disabled;
    FailureReason last_failure       = FailureReason::None;
};

constexpr const char *hdcp_scope_boundary_note() {
    return "Link-layer HDCP 1.4/2.3 protects external DP/HDMI links via PSP TA; "
           "macOS FairPlay / CoreMedia CDM additionally requires Apple-signed keys and entitlements.";
}

// ---- Wire Protocol Parsing & Validation Helpers ----

inline uint8_t popcount8(uint8_t v) {
    uint8_t c = 0u;
    while (v != 0u) {
        c += static_cast<uint8_t>(v & 1u);
        v >>= 1u;
    }
    return c;
}

// HDCP 1.4 mandates every valid 40-bit KSV contains exactly 20 ones and 20 zeros.
inline bool ksv_is_valid(const uint8_t ksv[kHdcp14KsvBytes]) {
    if (!ksv) return false;
    uint32_t ones = 0u;
    for (uint32_t i = 0u; i < kHdcp14KsvBytes; ++i) {
        ones += popcount8(ksv[i]);
    }
    return ones == 20u;
}

inline uint16_t load_le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u);
}

inline uint16_t load_be16(const uint8_t *p) {
    return (static_cast<uint16_t>(p[0]) << 8u) | static_cast<uint16_t>(p[1]);
}

inline uint32_t load_be24(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 16u) |
           (static_cast<uint32_t>(p[1]) << 8u)  |
           static_cast<uint32_t>(p[2]);
}

struct Hdcp2RxCaps {
    uint8_t version      = 0u;
    bool    hdcp_capable = false;
    bool    repeater     = false;

    bool valid_hdcp2() const {
        return version == kDpHdcp2RxCapsVersion && hdcp_capable;
    }
};

inline Hdcp2RxCaps parse_dp_hdcp2_rxcaps(const uint8_t raw[kHdcp2RxCapsBytes]) {
    Hdcp2RxCaps c {};
    if (!raw) return c;
    c.version      = raw[0];
    c.hdcp_capable = (raw[2] & kDpHdcp2RxCapsCapable) != 0u;
    c.repeater     = (raw[2] & kDpHdcp2RxCapsRepeater) != 0u;
    return c;
}

inline Hdcp2RxCaps parse_hdmi_hdcp2_rxcaps(const uint8_t raw[kHdcp2RxCapsBytes]) {
    Hdcp2RxCaps c {};
    if (!raw) return c;
    c.version      = raw[0];
    // HDMI AKE_Send_Cert RxCaps carries version 0x02 and bit 0 = REPEATER;
    // HDCP 2.2/2.3 capability on HDMI is advertised via HDCP2Version (0x50 bit 2).
    c.hdcp_capable = (raw[0] == kDpHdcp2RxCapsVersion);
    c.repeater     = (raw[2] & 0x01u) != 0u;
    return c;
}

struct Hdcp2RxInfo {
    uint16_t raw                        = 0u;
    uint8_t  depth                      = 0u;
    uint8_t  device_count               = 0u;
    bool     max_devs_exceeded          = false;
    bool     max_cascade_exceeded       = false;
    bool     hdcp20_repeater_downstream = false;
    bool     hdcp1_device_downstream    = false;
};

inline Hdcp2RxInfo parse_hdcp2_rx_info(const uint8_t raw[kHdcp2RxInfoBytes]) {
    Hdcp2RxInfo info {};
    if (!raw) return info;
    const uint16_t w = load_be16(raw);
    info.raw                        = w;
    info.depth                      = static_cast<uint8_t>((w >> 9u) & 0x07u);
    info.device_count               = static_cast<uint8_t>((w >> 4u) & 0x1Fu);
    info.max_devs_exceeded          = (w & 0x0008u) != 0u;
    info.max_cascade_exceeded       = (w & 0x0004u) != 0u;
    info.hdcp20_repeater_downstream = (w & 0x0002u) != 0u;
    info.hdcp1_device_downstream    = (w & 0x0001u) != 0u;
    return info;
}

inline bool validate_hdcp2_topology(const Hdcp2RxInfo &info, ContentType content_type,
                                    FailureReason &out_reason) {
    if (info.max_devs_exceeded || info.device_count > kHdcp2MaxDevices) {
        out_reason = FailureReason::MaxDevsExceeded;
        return false;
    }
    if (info.max_cascade_exceeded || info.depth > kHdcp2MaxDepth) {
        out_reason = FailureReason::MaxCascadeExceeded;
        return false;
    }
    if (content_type == ContentType::Type1 &&
        (info.hdcp1_device_downstream || info.hdcp20_repeater_downstream)) {
        out_reason = FailureReason::Type1TopologyDenied;
        return false;
    }
    out_reason = FailureReason::None;
    return true;
}

inline bool validate_seq_num_v(uint32_t seq_num_v, bool is_initial,
                               uint32_t prev_seq_num_v, FailureReason &out_reason) {
    if (seq_num_v > 0x00FFFFFFu) {
        out_reason = FailureReason::SeqNumVInvalid;
        return false;
    }
    if (is_initial) {
        if (seq_num_v != 0u) {
            out_reason = FailureReason::SeqNumVInvalid;
            return false;
        }
        out_reason = FailureReason::None;
        return true;
    }
    if (prev_seq_num_v >= 0x00FFFFFFu || seq_num_v == 0u || seq_num_v <= prev_seq_num_v) {
        out_reason = FailureReason::SeqNumVRollover;
        return false;
    }
    out_reason = FailureReason::None;
    return true;
}

struct Hdcp14Topology {
    uint16_t raw                  = 0u;
    uint8_t  device_count         = 0u;
    uint8_t  depth                = 0u;
    bool     max_devs_exceeded    = false;
    bool     max_cascade_exceeded = false;
    bool     hdmi_mode            = false;
};

inline Hdcp14Topology parse_hdcp14_binfo(const uint8_t raw[2]) {
    Hdcp14Topology t {};
    if (!raw) return t;
    const uint16_t w = load_le16(raw);
    t.raw                  = w;
    t.device_count         = static_cast<uint8_t>(w & 0x007Fu);
    t.max_devs_exceeded    = (w & 0x0080u) != 0u;
    t.depth                = static_cast<uint8_t>((w >> 8u) & 0x0007u);
    t.max_cascade_exceeded = (w & 0x0800u) != 0u;
    t.hdmi_mode            = (w & 0x1000u) != 0u;
    return t;
}

inline bool validate_hdcp14_topology(const Hdcp14Topology &t, FailureReason &out_reason) {
    if (t.max_devs_exceeded || t.device_count > kHdcp14MaxDevices) {
        out_reason = FailureReason::MaxDevsExceeded;
        return false;
    }
    if (t.max_cascade_exceeded || t.depth > kHdcp14MaxDepth) {
        out_reason = FailureReason::MaxCascadeExceeded;
        return false;
    }
    out_reason = FailureReason::None;
    return true;
}

struct HdmiHdcp2RxStatus {
    uint16_t message_size = 0u;
    bool     ready        = false;
    bool     reauth_req   = false;
};

inline HdmiHdcp2RxStatus parse_hdmi_rx_status(const uint8_t raw[2]) {
    HdmiHdcp2RxStatus s {};
    if (!raw) return s;
    const uint16_t w = load_le16(raw);
    s.message_size = static_cast<uint16_t>(w & kHdmiRxStatusMsgSizeMask);
    s.ready        = (w & kHdmiRxStatusReadyBit) != 0u;
    s.reauth_req   = (w & kHdmiRxStatusReauthBit) != 0u;
    return s;
}

// ---- Hardware Transport & PSP TA Callback Contracts ----

struct LinkTransportOps {
    void *ctx = nullptr;
    bool (*dpcd_read)(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)        = nullptr;
    bool (*dpcd_write)(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len) = nullptr;
    bool (*i2c_read)(void *ctx, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len)        = nullptr;
    bool (*i2c_write)(void *ctx, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len) = nullptr;
};

struct PspTaCryptoOps {
    void *ctx = nullptr;

    // Must return true strictly when both TA_FW_TYPE_PSP_HDCP and TA_FW_TYPE_PSP_DTM
    // have live, verified PSP session IDs.
    bool (*ta_ready)(void *ctx) = nullptr;

    bool (*dtm_update_topology)(void *ctx, const DisplayBinding &binding, bool enable) = nullptr;

    // HDCP 2.2/2.3 TA operations
    bool (*hdcp2_create_session)(void *ctx, uint32_t display_id, uint32_t *out_handle) = nullptr;
    bool (*hdcp2_destroy_session)(void *ctx, uint32_t handle) = nullptr;
    bool (*hdcp2_prepare_ake_init)(void *ctx, uint32_t handle,
                                   uint8_t out_rtx[kHdcp2RtxBytes],
                                   uint8_t out_txcaps[kHdcp2TxCapsBytes]) = nullptr;
    bool (*hdcp2_validate_cert_and_km)(void *ctx, uint32_t handle,
                                       const uint8_t cert_rx[kHdcp2CertRxBytes],
                                       const uint8_t rrx[kHdcp2RrxBytes],
                                       const uint8_t rxcaps[kHdcp2RxCapsBytes],
                                       bool *out_use_stored_km,
                                       uint8_t out_ekpub_km[kHdcp2EkpubKmBytes],
                                       uint8_t out_ekh_km[kHdcp2EkhKmBytes],
                                       uint8_t out_m[kHdcp2MBytes]) = nullptr;
    bool (*hdcp2_validate_h_prime)(void *ctx, uint32_t handle,
                                   const uint8_t h_prime[kHdcp2HPrimeBytes]) = nullptr;
    bool (*hdcp2_store_pairing_info)(void *ctx, uint32_t handle,
                                     const uint8_t ekh_km[kHdcp2EkhKmBytes]) = nullptr;
    bool (*hdcp2_prepare_lc_init)(void *ctx, uint32_t handle,
                                  uint8_t out_rn[kHdcp2RnBytes]) = nullptr;
    bool (*hdcp2_validate_l_prime)(void *ctx, uint32_t handle,
                                   const uint8_t l_prime[kHdcp2LPrimeBytes]) = nullptr;
    bool (*hdcp2_prepare_ske)(void *ctx, uint32_t handle,
                              uint8_t out_edkey_ks[kHdcp2EdkeyKsBytes],
                              uint8_t out_riv[kHdcp2RivBytes]) = nullptr;
    bool (*hdcp2_validate_rx_id_list)(void *ctx, uint32_t handle,
                                      const uint8_t rx_info[kHdcp2RxInfoBytes],
                                      const uint8_t seq_num_v[kHdcp2SeqNumBytes],
                                      const uint8_t v_prime[kHdcp2VPrimeBytes],
                                      const uint8_t *rx_id_list, uint32_t rx_id_count,
                                      uint8_t out_v_ack[kHdcp2VAckBytes]) = nullptr;
    bool (*hdcp2_prepare_stream_manage)(void *ctx, uint32_t handle, uint8_t content_type,
                                        uint8_t out_seq_num_m[kHdcp2SeqNumBytes],
                                        uint8_t out_k[2],
                                        uint8_t out_stream_id_type[2]) = nullptr;
    bool (*hdcp2_validate_m_prime)(void *ctx, uint32_t handle,
                                   const uint8_t m_prime[kHdcp2MPrimeBytes]) = nullptr;
    bool (*hdcp2_set_encryption)(void *ctx, uint32_t handle, bool enable) = nullptr;

    // HDCP 1.4 TA operations
    bool (*hdcp1_create_session)(void *ctx, uint32_t display_id, uint32_t *out_handle,
                                 uint8_t out_an[kHdcp14AnBytes],
                                 uint8_t out_aksv[kHdcp14KsvBytes]) = nullptr;
    bool (*hdcp1_destroy_session)(void *ctx, uint32_t handle) = nullptr;
    bool (*hdcp1_first_part_auth)(void *ctx, uint32_t handle,
                                  const uint8_t bksv[kHdcp14KsvBytes],
                                  uint8_t bcaps, uint16_t r0_prime) = nullptr;
    bool (*hdcp1_second_part_auth)(void *ctx, uint32_t handle, uint16_t binfo_or_bstatus,
                                   const uint8_t *ksv_list, uint32_t ksv_count,
                                   const uint8_t v_prime[kHdcp14VPrimeBytes]) = nullptr;
    bool (*hdcp1_set_encryption)(void *ctx, uint32_t handle, bool enable) = nullptr;
    bool (*hdcp1_verify_ri_prime)(void *ctx, uint32_t handle, uint16_t ri_prime) = nullptr;
};

// ---- Chunked DP AUX Helpers (<= 16 B per native AUX burst) ----

inline bool dpcd_read_chunked(const LinkTransportOps &io, uint32_t addr,
                              uint8_t *buf, uint32_t len) {
    if (!io.dpcd_read || !buf || len == 0u) return false;
    uint32_t off = 0u;
    while (off < len) {
        const uint32_t rem   = len - off;
        const uint32_t chunk = (rem > kDpAuxMaxChunk) ? kDpAuxMaxChunk : rem;
        if (!io.dpcd_read(io.ctx, addr + off, buf + off, chunk)) {
            return false;
        }
        off += chunk;
    }
    return true;
}

inline bool dpcd_write_chunked(const LinkTransportOps &io, uint32_t addr,
                               const uint8_t *buf, uint32_t len) {
    if (!io.dpcd_write || !buf || len == 0u) return false;
    uint32_t off = 0u;
    while (off < len) {
        const uint32_t rem   = len - off;
        const uint32_t chunk = (rem > kDpAuxMaxChunk) ? kDpAuxMaxChunk : rem;
        if (!io.dpcd_write(io.ctx, addr + off, buf + off, chunk)) {
            return false;
        }
        off += chunk;
    }
    return true;
}

// ---- HDCP Session State (Caller-Owned to Keep Kernel Stack Frames Tiny) ----

struct HdcpSession {
    DisplayBinding binding {};
    HdcpPolicy     policy {};
    HdcpTimeouts   timeouts {};

    HdcpState      state             = HdcpState::Disabled;
    AuthSubstep    substep           = AuthSubstep::None;
    HdcpVersion    active_version    = HdcpVersion::None;
    FailureReason  last_failure      = FailureReason::None;

    bool           sink_hdcp14_cap   = false;
    bool           sink_hdcp23_cap   = false;
    bool           sink_is_repeater  = false;
    bool           used_stored_km    = false;
    bool           encrypted         = false;
    bool           dtm_active        = false;
    bool           initial_topo_done = false;
    bool           topo_for_hdcp23   = false;

    uint32_t       psp_session_handle = 0u;
    HdcpVersion    handle_version     = HdcpVersion::None;
    uint32_t       lc_attempts        = 0u;
    uint32_t       reauth_count       = 0u;
    uint32_t       last_seq_num_v     = 0u;
    uint32_t       poll_pass_count    = 0u;
    uint32_t       cp_irq_count       = 0u;

    uint64_t       deadline_ms        = 0ull;
    uint64_t       enc_ready_ms       = 0ull;
    uint64_t       r0_ready_ms        = 0ull;
    uint64_t       last_poll_ms       = 0ull;

    // Session scratch buffers (never placed on kernel stack)
    uint8_t        bksv[kHdcp14KsvBytes]                    = {};
    uint8_t        bcaps                                    = 0u;
    uint8_t        cert_rx[kHdcp2CertRxBytes]               = {};
    uint8_t        rrx[kHdcp2RrxBytes]                      = {};
    uint8_t        rxcaps[kHdcp2RxCapsBytes]                = {};
    uint8_t        downstream_ids[kHdcp14MaxDevices * kHdcp14KsvBytes] = {};
    uint8_t        hdmi_msg_buf[kHdmiMaxMsgBytes]           = {};

    bool is_authenticated() const {
        return (state == HdcpState::Authenticated || state == HdcpState::LinkIntegrityPoll) &&
               encrypted &&
               active_version != HdcpVersion::None &&
               psp_session_handle != 0u;
    }

    HdcpCapabilityReport capability_report(bool psp_ta_ready_now) const {
        HdcpCapabilityReport r {};
        r.policy_enabled       = policy.enabled;
        r.psp_ta_ready         = psp_ta_ready_now;
        r.sink_hdcp14_capable  = sink_hdcp14_cap;
        r.sink_hdcp23_capable  = sink_hdcp23_cap;
        r.link_hdcp14_capable  = policy.enabled && psp_ta_ready_now && sink_hdcp14_cap &&
                                 policy.allow_hdcp14_fallback &&
                                 policy.content_type == ContentType::Type0;
        r.link_hdcp23_capable  = policy.enabled && psp_ta_ready_now && sink_hdcp23_cap &&
                                 policy.allow_hdcp23;
        r.link_authenticated   = is_authenticated() && psp_ta_ready_now;
        r.fairplay_cdm_capable = false;
        r.active_version       = r.link_authenticated ? active_version : HdcpVersion::None;
        r.state                = state;
        r.last_failure         = last_failure;
        return r;
    }
};

// ---- Internal Helpers ----

namespace detail {

inline bool transport_ready(const DisplayBinding &b, const LinkTransportOps &io) {
    if (b.transport == LinkTransport::DisplayPortAux) {
        return io.dpcd_read != nullptr && io.dpcd_write != nullptr;
    }
    return io.i2c_read != nullptr && io.i2c_write != nullptr;
}

inline bool psp_hdcp2_ops_complete(const PspTaCryptoOps &psp) {
    return psp.ta_ready && psp.dtm_update_topology &&
           psp.hdcp2_create_session && psp.hdcp2_destroy_session &&
           psp.hdcp2_prepare_ake_init && psp.hdcp2_validate_cert_and_km &&
           psp.hdcp2_validate_h_prime && psp.hdcp2_store_pairing_info &&
           psp.hdcp2_prepare_lc_init && psp.hdcp2_validate_l_prime &&
           psp.hdcp2_prepare_ske && psp.hdcp2_validate_rx_id_list &&
           psp.hdcp2_prepare_stream_manage && psp.hdcp2_validate_m_prime &&
           psp.hdcp2_set_encryption;
}

inline bool psp_hdcp1_ops_complete(const PspTaCryptoOps &psp) {
    return psp.ta_ready && psp.dtm_update_topology &&
           psp.hdcp1_create_session && psp.hdcp1_destroy_session &&
           psp.hdcp1_first_part_auth && psp.hdcp1_second_part_auth &&
           psp.hdcp1_set_encryption && psp.hdcp1_verify_ri_prime;
}

inline void scrub_session_secrets(HdcpSession &s) {
    memset(s.bksv, 0, sizeof(s.bksv));
    s.bcaps = 0u;
    memset(s.cert_rx, 0, sizeof(s.cert_rx));
    memset(s.rrx, 0, sizeof(s.rrx));
    memset(s.rxcaps, 0, sizeof(s.rxcaps));
    memset(s.downstream_ids, 0, sizeof(s.downstream_ids));
    memset(s.hdmi_msg_buf, 0, sizeof(s.hdmi_msg_buf));
}

inline void teardown_psp_session(HdcpSession &s, const PspTaCryptoOps &psp, bool drop_dtm) {
    if (s.psp_session_handle != 0u) {
        if (s.handle_version == HdcpVersion::Hdcp23) {
            if (s.encrypted && psp.hdcp2_set_encryption) {
                (void)psp.hdcp2_set_encryption(psp.ctx, s.psp_session_handle, false);
            }
            if (psp.hdcp2_destroy_session) {
                (void)psp.hdcp2_destroy_session(psp.ctx, s.psp_session_handle);
            }
        } else if (s.handle_version == HdcpVersion::Hdcp14) {
            if (s.encrypted && psp.hdcp1_set_encryption) {
                (void)psp.hdcp1_set_encryption(psp.ctx, s.psp_session_handle, false);
            }
            if (psp.hdcp1_destroy_session) {
                (void)psp.hdcp1_destroy_session(psp.ctx, s.psp_session_handle);
            }
        }
    }
    if (drop_dtm && s.dtm_active && psp.dtm_update_topology) {
        (void)psp.dtm_update_topology(psp.ctx, s.binding, false);
        s.dtm_active = false;
    }

    s.encrypted          = false;
    s.active_version     = HdcpVersion::None;
    s.psp_session_handle = 0u;
    s.handle_version     = HdcpVersion::None;
    s.substep            = AuthSubstep::None;
    s.used_stored_km     = false;
    s.initial_topo_done  = false;
    s.topo_for_hdcp23    = false;
    s.last_seq_num_v     = 0u;
    s.lc_attempts        = 0u;
    s.deadline_ms        = 0ull;
    s.enc_ready_ms       = 0ull;
    s.r0_ready_ms        = 0ull;
    scrub_session_secrets(s);
}

inline void fail_closed(HdcpSession &s, const PspTaCryptoOps &psp, FailureReason reason) {
    teardown_psp_session(s, psp, true);
    s.state        = HdcpState::FailedClosed;
    s.last_failure = reason;
}

inline void enter_reauth(HdcpSession &s, const PspTaCryptoOps &psp, FailureReason reason) {
    teardown_psp_session(s, psp, false);
    s.last_failure = reason;
    s.state        = HdcpState::Reauth;
}

inline bool enable_hdcp2_encryption(HdcpSession &s, const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!psp.hdcp2_set_encryption ||
        !psp.hdcp2_set_encryption(psp.ctx, s.psp_session_handle, true)) {
        fail_closed(s, psp, FailureReason::EncryptionEnableFailed);
        return false;
    }
    s.encrypted      = true;
    s.active_version = HdcpVersion::Hdcp23;
    s.last_poll_ms   = now_ms;
    s.substep        = AuthSubstep::None;
    s.state          = HdcpState::Authenticated;
    return true;
}

inline bool hdmi_read_hdcp2_msg(const LinkTransportOps &io, uint8_t *buf, uint32_t max_len,
                                uint8_t expected_msg_id, uint32_t min_len,
                                uint32_t *out_len, bool *out_reauth) {
    if (out_len) *out_len = 0u;
    if (out_reauth) *out_reauth = false;

    uint8_t raw_st[2] = {};
    if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2RxStatus, raw_st, 2u)) {
        return false;
    }
    const HdmiHdcp2RxStatus st = parse_hdmi_rx_status(raw_st);
    if (st.reauth_req) {
        if (out_reauth) *out_reauth = true;
        return false;
    }
    if (st.message_size == 0u) {
        return true; // Not ready yet; *out_len stays 0
    }
    if (st.message_size < min_len || st.message_size > max_len) {
        return false;
    }
    if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2ReadMessage, buf, st.message_size)) {
        return false;
    }
    if (buf[0] != expected_msg_id) {
        return false;
    }
    if (out_len) *out_len = st.message_size;
    return true;
}

inline bool step_cap_probe(HdcpSession &s, const LinkTransportOps &io,
                           const PspTaCryptoOps &psp) {
    if (!psp.ta_ready || !psp.ta_ready(psp.ctx)) {
        fail_closed(s, psp, FailureReason::PspTaUnavailable);
        return false;
    }
    if (!s.dtm_active) {
        if (!psp.dtm_update_topology ||
            !psp.dtm_update_topology(psp.ctx, s.binding, true)) {
            fail_closed(s, psp, FailureReason::DtmTopologyFailed);
            return false;
        }
        s.dtm_active = true;
    }

    s.sink_hdcp14_cap  = false;
    s.sink_hdcp23_cap  = false;
    s.sink_is_repeater = false;

    if (s.binding.transport == LinkTransport::DisplayPortAux) {
        uint8_t rx_caps[kHdcp2RxCapsBytes] = {};
        if (dpcd_read_chunked(io, kDpcdHdcp2RxCaps, rx_caps, kHdcp2RxCapsBytes)) {
            const Hdcp2RxCaps parsed = parse_dp_hdcp2_rxcaps(rx_caps);
            if (parsed.valid_hdcp2()) {
                s.sink_hdcp23_cap  = true;
                s.sink_is_repeater = parsed.repeater;
            }
        }
        uint8_t bcaps = 0u;
        if (dpcd_read_chunked(io, kDpcdHdcp14Bcaps, &bcaps, 1u)) {
            s.sink_hdcp14_cap = (bcaps & kDpBcapsHdcpCapable) != 0u;
        }
    } else {
        uint8_t ver = 0u;
        if (io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2Version, &ver, 1u)) {
            s.sink_hdcp23_cap = (ver & kHdmiHdcp2VersionCapBit) != 0u;
        }
        uint8_t bksv[kHdcp14KsvBytes] = {};
        if (io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14Bksv, bksv, kHdcp14KsvBytes)) {
            s.sink_hdcp14_cap = ksv_is_valid(bksv);
        }
    }

    // Prefer HDCP 2.2/2.3 whenever supported by the sink and allowed by policy.
    if (s.sink_hdcp23_cap && s.policy.allow_hdcp23) {
        if (!psp_hdcp2_ops_complete(psp)) {
            fail_closed(s, psp, FailureReason::PspTaUnavailable);
            return false;
        }
        s.state   = HdcpState::Auth23;
        s.substep = AuthSubstep::Hdcp2SendAkeInit;
        return true;
    }

    if (s.policy.content_type == ContentType::Type1) {
        fail_closed(s, psp, FailureReason::Type1RequiresHdcp23);
        return false;
    }

    if (s.sink_hdcp14_cap && s.policy.allow_hdcp14_fallback) {
        if (!psp_hdcp1_ops_complete(psp)) {
            fail_closed(s, psp, FailureReason::PspTaUnavailable);
            return false;
        }
        s.state   = HdcpState::FallbackAuth14;
        s.substep = AuthSubstep::Hdcp14Start;
        return true;
    }

    fail_closed(s, psp, FailureReason::SinkNotCapable);
    return false;
}

inline bool step_auth23(HdcpSession &s, const LinkTransportOps &io,
                        const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!psp.ta_ready(psp.ctx)) {
        fail_closed(s, psp, FailureReason::PspTaUnavailable);
        return false;
    }

    if (s.substep == AuthSubstep::Hdcp2SendAkeInit) {
        uint32_t handle = 0u;
        if (!psp.hdcp2_create_session(psp.ctx, s.binding.display_id, &handle) || handle == 0u) {
            fail_closed(s, psp, FailureReason::SessionCreateFailed);
            return false;
        }
        s.psp_session_handle = handle;
        s.handle_version     = HdcpVersion::Hdcp23;

        uint8_t rtx[kHdcp2RtxBytes]       = {};
        uint8_t txcaps[kHdcp2TxCapsBytes] = {};
        if (!psp.hdcp2_prepare_ake_init(psp.ctx, handle, rtx, txcaps)) {
            fail_closed(s, psp, FailureReason::SessionCreateFailed);
            return false;
        }

        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (!dpcd_write_chunked(io, kDpcdHdcp2Rtx, rtx, kHdcp2RtxBytes) ||
                !dpcd_write_chunked(io, kDpcdHdcp2TxCaps, txcaps, kHdcp2TxCapsBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            s.hdmi_msg_buf[0] = Hdcp2MsgId::AkeInit;
            memcpy(s.hdmi_msg_buf + 1u, rtx, kHdcp2RtxBytes);
            memcpy(s.hdmi_msg_buf + 1u + kHdcp2RtxBytes, txcaps, kHdcp2TxCapsBytes);
            if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2WriteMessage,
                              s.hdmi_msg_buf, 1u + kHdcp2RtxBytes + kHdcp2TxCapsBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        }

        s.deadline_ms = now_ms + s.timeouts.cert_rx_ms;
        s.substep     = AuthSubstep::Hdcp2WaitCert;
        return true;
    }

    if (s.substep == AuthSubstep::Hdcp2WaitCert) {
        if (now_ms > s.deadline_ms) {
            enter_reauth(s, psp, FailureReason::TimeoutCertRx);
            return false;
        }

        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (!dpcd_read_chunked(io, kDpcdHdcp2CertRx, s.cert_rx, kHdcp2CertRxBytes) ||
                !dpcd_read_chunked(io, kDpcdHdcp2Rrx, s.rrx, kHdcp2RrxBytes) ||
                !dpcd_read_chunked(io, kDpcdHdcp2RxCaps, s.rxcaps, kHdcp2RxCapsBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            const Hdcp2RxCaps parsed = parse_dp_hdcp2_rxcaps(s.rxcaps);
            if (!parsed.valid_hdcp2()) {
                fail_closed(s, psp, FailureReason::CertValidationFailed);
                return false;
            }
            s.sink_is_repeater = parsed.repeater;
        } else {
            constexpr uint32_t kCertMsgLen = 1u + kHdcp2CertRxBytes + kHdcp2RrxBytes + kHdcp2RxCapsBytes;
            uint32_t msg_len = 0u;
            bool reauth = false;
            if (!hdmi_read_hdcp2_msg(io, s.hdmi_msg_buf, kHdmiMaxMsgBytes,
                                     Hdcp2MsgId::AkeSendCert, kCertMsgLen, &msg_len, &reauth)) {
                if (reauth) enter_reauth(s, psp, FailureReason::ReauthRequested);
                else        fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if (msg_len == 0u) return true; // Keep polling until cert_rx deadline
            memcpy(s.cert_rx, s.hdmi_msg_buf + 1u, kHdcp2CertRxBytes);
            memcpy(s.rrx, s.hdmi_msg_buf + 1u + kHdcp2CertRxBytes, kHdcp2RrxBytes);
            memcpy(s.rxcaps, s.hdmi_msg_buf + 1u + kHdcp2CertRxBytes + kHdcp2RrxBytes, kHdcp2RxCapsBytes);
            const Hdcp2RxCaps parsed = parse_hdmi_hdcp2_rxcaps(s.rxcaps);
            if (!parsed.valid_hdcp2()) {
                fail_closed(s, psp, FailureReason::CertValidationFailed);
                return false;
            }
            s.sink_is_repeater = parsed.repeater;
        }

        bool use_stored = false;
        uint8_t ekpub_km[kHdcp2EkpubKmBytes] = {};
        uint8_t ekh_km[kHdcp2EkhKmBytes]     = {};
        uint8_t m_val[kHdcp2MBytes]          = {};
        if (!psp.hdcp2_validate_cert_and_km(psp.ctx, s.psp_session_handle,
                                            s.cert_rx, s.rrx, s.rxcaps,
                                            &use_stored, ekpub_km, ekh_km, m_val)) {
            fail_closed(s, psp, FailureReason::CertValidationFailed);
            return false;
        }
        s.used_stored_km = use_stored;

        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (use_stored) {
                if (!dpcd_write_chunked(io, kDpcdHdcp2EkhKmWrite, ekh_km, kHdcp2EkhKmBytes) ||
                    !dpcd_write_chunked(io, kDpcdHdcp2MWrite, m_val, kHdcp2MBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            } else {
                if (!dpcd_write_chunked(io, kDpcdHdcp2EkpubKm, ekpub_km, kHdcp2EkpubKmBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            }
        } else {
            if (use_stored) {
                s.hdmi_msg_buf[0] = Hdcp2MsgId::AkeStoredKm;
                memcpy(s.hdmi_msg_buf + 1u, ekh_km, kHdcp2EkhKmBytes);
                memcpy(s.hdmi_msg_buf + 1u + kHdcp2EkhKmBytes, m_val, kHdcp2MBytes);
                if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2WriteMessage,
                                  s.hdmi_msg_buf, 1u + kHdcp2EkhKmBytes + kHdcp2MBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            } else {
                s.hdmi_msg_buf[0] = Hdcp2MsgId::AkeNoStoredKm;
                memcpy(s.hdmi_msg_buf + 1u, ekpub_km, kHdcp2EkpubKmBytes);
                if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2WriteMessage,
                                  s.hdmi_msg_buf, 1u + kHdcp2EkpubKmBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            }
        }

        s.deadline_ms = now_ms + s.timeouts.h_prime_ms;
        s.substep     = AuthSubstep::Hdcp2WaitHPrime;
        return true;
    }

    if (s.substep == AuthSubstep::Hdcp2WaitHPrime) {
        if (now_ms > s.deadline_ms) {
            enter_reauth(s, psp, FailureReason::TimeoutHPrime);
            return false;
        }

        uint8_t h_prime[kHdcp2HPrimeBytes] = {};
        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            uint8_t rx_st = 0u;
            if (!dpcd_read_chunked(io, kDpcdHdcp2RxStatus, &rx_st, 1u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if ((rx_st & (kDpHdcp2RxStatusReauthReq | kDpHdcp2RxStatusLinkFail)) != 0u) {
                enter_reauth(s, psp, FailureReason::ReauthRequested);
                return false;
            }
            if ((rx_st & kDpHdcp2RxStatusHPrime) == 0u) {
                return true; // Still computing H' within 100 ms budget
            }
            if (!dpcd_read_chunked(io, kDpcdHdcp2HPrime, h_prime, kHdcp2HPrimeBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            uint32_t msg_len = 0u;
            bool reauth = false;
            if (!hdmi_read_hdcp2_msg(io, s.hdmi_msg_buf, kHdmiMaxMsgBytes,
                                     Hdcp2MsgId::AkeSendHPrime, 1u + kHdcp2HPrimeBytes,
                                     &msg_len, &reauth)) {
                if (reauth) enter_reauth(s, psp, FailureReason::ReauthRequested);
                else        fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if (msg_len == 0u) return true;
            memcpy(h_prime, s.hdmi_msg_buf + 1u, kHdcp2HPrimeBytes);
        }

        if (!psp.hdcp2_validate_h_prime(psp.ctx, s.psp_session_handle, h_prime)) {
            fail_closed(s, psp, FailureReason::HPrimeMismatch);
            return false;
        }

        if (s.used_stored_km) {
            s.lc_attempts = 0u;
            s.state       = HdcpState::LocalityCheck;
            s.substep     = AuthSubstep::Hdcp2SendLcInit;
        } else {
            s.deadline_ms = now_ms + s.timeouts.pairing_ekh_km_ms;
            s.substep     = AuthSubstep::Hdcp2WaitPairing;
        }
        return true;
    }

    if (s.substep == AuthSubstep::Hdcp2WaitPairing) {
        if (now_ms > s.deadline_ms) {
            enter_reauth(s, psp, FailureReason::TimeoutPairing);
            return false;
        }

        uint8_t ekh_km[kHdcp2EkhKmBytes] = {};
        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            uint8_t rx_st = 0u;
            if (!dpcd_read_chunked(io, kDpcdHdcp2RxStatus, &rx_st, 1u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if ((rx_st & (kDpHdcp2RxStatusReauthReq | kDpHdcp2RxStatusLinkFail)) != 0u) {
                enter_reauth(s, psp, FailureReason::ReauthRequested);
                return false;
            }
            if ((rx_st & kDpHdcp2RxStatusPairing) == 0u) {
                return true; // Still waiting within 200 ms E_kh(km) deadline
            }
            if (!dpcd_read_chunked(io, kDpcdHdcp2EkhKmRead, ekh_km, kHdcp2EkhKmBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            uint32_t msg_len = 0u;
            bool reauth = false;
            if (!hdmi_read_hdcp2_msg(io, s.hdmi_msg_buf, kHdmiMaxMsgBytes,
                                     Hdcp2MsgId::AkeSendPairingInfo, 1u + kHdcp2EkhKmBytes,
                                     &msg_len, &reauth)) {
                if (reauth) enter_reauth(s, psp, FailureReason::ReauthRequested);
                else        fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if (msg_len == 0u) return true;
            memcpy(ekh_km, s.hdmi_msg_buf + 1u, kHdcp2EkhKmBytes);
        }

        if (!psp.hdcp2_store_pairing_info(psp.ctx, s.psp_session_handle, ekh_km)) {
            fail_closed(s, psp, FailureReason::PairingStoreFailed);
            return false;
        }

        s.lc_attempts = 0u;
        s.state       = HdcpState::LocalityCheck;
        s.substep     = AuthSubstep::Hdcp2SendLcInit;
        return true;
    }

    fail_closed(s, psp, FailureReason::InvalidBinding);
    return false;
}

inline bool step_locality_check(HdcpSession &s, const LinkTransportOps &io,
                                const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!psp.ta_ready(psp.ctx)) {
        fail_closed(s, psp, FailureReason::PspTaUnavailable);
        return false;
    }

    if (s.substep == AuthSubstep::Hdcp2SendLcInit) {
        uint8_t rn[kHdcp2RnBytes] = {};
        if (!psp.hdcp2_prepare_lc_init(psp.ctx, s.psp_session_handle, rn)) {
            fail_closed(s, psp, FailureReason::LPrimeMismatch);
            return false;
        }

        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (!dpcd_write_chunked(io, kDpcdHdcp2Rn, rn, kHdcp2RnBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            s.hdmi_msg_buf[0] = Hdcp2MsgId::LcInit;
            memcpy(s.hdmi_msg_buf + 1u, rn, kHdcp2RnBytes);
            if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2WriteMessage,
                              s.hdmi_msg_buf, 1u + kHdcp2RnBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        }

        s.deadline_ms = now_ms + s.timeouts.l_prime_ms(s.binding.transport);
        s.substep     = AuthSubstep::Hdcp2WaitLPrime;
        return true;
    }

    if (s.substep == AuthSubstep::Hdcp2WaitLPrime) {
        if (now_ms > s.deadline_ms) {
            s.lc_attempts += 1u;
            if (s.lc_attempts < s.policy.max_lc_retries) {
                s.substep = AuthSubstep::Hdcp2SendLcInit;
                return true;
            }
            enter_reauth(s, psp, FailureReason::TimeoutLPrime);
            return false;
        }

        uint8_t l_prime[kHdcp2LPrimeBytes] = {};
        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (!dpcd_read_chunked(io, kDpcdHdcp2LPrime, l_prime, kHdcp2LPrimeBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            uint32_t msg_len = 0u;
            bool reauth = false;
            if (!hdmi_read_hdcp2_msg(io, s.hdmi_msg_buf, kHdmiMaxMsgBytes,
                                     Hdcp2MsgId::LcSendLPrime, 1u + kHdcp2LPrimeBytes,
                                     &msg_len, &reauth)) {
                if (reauth) enter_reauth(s, psp, FailureReason::ReauthRequested);
                else        fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if (msg_len == 0u) return true;
            memcpy(l_prime, s.hdmi_msg_buf + 1u, kHdcp2LPrimeBytes);
        }

        if (!psp.hdcp2_validate_l_prime(psp.ctx, s.psp_session_handle, l_prime)) {
            s.lc_attempts += 1u;
            if (s.lc_attempts < s.policy.max_lc_retries) {
                s.substep = AuthSubstep::Hdcp2SendLcInit;
                return true;
            }
            fail_closed(s, psp, FailureReason::LPrimeMismatch);
            return false;
        }

        s.substep = AuthSubstep::Hdcp2SendSke;
        return true;
    }

    if (s.substep == AuthSubstep::Hdcp2SendSke) {
        uint8_t edkey_ks[kHdcp2EdkeyKsBytes] = {};
        uint8_t riv[kHdcp2RivBytes]          = {};
        if (!psp.hdcp2_prepare_ske(psp.ctx, s.psp_session_handle, edkey_ks, riv)) {
            fail_closed(s, psp, FailureReason::SkePrepareFailed);
            return false;
        }

        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (!dpcd_write_chunked(io, kDpcdHdcp2EdkeyKs, edkey_ks, kHdcp2EdkeyKsBytes) ||
                !dpcd_write_chunked(io, kDpcdHdcp2Riv, riv, kHdcp2RivBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if (!s.sink_is_repeater) {
                const uint8_t type_byte = static_cast<uint8_t>(s.policy.content_type);
                if (!dpcd_write_chunked(io, kDpcdHdcp2Type, &type_byte, 1u)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            }
        } else {
            s.hdmi_msg_buf[0] = Hdcp2MsgId::SkeSendEks;
            memcpy(s.hdmi_msg_buf + 1u, edkey_ks, kHdcp2EdkeyKsBytes);
            memcpy(s.hdmi_msg_buf + 1u + kHdcp2EdkeyKsBytes, riv, kHdcp2RivBytes);
            if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2WriteMessage,
                              s.hdmi_msg_buf, 1u + kHdcp2EdkeyKsBytes + kHdcp2RivBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        }

        s.enc_ready_ms = now_ms + s.timeouts.ske_to_enc_delay_ms;
        if (s.sink_is_repeater) {
            s.topo_for_hdcp23   = true;
            s.initial_topo_done = false;
            s.deadline_ms       = now_ms + s.timeouts.repeater_topo_ms;
            s.state             = HdcpState::RepeaterTopology;
            s.substep           = AuthSubstep::Hdcp2WaitRepeaterReady;
        } else {
            s.substep = AuthSubstep::Hdcp2WaitEncDelay;
        }
        return true;
    }

    if (s.substep == AuthSubstep::Hdcp2WaitEncDelay) {
        if (now_ms < s.enc_ready_ms) {
            return true; // Wait 200 ms spec settle window before turning on encryption
        }
        return enable_hdcp2_encryption(s, psp, now_ms);
    }

    fail_closed(s, psp, FailureReason::InvalidBinding);
    return false;
}

inline bool step_repeater_topology(HdcpSession &s, const LinkTransportOps &io,
                                   const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!psp.ta_ready(psp.ctx)) {
        fail_closed(s, psp, FailureReason::PspTaUnavailable);
        return false;
    }

    if (s.topo_for_hdcp23) {
        if (s.substep == AuthSubstep::Hdcp2WaitRepeaterReady) {
            if (now_ms > s.deadline_ms) {
                fail_closed(s, psp, FailureReason::TimeoutRepeaterTopology);
                return false;
            }

            uint8_t rx_info_raw[kHdcp2RxInfoBytes] = {};
            uint8_t seq_v_raw[kHdcp2SeqNumBytes]   = {};
            uint8_t v_prime[kHdcp2VPrimeBytes]     = {};
            uint32_t dev_count                     = 0u;

            if (s.binding.transport == LinkTransport::DisplayPortAux) {
                uint8_t rx_st = 0u;
                if (!dpcd_read_chunked(io, kDpcdHdcp2RxStatus, &rx_st, 1u)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
                if ((rx_st & (kDpHdcp2RxStatusReauthReq | kDpHdcp2RxStatusLinkFail)) != 0u) {
                    enter_reauth(s, psp, FailureReason::ReauthRequested);
                    return false;
                }
                if ((rx_st & kDpHdcp2RxStatusReady) == 0u) {
                    return true; // Waiting within 3 s topology timeout
                }
                if (!dpcd_read_chunked(io, kDpcdHdcp2RxInfo, rx_info_raw, kHdcp2RxInfoBytes) ||
                    !dpcd_read_chunked(io, kDpcdHdcp2SeqNumV, seq_v_raw, kHdcp2SeqNumBytes) ||
                    !dpcd_read_chunked(io, kDpcdHdcp2VPrime, v_prime, kHdcp2VPrimeBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
                const Hdcp2RxInfo info = parse_hdcp2_rx_info(rx_info_raw);
                FailureReason topo_err = FailureReason::None;
                if (!validate_hdcp2_topology(info, s.policy.content_type, topo_err)) {
                    fail_closed(s, psp, topo_err);
                    return false;
                }
                dev_count = info.device_count;
                if (dev_count > 0u) {
                    const uint32_t list_bytes = dev_count * kHdcp2ReceiverIdBytes;
                    if (!dpcd_read_chunked(io, kDpcdHdcp2ReceiverIdList,
                                           s.downstream_ids, list_bytes)) {
                        fail_closed(s, psp, FailureReason::TransportError);
                        return false;
                    }
                }
            } else {
                constexpr uint32_t kMinTopoMsgLen = 1u + kHdcp2RxInfoBytes + kHdcp2SeqNumBytes + kHdcp2VPrimeBytes;
                uint32_t msg_len = 0u;
                bool reauth = false;
                if (!hdmi_read_hdcp2_msg(io, s.hdmi_msg_buf, kHdmiMaxMsgBytes,
                                         Hdcp2MsgId::RepeaterSendReceiverIds, kMinTopoMsgLen,
                                         &msg_len, &reauth)) {
                    if (reauth) enter_reauth(s, psp, FailureReason::ReauthRequested);
                    else        fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
                if (msg_len == 0u) return true;

                memcpy(rx_info_raw, s.hdmi_msg_buf + 1u, kHdcp2RxInfoBytes);
                memcpy(seq_v_raw, s.hdmi_msg_buf + 3u, kHdcp2SeqNumBytes);
                memcpy(v_prime, s.hdmi_msg_buf + 6u, kHdcp2VPrimeBytes);

                const Hdcp2RxInfo info = parse_hdcp2_rx_info(rx_info_raw);
                FailureReason topo_err = FailureReason::None;
                if (!validate_hdcp2_topology(info, s.policy.content_type, topo_err)) {
                    fail_closed(s, psp, topo_err);
                    return false;
                }
                dev_count = info.device_count;
                const uint32_t list_bytes = dev_count * kHdcp2ReceiverIdBytes;
                if (msg_len < kMinTopoMsgLen + list_bytes) {
                    fail_closed(s, psp, FailureReason::RepeaterAuthFailed);
                    return false;
                }
                if (list_bytes > 0u) {
                    memcpy(s.downstream_ids, s.hdmi_msg_buf + kMinTopoMsgLen, list_bytes);
                }
            }

            const uint32_t seq_v = load_be24(seq_v_raw);
            FailureReason seq_err = FailureReason::None;
            if (!validate_seq_num_v(seq_v, !s.initial_topo_done, s.last_seq_num_v, seq_err)) {
                fail_closed(s, psp, seq_err);
                return false;
            }

            uint8_t v_ack[kHdcp2VAckBytes] = {};
            if (!psp.hdcp2_validate_rx_id_list(psp.ctx, s.psp_session_handle,
                                               rx_info_raw, seq_v_raw, v_prime,
                                               s.downstream_ids, dev_count, v_ack)) {
                fail_closed(s, psp, FailureReason::RepeaterAuthFailed);
                return false;
            }

            if (s.binding.transport == LinkTransport::DisplayPortAux) {
                if (!dpcd_write_chunked(io, kDpcdHdcp2V, v_ack, kHdcp2VAckBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            } else {
                s.hdmi_msg_buf[0] = Hdcp2MsgId::RepeaterSendAck;
                memcpy(s.hdmi_msg_buf + 1u, v_ack, kHdcp2VAckBytes);
                if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2WriteMessage,
                                  s.hdmi_msg_buf, 1u + kHdcp2VAckBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            }

            s.last_seq_num_v    = seq_v;
            s.initial_topo_done = true;
            s.substep           = AuthSubstep::Hdcp2SendStreamManage;
            return true;
        }

        if (s.substep == AuthSubstep::Hdcp2SendStreamManage) {
            uint8_t seq_num_m[kHdcp2SeqNumBytes] = {};
            uint8_t k_val[2]                     = {};
            uint8_t stream_id_type[2]            = {};
            if (!psp.hdcp2_prepare_stream_manage(psp.ctx, s.psp_session_handle,
                                                 static_cast<uint8_t>(s.policy.content_type),
                                                 seq_num_m, k_val, stream_id_type)) {
                fail_closed(s, psp, FailureReason::RepeaterAuthFailed);
                return false;
            }

            if (s.binding.transport == LinkTransport::DisplayPortAux) {
                if (!dpcd_write_chunked(io, kDpcdHdcp2SeqNumM, seq_num_m, kHdcp2SeqNumBytes) ||
                    !dpcd_write_chunked(io, kDpcdHdcp2K, k_val, 2u) ||
                    !dpcd_write_chunked(io, kDpcdHdcp2StreamIdType, stream_id_type, 2u)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            } else {
                s.hdmi_msg_buf[0] = Hdcp2MsgId::RepeaterStreamManage;
                memcpy(s.hdmi_msg_buf + 1u, seq_num_m, kHdcp2SeqNumBytes);
                memcpy(s.hdmi_msg_buf + 4u, k_val, 2u);
                memcpy(s.hdmi_msg_buf + 6u, stream_id_type, 2u);
                if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2WriteMessage,
                                  s.hdmi_msg_buf, 8u)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            }

            s.deadline_ms = now_ms + s.timeouts.stream_ready_ms;
            s.substep     = AuthSubstep::Hdcp2WaitMPrime;
            return true;
        }

        if (s.substep == AuthSubstep::Hdcp2WaitMPrime) {
            if (now_ms > s.deadline_ms) {
                fail_closed(s, psp, FailureReason::TimeoutStreamReady);
                return false;
            }

            uint8_t m_prime[kHdcp2MPrimeBytes] = {};
            if (s.binding.transport == LinkTransport::DisplayPortAux) {
                if (!dpcd_read_chunked(io, kDpcdHdcp2MPrime, m_prime, kHdcp2MPrimeBytes)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
            } else {
                uint32_t msg_len = 0u;
                bool reauth = false;
                if (!hdmi_read_hdcp2_msg(io, s.hdmi_msg_buf, kHdmiMaxMsgBytes,
                                         Hdcp2MsgId::RepeaterStreamReady, 1u + kHdcp2MPrimeBytes,
                                         &msg_len, &reauth)) {
                    if (reauth) enter_reauth(s, psp, FailureReason::ReauthRequested);
                    else        fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
                if (msg_len == 0u) return true;
                memcpy(m_prime, s.hdmi_msg_buf + 1u, kHdcp2MPrimeBytes);
            }

            if (!psp.hdcp2_validate_m_prime(psp.ctx, s.psp_session_handle, m_prime)) {
                fail_closed(s, psp, FailureReason::MPrimeMismatch);
                return false;
            }

            if (s.encrypted) {
                s.last_poll_ms = now_ms;
                s.substep      = AuthSubstep::None;
                s.state        = HdcpState::Authenticated;
                return true;
            }
            if (now_ms < s.enc_ready_ms) {
                s.state   = HdcpState::LocalityCheck;
                s.substep = AuthSubstep::Hdcp2WaitEncDelay;
                return true;
            }
            return enable_hdcp2_encryption(s, psp, now_ms);
        }
    } else if (s.substep == AuthSubstep::Hdcp14WaitRepeaterReady) {
        if (now_ms > s.deadline_ms) {
            fail_closed(s, psp, FailureReason::TimeoutRepeaterTopology);
            return false;
        }

        uint8_t binfo_raw[2] = {};
        uint8_t v_prime[kHdcp14VPrimeBytes] = {};
        Hdcp14Topology topo {};

        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            uint8_t bstatus = 0u;
            if (!dpcd_read_chunked(io, kDpcdHdcp14Bstatus, &bstatus, 1u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if ((bstatus & (kDpBstatusLinkIntegrity | kDpBstatusReauthReq)) != 0u) {
                enter_reauth(s, psp, FailureReason::ReauthRequested);
                return false;
            }
            if ((bstatus & kDpBstatusReady) == 0u) {
                return true; // Waiting within 5 s HDCP 1.4 repeater timeout
            }
            if (!dpcd_read_chunked(io, kDpcdHdcp14Binfo, binfo_raw, 2u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            topo = parse_hdcp14_binfo(binfo_raw);
            FailureReason topo_err = FailureReason::None;
            if (!validate_hdcp14_topology(topo, topo_err)) {
                fail_closed(s, psp, topo_err);
                return false;
            }
            // DP KSV FIFO bursts up to 15 bytes (3 KSVs) per read at 0x6802C.
            const uint32_t total_bytes = static_cast<uint32_t>(topo.device_count) * kHdcp14KsvBytes;
            uint32_t got = 0u;
            while (got < total_bytes) {
                const uint32_t rem = total_bytes - got;
                const uint32_t burst = (rem > kDpcdHdcp14KsvFifoBurst) ? kDpcdHdcp14KsvFifoBurst : rem;
                if (!io.dpcd_read(io.ctx, kDpcdHdcp14KsvFifo, s.downstream_ids + got, burst)) {
                    fail_closed(s, psp, FailureReason::TransportError);
                    return false;
                }
                got += burst;
            }
            if (!dpcd_read_chunked(io, kDpcdHdcp14VPrimeH0, v_prime, kHdcp14VPrimeBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            uint8_t bcaps = 0u;
            if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14Bcaps, &bcaps, 1u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if ((bcaps & kHdmiBcapsReady) == 0u) {
                return true;
            }
            if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14Bstatus, binfo_raw, 2u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            topo = parse_hdcp14_binfo(binfo_raw);
            FailureReason topo_err = FailureReason::None;
            if (!validate_hdcp14_topology(topo, topo_err)) {
                fail_closed(s, psp, topo_err);
                return false;
            }
            const uint32_t total_bytes = static_cast<uint32_t>(topo.device_count) * kHdcp14KsvBytes;
            if (total_bytes > 0u &&
                !io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14KsvFifo,
                             s.downstream_ids, total_bytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14VPrimeH0,
                             v_prime, kHdcp14VPrimeBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        }

        for (uint32_t i = 0u; i < topo.device_count; ++i) {
            if (!ksv_is_valid(s.downstream_ids + i * kHdcp14KsvBytes)) {
                fail_closed(s, psp, FailureReason::InvalidKsv);
                return false;
            }
        }

        if (!psp.hdcp1_second_part_auth(psp.ctx, s.psp_session_handle, topo.raw,
                                        s.downstream_ids, topo.device_count, v_prime)) {
            fail_closed(s, psp, FailureReason::RepeaterAuthFailed);
            return false;
        }
        if (!psp.hdcp1_set_encryption(psp.ctx, s.psp_session_handle, true)) {
            fail_closed(s, psp, FailureReason::EncryptionEnableFailed);
            return false;
        }
        s.encrypted      = true;
        s.active_version = HdcpVersion::Hdcp14;
        s.last_poll_ms   = now_ms;
        s.substep        = AuthSubstep::None;
        s.state          = HdcpState::Authenticated;
        return true;
    }

    fail_closed(s, psp, FailureReason::InvalidBinding);
    return false;
}

inline bool step_fallback_auth14(HdcpSession &s, const LinkTransportOps &io,
                                 const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!psp.ta_ready(psp.ctx)) {
        fail_closed(s, psp, FailureReason::PspTaUnavailable);
        return false;
    }
    if (s.policy.content_type == ContentType::Type1) {
        fail_closed(s, psp, FailureReason::Type1RequiresHdcp23);
        return false;
    }

    if (s.substep == AuthSubstep::Hdcp14Start) {
        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (!dpcd_read_chunked(io, kDpcdHdcp14Bksv, s.bksv, kHdcp14KsvBytes) ||
                !dpcd_read_chunked(io, kDpcdHdcp14Bcaps, &s.bcaps, 1u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            s.sink_is_repeater = (s.bcaps & kDpBcapsRepeater) != 0u;
        } else {
            if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14Bksv, s.bksv, kHdcp14KsvBytes) ||
                !io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14Bcaps, &s.bcaps, 1u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
            s.sink_is_repeater = (s.bcaps & kHdmiBcapsRepeater) != 0u;
        }

        if (!ksv_is_valid(s.bksv)) {
            fail_closed(s, psp, FailureReason::InvalidKsv);
            return false;
        }

        uint32_t handle = 0u;
        uint8_t an[kHdcp14AnBytes]     = {};
        uint8_t aksv[kHdcp14KsvBytes]  = {};
        if (!psp.hdcp1_create_session(psp.ctx, s.binding.display_id, &handle, an, aksv) ||
            handle == 0u || !ksv_is_valid(aksv)) {
            fail_closed(s, psp, FailureReason::SessionCreateFailed);
            return false;
        }
        s.psp_session_handle = handle;
        s.handle_version     = HdcpVersion::Hdcp14;

        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            const uint8_t ainfo = kDpAinfoReauthEnableIrq;
            if (!dpcd_write_chunked(io, kDpcdHdcp14An, an, kHdcp14AnBytes) ||
                !dpcd_write_chunked(io, kDpcdHdcp14Aksv, aksv, kHdcp14KsvBytes) ||
                !dpcd_write_chunked(io, kDpcdHdcp14Ainfo, &ainfo, 1u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            if (!io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14An, an, kHdcp14AnBytes) ||
                !io.i2c_write(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14Aksv, aksv, kHdcp14KsvBytes)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        }

        s.r0_ready_ms = now_ms + s.timeouts.hdcp14_r0_ms;
        s.substep     = AuthSubstep::Hdcp14WaitR0;
        return true;
    }

    if (s.substep == AuthSubstep::Hdcp14WaitR0) {
        if (now_ms < s.r0_ready_ms) {
            return true; // Wait mandatory 100 ms before reading R0'
        }

        uint8_t r0_raw[2] = {};
        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            if (!dpcd_read_chunked(io, kDpcdHdcp14R0Prime, r0_raw, 2u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        } else {
            if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14RiPrime, r0_raw, 2u)) {
                fail_closed(s, psp, FailureReason::TransportError);
                return false;
            }
        }

        const uint16_t r0_prime = load_le16(r0_raw);
        if (!psp.hdcp1_first_part_auth(psp.ctx, s.psp_session_handle, s.bksv, s.bcaps, r0_prime)) {
            fail_closed(s, psp, FailureReason::R0Mismatch);
            return false;
        }

        if (s.sink_is_repeater) {
            s.topo_for_hdcp23 = false;
            s.deadline_ms     = now_ms + s.timeouts.hdcp14_repeater_ms;
            s.state           = HdcpState::RepeaterTopology;
            s.substep         = AuthSubstep::Hdcp14WaitRepeaterReady;
            return true;
        }

        if (!psp.hdcp1_set_encryption(psp.ctx, s.psp_session_handle, true)) {
            fail_closed(s, psp, FailureReason::EncryptionEnableFailed);
            return false;
        }
        s.encrypted      = true;
        s.active_version = HdcpVersion::Hdcp14;
        s.last_poll_ms   = now_ms;
        s.substep        = AuthSubstep::None;
        s.state          = HdcpState::Authenticated;
        return true;
    }

    fail_closed(s, psp, FailureReason::InvalidBinding);
    return false;
}

inline bool step_link_integrity_poll(HdcpSession &s, const LinkTransportOps &io,
                                     const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!psp.ta_ready || !psp.ta_ready(psp.ctx)) {
        fail_closed(s, psp, FailureReason::PspTaUnavailable);
        return false;
    }

    if (s.active_version == HdcpVersion::Hdcp23) {
        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            uint8_t rx_st = 0u;
            if (!dpcd_read_chunked(io, kDpcdHdcp2RxStatus, &rx_st, 1u)) {
                enter_reauth(s, psp, FailureReason::TransportError);
                return false;
            }
            if ((rx_st & kDpHdcp2RxStatusLinkFail) != 0u) {
                enter_reauth(s, psp, FailureReason::LinkIntegrityFailure);
                return false;
            }
            if ((rx_st & kDpHdcp2RxStatusReauthReq) != 0u) {
                enter_reauth(s, psp, FailureReason::ReauthRequested);
                return false;
            }
            if (s.sink_is_repeater && (rx_st & kDpHdcp2RxStatusReady) != 0u) {
                s.topo_for_hdcp23 = true;
                s.deadline_ms     = now_ms + s.timeouts.repeater_topo_ms;
                s.state           = HdcpState::RepeaterTopology;
                s.substep         = AuthSubstep::Hdcp2WaitRepeaterReady;
                return true;
            }
        } else {
            uint8_t raw_st[2] = {};
            if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp2RxStatus, raw_st, 2u)) {
                enter_reauth(s, psp, FailureReason::TransportError);
                return false;
            }
            const HdmiHdcp2RxStatus st = parse_hdmi_rx_status(raw_st);
            if (st.reauth_req) {
                enter_reauth(s, psp, FailureReason::ReauthRequested);
                return false;
            }
            if (s.sink_is_repeater && st.ready) {
                s.topo_for_hdcp23 = true;
                s.deadline_ms     = now_ms + s.timeouts.repeater_topo_ms;
                s.state           = HdcpState::RepeaterTopology;
                s.substep         = AuthSubstep::Hdcp2WaitRepeaterReady;
                return true;
            }
        }
    } else if (s.active_version == HdcpVersion::Hdcp14) {
        if (s.binding.transport == LinkTransport::DisplayPortAux) {
            uint8_t bstatus = 0u;
            if (!dpcd_read_chunked(io, kDpcdHdcp14Bstatus, &bstatus, 1u)) {
                enter_reauth(s, psp, FailureReason::TransportError);
                return false;
            }
            if ((bstatus & kDpBstatusLinkIntegrity) != 0u) {
                enter_reauth(s, psp, FailureReason::LinkIntegrityFailure);
                return false;
            }
            if ((bstatus & kDpBstatusReauthReq) != 0u) {
                enter_reauth(s, psp, FailureReason::ReauthRequested);
                return false;
            }
        } else {
            uint8_t ri_raw[2] = {};
            if (!io.i2c_read(io.ctx, kHdmiHdcpI2cAddr7, kHdmiHdcp14RiPrime, ri_raw, 2u)) {
                enter_reauth(s, psp, FailureReason::TransportError);
                return false;
            }
            const uint16_t ri_prime = load_le16(ri_raw);
            if (!psp.hdcp1_verify_ri_prime ||
                !psp.hdcp1_verify_ri_prime(psp.ctx, s.psp_session_handle, ri_prime)) {
                enter_reauth(s, psp, FailureReason::RiPrimeMismatch);
                return false;
            }
        }
    } else {
        fail_closed(s, psp, FailureReason::InvalidBinding);
        return false;
    }

    s.poll_pass_count += 1u;
    s.last_poll_ms     = now_ms;
    s.state            = HdcpState::Authenticated;
    return true;
}

} // namespace detail

// ---- Public State Machine Entrypoints ----

inline void init(HdcpSession &s, const DisplayBinding &binding,
                 const HdcpPolicy &policy, const HdcpTimeouts &timeouts = HdcpTimeouts{}) {
    memset(&s, 0, sizeof(s));
    s.binding  = binding;
    s.policy   = policy;
    s.timeouts = timeouts;
    s.state    = HdcpState::Disabled;
}

inline bool start_auth(HdcpSession &s, const LinkTransportOps &io,
                       const PspTaCryptoOps &psp, uint64_t now_ms) {
    (void)now_ms;
    if (!s.policy.enabled) {
        detail::teardown_psp_session(s, psp, true);
        s.state        = HdcpState::Disabled;
        s.last_failure = FailureReason::KillSwitchDisabled;
        return false;
    }
    if (!binding_valid(s.binding)) {
        detail::fail_closed(s, psp, FailureReason::InvalidBinding);
        return false;
    }
    if (!detail::transport_ready(s.binding, io)) {
        detail::fail_closed(s, psp, FailureReason::TransportError);
        return false;
    }
    if (!psp.ta_ready || !psp.ta_ready(psp.ctx)) {
        detail::fail_closed(s, psp, FailureReason::PspTaUnavailable);
        return false;
    }

    detail::teardown_psp_session(s, psp, false);
    s.last_failure = FailureReason::None;
    s.reauth_count = 0u;
    s.state        = HdcpState::CapProbe;
    s.substep      = AuthSubstep::None;
    return true;
}

inline bool step(HdcpSession &s, const LinkTransportOps &io,
                 const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!s.policy.enabled) {
        if (s.state != HdcpState::Disabled || s.encrypted || s.psp_session_handle != 0u) {
            detail::teardown_psp_session(s, psp, true);
            s.state        = HdcpState::Disabled;
            s.last_failure = FailureReason::KillSwitchDisabled;
        }
        return false;
    }

    switch (s.state) {
    case HdcpState::Disabled:
    case HdcpState::FailedClosed:
        return false;

    case HdcpState::CapProbe:
        return detail::step_cap_probe(s, io, psp);

    case HdcpState::Auth23:
        return detail::step_auth23(s, io, psp, now_ms);

    case HdcpState::LocalityCheck:
        return detail::step_locality_check(s, io, psp, now_ms);

    case HdcpState::RepeaterTopology:
        return detail::step_repeater_topology(s, io, psp, now_ms);

    case HdcpState::FallbackAuth14:
        return detail::step_fallback_auth14(s, io, psp, now_ms);

    case HdcpState::Authenticated:
        if (!psp.ta_ready || !psp.ta_ready(psp.ctx)) {
            detail::fail_closed(s, psp, FailureReason::PspTaUnavailable);
            return false;
        }
        if (now_ms >= s.last_poll_ms + s.timeouts.link_poll_ms) {
            s.state = HdcpState::LinkIntegrityPoll;
            return detail::step_link_integrity_poll(s, io, psp, now_ms);
        }
        return true;

    case HdcpState::LinkIntegrityPoll:
        return detail::step_link_integrity_poll(s, io, psp, now_ms);

    case HdcpState::Reauth:
        detail::teardown_psp_session(s, psp, false);
        s.reauth_count += 1u;
        if (s.reauth_count > s.policy.max_reauth_attempts) {
            detail::fail_closed(s, psp, FailureReason::ReauthBudgetExhausted);
            return false;
        }
        s.state   = HdcpState::CapProbe;
        s.substep = AuthSubstep::None;
        return true;
    }

    detail::fail_closed(s, psp, FailureReason::InvalidBinding);
    return false;
}

// Handles DisplayPort short-pulse CP_IRQ (DPCD 0x00201 bit 2) immediately.
inline bool on_cp_irq(HdcpSession &s, const LinkTransportOps &io,
                      const PspTaCryptoOps &psp, uint64_t now_ms) {
    if (!s.policy.enabled || s.binding.transport != LinkTransport::DisplayPortAux) {
        return false;
    }
    s.cp_irq_count += 1u;

    if (s.state == HdcpState::Authenticated || s.state == HdcpState::LinkIntegrityPoll) {
        s.state = HdcpState::LinkIntegrityPoll;
        return detail::step_link_integrity_poll(s, io, psp, now_ms);
    }
    if (s.state == HdcpState::Auth23 || s.state == HdcpState::RepeaterTopology) {
        return step(s, io, psp, now_ms);
    }
    return false;
}

// Immediate fail-closed teardown helpers (zero stale session survives unplug, modeset, or S3).

inline void on_hpd_unplug(HdcpSession &s, const PspTaCryptoOps &psp) {
    detail::teardown_psp_session(s, psp, true);
    s.sink_hdcp14_cap  = false;
    s.sink_hdcp23_cap  = false;
    s.sink_is_repeater = false;
    s.reauth_count     = 0u;
    s.state            = HdcpState::Disabled;
    s.last_failure     = FailureReason::HpdUnplugged;
}

inline void on_modeset_begin(HdcpSession &s, const PspTaCryptoOps &psp) {
    detail::teardown_psp_session(s, psp, true);
    s.reauth_count = 0u;
    s.state        = HdcpState::Disabled;
    s.last_failure = FailureReason::ModesetReset;
}

inline void on_s3_suspend(HdcpSession &s, const PspTaCryptoOps &psp) {
    detail::teardown_psp_session(s, psp, true);
    s.sink_hdcp14_cap  = false;
    s.sink_hdcp23_cap  = false;
    s.sink_is_repeater = false;
    s.reauth_count     = 0u;
    s.state            = HdcpState::Disabled;
    s.last_failure     = FailureReason::S3Suspend;
}

} // namespace rdna4hdcp
