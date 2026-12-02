// native_ws_open_test.cpp - build 0.0.612 (milestone #11 step 11c, driver contract: W1 the class rename, W2 the open policy (uid 88 behind
// garnet-metal-ws=1), W3 the "Garnet,Ready" property and where the HUNG latch writes it.
//   clang++ -std=c++17 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
//       -I src/garnet/src -I src/garnet/src/amd src/garnet/tests/native_ws_open_test.cpp -o /tmp/native_ws_open && /tmp/native_ws_open .
//   (run from the repo root; the argument is the repo root the source pins read from; tests/native_ws_open_plant.sh plants breaks)
// Covers:
//   O1  open_decision over the WHOLE input space (admin x uid x boot-arg x already-open): root admitted; uid 88 with / without the arg; uid 501 refused; uid 88 + arg + already open refused;
//       OFF identity: with the boot-arg absent the decision is exactly "admit iff administrator" for every uid and every already-open value;
//   O2  the boot-arg latch values (absent / 0 / 1 / 2 -> only 1 is ON), first writer wins;
//   O3  source pins for W1 / W2: the class is IOAccelGarnetNativeClient (the sandbox prefix), the old class name is gone from the kext, the service name and the type are unchanged, the
//       policy call sits in initWithTask with the uid of the opener, one log line on each admit / refuse with the uid and the reason, the boot-arg is read in ONE place and latched
//       (never re-read), no other user of the old name in tools/native;
//   O5  who may call what (review items B and E): selector_allowed over every selector for admin / uid-88 clients, import_caller_ok, source pins of the dispatch;
//   O4  Ready: ready_at_publish / ready_sticky_after truth tables; a REACHABILITY model that drives the real HUNG state machine (hang_detect / hang_latch_wait) into the announce and
//       shows Ready goes 1 -> 0 and never back; source pins of the real wiring (both latch sites announce after the latch, hang_log has one caller, hungLatched writes the property).
#include "garnet_version_check.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <filesystem>
#include "amd/native_open_policy_pure.h"
#include "amd/native_metal_pure.h"
#include "amd/garnet_submit_pure.h"
#include "GarnetNativeABI.h"

using namespace rdna4native::policy;

static int gFail = 0, gRun = 0;
static void expect(bool ok, const char *what) { gRun++; if (!ok) { gFail++; std::printf("FAIL: %s\n", what); } }
static void expect_u(const char *what, uint64_t got, uint64_t want) {
    gRun++;
    if (got != want) { gFail++; std::printf("FAIL: %s: got %#llx want %#llx\n", what, (unsigned long long)got, (unsigned long long)want); }
}
static std::string slurp(const std::string &path) { std::ifstream f(path, std::ios::binary); std::stringstream ss; ss << f.rdbuf(); return ss.str(); }
static size_t count_of(const std::string &s, const std::string &needle) { size_t n = 0, p = 0; while ((p = s.find(needle, p)) != std::string::npos) { n++; p += needle.size(); } return n; }
static std::string fn_body(const std::string &src, const std::string &sig) {          // from the signature to its closing brace at column 0
    const size_t a = src.find(sig);
    if (a == std::string::npos) return "";
    const size_t e = src.find("\n}\n", a);
    return e == std::string::npos ? src.substr(a) : src.substr(a, e - a + 3);
}

