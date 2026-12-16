#include "../src/dcn/dcn41_dmub_boot_pure.h"
#include "../src/amd/amdgpu_ucode_extract.h"
#include "../../dcn41/dcn41_allow_ranges.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
int gRun = 0, gFail = 0;
void check(bool ok, const char *msg) {
    ++gRun;
    if (!ok) { ++gFail; std::printf("FAIL  %s\n", msg); }
    else { std::printf("ok    %s\n", msg); }
}

constexpr uint32_t kSegs[5] = { 0x12u, 0xc0u, 0x34c0u, 0x9000u, 0x2403c00u };
constexpr uint32_t kStopCode = DCN41_DMUB_GPINT_STOP_FW << DCN41_DMUB_GPINT_COMMAND_SHIFT;
constexpr uint32_t kPipeDis = kSegs[2] + DCN41_CC_DC_PIPE_DIS;
constexpr uint32_t kGpint = kSegs[2] + DCN41_DMCUB_GPINT_DATAIN1;
constexpr uint32_t kCntl = kSegs[2] + DCN41_DMCUB_CNTL;
constexpr uint32_t kCntl2 = kSegs[2] + DCN41_DMCUB_CNTL2;
constexpr uint32_t kScratch0 = kSegs[2] + DCN41_DMCUB_SCRATCH0;
constexpr uint32_t kScratch7 = kSegs[2] + DCN41_DMCUB_SCRATCH7;
constexpr uint32_t kScratch14 = kSegs[2] + DCN41_DMCUB_SCRATCH14;
constexpr uint32_t kScratch15 = kSegs[2] + DCN41_DMCUB_SCRATCH15;
constexpr uint32_t kCw4Top = kSegs[2] + DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS;
constexpr uint32_t kRegion4Top = kSegs[2] + DCN41_DMCUB_REGION4_TOP_ADDRESS;
constexpr uint32_t kInboxWptr = kSegs[2] + DCN41_DMCUB_INBOX1_WPTR;
constexpr uint32_t kInboxRptr = kSegs[2] + DCN41_DMCUB_INBOX1_RPTR;

constexpr uint64_t kFbBaseMc = 0x8000000000ULL;
constexpr uint64_t kArenaMc = 0x8020000000ULL;
constexpr uint64_t kArenaSz = 4ULL * 1024ULL * 1024ULL;

void test_vbios_inbox_reservation() {
    constexpr uint64_t kVramSize = 16ULL << 30;
    constexpr uint64_t kReserveStart = 0x3dac00000ULL;
    constexpr uint32_t kReserveSize = 4U << 20;
    dcn41_dmub_state state {};
    state.enabled = state.mailbox_rdy = 1;
    state.verdict = DCN41_DMUB_ALIVE_IDLE;
    state.ring_map = DCN41_DMUB_MAP_REGION4;
    state.fb_base_mc = kFbBaseMc;
    state.ring_addr = state.fb_base_mc + kReserveStart;
    state.inbox1_size = DCN41_DMUB_RB_SIZE;
    check(dcn41_dmub_ring_in_vram_reservation(&state, kVramSize, kReserveStart, kReserveSize),
          "VBIOS inbox at the observed PSP extended reservation start fits");
    check(!dcn41_dmub_ring_in_vram_reservation(&state, kVramSize, kReserveStart + 0x1000, kReserveSize),
          "inbox below the reservation start is not owned by the reservation");
    check(!dcn41_dmub_ring_in_vram_reservation(&state, kVramSize, kReserveStart, DCN41_DMUB_RB_SIZE - 1),
          "partial overlap cannot prove ownership of the entire inbox");
    check(!dcn41_dmub_ring_in_vram_reservation(&state, kReserveStart + DCN41_DMUB_RB_SIZE, kReserveStart, kReserveSize),
          "reservation crossing VRAM top is not valid");
    check(!dcn41_dmub_ring_in_vram_reservation(&state, kVramSize, UINT64_MAX, kReserveSize),
          "wrapped PSP reservation is not valid");
    state.ring_addr = state.fb_base_mc - DCN41_DMUB_RB_SIZE;
    check(!dcn41_dmub_ring_in_vram_reservation(&state, kVramSize, kReserveStart, kReserveSize),
          "invalid MC-to-VRAM conversion fails closed");
    state.ring_addr = state.fb_base_mc + kReserveStart;
    state.ring_map = DCN41_DMUB_MAP_UNKNOWN;
    check(!dcn41_dmub_ring_in_vram_reservation(&state, kVramSize, kReserveStart, kReserveSize),
          "unknown DMUB mapping does not prove reservation ownership");
}

struct SimDmubHw {
    dcn41_dev dev {};
    dcn41_dmub_ring ring {};
    std::vector<uint32_t> regs;
    std::vector<uint32_t> originalRegs;
    std::vector<uint8_t> arenaVram;
    std::vector<uint8_t> vfctRom;
    std::vector<std::string> callOrder;
    uint32_t ignoredReg { UINT32_MAX };
    uint32_t writes { 0 };
    uint32_t hdpFlushes { 0 };
    uint32_t hdpFlushesAtRelease { 0 };
    uint32_t faultHookCalls { 0 };
    uint32_t cw4CommandsConsumed { 0 };
    rdna4dmub::HandoffStage lastFaultStage { rdna4dmub::HandoffStage::DisabledByPolicy };

    bool injectPreflightFail { false };
    bool injectStopTimeout { false };
    bool omitStopAck { false };
    bool omitStopResponse { false };
    bool injectPwaitTimeout { false };
    bool injectPspFail { false };
    bool injectPspClobbersReset { false };
    bool injectPspClobbersWindows { true }; // default proves flipped order survives PSP clobbering CW3..CW6
    bool injectVramPrepFail { false };
    bool injectWindowFail { false };
    bool injectBootOptsFail { false };
    bool injectBootTimeout { false };
    bool injectDeadBootStatus { false };
    bool injectRingAttachFail { false };
    bool injectRegion4PostBoot { false };
    bool injectCapsFail { false };
    bool injectCapsTimeout { false };
    uint32_t capsReplyHeaderXor { 0 };
    dcn41_dmub_feature_caps fakeCaps {};

