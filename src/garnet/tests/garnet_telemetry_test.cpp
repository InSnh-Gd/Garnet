#include "garnet_telemetry_pure.h"
#include "amdgpu_vram.h"
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <vector>

static unsigned gRun = 0, gFail = 0;

static void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

static void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %llu want %llu\n",
                    what, (unsigned long long)got, (unsigned long long)want);
    }
}

static void test_smu_decode_and_fallbacks() {
    using namespace garnet_telem;

    // Unverified layout or implausible values fail closed.
    SmuTelemetryInput bad {};
    bad.layoutVerified = false;
    bad.valuesPlausible = true;
    bad.avgGfxActivity = 42u;
    GarnetTelemetryV2 out {};
    expect(!decode_smu_sample(bad, &out) && out.valid_mask == 0u,
           "unverified SMU layout fails closed");

    bad.layoutVerified = true;
    bad.valuesPlausible = false;
    expect(!decode_smu_sample(bad, &out) && out.valid_mask == 0u,
           "implausible SMU sample fails closed");

    // Valid multi-SKU SMU metrics populate all 8 SMU fields.
    SmuTelemetryInput good {};
    good.layoutVerified = true;
    good.valuesPlausible = true;
    good.avgGfxActivity = 67u;
    good.effGfxClkMhz = 2450u;
    good.memClkMhz = 1250u;
    good.edgeTempC = 58;
    good.totalBoardPowerW = 145u;
    good.socketPowerW = 130u;
    good.fanRpm = 1650u;
    good.fanPwmPct = 44u;
    expect(decode_smu_sample(good, &out), "valid SMU sample decodes");
    const uint32_t wantSmuMask =
        GARNET_TELEM2_DEVICE_UTIL | GARNET_TELEM2_GPU_ACTIVITY |
        GARNET_TELEM2_CORE_CLOCK | GARNET_TELEM2_MEM_CLOCK |
        GARNET_TELEM2_TEMP | GARNET_TELEM2_TOTAL_POWER |
        GARNET_TELEM2_FAN_RPM | GARNET_TELEM2_FAN_PCT;
    expect_u("all 8 SMU bits set", out.valid_mask, wantSmuMask);
    expect_u("device util pct", out.device_util_pct, 67u);
    expect_u("gpu activity pct", out.gpu_activity_pct, 67u);
    expect_u("core clock mhz", out.core_clock_mhz, 2450u);
    expect_u("mem clock mhz", out.mem_clock_mhz, 1250u);
    expect_u("temp c", static_cast<uint64_t>(out.temp_c), 58u);
    expect_u("total power prefers board power", out.total_power_w, 145u);
    expect_u("fan rpm", out.fan_rpm, 1650u);
    expect_u("fan pct", out.fan_pct, 44u);

    // Per-field fail-closed: out-of-range fan/temp/power omitted while valid fields survive.
    SmuTelemetryInput partial = good;
    partial.totalBoardPowerW = 0u;
    partial.socketPowerW = 112u; // fallback to socket power
    partial.fanRpm = 99999u;     // implausible
    partial.fanPwmPct = 105u;    // > 100
    partial.edgeTempC = 200;     // > 150
    expect(decode_smu_sample(partial, &out), "partial SMU sample preserves valid fields");
    expect((out.valid_mask & GARNET_TELEM2_TEMP) == 0u, "out-of-range temp omitted");
    expect((out.valid_mask & GARNET_TELEM2_FAN_RPM) == 0u, "out-of-range fan rpm omitted");
    expect((out.valid_mask & GARNET_TELEM2_FAN_PCT) == 0u, "out-of-range fan pct omitted");
    expect_u("socket power fallback used when board power is 0", out.total_power_w, 112u);

    // THM fallback fills only missing TEMP/FAN_RPM without overwriting valid SMU fields.
    apply_thm_fallback(&out, true, 52, true, 1400u);
    expect((out.valid_mask & GARNET_TELEM2_TEMP) != 0u && out.temp_c == 52,
           "THM fallback supplies missing temp");
    expect((out.valid_mask & GARNET_TELEM2_FAN_RPM) != 0u && out.fan_rpm == 1400u,
           "THM fallback supplies missing fan rpm");
    apply_thm_fallback(&out, true, 99, true, 9999u);
    expect(out.temp_c == 52 && out.fan_rpm == 1400u,
           "THM fallback never overwrites already-valid temp/fan");

    // Ring-busy fallback fills device util only when SMU failed.
    GarnetTelemetryV2 empty {};
    apply_ring_busy_fallback(&empty, true);
    expect((empty.valid_mask & GARNET_TELEM2_DEVICE_UTIL) != 0u && empty.device_util_pct == 100u,
           "ring-busy fallback sets 100% when busy");
    apply_ring_busy_fallback(&empty, false);
    expect(empty.device_util_pct == 100u,
           "ring-busy fallback does not overwrite already-valid utilization");

    // Atomic VRAM + sysmem snapshot across both 16 GiB and 32 GiB topologies:
    // boot/firmware reserves (~856 MiB outside vram_alloc + vram_alloc_hi) must NOT
    // be billed as live vram_used_bytes.
    for (uint64_t totalVram : { 16ull << 30, 32ull << 30 }) {
        const uint64_t reserveB = 856ull << 20;
        const uint64_t poolTotal = totalVram - reserveB;
        const uint64_t usedB = 2ull << 30;
        const uint64_t freeB = poolTotal - usedB;
        GarnetTelemetryV2 mem {};
        apply_memory_snapshot(&mem, true, totalVram, freeB, usedB, true, 512ull << 20);
        expect_u("vram_free_bytes", mem.vram_free_bytes, freeB);
        expect_u("vram_used_bytes == poolUsed (excludes boot/fw reserve)", mem.vram_used_bytes, usedB);
        expect_u("vram_used + vram_free == poolTotal", mem.vram_used_bytes + mem.vram_free_bytes, poolTotal);
        expect_u("sys_used_bytes", mem.sys_used_bytes, 512ull << 20);
        expect((mem.valid_mask & (GARNET_TELEM2_VRAM_FREE | GARNET_TELEM2_VRAM_USED | GARNET_TELEM2_SYS_USED)) ==
               (GARNET_TELEM2_VRAM_FREE | GARNET_TELEM2_VRAM_USED | GARNET_TELEM2_SYS_USED),
               "memory valid bits set");

        GarnetTelemetryV2 idle {};
        apply_memory_snapshot(&idle, true, totalVram, poolTotal, 0ull, true, 0ull);
        expect_u("idle vram_used_bytes == 0 despite reserve gap", idle.vram_used_bytes, 0ull);
        expect_u("idle vram_free_bytes == poolTotal", idle.vram_free_bytes, poolTotal);
    }
}