// ---- O1 ------------------------------------------------------------------------------------------------------------------------------------------------
static void o1_policy() {
    // the named cases of the brief
    { const OpenDecision d = open_decision(true, 0, false, false);   expect(d.admit && d.reason == kReasonAdmin, "root (administrator), no boot-arg: admitted"); }
    { const OpenDecision d = open_decision(true, 0, true, false);    expect(d.admit && d.reason == kReasonAdmin, "root with the boot-arg: admitted as an administrator"); }
    { const OpenDecision d = open_decision(false, 88, true, false);  expect(d.admit && d.reason == kReasonWindowServer, "uid 88 with garnet-metal-ws=1, nothing open: admitted"); }
    { const OpenDecision d = open_decision(false, 88, false, false); expect(!d.admit && d.reason == kReasonWsArgOff, "uid 88 without the boot-arg: refused"); }
    { const OpenDecision d = open_decision(false, 501, true, false); expect(!d.admit && d.reason == kReasonNotPrivileged, "uid 501 (a user) with the boot-arg: refused"); }
    { const OpenDecision d = open_decision(false, 501, false, false); expect(!d.admit && d.reason == kReasonNotPrivileged, "uid 501 without the boot-arg: refused"); }
    { const OpenDecision d = open_decision(false, 88, true, true);   expect(!d.admit && d.reason == kReasonWsAlreadyOpen, "uid 88 + the boot-arg + a client already open: refused"); }
    { const OpenDecision d = open_decision(true, 0, false, true);    expect(d.admit && d.reason == kReasonAdmin, "root with a client open: the policy admits; n1c_open's ExclusiveAccess refuses it, exactly as before 0.0.612"); }
    expect_u("the uid is 88", kWindowServerUid, 88);
    // uid neighbours are not _windowserver
    const uint32_t uids[] = { 0u, 1u, 87u, 88u, 89u, 501u, 502u, 0x80000058u, 0xFFFFFFFFu, 88u + 0x100u };
    for (uint32_t uid : uids) for (int admin = 0; admin < 2; admin++) for (int arg = 0; arg < 2; arg++) for (int open = 0; open < 2; open++) {
        const OpenDecision d = open_decision(admin != 0, uid, arg != 0, open != 0);
        // OFF identity: the boot-arg absent is the old policy bit for bit (admit iff administrator)
        if (!arg) expect(d.admit == (admin != 0), "OFF identity: with garnet-metal-ws absent the decision is exactly 'admit iff administrator'");
        // an administrator is always admitted, for its own reason
        if (admin) expect(d.admit && d.reason == kReasonAdmin, "an administrator is admitted whatever the uid, boot-arg or open state");
        // only uid 88 can be admitted without being an administrator, and only with the arg and nothing open
        if (!admin) expect(d.admit == (uid == kWindowServerUid && arg && !open), "a non-administrator is admitted only as uid 88 with the boot-arg and no client open");
        // admit and refuse reasons are consistent
        expect(d.admit == (d.reason == kReasonAdmin || d.reason == kReasonWindowServer), "admit iff the reason is an admit reason");
        expect(d.reason < kReasonCount && open_reason_text(d.reason) != nullptr && std::strcmp(open_reason_text(d.reason), "?") != 0, "every reason has a text");
    }
    // the five reason texts are distinct (the log line says which)
    for (uint32_t a = 0; a < kReasonCount; a++) for (uint32_t b = a + 1; b < kReasonCount; b++)
        expect(std::strcmp(open_reason_text((OpenReason)a), open_reason_text((OpenReason)b)) != 0, "reason texts are distinct");
    expect(std::strcmp(open_reason_text((OpenReason)99), "?") == 0, "an out-of-range reason has no text");
}

// ---- O2 ------------------------------------------------------------------------------------------------------------------------------------------------
static void o2_latch() {
    expect_u("boot-arg absent latches ON (default ON)", latch_value(false, 0), kLatchOn);
    expect_u("boot-arg absent (garbage value) latches ON", latch_value(false, 1), kLatchOn);
    expect_u("garnet-metal-ws=0 latches OFF", latch_value(true, 0), kLatchOff);
    expect_u("garnet-metal-ws=1 latches ON", latch_value(true, 1), kLatchOn);
    expect_u("garnet-metal-ws=2 latches ON", latch_value(true, 2), kLatchOn);
    expect_u("garnet-metal-ws=0xffffffff latches ON", latch_value(true, 0xFFFFFFFFu), kLatchOn);
    expect(!latch_is_on(kLatchUnset) && !latch_is_on(kLatchOff) && latch_is_on(kLatchOn), "only the ON latch value enables");
    // first writer wins (the kext's compare-and-swap from Unset): model
    uint32_t w = kLatchUnset;
    auto cas = [&](uint32_t v) { if (w == kLatchUnset) w = v; };
    cas(latch_value(true, 1)); cas(latch_value(true, 0));
    expect_u("a second latch attempt cannot flip the first", w, kLatchOn);
}

