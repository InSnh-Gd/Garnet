#include "pat_diag_pure.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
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

static std::string slurp(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

int main(int argc, char **argv) {
    using namespace garnetpat;

    expect_u("IA32_PAT MSR address is 0x277", kIa32PatMsr, 0x277u);

    // Typical macOS/Linux PAT with PA6 = WC (0x01): PA0=WB PA1=WC PA2=UC- PA3=UC PA4=WB PA5=WC PA6=WC PA7=UC
    const uint64_t wcPat = 0x0001010600070106ull;
    const DecodedPat dWc = decode(wcPat);
    expect_u("PA0 = WB", dWc.raw[0], kMemWB);
    expect_u("PA1 = WC", dWc.raw[1], kMemWC);
    expect_u("PA2 = UC-", dWc.raw[2], kMemUCM);
    expect_u("PA3 = UC", dWc.raw[3], kMemUC);
    expect_u("PA4 = WB", dWc.raw[4], kMemWB);
    expect_u("PA5 = WC", dWc.raw[5], kMemWC);
    expect_u("PA6 = WC", dWc.raw[6], kMemWC);
    expect_u("PA7 = UC", dWc.raw[7], kMemUC);
    expect(dWc.pa6Wc, "PA6 == 0x01 reports WC active");
    expect(std::strcmp(dWc.status, "wc") == 0, "PA6 == 0x01 status is 'wc'");

    // Degraded PAT (e.g. OpenCore FixPAT setting PA6 = WB = 0x06)
    const uint64_t wbPat = 0x0006010600070106ull;
    const DecodedPat dWb = decode(wbPat);
    expect_u("degraded PA6 = WB", dWb.raw[6], kMemWB);
    expect(!dWb.pa6Wc, "PA6 == 0x06 reports WC degraded");
    expect(std::strcmp(dWb.status, "degraded-wb") == 0, "PA6 == 0x06 status is 'degraded-wb'");

    // All architectural encodings + reserved/corrupt upper bits
    expect(std::strcmp(pa6_status(0x0000000000000000ull), "degraded-uc") == 0, "PA6=0x00 -> degraded-uc");
    expect(std::strcmp(pa6_status(0x0007000000000000ull), "degraded-uc-") == 0, "PA6=0x07 -> degraded-uc-");
    expect(std::strcmp(pa6_status(0x0004000000000000ull), "degraded-wt") == 0, "PA6=0x04 -> degraded-wt");
    expect(std::strcmp(pa6_status(0x0005000000000000ull), "degraded-wp") == 0, "PA6=0x05 -> degraded-wp");
    expect(std::strcmp(pa6_status(0x0002000000000000ull), "degraded-rsvd") == 0, "PA6=0x02 -> degraded-rsvd");
    expect(std::strcmp(pa6_status(0x0003000000000000ull), "degraded-rsvd") == 0, "PA6=0x03 -> degraded-rsvd");
    expect(std::strcmp(pa6_status(0x0081000000000000ull), "degraded-rsvd") == 0, "PA6=0x81 (reserved high bit set) -> degraded-rsvd");
    expect(!pa6_wc_active(0x0081000000000000ull), "reserved upper bit on PA6 does not count as WC");

    expect(std::strcmp(type_name(kMemUC), "UC") == 0, "type_name UC");
    expect(std::strcmp(type_name(kMemWC), "WC") == 0, "type_name WC");
    expect(std::strcmp(type_name(kMemWT), "WT") == 0, "type_name WT");
    expect(std::strcmp(type_name(kMemWP), "WP") == 0, "type_name WP");
    expect(std::strcmp(type_name(kMemWB), "WB") == 0, "type_name WB");
    expect(std::strcmp(type_name(kMemUCM), "UC-") == 0, "type_name UC-");
    expect(std::strcmp(type_name(2u), "RSVD") == 0 && std::strcmp(type_name(3u), "RSVD") == 0, "type_name RSVD");
    expect(entry_valid(kMemUC) && entry_valid(kMemWC) && entry_valid(kMemWT) &&
           entry_valid(kMemWP) && entry_valid(kMemWB) && entry_valid(kMemUCM), "all 6 architectural PAT types valid");
    expect(!entry_valid(2u) && !entry_valid(3u) && !entry_valid(0x11u), "reserved PAT values rejected");
    expect_u("out-of-range index returns 0xFF", entry_raw(wcPat, 8u), 0xFFu);

    // Default-ON boot-arg gating (explicit garnet-pat-wc=0 disables)
    expect(pat_wc_opt_in(false, 0u), "absent garnet-pat-wc defaults ON");
    expect(pat_wc_opt_in(false, 1u), "absent garnet-pat-wc with value 1 defaults ON");
    expect(!pat_wc_opt_in(true, 0u), "garnet-pat-wc=0 disables");
    expect(pat_wc_opt_in(true, 2u), "garnet-pat-wc=2 stays ON");
    expect(pat_wc_opt_in(true, 1u), "garnet-pat-wc=1 stays ON");

    // Bit-exact PA6 replacement + PA0..PA5/PA7 preservation across degraded PAT values
    const uint64_t degradedCases[] = {
        0x0006010600070106ull, // PA6 = WB (FixPAT)
        0x0700040506070106ull, // PA6 = UC, varied PA7=UC-, PA5=WT, PA4=WP
        0x0607050400010706ull, // PA6 = UC-, varied PA7=WB
        0xFF86AABBCCDDEEFFull, // reserved bits in PA6 cleared, all other bytes preserved verbatim
        0x0001010600070106ull, // already WC: idempotent
    };
    for (uint64_t before : degradedCases) {
        const uint64_t patched = patch_pa6_wc(before);
        expect_u("patch_pa6_wc sets PA6 to 0x01", entry_raw(patched, 6u), kMemWC);
        expect(non_pa6_preserved(before, patched), "patch_pa6_wc preserves PA0..PA5 and PA7 bit-for-bit");
        expect(pa6_restore_verified(before, patched), "pa6_restore_verified passes on patched MSR");
        expect(!pa6_restore_verified(before, patched ^ 1ull), "pa6_restore_verified rejects PA0 mutation");
        expect(!pa6_restore_verified(before, patched ^ (1ull << 56)), "pa6_restore_verified rejects PA7 mutation");
        expect(!pa6_restore_verified(before, before & ~kPa6Mask), "pa6_restore_verified rejects PA6=UC");
    }

    // Status strings for opt-in restore outcomes
    expect(std::strcmp(restore_status(RestoreResult::Restored, wcPat), "WC_RESTORED") == 0,
           "Restored + WC -> WC_RESTORED");
    expect(std::strcmp(restore_status(RestoreResult::Restored, wbPat), "WB_DEGRADED") == 0,
           "Restored + WB readback -> WB_DEGRADED");
    expect(std::strcmp(restore_status(RestoreResult::Unavailable, 0ull), "WC_RESTORE_UNAVAILABLE") == 0,
           "Unavailable -> WC_RESTORE_UNAVAILABLE");
    expect(std::strcmp(restore_status(RestoreResult::Degraded, wbPat), "WB_DEGRADED") == 0,
           "Degraded -> WB_DEGRADED");
    expect(restore_status(RestoreResult::Disabled, wbPat) == nullptr,
           "Disabled returns nullptr (legacy read-only status used)");

    // Wait-free cross-core OR/AND agreement predicate
    expect(all_cores_match(wcPat, wcPat, 12u), "identical after across 12 cores matches");
    expect(all_cores_match(0ull, 0ull, 1u), "all-zero MSR across 1 core matches");
    expect(!all_cores_match(wcPat, wcPat, 0u), "0 cores seen fails match");
    expect(!all_cores_match(wcPat | wbPat, wcPat & wbPat, 12u), "1 mismatched core breaks match");
    expect(!all_cores_match(wcPat | 1ull, wcPat & ~1ull, 2u), "1-bit divergence breaks match");

    // CR0/CR4/CR3 helpers for SDM 11.12.4 cache-disable and TLB-flush protocol
    expect_u("cr0_enter_no_fill_cache sets CD and clears NW",
             cr0_enter_no_fill_cache(0x00000000A0050033ull),
             0x00000000C0050033ull);
    expect_u("cr0_enter_no_fill_cache preserves unrelated bits",
             cr0_enter_no_fill_cache(0x0000000080050033ull),
             0x00000000C0050033ull);
    expect(cr4_has_pge(0x00000000000206F8ull), "cr4_has_pge detects PGE bit 7");
    expect(!cr4_has_pge(0x0000000000020678ull), "cr4_has_pge false when bit 7 clear");
    expect_u("cr4_clear_pge clears only bit 7 and preserves PCIDE bit 17",
             cr4_clear_pge(0x00000000000206F8ull),
             0x0000000000020678ull);
    expect_u("cr3_flush_value clears PCID no-flush bit 63",
             cr3_flush_value(0x8000000123456001ull),
             0x0000000123456001ull);

    if (argc > 1) {
        const std::string srcDir = std::string(argv[1]) + "/src/garnet/src";
        const std::string drv = slurp(srcDir + "/GarnetDriverCore.cpp") + "\n" +
                                slurp(srcDir + "/GarnetDriverBarRebar.cpp") + "\n" +
                                slurp(srcDir + "/GarnetDriverPmS3.cpp");
        expect(!drv.empty(), "GarnetDriver decomposed TUs readable");
        expect(drv.find("garnetpat::kIa32PatMsr") != std::string::npos, "GarnetDriver reads IA32_PAT (0x277)");
        expect(drv.find("\"rdmsr\"") != std::string::npos, "GarnetDriver uses rdmsr");
        expect(drv.find("\"garnet-pat-wc\"") != std::string::npos &&
               drv.find("garnetpat::pat_wc_opt_in") != std::string::npos,
               "GarnetDriver gates PAT write strictly behind garnet-pat-wc=1");
        expect(drv.find("mp_rendezvous_no_intrs") != std::string::npos,
               "GarnetDriver uses public com.apple.kpi.unsupported mp_rendezvous_no_intrs");
        expect(drv.find("mp_cpus_call") == std::string::npos,
               "GarnetDriver NEVER references private mp_cpus_call KPI");
        expect(drv.find("\"wbinvd\"") != std::string::npos &&
               drv.find("\"wrmsr\"") != std::string::npos &&
               drv.find("garnetpat::cr0_enter_no_fill_cache") != std::string::npos &&
               drv.find("flush_tlb_all_local();") != std::string::npos &&
               drv.find("garnetpat::patch_pa6_wc") != std::string::npos &&
               drv.find("garnetpat::pa6_restore_verified") != std::string::npos,
               "GarnetDriver follows Intel SDM Vol. 3A 11.12.4 CR0.CD/wbinvd/TLB-flush/wrmsr/wbinvd/TLB-flush/CR0-restore");
        expect(drv.find("\"Garnet,PatPA6\"") != std::string::npos &&
               drv.find("\"Garnet,PatStatus\"") != std::string::npos,
               "GarnetDriver publishes Garnet,PatPA6 and Garnet,PatStatus IORegistry properties");
        expect(drv.find("configurePatWcIfRequested();") != std::string::npos,
               "GarnetDriver::start and S3 wake call configurePatWcIfRequested()");
    }

    std::printf("pat_diag_test: %u checks, %u failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