static void test_demand_refresh_and_s3_quiesce() {
    using namespace garnet_telem;

    // 0 Hz when no reader calls, ~1 Hz when polled.
    expect(needs_refresh(false, 0ull, 100ull), "no sample -> refresh needed");
    expect(!needs_refresh(true, 1000ull, 1000ull + kRefreshIntervalNs - 1ull),
           "sub-1s age stays cached");
    expect(needs_refresh(true, 1000ull, 1000ull + kRefreshIntervalNs),
           "1s age triggers demand refresh");
    expect(needs_refresh(true, 5000ull, 4000ull), "clock rollback triggers refresh");

    // Scheduling and SMU polling gate fail-closed on S3 sleep, quarantine, unverified wake, hang.
    expect(should_schedule_refresh(true, false, false, 0ull, 1000ull),
           "ready & healthy & stale -> schedule refresh");
    expect(!should_schedule_refresh(false, false, false, 0ull, 1000ull),
           "S3 quiesced (!ready) -> never schedule refresh");
    expect(!should_schedule_refresh(true, true, false, 0ull, 1000ull),
           "GPU hung -> never schedule refresh");

    expect(can_poll_smu(true, true, false, false, false, false), "healthy online -> can poll SMU");
    expect(!can_poll_smu(false, true, false, false, false, false), "quiesced -> no SMU poll");
    expect(!can_poll_smu(true, false, false, false, false, false), "SMU offline -> no SMU poll");
    expect(!can_poll_smu(true, true, true, false, false, false), "sleepPending -> no SMU poll");
    expect(!can_poll_smu(true, true, false, true, false, false), "wakeUnverified -> no SMU poll");
    expect(!can_poll_smu(true, true, false, false, true, false), "powerQuarantined -> no SMU poll");
    expect(!can_poll_smu(true, true, false, false, false, true), "hung -> no SMU poll");
}