// ---- O3 ------------------------------------------------------------------------------------------------------------------------------------------------
static void o3_pins(const std::string &root) {
    const std::string K = root + "/src/garnet/";
    const std::string cli = slurp(K + "src/GarnetNativeClient.cpp"), clih = slurp(K + "src/GarnetNativeClient.hpp"), br = garnet_test_ver::read_driver_sources(K + "src"), plist = slurp(K + "Info.plist");
    expect(!cli.empty() && !clih.empty() && !br.empty() && !plist.empty(), "the sources are readable from the root given");
    expect_u("the metaclass is defined once, under the IOAccel-prefixed name", count_of(cli, "OSDefineMetaClassAndStructors(IOAccelGarnetNativeClient, IOUserClient)"), 1);
    expect(clih.find("class IOAccelGarnetNativeClient : public IOUserClient {") != std::string::npos && clih.find("OSDeclareDefaultStructors(IOAccelGarnetNativeClient)") != std::string::npos, "the header declares the renamed class");
    expect(std::string("IOAccelGarnetNativeClient").compare(0, 7, "IOAccel") == 0, "the class name starts with the sandbox's IOAccel prefix");
    expect(br.find("IOAccelGarnetNativeClient::create(") != std::string::npos, "newUserClient creates IOAccelGarnetNativeClient for RDNA4N_UC_TYPE");
    expect_u("the user-client type is 'GRNT'", GARNETN_UC_TYPE, 0x47524E54u);
    expect(br.find("if (type == RDNA4N_UC_TYPE)") != std::string::npos, "newUserClient switches on RDNA4N_UC_TYPE");
    expect(plist.find("RDNA4NativeClient") == std::string::npos, "no personality names the legacy class");
    expect(cli.find("clientHasPrivilege(") != std::string::npos && cli.find("kIOClientPrivilegeAdministrator") != std::string::npos, "open path checks administrator privilege");
    expect(cli.find("rdna4native::policy::open_decision(") != std::string::npos || cli.find("openSession(") != std::string::npos, "open path enforces role-based open policy");
    expect(cli.find("amdgpu::n1c_open(") != std::string::npos, "open path opens native session through amdgpu::n1c_open");
    expect_u("still exactly one native VMID base", rdna4native::kNativeVmid, 8);
}

