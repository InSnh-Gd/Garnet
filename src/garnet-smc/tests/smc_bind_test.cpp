// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

#include "smc_keys_pure.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace garnet_smc;

namespace {

struct MockDriverCtx {
    GarnetTelemetryV2 v2{};
    GarnetTelemetryV3 v3{};
    GarnetFanState    fan{};
    int               telem_calls = 0;
    int               fan_read_calls = 0;
    int               fan_req_calls = 0;
    uint32_t          last_req_mode = 0u;
    uint32_t          last_req_pct = 0u;
    uint32_t          last_req_source = 0u;
};

int32_t mock_read_telemetry(void *ctx, GarnetTelemetryV2 *v2, GarnetTelemetryV3 *v3) {
    auto *m = static_cast<MockDriverCtx *>(ctx);
    ++m->telem_calls;
    *v2 = m->v2;
    *v3 = m->v3;
    return 0;
}

int32_t mock_read_fan(void *ctx, GarnetFanState *out) {
    auto *m = static_cast<MockDriverCtx *>(ctx);
    ++m->fan_read_calls;
    *out = m->fan;
    return 0;
}

int32_t mock_request_fan(void *ctx, uint32_t mode, uint32_t pct, uint32_t source) {
    auto *m = static_cast<MockDriverCtx *>(ctx);
    ++m->fan_req_calls;
    m->last_req_mode = mode;
    m->last_req_pct = pct;
    m->last_req_source = source;
    return 0;
}

GarnetSmcOpsV1 make_valid_ops(MockDriverCtx *ctx) {
    GarnetSmcOpsV1 ops{};
    ops.magic = GARNET_SMC_OPS_MAGIC;
    ops.version = GARNET_SMC_OPS_VERSION;
    ops.struct_size = sizeof(GarnetSmcOpsV1);
    ops.flags = 0u;
    ops.ctx = ctx;
    ops.read_telemetry = mock_read_telemetry;
    ops.read_fan = mock_read_fan;
    ops.request_fan = mock_request_fan;
    return ops;
}

} // namespace

static void test_unbound_returns_zero_and_const_keys() {
    GarnetSmcBinding binding;
    assert(!binding.is_bound());

    uint8_t b2[2] = {0xAAu, 0xBBu};
    uint8_t b4[4] = {1u, 2u, 3u, 4u};
    smc_eval_key_read(binding, SmcKeyKind::TempEdge, b2, 2u);
    assert(b2[0] == 0u && b2[1] == 0u);

    smc_eval_key_read(binding, SmcKeyKind::PowerTbp, b4, 4u);
    assert(b4[0] == 0u && b4[1] == 0u && b4[2] == 0u && b4[3] == 0u);

    smc_eval_key_read(binding, SmcKeyKind::FanActual, b2, 2u);
    assert(b2[0] == 0u && b2[1] == 0u);

    uint8_t b1[1] = {0u};
    smc_eval_key_read(binding, SmcKeyKind::FanNum, b1, 1u);
    assert(b1[0] == 1u);

    uint8_t f0id[16] = {};
    smc_eval_key_read(binding, SmcKeyKind::FanId, f0id, 16u);
    assert(memcmp(f0id + 4u, "GPU Fan     ", 12u) == 0);
}

static void test_ops_validation() {
    MockDriverCtx ctx{};
    GarnetSmcBinding binding;

    assert(!binding.bind(nullptr));

    GarnetSmcOpsV1 bad_magic = make_valid_ops(&ctx);
    bad_magic.magic = 0xDEADBEEFu;
    assert(!binding.bind(&bad_magic));

    GarnetSmcOpsV1 bad_ver = make_valid_ops(&ctx);
    bad_ver.version = 0u;
    assert(!binding.bind(&bad_ver));

    GarnetSmcOpsV1 bad_size = make_valid_ops(&ctx);
    bad_size.struct_size = sizeof(GarnetSmcOpsV1) - 8u;
    assert(!binding.bind(&bad_size));

    GarnetSmcOpsV1 bad_fn = make_valid_ops(&ctx);
    bad_fn.read_telemetry = nullptr;
    assert(!binding.bind(&bad_fn));

    assert(!binding.is_bound());
}