    SimDmubHw() : regs(0x10000u, 0u), arenaVram(kArenaSz, 0xA5u), vfctRom(0xE800u, 0x3Cu) {
        for (size_t i = 0; i < vfctRom.size(); ++i)
            vfctRom[i] = static_cast<uint8_t>((i * 37u + 0x5Au) & 0xFFu);
        vfctRom[0] = 0x55u;
        vfctRom[1] = 0xAAu;
        dcn41_dev_init(&dev, this, &SimDmubHw::rd, &SimDmubHw::wr, &SimDmubHw::udelay, kSegs, 0x10000u, 0);
        // Simulate running idle VBIOS DMUB on REGION4 with CC_DC_PIPE_DIS.DC_DMCUB_ENABLE=1.
        regs[kPipeDis] = DCN41_CC_DC_PIPE_DIS__DC_DMCUB_ENABLE_MASK;
        regs[kCntl] = DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK;
        regs[kCntl2] = 0u;
        regs[kScratch0] = DCN41_DMUB_BOOT_MAILBOX_RDY | DCN41_DMUB_BOOT_HW_POWER_INIT_DONE;
        regs[kSegs[2] + DCN41_DMCUB_INBOX1_BASE_ADDRESS] = DCN41_DMUB_REGION4_INBOX1_BASE;
        regs[kSegs[2] + DCN41_DMCUB_INBOX1_SIZE] = DCN41_DMUB_RB_SIZE;
        regs[kInboxWptr] = 0x640u;
        regs[kInboxRptr] = 0x640u;
        regs[kSegs[2] + DCN41_DMCUB_REGION4_OFFSET] = 0xdac00000u;
        regs[kSegs[2] + DCN41_DMCUB_REGION4_OFFSET_HIGH] = 0x83u;
        regs[kRegion4Top] = DCN41_DMCUB_REGION4_TOP_ADDRESS__DMCUB_REGION4_ENABLE_MASK | 0xffffu;
        regs[kSegs[2] + DCN41_DCN_VM_FB_LOCATION_BASE] = static_cast<uint32_t>(kFbBaseMc >> 24);
        regs[kSegs[2] + DCN41_DCN_VM_FB_LOCATION_TOP] = 0x83fbu;
        originalRegs = regs;

        fakeCaps.fw_assisted_mclk_switch_ver = 0x41u;
        fakeCaps.subvp_psr_support = 1u;
        fakeCaps.lsdma_support_in_dmu = 1u;
    }

    static uint32_t rd(void *c, uint32_t a) {
        return static_cast<SimDmubHw *>(c)->regs[a];
    }

    static void wr(void *c, uint32_t a, uint32_t v) {
        auto *s = static_cast<SimDmubHw *>(c);
        ++s->writes;
        if (a == s->ignoredReg) return;
        s->regs[a] = v;
        if (a == kGpint && (v & DCN41_DMUB_GPINT_STATUS_MASK) && !s->injectStopTimeout) {
            if (!s->omitStopAck)
                s->regs[a] = v & ~DCN41_DMUB_GPINT_STATUS_MASK;
            if (!s->omitStopResponse)
                s->regs[kScratch7] = DCN41_DMUB_GPINT_STOP_FW_RESPONSE;
            if (!s->injectPwaitTimeout)
                s->regs[kCntl] |= DCN41_DMCUB_CNTL__DMCUB_PWAIT_MODE_STATUS_MASK;
        }
        if (a == kCntl2 && !s->injectBootTimeout &&
            (v & DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK) == 0u) {
            s->regs[kScratch0] =
                s->injectDeadBootStatus ? UINT32_MAX : DCN41_DMUB_BOOT_DAL_FW |
                DCN41_DMUB_BOOT_MAILBOX_RDY | DCN41_DMUB_BOOT_HW_POWER_INIT_DONE;
            if (s->injectRegion4PostBoot) {
                s->regs[kSegs[2] + DCN41_DMCUB_INBOX1_BASE_ADDRESS] = DCN41_DMUB_REGION4_INBOX1_BASE;
                s->regs[kRegion4Top] = DCN41_DMCUB_REGION4_TOP_ADDRESS__DMCUB_REGION4_ENABLE_MASK | 0xffffu;
            }
        }
        if (a == kInboxWptr && (s->regs[kScratch0] & DCN41_DMUB_BOOT_DAL_FW) != 0u && !s->injectCapsTimeout) {
            s->consume_cw4_inbox(v);
        }
        bool allowed = false;
        for (uint32_t i = 0; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
            if (a >= dcn41_allow_ranges[i].abs_lo && a <= dcn41_allow_ranges[i].abs_hi) {
                allowed = true;
                break;
            }
        }
        check(allowed, "DMUB write within dcn41_allow_ranges");
    }

    static void udelay(void *, uint32_t) {}

    static uint32_t bar0_read(void *c, uint64_t gpuAddr) {
        auto *s = static_cast<SimDmubHw *>(c);
        if (gpuAddr < kArenaMc || gpuAddr - kArenaMc + 4u > s->arenaVram.size()) return UINT32_MAX;
        uint32_t v = 0;
        std::memcpy(&v, s->arenaVram.data() + (gpuAddr - kArenaMc), 4u);
        return v;
    }

    static void bar0_write(void *c, uint64_t gpuAddr, uint32_t value) {
        auto *s = static_cast<SimDmubHw *>(c);
        if (gpuAddr < kArenaMc || gpuAddr - kArenaMc + 4u > s->arenaVram.size()) return;
        std::memcpy(s->arenaVram.data() + (gpuAddr - kArenaMc), &value, 4u);
        if ((gpuAddr & (DCN41_DMUB_CMD_SIZE - 1u)) == (DCN41_DMUB_CMD_SIZE - 4u))
            ++s->hdpFlushes;
    }