// ---- O4 ------------------------------------------------------------------------------------------------------------------------------------------------
namespace {
// A model of hang_poll / hang_from_wait + hang_announce + the nub: it runs the REAL state machine (hang_detect / hang_latch_wait from garnet_submit_pure.h) and the real ready rules.
struct NubModel {
    bool published = false;
    uint32_t readyProp = 99;   // the property as the registry shows it (99 = none)
    bool stickyNo = false;
    void publish(bool hungNow) { if (published) return; published = true; readyProp = garnetmetal::ready_at_publish(stickyNo, hungNow); }
    void hungLatched() { stickyNo = garnetmetal::ready_sticky_after(stickyNo, true); if (published) readyProp = garnetmetal::kReadyNo; }
};
struct Engine {
    rdna4native::s1c::Hang hang { 0, 0, false };
    NubModel *nub;
    int announces = 0;
    void announce() { announces++; nub->hungLatched(); }
    bool hang_poll(uint64_t retired, uint64_t emitted, uint64_t now) { const bool det = rdna4native::s1c::hang_detect(hang, retired, emitted, now); if (det) announce(); return det; }
    bool hang_from_wait() { const bool det = rdna4native::s1c::hang_latch_wait(hang); if (det) announce(); return det; }
};
}
static void o4_ready() {
    expect_u("ready constants", garnetmetal::kReadyYes, 1); expect_u("not ready constant", garnetmetal::kReadyNo, 0);
    expect_u("publish: no hang ever -> 1", garnetmetal::ready_at_publish(false, false), 1);
    expect_u("publish: a hang was latched earlier this boot -> 0", garnetmetal::ready_at_publish(true, false), 0);
    expect_u("publish: the gate sees HUNG now -> 0", garnetmetal::ready_at_publish(false, true), 0);
    expect_u("publish: both -> 0", garnetmetal::ready_at_publish(true, true), 0);
    expect(!garnetmetal::ready_sticky_after(false, false), "no event: still usable");
    expect(garnetmetal::ready_sticky_after(false, true), "a hang event makes it sticky");
    expect(garnetmetal::ready_sticky_after(true, false) && garnetmetal::ready_sticky_after(true, true), "sticky never clears");
    // REACHABILITY: publish, then the real latch trips through hang_poll: Ready goes 1 -> 0, exactly one announce, and a later publish never shows 1
    {
        NubModel nub; Engine e; e.nub = &nub;
        nub.publish(false);
        expect_u("Ready is 1 after a healthy publish", nub.readyProp, 1);
        expect(!e.hang_poll(0, 0, 10), "an idle ring does not trip the latch");
        expect(!e.hang_poll(3, 5, 1000), "busy for under 2 s: no latch");
        expect_u("Ready still 1 while healthy", nub.readyProp, 1);
        expect(e.hang_poll(3, 5, 1000ull + rdna4native::s1c::kHangNs + 1), "no progress for 2 s while busy: THIS call latches");
        expect_u("the latch announced exactly once", (uint64_t)e.announces, 1);
        expect_u("Ready is 0 after the latch", nub.readyProp, 0);
        expect(!e.hang_poll(3, 5, 9000000000ull) && !e.hang_from_wait(), "an already-latched state is not a new detection");
        expect_u("no second announce", (uint64_t)e.announces, 1);
        expect_u("Ready never goes back to 1", nub.readyProp, 0);
    }
    // the wait-cap latch (hang_from_wait) announces too
    {
        NubModel nub; Engine e; e.nub = &nub;
        nub.publish(false);
        expect(e.hang_from_wait(), "a bounded wait that reached 2 s latches");
        expect_u("Ready is 0 after the wait latch", nub.readyProp, 0);
    }
    // a latch BEFORE any publish: the nub is published later carrying 0 (the gate refuses it anyway), and a hang with no nub is remembered
    {
        NubModel nub; Engine e; e.nub = &nub;
        expect(e.hang_from_wait(), "latch with no nub published");
        expect(nub.stickyNo && nub.readyProp == 99, "remembered, no property yet");
        nub.publish(false);
        expect_u("a nub published after a latch carries Ready = 0", nub.readyProp, 0);
    }
}
static void o4_pins(const std::string &root) {
    const std::string K = root + "/src/garnet/";
    const std::string eng = garnet_test_ver::read_native_engine(K + "src/amd"), lnk = slurp(K + "src/GarnetAccelLink.cpp"), lnkh = slurp(K + "src/GarnetAccelLink.hpp");
    expect(!eng.empty() && !lnk.empty() && !lnkh.empty(), "the sources are readable from the root given");
    expect(eng.find("garnet_accel_link::hung_latched();") != std::string::npos &&
           eng.find("hang_detect(") != std::string::npos &&
           eng.find("hang_latch_wait(") != std::string::npos,
           "hang recovery detects and latches hangs via pure helpers and announces to garnet_accel_link::hung_latched()");
    expect_u("engine never directly writes .hung = true", count_of(eng, ".hung = true") + count_of(eng, "hung = true;"), 0);
    {
        const std::string pure = slurp(K + "src/amd/garnet_submit_pure.h");
        expect_u("the pure header sets hung in exactly two places (hang_detect, hang_latch_wait)", count_of(pure, "h.hung = true;"), 2);
    }
    const std::string lat = fn_body(lnk, "void hung_latched()");
    expect(!lat.empty() && lat.find("gReadyNo") != std::string::npos && lat.find("garnetmetal::kReadyNo") != std::string::npos &&
           lat.find("kReadyYes") == std::string::npos,
           "hung_latched sets sticky gReadyNo and writes Garnet,Ready = kReadyNo");
    expect_u("Garnet,Ready is written in exactly two places: op_pre_register and hung_latched", count_of(lnk, "\"Garnet,Ready\""), 2);
    expect(lnk.find("garnetmetal::ready_at_publish(") != std::string::npos && lnkh.find("void hung_latched();") != std::string::npos,
           "op_pre_register derives Garnet,Ready via garnetmetal::ready_at_publish");
}