static void test_bind_read_and_terminate_invalidation() {
    // Heap-allocate mock context so ASan catches any dereference after unbind+free.
    auto *ctx = new MockDriverCtx{};
    ctx->v2.valid_mask = GARNET_TELEM2_TEMP | GARNET_TELEM2_TOTAL_POWER | GARNET_TELEM2_FAN_RPM;
    ctx->v2.temp_c = 58;
    ctx->v2.total_power_w = 172u;
    ctx->v2.fan_rpm = 1450u;
    ctx->v3.valid_mask = GARNET_TELEM3_HOTSPOT_TEMP | GARNET_TELEM3_VRAM_TEMP |
                         GARNET_TELEM3_VR_TEMP | GARNET_TELEM3_SOCKET_POWER;
    ctx->v3.hotspot_temp_c = 71;
    ctx->v3.vram_temp_c = 66;
    ctx->v3.vr_temp_c = 54;
    ctx->v3.socket_power_w = 160u;
    ctx->fan.valid = 1u;
    ctx->fan.mode = 1u;
    ctx->fan.user_pct = 60u;
    ctx->fan.limit_min_pct = 20u;
    ctx->fan.limit_max_pct = 100u;
    ctx->fan.rpm_est_max = 3000u;

    GarnetSmcOpsV1 ops = make_valid_ops(ctx);
    GarnetSmcBinding binding;
    uint64_t ep0 = binding.epoch();
    assert(binding.bind(&ops));
    assert(binding.is_bound());
    assert(binding.epoch() > ep0);

    uint8_t b2[2] = {};
    uint8_t b4[4] = {};
    smc_eval_key_read(binding, SmcKeyKind::TempEdge, b2, 2u);
    assert(smc_decode_sp78_int(b2) == 58);

    smc_eval_key_read(binding, SmcKeyKind::TempHotspot, b2, 2u);
    assert(smc_decode_sp78_int(b2) == 71);

    smc_eval_key_read(binding, SmcKeyKind::TempVram, b2, 2u);
    assert(smc_decode_sp78_int(b2) == 66);

    smc_eval_key_read(binding, SmcKeyKind::TempVr, b2, 2u);
    assert(smc_decode_sp78_int(b2) == 54);

    smc_eval_key_read(binding, SmcKeyKind::PowerTbp, b4, 4u);
    float power_f = 0.0f;
    memcpy(&power_f, b4, 4u);
    assert(power_f == 172.0f);

    smc_eval_key_read(binding, SmcKeyKind::FanActual, b2, 2u);
    assert(smc_decode_fpe2(b2) == 1450u);

    smc_eval_key_read(binding, SmcKeyKind::FanMin, b2, 2u);
    assert(smc_decode_fpe2(b2) == 600u);

    smc_eval_key_read(binding, SmcKeyKind::FanMax, b2, 2u);
    assert(smc_decode_fpe2(b2) == 3000u);

    smc_eval_key_read(binding, SmcKeyKind::FanTarget, b2, 2u);
    assert(smc_decode_fpe2(b2) == 1800u);

    uint8_t b1[1] = {};
    smc_eval_key_read(binding, SmcKeyKind::FanMode, b1, 1u);
    assert(b1[0] == 1u);

    smc_eval_key_read(binding, SmcKeyKind::FanForceMask, b2, 2u);
    assert(smc_decode_ui16_be(b2) == 1u);

    // Terminate notification unbinds, bumps epoch, and frees old context.
    uint64_t ep_bound = binding.epoch();
    binding.unbind();
    assert(!binding.is_bound());
    assert(binding.epoch() > ep_bound);
    delete ctx;

    // Reads after terminate must return 0 without touching freed ctx.
    smc_eval_key_read(binding, SmcKeyKind::TempEdge, b2, 2u);
    assert(b2[0] == 0u && b2[1] == 0u);
    smc_eval_key_read(binding, SmcKeyKind::PowerTbp, b4, 4u);
    assert(b4[0] == 0u && b4[1] == 0u && b4[2] == 0u && b4[3] == 0u);
    assert(!binding.request_fan(1u, 50u, GARNET_FAN_SRC_SMC));
}