static void test_seqlock_concurrency() {
    using namespace garnet_telem;

    TelemetryV2Cache cache {};
    bool has = true;
    uint64_t ts = 99ull;
    GarnetTelemetryV2 snap {};
    expect(cache_read(cache, &has, &ts, &snap) && !has && ts == 0ull && snap.valid_mask == 0u,
           "empty seqlock cache reads cleanly");

    // Odd sequence fails closed.
    __atomic_store_n(&cache.seq, 1u, __ATOMIC_RELAXED);
    expect(!cache_read(cache, &has, &ts, &snap), "odd seqlock seq refuses torn read");
    __atomic_store_n(&cache.seq, 0u, __ATOMIC_RELAXED);

    // Concurrent multi-thread writer + readers: every observed snapshot must be internally coherent.
    std::atomic<bool> stop { false };
    std::atomic<uint32_t> readersReady { 0 };
    std::atomic<uint64_t> readsOk { 0 };
    std::atomic<uint64_t> torn { 0 };

    auto readerFn = [&]() {
        readersReady.fetch_add(1u, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire)) {
            bool h = false;
            uint64_t t = 0ull;
            GarnetTelemetryV2 s {};
            if (cache_read(cache, &h, &t, &s) && h) {
                const uint32_t tag = s.fan_rpm;
                if (t != static_cast<uint64_t>(tag) * 1000ull ||
                    s.device_util_pct != (tag % 101u) ||
                    s.core_clock_mhz != 1000u + (tag % 2000u) ||
                    s.temp_c != 30 + static_cast<int32_t>(tag % 70u)) {
                    torn.fetch_add(1, std::memory_order_relaxed);
                } else {
                    readsOk.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    };

    std::thread r1(readerFn);
    std::thread r2(readerFn);
    while (readersReady.load(std::memory_order_acquire) < 2u) {
        std::this_thread::yield();
    }

    std::thread writer([&]() {
        for (uint32_t i = 1u; i <= 40000u; ++i) {
            GarnetTelemetryV2 s {};
            s.valid_mask = GARNET_TELEM2_DEVICE_UTIL | GARNET_TELEM2_CORE_CLOCK | GARNET_TELEM2_TEMP;
            s.device_util_pct = i % 101u;
            s.core_clock_mhz = 1000u + (i % 2000u);
            s.temp_c = 30 + static_cast<int32_t>(i % 70u);
            s.fan_rpm = i; // correlation tag
            cache_write(cache, static_cast<uint64_t>(i) * 1000ull, s);
        }
        stop.store(true, std::memory_order_release);
    });

    writer.join();
    r1.join();
    r2.join();

    expect(torn.load() == 0ull, "concurrent seqlock readers observe zero torn snapshots");
    expect(readsOk.load() > 0ull, "concurrent seqlock readers observed live snapshots");
}

static void test_per_session_gpu_time_accounting() {
    using namespace garnet_telem;
    using namespace rdna4native::g2;

    OwnerLog log {};
    RingAcctState acct {};
    uint64_t sessAccum[kMaxSessions] {};
    uint32_t sessLiveId[kMaxSessions] {};
    sessLiveId[0] = 10u; // WindowServer
    sessLiveId[1] = 11u; // App A
    sessLiveId[2] = 12u; // App B

    auto credit = [&](uint32_t slot, uint32_t sessId, uint64_t deltaNs) {
        if (slot < kMaxSessions && sessLiveId[slot] == sessId) {
            sessAccum[slot] += deltaNs;
        }
    };

    // 1. Single submission retired cleanly: credit = endNs - submitNs.
    owner_note(log, 1ull, 0u, 10u, 0ull, 8u, 1000ull);
    const uint64_t c1 = account_retired_ring(acct, log, 1ull, 1350ull, credit);
    expect_u("single submit credited 350 ns", c1, 350ull);
    expect_u("slot 0 accum == 350 ns", sessAccum[0], 350ull);

    // 2. Duplicate poll at same retired seq credits 0 ns (no double count).
    const uint64_t cDup = account_retired_ring(acct, log, 1ull, 2000ull, credit);
    expect_u("duplicate retire seq credits 0", cDup, 0ull);
    expect_u("slot 0 unchanged after duplicate poll", sessAccum[0], 350ull);

    // 3. Overlapping / coalesced multi-session batch: seq 2 (slot 1 @ 1200) and seq 3 (slot 2 @ 1300)
    //    both retire together at t=1750 (prevRetireNs=1350). Total wall delta = 1750 - 1350 = 400 ns.
    owner_note(log, 2ull, 1u, 11u, 16ull, 9u, 1200ull);
    owner_note(log, 3ull, 2u, 12u, 32ull, 10u, 1300ull);
    const uint64_t cBatch = account_retired_ring(acct, log, 3ull, 1750ull, credit);
    expect_u("coalesced batch total never exceeds wall delta (400 ns)", cBatch, 400ull);
    expect_u("slot 1 gets 200 ns share", sessAccum[1], 200ull);
    expect_u("slot 2 gets 200 ns share", sessAccum[2], 200ull);

    // 4. Kernel probe fence (kOwnerKernel, sessId=0) skipped without crediting any session.
    owner_note(log, 4ull, kOwnerKernel, 0u, 48ull, 0u, 1800ull);
    const uint64_t cKern = account_retired_ring(acct, log, 4ull, 1950ull, credit);
    expect_u("kernel probe fence credits 0", cKern, 0ull);

    // 5. Closed / reopened session: slot 1 closes and reopens as sessId=99 before seq 5 retires.
    owner_note(log, 5ull, 1u, 11u, 64ull, 9u, 2000ull);
    sessLiveId[1] = 99u; // old session 11 is gone, slot 1 now belongs to session 99
    sessAccum[1] = 0ull;
    (void)account_retired_ring(acct, log, 5ull, 2500ull, credit);
    expect_u("reopened session never inherits old session's GPU time", sessAccum[1], 0ull);

    // 6. Out-of-order / backward clock skew clamps cleanly to 0 without underflow.
    owner_note(log, 6ull, 0u, 10u, 80ull, 8u, 2600ull);
    const uint64_t cSkew = account_retired_ring(acct, log, 6ull, 2400ull, credit);
    expect_u("backward clock skew clamps to 0", cSkew, 0ull);
    expect_u("slot 0 monotonic under clock skew", sessAccum[0], 350ull);

    // 7. Ring wrap (> kOwnerN gap) skips overwritten entries cleanly without UB or wrap.
    const uint64_t bigSeq = 6ull + static_cast<uint64_t>(kOwnerN) + 50ull;
    owner_note(log, bigSeq, 2u, 12u, 96ull, 10u, 3000ull);
    const uint64_t cWrap = account_retired_ring(acct, log, bigSeq, 3250ull, credit);
    expect_u("large seq jump credits only surviving live entry", cWrap, 250ull);
    expect_u("slot 2 accumulated 200 + 250 = 450 ns", sessAccum[2], 450ull);

    // 8. Non-blocking try-CAS busy guard: concurrent caller returns 0 immediately without blocking.
    __atomic_store_n(&acct.busy, 1u, __ATOMIC_RELEASE);
    owner_note(log, bigSeq + 1ull, 0u, 10u, 112ull, 8u, 3300ull);
    expect_u("busy ring accounting returns 0 immediately",
             account_retired_ring(acct, log, bigSeq + 1ull, 3500ull, credit), 0ull);
    __atomic_store_n(&acct.busy, 0u, __ATOMIC_RELEASE);
    expect_u("subsequent uncontended call credits deferred seq",
             account_retired_ring(acct, log, bigSeq + 1ull, 3500ull, credit), 200ull);
    expect_u("slot 0 now 550 ns", sessAccum[0], 550ull);

    // 9. VCN elapsed ns accounting helper.
    expect_u("vcn normal elapsed", vcn_elapsed_ns(1000ull, 2750ull), 1750ull);
    expect_u("vcn zero submit clamps to 0", vcn_elapsed_ns(0ull, 2750ull), 0ull);
    expect_u("vcn backward clock clamps to 0", vcn_elapsed_ns(3000ull, 2750ull), 0ull);
}

static void test_telemetry_v3_and_vram_largest_free_span() {
    using namespace garnet_telem;

    // 1. decode_smu_sample_v3 fails closed on unverified layout or implausible values.
    SmuTelemetryV3Input in {};
    in.layoutVerified = false;
    in.valuesPlausible = true;
    in.hotspotTempC = 72;
    GarnetTelemetryV3 v3 {};
    expect(!decode_smu_sample_v3(in, &v3) && v3.valid_mask == 0u,
           "v3 unverified layout fails closed");

    // 2. Unpopulated 0 C sensors are omitted while populated sensors & clocks decode cleanly.
    in.layoutVerified = true;
    in.valuesPlausible = true;
    in.hotspotTempC = 0;   // unpopulated
    in.vramTempC = 64;
    in.vrTempC = 0;        // unpopulated
    in.socketPowerW = 185u;
    in.vcnActivityPct = 25u;
    in.uclkActivityPct = 40u;
    in.fclkMhz = 2100u;
    in.socclkMhz = 1200u;
    in.dclkMhz = 1600u;
    in.vclkMhz = 1900u;
    in.pcieGen = 5u;
    in.pcieWidth = 16u;
    in.gfxVoltageMv = 915u;
    in.gfxCurrentMa = decode_smu14_avg_current_ma(350u); // uncalibrated raw AvgCurrent[] -> fail closed
    expect(decode_smu_sample_v3(in, &v3), "v3 valid sample decodes");
    expect((v3.valid_mask & GARNET_TELEM3_HOTSPOT_TEMP) == 0u, "v3 0 C hotspot sensor filtered");
    expect((v3.valid_mask & GARNET_TELEM3_VR_TEMP) == 0u, "v3 0 C VR sensor filtered");
    expect((v3.valid_mask & GARNET_TELEM3_VRAM_TEMP) != 0u && v3.vram_temp_c == 64,
           "v3 populated VRAM temp retained");
    expect_u("v3 socket power", v3.socket_power_w, 185u);
    expect_u("v3 pcie gen", v3.pcie_gen, 5u);
    expect_u("v3 pcie width", v3.pcie_width, 16u);
    expect((v3.valid_mask & GARNET_TELEM3_GFX_VOLTAGE) != 0u, "v3 plausible gfx voltage valid");
    expect_u("v3 gfx voltage mv", v3.gfx_voltage_mv, 915u);
    expect((v3.valid_mask & GARNET_TELEM3_GFX_CURRENT) == 0u, "v3 uncalibrated gfx current stays unset");
    expect_u("v3 uncalibrated gfx current ma == 0", v3.gfx_current_ma, 0u);

    // Every raw 16-bit SMU AvgCurrent[] payload must fail closed to 0 mA (never fabricated from
    // an unverified scale constant or from whole-ASIC AverageSocketPower / AvgVoltage).
    const uint16_t rawCurrentSamples[] = { 0u, 1u, 25u, 350u, 42500u, 65535u };
    for (uint16_t rawCur : rawCurrentSamples) {
        expect_u("decode_smu14_avg_current_ma fails closed",
                 decode_smu14_avg_current_ma(rawCur), 0u);
        SmuTelemetryV3Input rawIn = in;
        rawIn.gfxCurrentMa = decode_smu14_avg_current_ma(rawCur);
        GarnetTelemetryV3 rawOut {};
        expect(decode_smu_sample_v3(rawIn, &rawOut), "v3 decodes other fields with uncalibrated current");
        expect((rawOut.valid_mask & GARNET_TELEM3_GFX_CURRENT) == 0u && rawOut.gfx_current_ma == 0u,
               "v3 keeps GARNET_TELEM3_GFX_CURRENT unset for every raw AvgCurrent sample");
    }

    // Out-of-bounds voltage and current must fail closed while valid calibrated bounds pass.
    SmuTelemetryV3Input badVolt = in;
    badVolt.gfxVoltageMv = 3600u;
    GarnetTelemetryV3 v3Bad {};
    expect(decode_smu_sample_v3(badVolt, &v3Bad), "v3 sample still decodes other sensors");
    expect((v3Bad.valid_mask & GARNET_TELEM3_GFX_VOLTAGE) == 0u, "v3 implausible high voltage filtered");

    badVolt.gfxVoltageMv = kMinPlausibleGfxVoltMv - 1u;
    expect(decode_smu_sample_v3(badVolt, &v3Bad) &&
           (v3Bad.valid_mask & GARNET_TELEM3_GFX_VOLTAGE) == 0u,
           "v3 implausible low voltage filtered");

    SmuTelemetryV3Input edgeVolt = in;
    edgeVolt.gfxVoltageMv = kMinPlausibleGfxVoltMv;
    expect(decode_smu_sample_v3(edgeVolt, &v3Bad) &&
           (v3Bad.valid_mask & GARNET_TELEM3_GFX_VOLTAGE) != 0u &&
           v3Bad.gfx_voltage_mv == kMinPlausibleGfxVoltMv,
           "v3 min plausible voltage accepted");
    edgeVolt.gfxVoltageMv = kMaxPlausibleGfxVoltMv;
    expect(decode_smu_sample_v3(edgeVolt, &v3Bad) &&
           (v3Bad.valid_mask & GARNET_TELEM3_GFX_VOLTAGE) != 0u &&
           v3Bad.gfx_voltage_mv == kMaxPlausibleGfxVoltMv,
           "v3 max plausible voltage accepted");

    SmuTelemetryV3Input curTest = in;
    curTest.gfxCurrentMa = kMaxPlausibleGfxCurrMa + 1u;
    expect(decode_smu_sample_v3(curTest, &v3Bad) &&
           (v3Bad.valid_mask & GARNET_TELEM3_GFX_CURRENT) == 0u &&
           v3Bad.gfx_current_ma == 0u,
           "v3 out-of-range current filtered fail-closed");

    curTest.gfxCurrentMa = 42500u;
    GarnetTelemetryV3 v3Cal {};
    expect(decode_smu_sample_v3(curTest, &v3Cal) &&
           (v3Cal.valid_mask & GARNET_TELEM3_GFX_CURRENT) != 0u &&
           v3Cal.gfx_current_ma == 42500u,
           "v3 calibrated current within bounds sets GARNET_TELEM3_GFX_CURRENT");

    // Seqlock cache preserves gfx_voltage_mv and fail-closed gfx_current_ma round-trip.
    TelemetryV3Cache v3Cache {};
    cache_write_v3(v3Cache, v3);
    bool hasV3 = false;
    GarnetTelemetryV3 v3Read {};
    expect(cache_read_v3(v3Cache, &hasV3, &v3Read) && hasV3, "v3 cache round-trip ok");
    expect_u("v3 cache gfx voltage mv", v3Read.gfx_voltage_mv, 915u);
    expect((v3Read.valid_mask & GARNET_TELEM3_GFX_CURRENT) == 0u && v3Read.gfx_current_ma == 0u,
           "v3 cache preserves fail-closed gfx_current_ma");
    cache_write_v3(v3Cache, v3Cal);
    expect(cache_read_v3(v3Cache, &hasV3, &v3Read) && hasV3 &&
           (v3Read.valid_mask & GARNET_TELEM3_GFX_CURRENT) != 0u &&
           v3Read.gfx_current_ma == 42500u,
           "v3 cache round-trips calibrated gfx_current_ma");

    // 3. apply_vram_largest_free sets largest contiguous free span and slab free bytes.
    apply_vram_largest_free(&v3, true, 512ull << 20, 128ull << 20);
    expect((v3.valid_mask & GARNET_TELEM3_VRAM_LARGEST_FREE) != 0u, "v3 largest-free valid bit set");
    expect_u("v3 largest free bytes", v3.vram_largest_free_bytes, 512ull << 20);
    expect_u("v3 slab free bytes", v3.slab_free_bytes, 128ull << 20);

    // 4. Lock-free O(1) VRAMBumpAllocator::largest_free_span() across init/alloc/alloc_at/free/reset/destroy.
    amdgpu::VRAMBumpAllocator alloc;
    expect(!alloc.is_inited() && alloc.largest_free_span() == 0ull, "uninited allocator has 0 largest_free_span");

    constexpr uint64_t kBase = 0x100000000ull;
    constexpr uint64_t kTotal = 8ull << 20; // 8 MiB
    alloc.init(kBase, kTotal);
    expect(alloc.is_inited(), "allocator initialized");
    expect_u("full span after init", alloc.largest_free_span(), kTotal);
    expect_u("bytes_free after init", alloc.bytes_free(), kTotal);

    amdgpu::VRAMAllocation a1{}, a2{}, a3{}, a4{};
    expect(alloc.alloc(2ull << 20, 65536ull, &a1), "alloc 2 MiB a1");
    expect_u("span after 2 MiB alloc", alloc.largest_free_span(), 6ull << 20);
    expect(alloc.alloc(2ull << 20, 65536ull, &a2), "alloc 2 MiB a2");
    expect_u("span after 4 MiB alloc", alloc.largest_free_span(), 4ull << 20);

    // Explicit alloc_at in middle of remaining 4 MiB fragments it into [1 MiB, 1 MiB alloc, 2 MiB].
    expect(alloc.alloc_at(kBase + (5ull << 20), 1ull << 20, &a3), "alloc_at 1 MiB in remaining tail");
    expect_u("span after middle alloc_at", alloc.largest_free_span(), 2ull << 20);

    // Allocating from a smaller span (1 MiB) leaves the 2 MiB largest span intact.
    expect(alloc.alloc(1ull << 20, 65536ull, &a4), "alloc 1 MiB into fragmented hole");
    expect_u("span stays 2 MiB", alloc.largest_free_span(), 2ull << 20);

    // Freeing a1+a2 coalesces into 4 MiB, overtaking 2 MiB in O(1).
    alloc.free(a1);
    expect_u("span after freeing a1", alloc.largest_free_span(), 2ull << 20);
    alloc.free(a2);
    expect_u("span after coalescing a1+a2", alloc.largest_free_span(), 4ull << 20);
    // Freeing a4+a3 coalesces everything back to full 8 MiB.
    alloc.free(a4);
    expect_u("span after coalescing a1+a2+a4", alloc.largest_free_span(), 5ull << 20);
    alloc.free(a3);
    expect_u("full 8 MiB span restored after full coalesce", alloc.largest_free_span(), kTotal);
    expect_u("bytes_used == 0 after full free", alloc.bytes_used(), 0ull);

    expect(alloc.alloc(3ull << 20, 65536ull, &a1), "alloc before reset");
    expect_u("span 5 MiB before reset", alloc.largest_free_span(), 5ull << 20);
    alloc.reset();
    expect_u("reset restores full 8 MiB span", alloc.largest_free_span(), kTotal);
    expect_u("reset clears bytes_used", alloc.bytes_used(), 0ull);

    alloc.destroy();
    expect(!alloc.is_inited() && alloc.largest_free_span() == 0ull && alloc.bytes_used() == 0ull,
           "destroy clears inited, largest_free_span, and bytes_used");
}

int main() {
    test_smu_decode_and_fallbacks();
    test_demand_refresh_and_s3_quiesce();
    test_seqlock_concurrency();
    test_per_session_gpu_time_accounting();
    test_telemetry_v3_and_vram_largest_free_span();
    std::printf("garnet_telemetry_test: %u checks, %u failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
