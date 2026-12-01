#include "thm_telemetry_pure.h"
#include "amdgpu_ip.h"
#include "GarnetMetalOps.h"
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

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
        std::printf("FAIL: %s: got %#llx want %#llx\n",
                    what, (unsigned long long)got, (unsigned long long)want);
    }
}

static void expect_i(const char *what, int64_t got, int64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %lld want %lld\n",
                    what, (long long)got, (long long)want);
    }
}

static std::string slurp(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

int main(int argc, char **argv) {
    using namespace garnetthm;

    // Register offset bounds checks (BAR5 = 2 MiB = 0x200000)
    uint32_t off = 0u;
    expect(reg_byte_offset(0x16600u, amdgpu::THMRegs::TCON_CUR_TMP, 0x200000ull, &off) && off == 0x59800u,
           "discovered THM base 0x16600 + 0x0000 -> byte offset 0x59800");
    expect(reg_byte_offset(0x16600u, amdgpu::THMRegs::CG_TACH_STATUS, 0x200000ull, &off) && off == 0x59854u,
           "discovered THM base 0x16600 + 0x0015 -> byte offset 0x59854");
    expect(reg_byte_offset(0x14200u, amdgpu::THMRegs::TCON_CUR_TMP, 0x200000ull, &off) && off == 0x50800u,
           "alternate discovered THM base works dynamically (never hardcoded)");
    expect(!reg_byte_offset(0u, 0u, 0x200000ull, &off), "base 0 rejected (fail-closed)");
    expect(!reg_byte_offset(0xFFFFFFFFu, 0u, 0x200000ull, &off), "sentinel 0xFFFFFFFF rejected");
    expect(!reg_byte_offset(0x80000u, 0u, 0x200000ull, &off), "offset at end of 2 MiB BAR5 rejected");
    expect(!reg_byte_offset(0x3FFFFFFFu, 1u, 0x100000000ull, &off), "dword overflow rejected");
    expect(!reg_byte_offset(0x16600u, 0u, 0x59803ull, &off), "partial dword at BAR5 end rejected");
    expect(!reg_byte_offset(0x16600u, 0u, 0x200000ull, nullptr), "null out pointer rejected");

    // THM_TCON_CUR_TMP decoding: CUR_TEMP[31:21] (1/8 C), RANGE_SEL[19] (-49 C)
    int32_t tempC = 999;
    expect(!decode_temp_c(0u, &tempC), "raw 0 fails closed");
    expect(!decode_temp_c(0xFFFFFFFFu, &tempC), "raw 0xFFFFFFFF fails closed");
    expect(!decode_temp_c(0x00080000u, &tempC), "curRaw == 0 with RANGE_SEL=1 fails closed");
    expect(!decode_temp_c(0x00000001u, &tempC), "curRaw == 0 with low control bit fails closed");
    // 55.5 C (444 * 1/8 C), RANGE_SEL = 0 -> integer 55 C
    const uint32_t raw55 = (444u << kCurTempShift);
    expect(decode_temp_c(raw55, &tempC), "55.5 C decodes");
    expect_i("55.5 C -> 55 C", tempC, 55);
    // 42 C with RANGE_SEL = 1 -> curRaw = (42 + 49) * 8 = 728
    const uint32_t raw42Range = (728u << kCurTempShift) | kCurTempRangeSelMask;
    expect(decode_temp_c(raw42Range, &tempC), "42 C with RANGE_SEL=1 decodes");
    expect_i("42 C with RANGE_SEL=1 -> 42 C", tempC, 42);
    // 0 C with RANGE_SEL = 1 -> curRaw = 49 * 8 = 392
    const uint32_t raw0Range = (392u << kCurTempShift) | kCurTempRangeSelMask;
    expect(decode_temp_c(raw0Range, &tempC), "0 C with RANGE_SEL=1 decodes");
    expect_i("0 C with RANGE_SEL=1 -> 0 C", tempC, 0);
    // Implausible high temp (200 C = 1600 * 1/8 C) rejected
    expect(!decode_temp_c(1600u << kCurTempShift, &tempC), "200 C exceeds plausible range");
    // Implausible low temp (-45 C: curRaw = 4 * 8 = 32, RANGE_SEL = 1 -> 4 - 49 = -45) rejected
    expect(!decode_temp_c((32u << kCurTempShift) | kCurTempRangeSelMask, &tempC), "-45 C below plausible range");

    // CG_TACH_STATUS decoding
    uint32_t rpm = 999u;
    expect(!decode_fan_rpm(0xFFFFFFFFu, &rpm), "tach 0xFFFFFFFF fails closed");
    expect(!decode_fan_rpm(1000000u, nullptr), "null rpm out pointer fails closed");
    expect(decode_fan_rpm(0u, &rpm) && rpm == 0u, "tach 0 reports 0 RPM (zero-RPM fan-stop)");
    expect(decode_fan_rpm(1000000u, &rpm), "tach 1,000,000 decodes");
    expect_u("tach 1,000,000 -> 1500 RPM", rpm, 1500u);
    expect(decode_fan_rpm(500000u, &rpm), "tach 500,000 decodes");
    expect_u("tach 500,000 -> 3000 RPM", rpm, 3000u);
    expect(!decode_fan_rpm(100u, &rpm), "implausibly high RPM (>25000) rejected");

    // >= 2 s rate-limited cache freshness
    expect(!cache_fresh(false, 1000ull, 1500ull), "no prior sample -> not fresh");
    expect(cache_fresh(true, 1000ull, 1000ull), "same timestamp -> fresh");
    expect(cache_fresh(true, 1000ull, 1000ull + kCacheIntervalNs - 1ull), "just under 2 s -> fresh");
    expect(!cache_fresh(true, 1000ull, 1000ull + kCacheIntervalNs), "exactly 2 s -> stale (refresh)");
    expect(!cache_fresh(true, 5000ull, 4000ull), "backward timestamp -> stale");

    // Atomic seqlock cache read/write consistency
    {
        Cache c {};
        bool has = true; uint64_t ts = 1u; int32_t t = 1; uint32_t f = 1u, v = 1u;
        expect(cache_read(c, &has, &ts, &t, &f, &v) && !has && ts == 0u && t == 0 && f == 0u && v == 0u,
               "empty seqlock cache reads cleanly as hasCache=false");
        cache_write(c, 123456789ull, 61, 1850u, GARNET_TELEM_TEMP | GARNET_TELEM_FAN);
        expect(cache_read(c, &has, &ts, &t, &f, &v) && has && ts == 123456789ull && t == 61 &&
               f == 1850u && v == (GARNET_TELEM_TEMP | GARNET_TELEM_FAN),
               "seqlock cache_write publishes consistent atomic snapshot");
        // Odd sequence (writer active) fails closed rather than returning torn fields.
        __atomic_store_n(&c.seq, 3u, __ATOMIC_RELAXED);
        expect(!cache_read(c, &has, &ts, &t, &f, &v), "odd seqlock sequence refuses torn read");
    }

    // Source pins: fail-closed IP discovery, no hardcoded THM base, zero SMU mailbox in telemetry, zero MMIO in GarnetAccel
    if (argc > 1) {
        const std::string root(argv[1]);
        const std::string drv = slurp(root + "/src/garnet/src/GarnetDriver.cpp");
        const std::string stg = slurp(root + "/src/garnet/src/GarnetDriverStages.cpp");
        const std::string acc = slurp(root + "/src/garnet-accel/src/GarnetAccel.cpp");
        const std::string lnk = slurp(root + "/src/garnet/src/GarnetAccelLink.cpp");
        const std::string ucp = slurp(root + "/src/garnet/src/GarnetUserClient.cpp");
        expect(!drv.empty() && !stg.empty() && !acc.empty() && !lnk.empty() && !ucp.empty(), "kernel sources readable");
        expect(stg.find("IPBlock::THM") != std::string::npos, "buildDeviceContext resolves THM from IP discovery");
        expect(stg.find("0x16600") == std::string::npos && drv.find("0x16600") == std::string::npos &&
               stg.find("0x59800") == std::string::npos && drv.find("0x59800") == std::string::npos,
               "no hardcoded THM base address (0x16600 / 0x59800) in GarnetDriver");
        const size_t fn = drv.find("int32_t GarnetDriver::readThermalTelemetry(");
        const size_t fnEnd = fn == std::string::npos ? std::string::npos : drv.find("\n}\n", fn);
        const std::string body = (fn != std::string::npos && fnEnd != std::string::npos) ? drv.substr(fn, fnEnd - fn) : "";
        expect(!body.empty(), "readThermalTelemetry found in GarnetDriver.cpp");
        expect(body.find("smu_") == std::string::npos && body.find("C2PMSG") == std::string::npos &&
               body.find("IOLockLock") == std::string::npos && body.find("ScopedGfxOffGuard") == std::string::npos,
               "readThermalTelemetry is lockless and never touches SMU mailbox or GfxOffGuard");
        expect(body.find("__ATOMIC_SEQ_CST") != std::string::npos &&
               body.find("garnetthm::cache_read(") != std::string::npos &&
               body.find("garnetthm::cache_write(") != std::string::npos,
               "readThermalTelemetry uses Dekker SEQ_CST guard and atomic seqlock cache");
        // All 4 teardown/sleep paths call quiesceThermalTelemetry() (no bare thmTelemetryReady = 0 stores left)
        size_t qCalls = 0, qPos = 0;
        while ((qPos = drv.find("quiesceThermalTelemetry()", qPos)) != std::string::npos) { ++qCalls; qPos += 25; }
        expect(qCalls >= 7u, "quiesceThermalTelemetry defined and invoked across stop, sleepWakeCallback, s3QuiesceDisplayHook, and s3SleepInterestCallback");
        expect(drv.find("thmTelemetryReady, 0u, __ATOMIC_RELEASE") == std::string::npos,
               "no un-drained thmTelemetryReady=0 release store remains");
        // GarnetAccelLink static singleton (no IOFree UAF) and GarnetUserClient lock + smuSeq.held guards
        expect(lnk.find("gStaticDev") != std::string::npos && lnk.find("IOFree(") == std::string::npos,
               "GarnetAccelLink uses static singleton Dev instead of lockless IOFree");
        expect(ucp.find("IOLockLock(clientLock)") != std::string::npos &&
               ucp.find("if (!smuSeq.held)") != std::string::npos &&
               ucp.find("n1c_vram_alloc_excl(") != std::string::npos,
               "GarnetUserClient synchronizes slots with clientLock, guards smuSeq.held, and locks VRAM allocator");
        expect(acc.find("\"Temperature(C)\"") != std::string::npos &&
               acc.find("\"Fan Speed(RPM)\"") != std::string::npos &&
               acc.find("gOps->get_telemetry(") != std::string::npos,
               "GarnetAccel publishes Temperature(C) and Fan Speed(RPM) via GarnetMetalOps get_telemetry");
    }

    std::printf("thm_telemetry_test: %u checks, %u failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