static void test_fan_write_debounce_coalescing() {
    MockDriverCtx ctx{};
    ctx.fan.valid = 1u;
    ctx.fan.rpm_est_max = 3200u;

    GarnetSmcOpsV1 ops = make_valid_ops(&ctx);
    GarnetSmcBinding binding;
    assert(binding.bind(&ops));

    GarnetSmcFanDebounce debounce;
    uint64_t t0 = 1000ull * 1000ull * 1000ull;

    // Rapid sequence (FS! manual + F0Tg 1200 + F0Tg 1600) within 100 ms coalesces into one dispatch.
    debounce.stage_force_mask(0x0001u, t0);
    assert(debounce.has_pending());
    assert(ctx.fan_req_calls == 0);

    debounce.stage_target_rpm(1200u, t0 + 10ull * 1000ull * 1000ull);
    debounce.stage_target_rpm(1600u, t0 + 30ull * 1000ull * 1000ull);
    assert(!debounce.flush(binding, t0 + 99ull * 1000ull * 1000ull));
    assert(ctx.fan_req_calls == 0);

    // Deadline shifted to t0 + 130 ms by the last write.
    assert(!debounce.flush(binding, t0 + 129ull * 1000ull * 1000ull));
    assert(debounce.flush(binding, t0 + 130ull * 1000ull * 1000ull));
    assert(!debounce.has_pending());
    assert(ctx.fan_req_calls == 1);
    assert(ctx.last_req_mode == 1u);
    assert(ctx.last_req_pct == 50u); // 1600 / 3200 = 50%
    assert(ctx.last_req_source == GARNET_FAN_SRC_SMC);

    // Restoring AUTO via F0Md=0 dispatches mode=0, pct=0.
    debounce.stage_mode(0u, t0 + 200ull * 1000ull * 1000ull);
    assert(debounce.flush(binding, t0 + 300ull * 1000ull * 1000ull));
    assert(ctx.fan_req_calls == 2);
    assert(ctx.last_req_mode == 0u);
    assert(ctx.last_req_pct == 0u);
    assert(ctx.last_req_source == GARNET_FAN_SRC_SMC);
}