    void consume_cw4_inbox(uint32_t newWptr) {
        const uint64_t cw4Mc =
            (static_cast<uint64_t>(regs[kSegs[2] + DCN41_DMCUB_REGION3_CW4_OFFSET_HIGH]) << 32) |
            regs[kSegs[2] + DCN41_DMCUB_REGION3_CW4_OFFSET];
        const uint32_t cap = regs[kSegs[2] + DCN41_DMCUB_INBOX1_SIZE];
        uint32_t rptr = regs[kInboxRptr];
        while (rptr != newWptr && cap != 0u) {
            dcn41_dmub_cmd cmd {};
            const uint64_t off = (cw4Mc - kArenaMc) + rptr;
            std::memcpy(&cmd, arenaVram.data() + off, sizeof(cmd));
            const uint32_t type = (cmd.header & DCN41_DMUB_HDR_TYPE_MASK) >> DCN41_DMUB_HDR_TYPE_SHIFT;
            if (type == DCN41_DMUB_CMD_QUERY_FEATURE_CAPS) {
                const uint32_t expected = dcn41_dmub_header(DCN41_DMUB_CMD_QUERY_FEATURE_CAPS, 0u, sizeof(fakeCaps), true);
                check(cmd.header == expected, "QUERY_FEATURE_CAPS asks firmware to clear ret_status");
                cmd.header = (expected & ~DCN41_DMUB_HDR_RET_STATUS_MASK) ^ capsReplyHeaderXor;
                std::memcpy(cmd.payload, &fakeCaps, sizeof(fakeCaps));
                std::memcpy(arenaVram.data() + off, &cmd, sizeof(cmd));
            }
            ++cw4CommandsConsumed;
            rptr += DCN41_DMUB_CMD_SIZE;
            if (rptr == cap) rptr = 0u;
        }
        regs[kInboxRptr] = rptr;
    }

    bool prepare_handoff(const rdna4dmub::RegionLayout &layout) {
        callOrder.push_back("prepare");
        originalRegs = regs;
        bool supported = false;
        if (dcn41_dmub_is_supported(&dev, &supported) != DCN41_OK || !supported) return false;
        dcn41_dmub_state st {};
        if (dcn41_dmub_probe(&dev, &st) != DCN41_OK || st.verdict != DCN41_DMUB_ALIVE_IDLE || st.dal_fw) return false;
        if (vfctRom.empty() || vfctRom.size() > layout.cw3Size) return false;
        return !injectPreflightFail;
    }

    int stop_and_reset(uint32_t timeoutUs) {
        callOrder.push_back("stop");
        return dcn41_dmub_stop_and_reset(&dev, timeoutUs);
    }

    bool psp_load_dmub_fw() {
        callOrder.push_back("psp");
        if (injectPspFail) return false;
        if (injectPspClobbersWindows) {
            // Simulate PSP LOAD_IP_FW clobbering CW3..CW6 / REGION4; post-PSP program_windows must restore them.
            regs[kCw4Top] = 0xDEAD0000u;
            regs[kRegion4Top] = DCN41_DMCUB_REGION4_TOP_ADDRESS__DMCUB_REGION4_ENABLE_MASK | 0x1234u;
            regs[kInboxWptr] = 0x40u;
        }
        if (injectPspClobbersReset) {
            regs[kCntl] |= DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK;
        }
        return true;
    }

    int verify_post_psp_reset() {
        callOrder.push_back("verify_reset");
        return dcn41_dmub_verify_reset(&dev);
    }

    bool prepare_vram(const rdna4dmub::RegionLayout &layout) {
        callOrder.push_back("vram_prep");
        if (injectVramPrepFail) return false;
        std::memset(arenaVram.data() + (layout.cw3GpuAddr - kArenaMc), 0, layout.cw3Size);
        std::memcpy(arenaVram.data() + (layout.cw3GpuAddr - kArenaMc), vfctRom.data(), vfctRom.size());
        std::memset(arenaVram.data() + (layout.mailboxGpuAddr - kArenaMc), 0, layout.mailboxSize);
        std::memset(arenaVram.data() + (layout.traceGpuAddr - kArenaMc), 0, layout.traceSize);
        std::memset(arenaVram.data() + (layout.cw6GpuAddr - kArenaMc), 0, layout.cw6Size);
        std::memset(arenaVram.data() + (layout.sharedStateGpuAddr - kArenaMc), 0, layout.sharedStateSize);
        ++hdpFlushes;
        return true;
    }

    int program_windows(const dcn41_dmub_handoff_windows &w) {
        callOrder.push_back("windows");
        if (injectWindowFail) return DCN41_E_STATE;
        return dcn41_dmub_program_windows(&dev, &w);
    }

    int write_boot_options(uint32_t bootOpts) {
        callOrder.push_back("boot_opts");
        if (injectBootOptsFail) return DCN41_E_STATE;
        return dcn41_dmub_write_boot_options(&dev, bootOpts);
    }

    int release_and_wait(uint32_t pspVersion, uint32_t timeoutUs) {
        callOrder.push_back("release");
        hdpFlushesAtRelease = hdpFlushes;
        return dcn41_dmub_release_and_wait(&dev, pspVersion, timeoutUs);
    }

    bool attach_cw4_ring(const rdna4dmub::RegionLayout &layout) {
        callOrder.push_back("attach_cw4");
        if (injectRingAttachFail) return false;
        dcn41_dmub_state post {};
        if (dcn41_dmub_probe(&dev, &post) != DCN41_OK) return false;
        if (post.verdict != DCN41_DMUB_ALIVE_IDLE || !post.dal_fw ||
            post.ring_map != DCN41_DMUB_MAP_CW4 || post.ring_addr != layout.mailboxGpuAddr ||
            post.inbox1_size != DCN41_DMUB_RB_SIZE)
            return false;
        return dcn41_dmub_ring_attach(&ring, &dev, &post, &SimDmubHw::bar0_read, &SimDmubHw::bar0_write, this) == DCN41_OK;
    }

    bool submit_and_read_reply(dcn41_dmub_cmd &cmd, uint32_t timeoutUs) {
        callOrder.push_back("caps");
        if (injectCapsFail) return false;
        if (dcn41_dmub_ring_submit(&ring, &cmd) != DCN41_OK) return false;
        if (dcn41_dmub_ring_wait_idle(&ring, timeoutUs) != DCN41_OK) return false;
        ++hdpFlushes;
        return dcn41_dmub_ring_return_data(&ring, &cmd) == DCN41_OK;
    }