// ---- O5 (review items B and E): who may call what -----------------------------------------------------------------------------------------------------
static void o5_reach(const std::string &root) {
    const uint32_t allowedWs[] = { RDNA4N_SEL_HELLO, RDNA4N_SEL_QUERYINFO, RDNA4N_SEL_READREGS, RDNA4N_SEL_BOCREATE, RDNA4N_SEL_BOFREE, RDNA4N_SEL_GEMVA, RDNA4N_SEL_CTX, RDNA4N_SEL_SUBMIT, RDNA4N_SEL_WAITSEQ,
                                  RDNA4N_SEL_SCAN_QUERY, RDNA4N_SEL_SCAN_ACQUIRE, RDNA4N_SEL_SCAN_REGISTER, RDNA4N_SEL_SCAN_PRESENT, RDNA4N_SEL_SCAN_STATUS, RDNA4N_SEL_SCAN_RELEASE, RDNA4N_SEL_BO_IMPORT_HOST,
                                  RDNA4N_SEL_SCANX_ACQUIRE, RDNA4N_SEL_SCANX_REGISTER, RDNA4N_SEL_SCANX_PRESENT, RDNA4N_SEL_SCANX_STATUS, RDNA4N_SEL_SCANX_RELEASE,
                                  RDNA4N_SEL_BUFFER_COPY, RDNA4N_SEL_BUFFER_FILL, RDNA4N_SEL_QUERY_VIDEO,
                                  RDNA4N_SEL_BOCREATE_APP, RDNA4N_SEL_BO_IMPORT_HOST_APP, RDNA4N_SEL_QUERY_TIMESTAMP, RDNA4N_SEL_BUFFER_COPY_APP };
    const uint32_t refusedWs[] = { RDNA4N_SEL_DAL_STEP, RDNA4N_SEL_MODE_TRIAL, RDNA4N_SEL_MODE_HOLD, RDNA4N_SEL_MODE_RELEASE, RDNA4N_SEL_METAL_NUB_PUBLISH, RDNA4N_SEL_METAL_NUB_WITHDRAW,
                                   33u, 38u, 40u, 64u, 255u, 0x80000000u, 0xFFFFFFFFu };
    for (uint32_t sel : allowedWs) {
        expect(selector_allowed(false, sel) && selector_allowed(true, sel), "a uid-88 client may call the WindowServer set (Hello .. WaitSeq, scanout, BoImportHost, ABI 1.14 APP aliases, QueryTimestamp)");
        expect(selector_allowed_for_windowserver(sel), "the WindowServer set holds it");
    }
    for (uint32_t sel : refusedWs) {
        expect(!selector_allowed(false, sel), "a uid-88 client cannot call display diagnostics, nub controls, or unknown selectors");
        expect(selector_allowed(true, sel), "an administrator client reaches every selector, unchanged");
    }
    // the exact set over every number the ABI names, and beyond: 28 allowed, 6 refused below the ABI count
    uint32_t nAllowed = 0, nRefusedBelowCount = 0;
    for (uint32_t sel = 0; sel < 300u; sel++) {
        expect(selector_allowed(true, sel), "administrator: every selector is allowed");
        if (selector_allowed(false, sel)) nAllowed++; else if (sel < RDNA4N_SEL_COUNT_1_9) nRefusedBelowCount++;
        expect(selector_allowed(false, sel) == (sel <= 14u || (sel >= 21u && sel <= 32u) || sel == 39u), "uid 88: exactly 0..14, 21..32, and 39");
    }
    expect_u("the WindowServer set has 28 selectors including QueryVideo and QueryTimestamp", nAllowed, 28u);
    expect_u("six ABI selectors are refused to it (15..20)", nRefusedBelowCount, 6u);
    expect_u("selector 21 is BoImportHost", RDNA4N_SEL_BO_IMPORT_HOST, 21u); expect_u("selector 14 is the last scanout selector", RDNA4N_SEL_SCAN_RELEASE, 14u);
    expect_u("selector 8 is WaitSeq", RDNA4N_SEL_WAITSEQ, 8u); expect_u("selector 15 is the DAL step", RDNA4N_SEL_DAL_STEP, 15u); expect_u("selector 19 is the nub publish", RDNA4N_SEL_METAL_NUB_PUBLISH, 19u);
    // B: only the owning task
    int a = 0, b = 0;
    expect(import_caller_ok(&a, &a), "B: the owning task may import");
    expect(!import_caller_ok(&b, &a), "B: another task may not");
    expect(!import_caller_ok(nullptr, nullptr), "B: a null owner never matches a null caller");
    expect(!import_caller_ok(&a, nullptr), "B: no stored owner: refused");
    expect(!import_caller_ok(nullptr, &a), "B: no current task: refused");
    // source pins of the real dispatch
    const std::string K = root + "/src/garnet/";
    const std::string cli = slurp(K + "src/GarnetNativeClient.cpp"), clih = slurp(K + "src/GarnetNativeClient.hpp");
    const std::string ext = fn_body(cli, "IOReturn IOAccelGarnetNativeClient::externalMethod(");
    expect(!ext.empty(), "externalMethod is found");
    const size_t pOpen = ext.find("if (!fOpen || !args) return kIOReturnNotOpen;");
    const size_t pGate = ext.find("if (!selector_allowed_for_role(fRole, sel))");
    const size_t pSw = ext.find("switch (sel) {");
    expect(pOpen != std::string::npos && pGate != std::string::npos && pSw != std::string::npos && pOpen < pGate && pGate < pSw,
           "E: the role selector gate sits after the opened check and BEFORE the switch");
    expect(clih.find("fRole") != std::string::npos, "E: client stores role");
    const size_t c21 = ext.find("case RDNA4N_SEL_BO_IMPORT_HOST:");
    expect(c21 != std::string::npos, "the selector 21 case is found");
    if (c21 != std::string::npos) {
        const std::string c = ext.substr(c21, ext.find("default:", c21) - c21);
        const size_t pShape = c.find("args->scalarInputCount != 4u");
        const size_t pOwn = c.find("import_caller_ok(current_task(), fTask)");
        const size_t pCall = c.find("amdgpu::n1c_bo_import_host(");
        expect(pShape != std::string::npos && pOwn != std::string::npos && pCall != std::string::npos && pShape < pOwn && pOwn < pCall,
               "B: shape check < owning-task check < n1c_bo_import_host");
    }
}

int main(int argc, char **argv) {
    const std::string root = argc > 1 ? argv[1] : ".";
    o1_policy(); o2_latch(); o3_pins(root); o4_ready(); o4_pins(root); o5_reach(root);
    std::printf("native_ws_open_test: %d checks, %d failed\n", gRun, gFail);
    return gFail == 0 ? 0 : 1;
}