static void test_multi_gpu_binding_sensors_and_fan_isolation() {
    auto *ctx0 = new MockDriverCtx{};
    auto *ctx1 = new MockDriverCtx{};

    ctx0->v2.valid_mask = GARNET_TELEM2_TEMP | GARNET_TELEM2_TOTAL_POWER | GARNET_TELEM2_FAN_RPM;
    ctx0->v2.temp_c = 52;
    ctx0->v2.total_power_w = 180u;
    ctx0->v2.fan_rpm = 1200u;
    ctx0->v3.valid_mask = GARNET_TELEM3_HOTSPOT_TEMP | GARNET_TELEM3_VRAM_TEMP |
                          GARNET_TELEM3_SOCKET_POWER | GARNET_TELEM3_GFX_VOLTAGE |
                          GARNET_TELEM3_GFX_CURRENT;
    ctx0->v3.hotspot_temp_c = 68;
    ctx0->v3.vram_temp_c = 74;
    ctx0->v3.socket_power_w = 155u;
    ctx0->v3.gfx_voltage_mv = 925u;
    ctx0->v3.gfx_current_ma = 42500u;
    ctx0->fan.valid = 1u;
    ctx0->fan.mode = 1u;
    ctx0->fan.user_pct = 50u;
    ctx0->fan.rpm_est_max = 3000u;

    ctx1->v2.valid_mask = GARNET_TELEM2_TEMP | GARNET_TELEM2_TOTAL_POWER | GARNET_TELEM2_FAN_RPM;
    ctx1->v2.temp_c = 44;
    ctx1->v2.total_power_w = 95u;
    ctx1->v2.fan_rpm = 900u;
    ctx1->v3.valid_mask = GARNET_TELEM3_HOTSPOT_TEMP | GARNET_TELEM3_SOCKET_POWER |
                          GARNET_TELEM3_GFX_VOLTAGE;
    ctx1->v3.hotspot_temp_c = 59;
    ctx1->v3.socket_power_w = 82u;
    ctx1->v3.gfx_voltage_mv = 850u;
    ctx1->fan.valid = 1u;
    ctx1->fan.mode = 0u;
    ctx1->fan.rpm_est_max = 2800u;

    GarnetSmcOpsV2 ops0{};
    ops0.v1 = make_valid_ops(ctx0);
    ops0.v1.version = GARNET_SMC_OPS_VERSION_V2;
    ops0.v1.struct_size = sizeof(GarnetSmcOpsV2);
    ops0.gpu_index = 0u;
    ops0.pci_bdf = 0x00030000u;

    GarnetSmcOpsV2 ops1{};
    ops1.v1 = make_valid_ops(ctx1);
    ops1.v1.version = GARNET_SMC_OPS_VERSION_V2;
    ops1.v1.struct_size = sizeof(GarnetSmcOpsV2);
    ops1.gpu_index = 1u;
    ops1.pci_bdf = 0x00080000u;

    // Out-of-range V2 gpu_index fails closed.
    GarnetSmcOpsV2 badIdx = ops1;
    badIdx.gpu_index = kSmcMaxGpus;
    GarnetSmcMultiBinding multi;
    assert(!multi.bind_driver(&badIdx.v1, reinterpret_cast<const void *>(0x1001)));

    uint32_t slot0 = kInvalidSlot, slot1 = kInvalidSlot;
    assert(multi.bind_driver(&ops0.v1, reinterpret_cast<const void *>(0x1001), &slot0) && slot0 == 0u);
    assert(multi.bind_driver(&ops1.v1, reinterpret_cast<const void *>(0x1002), &slot1) && slot1 == 1u);
    assert(multi.bound_count() == 2u && multi.bound_mask() == 0x3u);

    uint8_t b1[1]{}, b2[2]{}, b4[4]{}, fid[16]{};
    float f = 0.0f;

    // FNum == 2 and per-GPU F0ID / F1ID labels.
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::FanNum, b1, 1u);
    assert(b1[0] == 2u);
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::FanId, fid, 16u);
    assert(memcmp(fid + 4u, "GPU 0 Fan   ", 12u) == 0);
    smc_eval_key_read_multi(multi, 2u, 1u, SmcKeyKind::FanId, fid, 16u);
    assert(memcmp(fid + 4u, "GPU 1 Fan   ", 12u) == 0);

    // TG0P / TG1P proximity temps and PG0C / PG1C core power.
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::TempProximity, b2, 2u);
    assert(smc_decode_sp78_int(b2) == 52);
    smc_eval_key_read_multi(multi, 2u, 1u, SmcKeyKind::TempProximity, b2, 2u);
    assert(smc_decode_sp78_int(b2) == 44);

    // Lowercase alias resolution: single-GPU TG1d maps to GPU 0 VRAM (74 C), while
    // 2-GPU TG1d maps to GPU 1 die/hotspot (59 C).
    auto eval_collected = [&](uint8_t n_gpus, uint32_t key) -> int16_t {
        SmcKeyDesc descs[kSmcMaxKeyCount]{};
        const size_t cnt = smc_collect_keys_multi(n_gpus, false, false, descs, kSmcMaxKeyCount);
        for (size_t i = 0; i < cnt; ++i) {
            if (descs[i].key == key) {
                uint8_t tmp[2]{};
                smc_eval_key_read_multi(multi, n_gpus, descs[i].gpu_index, descs[i].kind, tmp, 2u);
                return smc_decode_sp78_int(tmp);
            }
        }
        assert(false && "expected SMC key missing");
        return 0;
    };
    assert(eval_collected(1u, kKeyTG0d) == 68);
    assert(eval_collected(1u, kKeyTG0p) == 52);
    assert(eval_collected(1u, kKeyTG1d) == 74);
    assert(eval_collected(2u, kKeyTG0d) == 68);
    assert(eval_collected(2u, kKeyTG0p) == 52);
    assert(eval_collected(2u, kKeyTG1d) == 59);
    assert(eval_collected(2u, smc_gpu_key('T', 'G', 1u, 'p')) == 44);

    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::PowerCore, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 155.0f);
    smc_eval_key_read_multi(multi, 2u, 1u, SmcKeyKind::PowerCore, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 82.0f);

    // PGTR sums rail power across both bound GPUs (180 + 95 = 275 W).
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::PowerTotalRail, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 275.0f);

    // VG0C = 0.925 V, VG1C = 0.850 V; IG0C = 42.5 A, IG1C = 0.0 A (bit unset -> fail closed).
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::VoltageCore, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 0.925f);
    smc_eval_key_read_multi(multi, 2u, 1u, SmcKeyKind::VoltageCore, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 0.85f);
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::CurrentCore, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 42.5f);
    smc_eval_key_read_multi(multi, 2u, 1u, SmcKeyKind::CurrentCore, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 0.0f);

    // FS! combines GPU 0 (manual -> bit 0) and GPU 1 (auto -> bit 1 clear) => 0x0001.
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::FanForceMask, b2, 2u);
    assert(smc_decode_ui16_be(b2) == 0x0001u);

    // Writing FS! = 0x0002 switches GPU 0 to auto and GPU 1 to manual independently.
    GarnetSmcFanDebounce deb0, deb1;
    uint64_t t0 = 5000ull * 1000ull * 1000ull;
    deb0.stage_force_mask_for_gpu(0x0002u, 0u, t0);
    deb1.stage_force_mask_for_gpu(0x0002u, 1u, t0);
    deb1.stage_target_rpm(1400u, t0 + 10ull * 1000ull * 1000ull);
    assert(deb0.flush(multi.slot(0u), t0 + 100ull * 1000ull * 1000ull));
    assert(deb1.flush(multi.slot(1u), t0 + 110ull * 1000ull * 1000ull));
    assert(ctx0->last_req_mode == 0u && ctx0->last_req_pct == 0u);
    assert(ctx1->last_req_mode == 1u && ctx1->last_req_pct == 50u);

    // Unbinding GPU 0 leaves GPU 1 intact and updates PGTR to 95 W.
    uint32_t unbSlot = kInvalidSlot;
    assert(multi.unbind_driver(reinterpret_cast<const void *>(0x1001), &unbSlot) && unbSlot == 0u);
    delete ctx0;
    assert(multi.bound_count() == 1u && multi.bound_mask() == 0x2u);
    smc_eval_key_read_multi(multi, 2u, 0u, SmcKeyKind::PowerTotalRail, b4, 4u);
    memcpy(&f, b4, 4u);
    assert(f == 95.0f);

    multi.unbind_all();
    delete ctx1;
    assert(multi.bound_count() == 0u && multi.bound_mask() == 0u);
}

static void test_garnet_zero_disables_submission() {
    assert(smc_should_submit_plugin(false));
    assert(!smc_should_submit_plugin(true));
}

int main() {
    test_unbound_returns_zero_and_const_keys();
    test_ops_validation();
    test_bind_read_and_terminate_invalidation();
    test_fan_write_debounce_coalescing();
    test_multi_gpu_binding_sensors_and_fan_isolation();
    test_garnet_zero_disables_submission();
    std::printf("PASS: smc_bind_test\n");
    return 0;
}