    void on_post_stop_fault(rdna4dmub::HandoffStage stage) {
        callOrder.push_back("fault");
        ++faultHookCalls;
        lastFaultStage = stage;
    }
};

std::vector<uint8_t> make_signed_fixture(bool dalFw, uint32_t footerBytes = 256u) {
    std::vector<uint8_t> buf(256u + 4096u + footerBytes, 0u);
    dcn41_dmub_fw_meta_info meta {};
    meta.magic_value = DCN41_DMUB_FW_META_MAGIC;
    meta.fw_region_size = 0x4000u;
    meta.trace_buffer_size = 0x10000u;
    meta.fw_version = 0x0A005000u;
    meta.dal_fw = dalFw ? 1u : 0u;
    meta.shared_state_size = 0x1000u;
    std::memcpy(buf.data() + buf.size() - footerBytes - 64u - 4u, &meta, sizeof(meta));
    return buf;
}

bool all_zero(const std::vector<uint8_t> &buf, uint64_t offset, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i)
        if (buf[offset + i] != 0u) return false;
    return true;
}
} // namespace

int main(int argc, char **argv) {
    test_vbios_inbox_reservation();
    check(rdna4dmub::dmcub_fw_opt_in(false, 0u), "garnet-dmcub-fw absent defaults ON");
    check(!rdna4dmub::dmcub_fw_opt_in(true, 0u), "garnet-dmcub-fw=0 disables DAL DMUB");
    check(rdna4dmub::dmcub_fw_opt_in(true, 2u), "garnet-dmcub-fw=2 stays ON");
    check(rdna4dmub::dmcub_fw_opt_in(true, 1u), "garnet-dmcub-fw=1 stays ON");
    check(rdna4dmub::kDmubBootOptionsClean == 0x60u,
          "SCRATCH14 clean boot options set z10_disable=1, skip_phy_access=0, skip_phy_init_panel_sequence=1");

    const auto inst = make_signed_fixture(true);

    const dcn41_dmub_fw_meta_info emptyMeta {};
    const auto ringOnly = rdna4dmub::plan_region_layout(kArenaMc, kArenaSz, 4096u, 0u, emptyMeta, 0xE800u);
    check(ringOnly.valid && ringOnly.cw3Size == 0xF000u && ringOnly.cw3GpuAddr == ringOnly.hw.cw3.gpu_addr &&
          ringOnly.cw6Size == rdna4dmub::kDmubDefaultFwState && ringOnly.cw6GpuAddr == ringOnly.hw.cw6.gpu_addr &&
          ringOnly.fams2IbGpuAddr == 0u && ringOnly.fams2IbAllocBytes == 0u &&
          rdna4dmub::measure_arena_bytes(4096u, 0u, emptyMeta, 0xE800u) == ringOnly.totalBytes,
          "CW3 sizes from aligned VFCT ROM length and ring-only FAMS2 v2.1 reserves no IB");

    const auto withIb = rdna4dmub::plan_region_layout(kArenaMc, kArenaSz, 4096u, 0u, emptyMeta,
        rdna4dmub::kDmubVbiosWindowSize, 0x1001u);
    const auto defaultRom = rdna4dmub::plan_region_layout(kArenaMc, kArenaSz, 4096u, 0u, emptyMeta);
    check(withIb.valid && withIb.fams2IbGpuAddr % 4096u == 0u &&
          withIb.fams2IbGpuAddr == withIb.sharedStateGpuAddr + withIb.sharedStateSize &&
          withIb.fams2IbAllocBytes == 0x2000u && withIb.totalBytes == defaultRom.totalBytes + 0x2000u,
          "caller-supplied indirect buffer gets a separate page-rounded allocation");
    check(!rdna4dmub::plan_region_layout(kArenaMc, withIb.totalBytes - 1u, 4096u, 0u, emptyMeta,
              rdna4dmub::kDmubVbiosWindowSize, 0x1001u).valid &&
          !rdna4dmub::plan_region_layout(kArenaMc + 1u, kArenaSz, 4096u, 0u, emptyMeta,
              rdna4dmub::kDmubVbiosWindowSize, 0x1001u).valid,
          "indirect allocation must fit the arena and use an aligned base");
    for (const uint32_t excessiveBytes : {UINT32_MAX, UINT32_MAX - 0xFFFu}) {
        check(!rdna4dmub::plan_region_layout(kArenaMc, UINT64_MAX, 4096u, 0u, emptyMeta,
                  rdna4dmub::kDmubVbiosWindowSize, excessiveBytes).valid,
              "indirect size and total cannot wrap 32-bit allocation lengths");
    }

    for (const uint32_t footerBytes : {256u, 512u}) {
        const auto signedSlice = make_signed_fixture(true, footerBytes);
        dcn41_dmub_fw_meta_info meta {};
        uint32_t codeBytes = 0;
        check(dcn41_dmub_fw_meta_from_psp(signedSlice.data(), static_cast<uint32_t>(signedSlice.size()), &meta, &codeBytes) ==
                  DCN41_OK && meta.fw_version == 0x0A005000u && meta.dal_fw == 1u && codeBytes == 4096u,
              "DMUB meta scan skips signed PSP header/footer");
        check(dcn41_dmub_fw_meta_from_psp(signedSlice.data(), 512u, &meta, nullptr) == DCN41_E_ARG,
              "truncated signed PSP image is rejected before scanning");
        SimDmubHw hw;
        const auto result = rdna4dmub::execute_handoff(hw, true, 1u, signedSlice.data(),
            static_cast<uint32_t>(signedSlice.size()), 0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
            static_cast<uint32_t>(hw.vfctRom.size()));
        check(result.usingDalFw && !result.faulted && result.layout.cw0Bytes == 4096u,
              "handoff uses signed input and sizes CW0 from stripped code length");
    }

    if (argc > 1) {
        std::ifstream input(argv[1], std::ios::binary);
        const std::vector<uint8_t> file((std::istreambuf_iterator<char>(input)), {});
        amdgpu::UcodePayload payloads[amdgpu::kMaxUcodePayloadsPerFile] {};
        const uint32_t count = amdgpu::amdgpu_ucode_extract(amdgpu::kHostFwFile_DCN_DMUB, file.data(), file.size(), payloads);
        check(count == 1u, "real firmware produces one signed PSP payload");
        if (count == 1u) {
            SimDmubHw hw;
            const auto &payload = payloads[0];
            const auto result = rdna4dmub::execute_handoff(hw, true, 1u, file.data() + payload.offset_bytes,
                payload.size_bytes, 0u, kArenaMc, kArenaSz, 0u, 4u, 4u, static_cast<uint32_t>(hw.vfctRom.size()));
            check(result.usingDalFw && !result.faulted && result.fwVersion != 0u && result.layout.valid &&
                  result.layout.cw3Size == rdna4dmub::align_up_4k(static_cast<uint32_t>(hw.vfctRom.size())),
                  "handoff accepts the real signed payload selected by the loader");
        }
    }

    // Stop-and-reset low-level guardrails (including REGION4_TOP clearing)
    for (const uint32_t existingRequest : {kStopCode, 1u << DCN41_DMUB_GPINT_STATUS_SHIFT}) {
        SimDmubHw hw;
        hw.regs[kGpint] = existingRequest;
        hw.regs[kCntl] |= DCN41_DMCUB_CNTL__DMCUB_PWAIT_MODE_STATUS_MASK;
        hw.regs[kScratch7] = DCN41_DMUB_GPINT_STOP_FW_RESPONSE;
        check(dcn41_dmub_stop_and_reset(&hw.dev, 4u) == DCN41_E_STATE &&
              hw.writes == 0u && hw.regs[kGpint] == existingRequest,
              "in-flight GPINT and pre-acked STOP are rejected without changing another request");
    }
    {
        SimDmubHw hw;
        hw.regs[kCntl] |= DCN41_DMCUB_CNTL__DMCUB_PWAIT_MODE_STATUS_MASK;
        hw.regs[kScratch7] = DCN41_DMUB_GPINT_STOP_FW_RESPONSE;
        check(dcn41_dmub_stop_and_reset(&hw.dev, 4u) == DCN41_E_STATE && hw.writes == 0u,
              "pre-existing DEADDEAD and PWAIT cannot certify a new STOP");
    }
    {
        SimDmubHw hw;
        check(dcn41_dmub_stop_and_reset(&hw.dev, 4u) == DCN41_OK &&
              hw.regs[kRegion4Top] == 0u &&
              (hw.regs[kCntl] & DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK) == 0u &&
              (hw.regs[kCntl2] & DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK) != 0u,
              "stop_and_reset clears DMCUB_REGION4_TOP_ADDRESS so stale VBIOS REGION4 cannot alias");
    }
    for (const uint32_t ignoredReg : {kCntl2, kCntl}) {
        SimDmubHw hw;
        hw.ignoredReg = ignoredReg;
        hw.regs[kCw4Top] = DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS__DMCUB_REGION3_CW4_ENABLE_MASK;
        check(dcn41_dmub_stop_and_reset(&hw.dev, 4u) == DCN41_E_READBACK && hw.regs[kCw4Top] != 0u,
              "dropped reset or disable write leaves VBIOS windows intact");
    }
    {
        SimDmubHw hw;
        hw.omitStopAck = true;
        hw.regs[kCw4Top] = DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS__DMCUB_REGION3_CW4_ENABLE_MASK;
        check(dcn41_dmub_stop_and_reset(&hw.dev, 4u) == DCN41_E_TIMEOUT && hw.regs[kCw4Top] != 0u &&
              hw.regs[kCntl2] == 0u && hw.regs[kGpint] == 0u,
              "DEADDEAD and PWAIT do not replace the GPINT STOP acknowledgement");
    }
    {
        SimDmubHw hw;
        hw.omitStopResponse = true;
        hw.regs[kCw4Top] = DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS__DMCUB_REGION3_CW4_ENABLE_MASK;
        check(dcn41_dmub_stop_and_reset(&hw.dev, 4u) == DCN41_E_TIMEOUT && hw.regs[kCw4Top] != 0u &&
              hw.regs[kCntl2] == 0u && hw.regs[kGpint] == 0u,
              "GPINT STOP acknowledgement and PWAIT do not replace DEADDEAD");
    }

    // 1. Explicit garnet-dmcub-fw=0 kill-switch aborts cleanly with zero HW writes and leaves VBIOS untouched
    {
        SimDmubHw hw;
        auto res = rdna4dmub::execute_handoff(hw, true, 0u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 8u, 8u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && res.fallbackVbios && !res.faulted &&
              res.stage == rdna4dmub::HandoffStage::DisabledByPolicy &&
              hw.callOrder.empty() && hw.writes == 0u && hw.regs == hw.originalRegs && hw.faultHookCalls == 0u,
              "garnet-dmcub-fw=0 kill-switch touches no hardware and leaves VBIOS DMUB untouched");
    }

    // 1b. Default-ON (boot-arg absent) with missing/empty firmware fails closed pre-STOP with zero HW writes
    {
        SimDmubHw hw;
        auto res = rdna4dmub::execute_handoff(hw, false, 0u, nullptr, 0u,
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 8u, 8u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && res.fallbackVbios && !res.faulted &&
              hw.callOrder.empty() && hw.writes == 0u && hw.regs == hw.originalRegs && hw.faultHookCalls == 0u,
              "default-ON absent dmcub payload fails closed pre-STOP and leaves VBIOS DMUB untouched");
    }

    // 1c. Default-ON (boot-arg absent) with valid firmware executes full DAL handoff
    {
        SimDmubHw hw;
        const uint32_t vfctSize = static_cast<uint32_t>(hw.vfctRom.size());
        auto res = rdna4dmub::execute_handoff(hw, false, 0u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 8u, 8u, vfctSize);
        check(res.usingDalFw && !res.fallbackVbios && !res.faulted &&
              res.stage == rdna4dmub::HandoffStage::ActiveDalFw,
              "default-ON absent boot-arg executes DAL DMUB handoff cleanly");
    }

    // 2. Opt-in happy path: exact flipped Linux sequence + CW3 VFCT copy + CW4..R6 zero + HDP flush + post-handoff CW4 batch
    {
        SimDmubHw hw;
        const uint32_t vfctSize = static_cast<uint32_t>(hw.vfctRom.size());
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 8u, 8u, vfctSize);
        const std::vector<std::string> expectedOrder = {
            "prepare", "stop", "psp", "verify_reset", "vram_prep",
            "windows", "boot_opts", "release", "attach_cw4", "caps"
        };
        check(res.usingDalFw && !res.fallbackVbios && !res.faulted && hw.faultHookCalls == 0u &&
              res.stage == rdna4dmub::HandoffStage::ActiveDalFw &&
              res.fams2Version == 0x41u && res.fwVersion == 0x0A005000u &&
              hw.callOrder == expectedOrder,
              "opt-in happy path executes strict STOP->PSP->VERIFY_RESET->VRAM_PREP->WINDOWS->SCRATCH14->RELEASE->CW4->CAPS");
        check(hw.regs[kRegion4Top] == 0u,
              "stale VBIOS REGION4 remains disabled after PSP load and window programming");
        check(hw.regs[kScratch14] == rdna4dmub::kDmubBootOptionsClean && hw.regs[kScratch14] == 0x60u,
              "DMCUB_SCRATCH14 programmed with clean boot options before release");
        check(hw.hdpFlushesAtRelease >= 1u,
              "HDP flush issued after CW3/CW4/CW5/CW6/REGION6 VRAM prep and before release_and_wait");

        const uint64_t cw3Off = res.layout.cw3GpuAddr - kArenaMc;
        check(std::memcmp(hw.arenaVram.data() + cw3Off, hw.vfctRom.data(), vfctSize) == 0 &&
              all_zero(hw.arenaVram, cw3Off + vfctSize, res.layout.cw3Size - vfctSize),
              "CW3 holds exact validated VFCT ROM bytes with zero-padded 4 KiB tail");
        check(all_zero(hw.arenaVram, res.layout.traceGpuAddr - kArenaMc, res.layout.traceSize) &&
              all_zero(hw.arenaVram, res.layout.cw6GpuAddr - kArenaMc, res.layout.cw6Size) &&
              all_zero(hw.arenaVram, res.layout.sharedStateGpuAddr - kArenaMc, res.layout.sharedStateSize) &&
              all_zero(hw.arenaVram, res.layout.mailboxGpuAddr - kArenaMc + DCN41_DMUB_CMD_SIZE,
                       res.layout.mailboxSize - DCN41_DMUB_CMD_SIZE),
              "CW4/CW5/CW6/REGION6 VRAM regions zeroed prior to boot");
        check((hw.regs[kSegs[2] + DCN41_DMCUB_INBOX1_BASE_ADDRESS] == DCN41_DMUB_CW4_BASE) &&
              (hw.regs[kSegs[2] + DCN41_DMCUB_INBOX1_SIZE] == DCN41_DMUB_RB_SIZE) &&
              (hw.regs[kSegs[2] + DCN41_DMCUB_OUTBOX1_BASE_ADDRESS] == DCN41_DMUB_CW4_BASE + DCN41_DMUB_RB_SIZE) &&
              ((hw.regs[kCntl2] & DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK) == 0u),
              "CW4 inbox/outbox configured and soft reset released");
        check(res.layout.fams2IbGpuAddr == 0ULL && res.layout.fams2IbAllocBytes == 0u &&
              res.layout.totalBytes <= kArenaSz,
              "handoff for FAMS2 v2.1 leaves indirect command buffers unallocated");
        check(hw.regs[kScratch15] == (0x003a1014u & 0x001100FFu),
              "SCRATCH15 uses the caller's masked PSP version, not DAL firmware metadata");
        check(res.layout.hw.cw1.top - res.layout.hw.cw1.base + 1u == 640u * 1024u,
              "CW1 provides 128 KiB stack and 512 KiB context");
        check(hw.regs[kSegs[2] + DCN41_DMCUB_OUTBOX0_BASE_ADDRESS] == DCN41_DMUB_OUTBOX0_TRACE_BASE &&
              hw.regs[kSegs[2] + DCN41_DMCUB_OUTBOX0_SIZE] == res.layout.traceSize - DCN41_DMUB_TRACE_ENTRY_OFFSET &&
              hw.regs[kSegs[2] + DCN41_DMCUB_REGION3_CW0_TOP_ADDRESS] == 0u &&
              hw.regs[kSegs[2] + DCN41_DMCUB_REGION3_CW1_TOP_ADDRESS] == 0u &&
              hw.regs[kSegs[2] + DCN41_DMCUB_SEC_CNTL] == 0u,
              "trace ring is mapped without writing PSP's code, stack or security registers");

        // Post-handoff CW4 ring command batch submission (REGION4 stays disabled)
        dcn41_dmub_cmd batch[2] {};
        dcn41_dmub_build_disp_power_gating(&batch[0], 1u, 1u);
        batch[0].header |= DCN41_DMUB_HDR_MULTI_CMD_PENDING_MASK;
        dcn41_dmub_build_disp_power_gating(&batch[1], 2u, 1u);
        const uint32_t beforeConsumed = hw.cw4CommandsConsumed;
        const uint32_t beforeFlushes = hw.hdpFlushes;
        check(dcn41_dmub_ring_submit_batch(&hw.ring, batch, 2u) == DCN41_OK &&
              dcn41_dmub_ring_wait_idle(&hw.ring, 4u) == DCN41_OK &&
              hw.cw4CommandsConsumed == beforeConsumed + 2u &&
              hw.hdpFlushes >= beforeFlushes + 2u &&
              hw.regs[kRegion4Top] == 0u && hw.regs[kInboxWptr] == 3u * DCN41_DMUB_CMD_SIZE &&
              hw.regs[kInboxRptr] == 3u * DCN41_DMUB_CMD_SIZE,
              "post-handoff CW4 ring submits and completes multi-command batch over BAR0 without REGION4");
    }

    // 3. Pre-STOP failures abort cleanly with zero hardware writes (VBIOS untouched)
    {
        SimDmubHw hw;
        const auto badMeta = make_signed_fixture(false);
        auto res1 = rdna4dmub::execute_handoff(hw, true, 1u, badMeta.data(), (uint32_t)badMeta.size(),
                                               0u, kArenaMc, kArenaSz, 0x003a1014u, 4u, 4u);
        auto res2 = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                               0u, kArenaMc, 0x4000ULL, 0x003a1014u, 4u, 4u);
        check(res1.stage == rdna4dmub::HandoffStage::InvalidMetadata && res1.fallbackVbios && !res1.faulted &&
              res2.stage == rdna4dmub::HandoffStage::InvalidLayout && res2.fallbackVbios && !res2.faulted &&
              hw.callOrder.empty() && hw.writes == 0u && hw.faultHookCalls == 0u,
              "non-DAL firmware or tiny arena rejected cleanly with zero HW writes");
    }
    {
        SimDmubHw hw;
        hw.regs[kPipeDis] = 0u; // CC_DC_PIPE_DIS.DC_DMCUB_ENABLE == 0
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && res.fallbackVbios && !res.faulted &&
              res.stage == rdna4dmub::HandoffStage::VbiosPreflightFailed &&
              hw.callOrder == std::vector<std::string>{"prepare"} && hw.writes == 0u && hw.faultHookCalls == 0u,
              "CC_DC_PIPE_DIS.DC_DMCUB_ENABLE=0 aborts pre-STOP with zero HW writes");
    }
    {
        SimDmubHw hw;
        hw.regs[kGpint] = 1u << DCN41_DMUB_GPINT_STATUS_SHIFT;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && res.fallbackVbios && !res.faulted &&
              res.stage == rdna4dmub::HandoffStage::StopRefused &&
              hw.callOrder == std::vector<std::string>{"prepare", "stop"} && hw.writes == 0u && hw.faultHookCalls == 0u,
              "DCN41_E_STATE from stop_and_reset aborts cleanly pre-STOP with zero HW writes");
    }

    // 4. Post-STOP one-way fail-closed faults (no VBIOS restore, faulted=true, fallbackVbios=false)
    {
        SimDmubHw hw;
        hw.injectStopTimeout = true;
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 4u, 4u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::StopTimeout &&
              hw.faultHookCalls == 1u && hw.lastFaultStage == rdna4dmub::HandoffStage::StopTimeout &&
              hw.callOrder == std::vector<std::string>{"prepare", "stop", "fault"},
              "STOP timeout latches one-way fail-closed without PSP load or VBIOS restore");
        check((hw.regs[kCntl] & DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK) != 0u &&
              (hw.regs[kCntl2] & DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK) == 0u,
              "missing STOP acknowledgement does not assert reset");
    }
    {
        SimDmubHw hw;
        hw.injectPwaitTimeout = true;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(res.stage == rdna4dmub::HandoffStage::StopTimeout && res.faulted && !res.fallbackVbios &&
              hw.regs[kCntl2] == 0u && hw.regs[kGpint] == 0u,
              "STOP acknowledgement without PWAIT latches fail-closed and clears pending GPINT");
    }
    {
        SimDmubHw hw;
        hw.injectPspFail = true;
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 4u, 4u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::PspLoadFailed &&
              hw.faultHookCalls == 1u &&
              hw.callOrder == std::vector<std::string>{"prepare", "stop", "psp", "fault"},
              "PSP load failure latches fail-closed before window programming");
    }
    {
        SimDmubHw hw;
        hw.injectPspClobbersReset = true;
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 4u, 4u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::PostPspResetCheckFailed &&
              hw.faultHookCalls == 1u &&
              hw.callOrder == std::vector<std::string>{"prepare", "stop", "psp", "verify_reset", "fault"},
              "post-PSP ENABLE!=0 or SOFT_RESET!=1 fails closed before VRAM prep or window writes");
    }
    {
        SimDmubHw hw;
        hw.injectVramPrepFail = true;
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 4u, 4u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::VramPrepFailed &&
              hw.callOrder == std::vector<std::string>{"prepare", "stop", "psp", "verify_reset", "vram_prep", "fault"},
              "VRAM prep failure latches fail-closed before programming windows");
    }
    {
        SimDmubHw hw;
        hw.injectWindowFail = true;
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(res.stage == rdna4dmub::HandoffStage::WindowProgramFailed && !res.fallbackVbios && res.faulted &&
              hw.callOrder == std::vector<std::string>{"prepare", "stop", "psp", "verify_reset", "vram_prep", "windows", "fault"},
              "program-window failure latches fail-closed before SCRATCH14 or release");
    }
    {
        SimDmubHw hw;
        hw.injectBootOptsFail = true;
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(res.stage == rdna4dmub::HandoffStage::BootOptionsFailed && !res.fallbackVbios && res.faulted &&
              hw.callOrder == std::vector<std::string>{"prepare", "stop", "psp", "verify_reset", "vram_prep", "windows", "boot_opts", "fault"},
              "SCRATCH14 boot options failure latches fail-closed before release");
    }
    {
        SimDmubHw hw;
        hw.injectBootTimeout = true;
        auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                              0u, kArenaMc, kArenaSz, 0x003a1014u, 4u, 4u,
                                              static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::BootWaitTimeout && hw.faultHookCalls == 1u,
              "planted DAL SCRATCH0 timeout latches fail-closed");
    }
    {
        SimDmubHw hw;
        hw.injectDeadBootStatus = true;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(res.stage == rdna4dmub::HandoffStage::BootWaitTimeout && !res.usingDalFw &&
              !res.fallbackVbios && res.faulted,
              "all-ones SCRATCH0 from dead MMIO does not mean DAL booted");
    }
    {
        SimDmubHw hw;
        hw.injectRegion4PostBoot = true;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(res.stage == rdna4dmub::HandoffStage::RingAttachFailed && !res.usingDalFw &&
              !res.fallbackVbios && res.faulted && hw.faultHookCalls == 1u,
              "post-boot REGION4 mapping instead of CW4 fails ring attach and latches fail-closed");
    }
    {
        SimDmubHw hw;
        hw.fakeCaps.fw_assisted_mclk_switch_ver = 21u;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::FeatureCapsFailed,
              "reject a FAMS capability byte other than 0x41 and latch fail-closed");
    }
    {
        SimDmubHw hw;
        hw.fakeCaps.subvp_psr_support = 0u;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(res.usingDalFw && !res.faulted && res.caps.subvp_psr_support == 0u && res.fams2Version == 0x41u,
              "FAMS2 v2.1 is valid without the separate SubVP+PSR capability");
    }
    for (const uint32_t headerXor : { DCN41_DMUB_HDR_RET_STATUS_MASK, 1u, 1u << DCN41_DMUB_HDR_PAYLOAD_BYTES_SHIFT }) {
        SimDmubHw hw;
        hw.capsReplyHeaderXor = headerXor;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::FeatureCapsFailed && hw.callOrder.back() == "fault",
              "reject uncleared ret_status, wrong command or wrong size and latch fail-closed");
    }
    {
        SimDmubHw hw;
        hw.injectCapsTimeout = true;
        const auto res = rdna4dmub::execute_handoff(hw, true, 1u, inst.data(), (uint32_t)inst.size(),
                                                    0u, kArenaMc, kArenaSz, 0u, 4u, 4u,
                                                    static_cast<uint32_t>(hw.vfctRom.size()));
        check(!res.usingDalFw && !res.fallbackVbios && res.faulted &&
              res.stage == rdna4dmub::HandoffStage::FeatureCapsFailed && hw.callOrder.back() == "fault",
              "CW4 inbox consume timeout latches fail-closed");
    }

    // S3 / D3cold DMUB entry classification & cold-reset path.
    {
        constexpr uint64_t kCw4Mc = 0x8001200000ULL;
        check(rdna4dmub::classify_dmub_handoff_entry(DCN41_DMUB_ALIVE_IDLE, 0u, false,
                                                     DCN41_DMUB_MAP_REGION4, 0x8000000000ULL,
                                                     0ull, DCN41_DMUB_RB_SIZE) ==
                  rdna4dmub::DmubHandoffEntryMode::StopAndResetVbios,
              "idle VBIOS DMUB classifies as StopAndResetVbios");
        check(rdna4dmub::classify_dmub_handoff_entry(DCN41_DMUB_NOT_RUNNING, 0u, true,
                                                     DCN41_DMUB_MAP_UNKNOWN, 0ull,
                                                     kCw4Mc, 0u) ==
                  rdna4dmub::DmubHandoffEntryMode::ColdResetHalted,
              "post-D3cold NOT_RUNNING DMUB classifies as ColdResetHalted");
        check(rdna4dmub::classify_dmub_handoff_entry(DCN41_DMUB_IN_RESET, 0u, true,
                                                     DCN41_DMUB_MAP_UNKNOWN, 0ull,
                                                     kCw4Mc, 0u) ==
                  rdna4dmub::DmubHandoffEntryMode::ColdResetHalted,
              "post-D3cold IN_RESET DMUB classifies as ColdResetHalted");
        check(rdna4dmub::classify_dmub_handoff_entry(DCN41_DMUB_ALIVE_IDLE, 1u, true,
                                                     DCN41_DMUB_MAP_CW4, kCw4Mc,
                                                     kCw4Mc, DCN41_DMUB_RB_SIZE) ==
                  rdna4dmub::DmubHandoffEntryMode::ReattachRunningDal,
              "aborted-S3 running DAL DMUB on our matching CW4 arena classifies as ReattachRunningDal");
        check(rdna4dmub::classify_dmub_handoff_entry(DCN41_DMUB_ALIVE_IDLE, 1u, true,
                                                     DCN41_DMUB_MAP_CW4, kCw4Mc + 0x10000ULL,
                                                     kCw4Mc, DCN41_DMUB_RB_SIZE) ==
                  rdna4dmub::DmubHandoffEntryMode::Refuse,
              "DAL DMUB on mismatched CW4 address refuses");
        check(rdna4dmub::classify_dmub_handoff_entry(DCN41_DMUB_ALIVE_BUSY, 0u, false,
                                                     DCN41_DMUB_MAP_REGION4, 0ull,
                                                     0ull, DCN41_DMUB_RB_SIZE) ==
                  rdna4dmub::DmubHandoffEntryMode::Refuse,
              "busy DMUB refuses handoff");
    }
    {
        // dcn41_dmub_prepare_cold_reset: refuses running DMUB with zero writes, prepares halted DMUB cleanly.
        SimDmubHw hw;
        // Default SimDmubHw starts with running VBIOS DMUB (ENABLE=1, SOFT_RESET=0).
        hw.writes = 0u;
        check(dcn41_dmub_prepare_cold_reset(&hw.dev) == DCN41_E_STATE && hw.writes == 0u,
              "prepare_cold_reset refuses running DMUB with zero MMIO writes");

        // Post-D3cold halted (ENABLE=0, SOFT_RESET=0) asserts SOFT_RESET=1, clears windows/scratch0/gpint.
        hw.regs[kCntl]     = 0u;
        hw.regs[kCntl2]    = 0u;
        hw.regs[kScratch0] = 0x12345678u;
        hw.regs[kGpint]    = 0xDEAD0001u;
        hw.writes = 0u;
        check(dcn41_dmub_prepare_cold_reset(&hw.dev) == DCN41_OK &&
              dcn41_dmub_verify_reset(&hw.dev) == DCN41_OK &&
              hw.regs[kScratch0] == 0u && hw.regs[kGpint] == 0u,
              "prepare_cold_reset transitions halted post-D3cold DMUB into verified reset state");
    }

    std::printf("%d/%d checks passed\n", gRun - gFail, gRun);
    return gFail == 0 ? 0 : 1;
}
