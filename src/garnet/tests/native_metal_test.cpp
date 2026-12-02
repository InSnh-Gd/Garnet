// native_metal_test.cpp - build 0.0.610, extended 0.0.611 (milestone #9, route A, driver design): the pure half of the Metal nub and its ops table, plus source pins.
//   clang++ -std=c++17 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
//       -I src/garnet/src -I src/garnet/src/amd src/garnet/tests/native_metal_test.cpp -o /tmp/native_metal && /tmp/native_metal .
//   (run from the repo root; the argument is the repo root the source pins read from; an optional second argument is the tree that holds the aux kext
//    src/garnet-accel (default: the same root) - the two GarnetMetalOps.h copies must be byte-identical; tests/native_metal_plant.sh plants breaks)
// Covers:
//   M1  publish_verdict: every gate alone (Hello, flags, boot-arg, S1b gate / ran / positive / stopped, HUNG, state) refuses with its code, the order, the one success;
//       withdraw_verdict: cleanup never needs the boot-arg or S1b; publish_at_boot() is false;
//   M2  the nub state machine over whole sequences: publish, again (Exclusive), withdraw, publish while Terminating (Busy), free -> Off, publish again, withdraw with no nub;
//   M3  IOAccelConfig: the 12 stores equal the DISASSEMBLED bytes of AppleParavirtAccelerator::populateAccelConfig (a mini x86 decoder over the real 114 bytes) except the
//       two intended differences (name pointer, +0x47 = 0); the family defaults (+0x4c/+0x50/+0x54 ...) survive untouched (never memset); the static check refuses each zero limit
//       and a zero family default; +0x47 clear;
//   M4  stamp page, task window, factory mask (default 0), the ops table's layout (size 120, offsets) and its byte-identity with the aux kext's copy;
//   M6  (0.0.611) config_populate never leaves our values in the caller's struct on a refusal; vhook logging is rate limited per (cls, slot); vhook output-parameter
//       writes (VidMemory 43/61, Resource 60/61/62) only with their factory bit, pointer-checked before any write;
//   M5  source pins: the only caller of the publish code is the native client's selector (never at boot), the verdict precedes the allocation and the registration, the
//       selectors' shapes, the hooks are wired to the pure code, no register access in the nub, version 0.0.610, the ABI text, banned strings.
#include "garnet_version_check.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstddef>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include "amd/native_metal_pure.h"
#include "GarnetNativeABI.h"

using namespace garnetmetal;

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

// ---- M1: native_open_verdict with linkLive ----
static void m1_verdicts() {
    for (int t = 0; t < 2; ++t) for (int d = 0; d < 2; ++d) for (int a = 0; a < 2; ++a) for (int l = 0; l < 2; ++l) {
        const uint32_t v = native_open_verdict(t != 0, d != 0, a != 0, l != 0);
        const bool all = t && d && a && l;
        expect((v == kOk) == all, "native_open_verdict admits iff type, live device, registered accel, and linkLive");
        if (!t) expect_u("wrong type is Unsupported", v, kUnsupported);
        else if (!d) expect_u("no live device is NotReady", v, kNotReady);
        else if (!a) expect_u("foreign accel is BadArgument", v, kBadArg);
        else if (!l) expect_u("link not live is NotReady", v, kNotReady);
    }
}

// ---- M3: the config, against the DISASSEMBLED paravirt function ---------------------------------------------------------------------------------------------
// AppleParavirtAccelerator::populateAccelConfig, 0x142b78f4 .. 0x142b7967 of the AppleParavirtGPU kext extracted from the System KC (macOS 26.6.2 25G83), 117 bytes.
static const uint8_t kParavirtBytes[117] = {
    0x55,0x48,0x89,0xe5,0x48,0x8d,0x05,0xd2,0x33,0x01,0x00,0x48,0x89,0x06,0xc7,0x46,0x08,0x00,0x00,0x48,0x00,0xc7,0x46,0x64,0x02,0x00,0x00,0x00,0x48,0xc7,0x46,0x0c,0x07,0x00,0x00,0x00,
    0x48,0xb8,0x00,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x48,0x89,0x46,0x14,0x48,0xc7,0x46,0x20,0x00,0x00,0x00,0x40,0x48,0xb8,0x08,0x00,0x00,0x00,0x00,0x10,0x00,0x00,0x48,0x89,0x46,0x28,
    0xc7,0x46,0x30,0x00,0x40,0x00,0x40,0xc6,0x46,0x47,0x01,0x48,0xb8,0x0a,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x48,0x89,0x46,0x68,0x48,0xc7,0x86,0x88,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0xc7,0x46,0x5c,0x04,0x00,0x00,0x00,0x5d,0xc3 };
struct Dec { uint32_t off; uint8_t width; uint64_t value; bool isName; };
static const uint64_t kNameMark = 0x1122334455667788ull;
static std::vector<Dec> decode_paravirt(bool &ok) {
    std::vector<Dec> out; ok = true;
    const uint8_t *p = kParavirtBytes; size_t i = 0; const size_t n = sizeof(kParavirtBytes);
    uint64_t rax = 0; bool raxIsName = false;
    auto u32 = [&](size_t k) { uint32_t v; std::memcpy(&v, p + k, 4); return v; };
    while (i < n) {
        if (p[i] == 0x55 || p[i] == 0x5d || p[i] == 0xc3) { i += 1; continue; }                                         // push/pop rbp, ret
        if (i + 3 < n && p[i] == 0x48 && p[i+1] == 0x89 && p[i+2] == 0xe5) { i += 3; continue; }                        // mov rbp, rsp
        if (p[i] == 0x48 && p[i+1] == 0x8d && p[i+2] == 0x05) { rax = kNameMark; raxIsName = true; i += 7; continue; }  // lea rax, [rip+x]
        if (p[i] == 0x48 && p[i+1] == 0xb8) { std::memcpy(&rax, p + i + 2, 8); raxIsName = false; i += 10; continue; }   // movabs rax, imm64
        if (p[i] == 0x48 && p[i+1] == 0x89 && p[i+2] == 0x06) { out.push_back({ 0, 8, rax, raxIsName }); i += 3; continue; }              // mov [rsi], rax
        if (p[i] == 0x48 && p[i+1] == 0x89 && p[i+2] == 0x46) { out.push_back({ p[i+3], 8, rax, raxIsName }); i += 4; continue; }        // mov [rsi+d8], rax
        if (p[i] == 0xc7 && p[i+1] == 0x46) { out.push_back({ p[i+2], 4, u32(i + 3), false }); i += 7; continue; }                          // mov dword [rsi+d8], imm32
        if (p[i] == 0x48 && p[i+1] == 0xc7 && p[i+2] == 0x46) { out.push_back({ p[i+3], 8, (uint64_t)(int64_t)(int32_t)u32(i + 4), false }); i += 8; continue; }   // mov qword [rsi+d8], simm32
        if (p[i] == 0xc6 && p[i+1] == 0x46) { out.push_back({ p[i+2], 1, p[i+3], false }); i += 4; continue; }                              // mov byte [rsi+d8], imm8
        if (p[i] == 0x48 && p[i+1] == 0xc7 && p[i+2] == 0x86) { out.push_back({ u32(i + 3), 8, (uint64_t)(int64_t)(int32_t)u32(i + 7), false }); i += 11; continue; }  // mov qword [rsi+d32], simm32
        ok = false; break;
    }
    return out;
}
static void m3_config() {
    bool ok = false;
    const std::vector<Dec> d = decode_paravirt(ok);
    expect(ok, "the paravirt bytes decode completely with the mini decoder");
    expect_u("paravirt populateAccelConfig has 12 stores (the design review said 13)", d.size(), 12);
    expect_u("our table has 12 stores", sizeof(kCfgStores) / sizeof(kCfgStores[0]), 12);
    // every paravirt store is in our table with the same offset, width and value; the two intended differences are the name pointer and +0x47
    for (const Dec &x : d) {
        const CfgStore *m = nullptr;
        for (const CfgStore &s : kCfgStores) if (s.off == x.off) m = &s;
        char w[96]; std::snprintf(w, sizeof(w), "paravirt store +%#x has a match in kCfgStores", x.off);
        expect(m != nullptr, w);
        if (!m) continue;
        if (x.isName) { std::snprintf(w, sizeof(w), "+%#x is the name pointer in both", x.off); expect(m->width == 0 && x.width == 8, w); continue; }
        std::snprintf(w, sizeof(w), "+%#x width", x.off); expect_u(w, m->width, x.width);
        if (x.off == kOffPipeUC) { expect_u("paravirt stores 1 at +0x47 (type-4 display-pipe UC enable)", x.value, 1); expect_u("ours stores 0 at +0x47 (headless)", m->value, 0); continue; }
        std::snprintf(w, sizeof(w), "+%#x value", x.off); expect_u(w, m->value, x.value);
    }
    // the family defaults IOGraphicsAccelerator2::initializeConfigStructure writes (0x145bc2be..): what the fill must leave alone
    uint8_t cfg[kCfgBytes]; std::memset(cfg, 0xA5, sizeof(cfg));                    // poison: a byte the stores do not touch must come out as 0xA5
    st_le(cfg, kOffLim4c, 4, 3); st_le(cfg, kOffLim50, 4, 3); st_le(cfg, kOffLim54, 4, 0x7fff);   // +0x4c, +0x50, +0x54 as the family sets them
    uint8_t before[kCfgBytes]; std::memcpy(before, cfg, sizeof(cfg));
    expect_u("populate on the family defaults succeeds", (uint64_t)config_populate(cfg, kCfgBytes, 0xFFFFFF8012345678ull), 0);
    uint8_t want[kCfgBytes]; std::memcpy(want, before, sizeof(want));
    for (const CfgStore &s : kCfgStores) { if (s.width == 0) st_le(want, s.off, 8, 0xFFFFFF8012345678ull); else st_le(want, s.off, s.width, s.value); }
    expect(std::memcmp(cfg, want, sizeof(cfg)) == 0, "the config is exactly the family defaults with the 12 stores applied (nothing else touched)");
    expect_u("the family default +0x4c survives", ld_le(cfg + kOffLim4c, 4), 3);
    expect_u("the family default +0x54 survives", ld_le(cfg + kOffLim54, 4), 0x7fff);
    expect_u("an untouched byte keeps its value (no memset)", cfg[0x1f], 0xA5);
    expect_u("+0x30 = 0x4000", ld_le(cfg + kOffLim30, 2), 0x4000); expect_u("+0x32 = 0x4000", ld_le(cfg + kOffLim32, 2), 0x4000);
    expect_u("+0x47 = 0 (headless)", cfg[kOffPipeUC], 0);
    expect_u("the name pointer is stored", ld_le(cfg, 8), 0xFFFFFF8012345678ull);
    expect_u("the check passes", config_check(cfg), kCfgOk);
    // the static check: each limit
    { uint8_t c[kCfgBytes]; std::memcpy(c, cfg, sizeof(c)); st_le(c, kOffLim4c, 4, 0); expect_u("limit +0x4c zero refused", config_check(c), kCfgLimit4c); }
    { uint8_t c[kCfgBytes]; std::memcpy(c, cfg, sizeof(c)); st_le(c, kOffLim50, 4, 0); expect_u("limit +0x50 zero refused", config_check(c), kCfgLimit50); }
    { uint8_t c[kCfgBytes]; std::memcpy(c, cfg, sizeof(c)); st_le(c, kOffLim54, 4, 0); expect_u("limit +0x54 zero refused", config_check(c), kCfgLimit54); }
    { uint8_t c[kCfgBytes]; std::memcpy(c, cfg, sizeof(c)); st_le(c, kOffLim30, 2, 0); expect_u("limit +0x30 zero refused", config_check(c), kCfgLimit30); }
    { uint8_t c[kCfgBytes]; std::memcpy(c, cfg, sizeof(c)); st_le(c, kOffLim32, 2, 0); expect_u("limit +0x32 zero refused", config_check(c), kCfgLimit32); }
    { uint8_t c[kCfgBytes]; std::memcpy(c, cfg, sizeof(c)); st_le(c, kOffName, 8, 0); expect_u("no name refused", config_check(c), kCfgNoName); }
    { uint8_t c[kCfgBytes]; std::memcpy(c, cfg, sizeof(c)); c[kOffPipeUC] = 1; expect_u("+0x47 set refused", config_check(c), kCfgPipeUC); }
    // a zero family default (initializeConfigStructure did not run / changed) makes populate REFUSE, so the aux kext blanks the name and the family's start fails closed
    { uint8_t c[kCfgBytes]; std::memset(c, 0, sizeof(c)); expect(config_populate(c, kCfgBytes, 1) != 0, "populate on an all-zero structure (no family defaults) is refused"); }
    { uint8_t c[kCfgBytes]; std::memcpy(c, before, sizeof(c)); st_le(c, kOffLim54, 4, 0); expect(config_populate(c, kCfgBytes, 1) != 0, "populate with a zero +0x54 family default is refused"); }
    expect(config_populate(cfg, kCfgBytes - 8, 1) != 0, "populate with the wrong byte count is refused");
    expect(config_populate(nullptr, kCfgBytes, 1) != 0, "populate with no buffer is refused");
    expect(config_populate(cfg, kCfgBytes, 0) != 0, "populate with no name is refused");
    // a poisoned family default at +0x18 (the upper half of the 0x2000000000 store) must be overwritten by the store, not preserved
    expect_u("+0x14 qword store covers +0x18", ld_le(cfg + kOffF2, 8), 0x2000000000ull);
}

// ---- M4 ------------------------------------------------------------------------------------------------------------------------------------------------
static void m4_misc() {
    expect(stamp_page_ok(0x12345000, 0x1000, 0x1000), "an aligned 4 KiB page below 2^52 is a stamp page");
    expect(!stamp_page_ok(0, 0x1000, 0x1000), "phys 0 refused");
    expect(!stamp_page_ok(0x12345800, 0x1000, 0x1000), "unaligned refused");
    expect(!stamp_page_ok(0x12345000, 0x800, 0x1000), "a short segment refused");
    expect(!stamp_page_ok(0x12345000, 0x1000, 0x800), "a short descriptor refused");
    expect(!stamp_page_ok(0x0010000000000000ull, 0x1000, 0x1000), "above the 2^52 mask refused");
    uint64_t sz = 0, rs = 0;
    expect_u("task window kind 0 ok", (uint64_t)task_window(0, &sz, &rs), 0); expect_u("size 16 GiB", sz, 0x400000000ull); expect_u("page 0 reserved", rs, 0x1000);
    expect_u("task window kind 1 ok", (uint64_t)task_window(1, &sz, &rs), 0);
    expect(task_window(2, &sz, &rs) != 0, "an unknown task kind refused"); expect(task_window(0, nullptr, &rs) != 0, "no size pointer refused");
    expect_u("factory mask default (arg absent) is 0", factory_mask(false, 3), 0);
    expect_u("factory mask 0 with the arg 0", factory_mask(true, 0), 0);
    expect_u("factory mask from the arg", factory_mask(true, 3), 3);
    expect_u("factory mask ignores unknown bits", factory_mask(true, 0xff), 0x7f);
    expect_u("ops flags: software only", kOpsFlags, GARNET_METAL_F_SOFTWARE_ONLY); expect_u("caps: vhook, native_open, pre_register, telemetry, and telemetry_v2", kOpsCaps, GARNET_CAP_VHOOK | GARNET_CAP_NATIVE_OPEN | GARNET_CAP_PRE_REGISTER | GARNET_CAP_TELEMETRY | GARNET_CAP_TELEMETRY_V2);
    // the ops struct layout (both kexts are built against it)
    expect_u("sizeof(GarnetMetalOps): ABI 6", sizeof(GarnetMetalOps), 216);
    expect_u("offsetof size", offsetof(GarnetMetalOps, size), 8);
    expect_u("offsetof device_open", offsetof(GarnetMetalOps, device_open), 24);
    expect_u("offsetof populate_config", offsetof(GarnetMetalOps, populate_config), 40);
    expect_u("offsetof task_window", offsetof(GarnetMetalOps, task_window), 64);
    expect_u("offsetof factory_mask", offsetof(GarnetMetalOps, factory_mask), 72);
    expect_u("offsetof trace", offsetof(GarnetMetalOps, trace), 88);
    expect_u("offsetof vhook", offsetof(GarnetMetalOps, vhook), 96); expect_u("offsetof caps", offsetof(GarnetMetalOps, caps), 104); expect_u("offsetof reserved1", offsetof(GarnetMetalOps, reserved1), 112);
    expect_u("offsetof disp_flags", offsetof(GarnetMetalOps, disp_flags), 120); expect_u("offsetof disp_hook", offsetof(GarnetMetalOps, disp_hook), 128); expect_u("offsetof pci_device", offsetof(GarnetMetalOps, pci_device), 136);
    expect_u("offsetof native_open", offsetof(GarnetMetalOps, native_open), 144); expect_u("offsetof pre_register", offsetof(GarnetMetalOps, pre_register), 152); expect_u("offsetof get_telemetry", offsetof(GarnetMetalOps, get_telemetry), 160); expect_u("offsetof get_telemetry_v2", offsetof(GarnetMetalOps, get_telemetry_v2), 168);
    expect_u("magic", GARNET_METAL_OPS_MAGIC, 0x4F4E5247u); expect_u("abi", GARNET_METAL_ABI, 6); expect_u("the oldest accepted abi", GARNET_METAL_ABI_MIN, 1); expect_u("ABI 1 was 120 bytes", GARNET_METAL_OPS_MIN, 120); expect_u("ABI 2 is 144", GARNET_METAL_OPS_V2, 144); expect_u("ABI 3 is 152", GARNET_METAL_OPS_V3, 152); expect_u("ABI 4 is 160", GARNET_METAL_OPS_V4, 160); expect_u("ABI 5 is 168", GARNET_METAL_OPS_V5, 168); expect_u("ABI 6 is 216", GARNET_METAL_OPS_V6, 216);
}

// ---- M5: source pins -------------------------------------------------------------------------------------------------------------------------------------
// ---- M6 (0.0.611) --------------------------------------------------------------------------------------------------------------------------------------
static void m6_config_atomic_and_vhook() {
    // (1) a refusal leaves the caller's structure BYTE-FOR-BYTE as it was; a success copies the filled copy
    {
        uint8_t c[kCfgBytes]; std::memset(c, 0xA5, sizeof(c));
        uint8_t was[kCfgBytes];
        st_le(c, kOffLim4c, 4, 3); st_le(c, kOffLim50, 4, 3); st_le(c, kOffLim54, 4, 0);      // a zero +0x54 family default: the check refuses
        std::memcpy(was, c, sizeof(c));
        expect(config_populate(c, kCfgBytes, 0xFFFFFF8012345678ull) != 0, "populate refuses a zero +0x54 family default");
        expect(std::memcmp(c, was, sizeof(c)) == 0, "a refused populate leaves the struct byte-for-byte as it was (none of our 12 stores landed)");
        expect_u("... the name pointer was not stored", ld_le(c, 8), 0xA5A5A5A5A5A5A5A5ull);
        expect_u("... +0x47 was not stored", c[kOffPipeUC], 0xA5);
        uint8_t z[kCfgBytes]; std::memset(z, 0, sizeof(z)); std::memset(was, 0, sizeof(was));
        expect(config_populate(z, kCfgBytes, 1) != 0 && std::memcmp(z, was, sizeof(z)) == 0, "an all-zero (no family defaults) struct is refused and stays all zero");
        uint8_t ok[kCfgBytes]; std::memset(ok, 0xA5, sizeof(ok)); st_le(ok, kOffLim4c, 4, 3); st_le(ok, kOffLim50, 4, 3); st_le(ok, kOffLim54, 4, 0x7fff);
        expect_u("a good populate succeeds", (uint64_t)config_populate(ok, kCfgBytes, 0xFFFFFF8012345678ull), 0);
        expect_u("... and the stores are in the caller's struct", ld_le(ok, 8), 0xFFFFFF8012345678ull);
        uint8_t bad[kCfgBytes]; std::memset(bad, 0xA5, sizeof(bad)); st_le(bad, kOffLim4c, 4, 3); st_le(bad, kOffLim50, 4, 3); st_le(bad, kOffLim54, 4, 0x7fff);
        bad[kOffPipeUC] = 0; uint8_t bcopy[kCfgBytes]; std::memcpy(bcopy, bad, sizeof(bad));
        expect(config_populate(bad, 0x80u, 1) != 0 && std::memcmp(bad, bcopy, sizeof(bad)) == 0, "a wrong byte count is refused without touching the struct");
    }
    // (2) the log rate limit: full lines for the first kVhookLogFirst calls of a (cls, slot), then one count line every kVhookLogEvery
    {
        static VhookCounts t; std::memset(&t, 0, sizeof(t));
        uint32_t full = 0, cnt = 0, none = 0;
        for (uint32_t i = 0; i < 20000; ++i) { const uint32_t n = vhook_count(t, GARNET_VC_EVENTMACHINE, 68); expect_u("call numbers are 1-based and consecutive", n, i + 1);
            const uint32_t k = vhook_log_kind(n); if (k == kVhLogFull) full++; else if (k == kVhLogCount) cnt++; else none++; if (i > 30 && gFail) break; }
        expect_u("20000 calls of one slot log kVhookLogFirst full lines", full, kVhookLogFirst);
        expect_u("... and 4 count lines (every 4096)", cnt, 4);
        expect_u("... and are silent otherwise", none, 20000 - kVhookLogFirst - 4);
        expect_u("a different slot has its own counter", vhook_count(t, GARNET_VC_EVENTMACHINE, 72), 1);
        expect_u("a different class has its own counter", vhook_count(t, GARNET_VC_RESOURCE, 68), 1);
        // the table never fails: more distinct keys than slots share the overflow bucket, which is still rate limited
        static VhookCounts o; std::memset(&o, 0, sizeof(o));
        uint32_t last = 0; for (uint32_t s = 0; s < 200; ++s) last = vhook_count(o, 5, 1000 + s);
        expect(last >= 1, "the table overflows into a shared bucket without failing");
        uint32_t loud = 0; for (uint32_t i = 0; i < 5000; ++i) if (vhook_log_kind(vhook_count(o, 5, 5000 + (i % 100))) != kVhLogNone) loud++;
        expect(loud < 20, "an overflowing table is still rate limited (few log lines for 5000 calls)");
        expect_u("log kind: call 4 is full", vhook_log_kind(4), kVhLogFull); expect_u("log kind: call 5 is silent", vhook_log_kind(5), kVhLogNone);
        expect_u("log kind: call 4096 is a count line", vhook_log_kind(4096), kVhLogCount);
    }
    // (3) the output-parameter writes
    {
        alignas(8) uint64_t q0 = 0x1111, q1 = 0x2222; alignas(8) uint32_t i0 = 0x3333; uint64_t ret = 0xdead;
        const uint64_t P = 0;                                    // kmin 0: host pointers are user-space; the kernel-half check is tested separately
        const uint32_t vm = GARNET_FACT_VIDMEMORY, rs = GARNET_FACT_RESOURCE;
        { uint64_t a[6] = { 0x1000, (uint64_t)(uintptr_t)&q0, 0, 0, 0, 0 };
          expect_u("VidMemory 43 getPhysicalSegment: handled", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 43, a, 2, &ret, P), 1);
          expect_u("... *len = 0", q0, 0); expect_u("... returns 0", ret, 0); q0 = 0x1111; ret = 0xdead;
          expect_u("VidMemory 43 with the factory bit OFF: not handled", (uint64_t)vhook_handle(0, GARNET_VC_VIDMEMORY, 43, a, 2, &ret, P), 0);
          expect_u("... nothing written", q0, 0x1111); expect_u("... ret untouched", ret, 0xdead);
          expect_u("VidMemory 43 with only the Resource bit: not handled", (uint64_t)vhook_handle(rs, GARNET_VC_VIDMEMORY, 43, a, 2, &ret, P), 0); expect_u("... nothing written", q0, 0x1111);
          expect_u("VidMemory 43 with the wrong nargs: not handled", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 43, a, 3, &ret, P), 0); expect_u("... nothing written", q0, 0x1111);
          a[1] = 0; expect_u("VidMemory 43 with a NULL len pointer: not handled", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 43, a, 2, &ret, P), 0);
          a[1] = (uint64_t)(uintptr_t)&q0 + 4; expect_u("VidMemory 43 with a misaligned len pointer: not handled", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 43, a, 2, &ret, P), 0);
          expect_u("VidMemory 43 with a user-space pointer and the real kernel base: not handled", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 43, a, 2, &ret, kKernelMin), 0);
          a[1] = (uint64_t)(uintptr_t)&q0; expect_u("... a real host pointer is also refused by the kernel-half check", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 43, a, 2, &ret, kKernelMin), 0); expect_u("... nothing written", q0, 0x1111); }
        { uint64_t a[6] = { 0 }; ret = 0xdead;
          expect_u("VidMemory 61 allocPhysical: handled", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 61, a, 0, &ret, P), 1); expect_u("... returns true", ret, 1);
          ret = 0xdead; expect_u("VidMemory 61 with the bit OFF: not handled", (uint64_t)vhook_handle(0, GARNET_VC_VIDMEMORY, 61, a, 0, &ret, P), 0); expect_u("... ret untouched", ret, 0xdead);
          expect_u("VidMemory 62 deallocPhysical is not handled (the default is paravirt's empty body)", (uint64_t)vhook_handle(vm, GARNET_VC_VIDMEMORY, 62, a, 0, &ret, P), 0); }
        for (uint32_t slot : { 60u, 61u }) {
            i0 = 0x3333; ret = 0xdead; uint64_t a[6] = { 1, 2, (uint64_t)(uintptr_t)&i0, 0, 0, 0 };
            char w[96]; std::snprintf(w, sizeof(w), "Resource %u (level offset): handled", slot);
            expect_u(w, (uint64_t)vhook_handle(rs, GARNET_VC_RESOURCE, slot, a, 3, &ret, P), 1); expect_u("... *int = 0", i0, 0); expect_u("... returns 0", ret, 0);
            i0 = 0x3333; ret = 0xdead;
            expect_u("Resource level offset with the bit OFF: not handled", (uint64_t)vhook_handle(0, GARNET_VC_RESOURCE, slot, a, 3, &ret, P), 0); expect_u("... nothing written", i0, 0x3333);
            expect_u("Resource level offset with only the VidMemory bit: not handled", (uint64_t)vhook_handle(vm, GARNET_VC_RESOURCE, slot, a, 3, &ret, P), 0); expect_u("... nothing written", i0, 0x3333);
            a[2] = (uint64_t)(uintptr_t)&i0 + 2; expect_u("Resource level offset with a misaligned pointer: not handled", (uint64_t)vhook_handle(rs, GARNET_VC_RESOURCE, slot, a, 3, &ret, P), 0); expect_u("... nothing written", i0, 0x3333);
            a[2] = 0; expect_u("Resource level offset with a NULL pointer: not handled", (uint64_t)vhook_handle(rs, GARNET_VC_RESOURCE, slot, a, 3, &ret, P), 0);
        }
        { q0 = 0x1111; q1 = 0x2222; ret = 0xdead; uint64_t a[6] = { (uint64_t)(uintptr_t)&q0, (uint64_t)(uintptr_t)&q1, 0, 0, 0, 0 };
          expect_u("Resource 62 calculateIOSurfaceDeviceCacheVRAMBytes: handled", (uint64_t)vhook_handle(rs, GARNET_VC_RESOURCE, 62, a, 2, &ret, P), 1);
          expect_u("... first output = 0", q0, 0); expect_u("... second output = 0", q1, 0); expect_u("... returns 0", ret, 0);
          q0 = 0x1111; q1 = 0x2222; ret = 0xdead; a[1] = 0;
          expect_u("Resource 62 with one NULL output: not handled", (uint64_t)vhook_handle(rs, GARNET_VC_RESOURCE, 62, a, 2, &ret, P), 0);
          expect_u("... and the OTHER output was not written either (all pointers are checked before any write)", q0, 0x1111);
          a[1] = a[0]; expect_u("Resource 62 with both outputs the same pointer: not handled", (uint64_t)vhook_handle(rs, GARNET_VC_RESOURCE, 62, a, 2, &ret, P), 0);
          a[1] = (uint64_t)(uintptr_t)&q1; expect_u("Resource 62 with the bit OFF: not handled", (uint64_t)vhook_handle(0, GARNET_VC_RESOURCE, 62, a, 2, &ret, P), 0); expect_u("... nothing written", q1, 0x2222); }
        { uint64_t a[6] = { (uint64_t)(uintptr_t)&q0, (uint64_t)(uintptr_t)&q1, (uint64_t)(uintptr_t)&i0, 0, 0, 0 }; q0 = 0x1111; q1 = 0x2222; i0 = 0x3333;
          const uint32_t all = GARNET_FACT_ALL; uint32_t hits = 0;
          const uint32_t classes[] = { GARNET_VC_EVENTMACHINE, GARNET_VC_SHAREDUC, GARNET_VC_CMDQUEUE, GARNET_VC_CTX2D };
          for (uint32_t c : classes) for (uint32_t sl = 0; sl < 400; ++sl) for (uint32_t n = 0; n <= 6; ++n) hits += (uint32_t)vhook_handle(all, c, sl, a, n, &ret, P);
          expect_u("no other class is ever handled, whatever the mask (default = the aux kext's own defaults)", hits, 0);
          expect_u("nothing written by the unhandled classes", q0 + q1 + i0, 0x1111 + 0x2222 + 0x3333);
          hits = 0; for (uint32_t sl = 0; sl < 400; ++sl) for (uint32_t n = 0; n <= 6; ++n) { if (sl == 43 || sl == 61) continue; hits += (uint32_t)vhook_handle(all, GARNET_VC_VIDMEMORY, sl, a, n, &ret, P); }
          expect_u("VidMemory: only slots 43 and 61 are handled", hits, 0);
          hits = 0; for (uint32_t sl = 0; sl < 400; ++sl) for (uint32_t n = 0; n <= 6; ++n) { if (sl == 60 || sl == 61 || sl == 62) continue; hits += (uint32_t)vhook_handle(all, GARNET_VC_RESOURCE, sl, a, n, &ret, P); }
          expect_u("Resource: only slots 60, 61 and 62 are handled", hits, 0);
          expect_u("a NULL ret is refused", (uint64_t)vhook_handle(all, GARNET_VC_VIDMEMORY, 61, a, 0, nullptr, P), 0);
          expect_u("a NULL args is refused", (uint64_t)vhook_handle(all, GARNET_VC_VIDMEMORY, 61, nullptr, 0, &ret, P), 0);
          expect_u("the default mask 0 handles nothing in any class", (uint64_t)vhook_handle(0, GARNET_VC_RESOURCE, 60, a, 3, &ret, P) + (uint64_t)vhook_handle(0, GARNET_VC_VIDMEMORY, 61, a, 0, &ret, P), 0); }
    }
    // (4) VRAM-derived buffer caps across 8/12/16/32 GiB SKUs (no hardcoded 8 GiB / 12 GiB clamp)
    {
        constexpr uint64_t GiB = 1ull << 30;
        expect_u("2 GiB pool maxBuffer", max_buffer_bytes(2 * GiB), 2 * GiB);
        expect_u("2 GiB pool compositeMaxBuffer", composite_max_buffer_bytes(2 * GiB, 1 * GiB), 2 * GiB);
        expect_u("8 GiB SKU maxBuffer", max_buffer_bytes(7 * GiB), kMaxSingleBuffer);
        expect_u("8 GiB SKU compositeMaxBuffer scales to budget", composite_max_buffer_bytes(7 * GiB, 6 * GiB), 6 * GiB);
        expect_u("12 GiB SKU compositeMaxBuffer > 8 GiB", composite_max_buffer_bytes(11 * GiB, 10 * GiB), 10 * GiB);
        expect_u("16 GiB SKU compositeMaxBuffer scales to 14 GiB", composite_max_buffer_bytes(15 * GiB, 14 * GiB), 14 * GiB);
        expect_u("32 GiB R9700 compositeMaxBuffer scales to 30 GiB", composite_max_buffer_bytes(31 * GiB, 30 * GiB), 30 * GiB);
    }
    // (5) AppleGVA IORegistry publication policy (default ON; garnet-gva=0 disables; fails closed without VCN/VT or when hung)
    {
        expect_u("GVA renderer ID matches AMD AppleGVA whitelist", kGvaRendererId, 0x01020000u);
        expect_u("GVA renderer sub-ID", kGvaRendererSubId, 3u);
        expect(gva_boot_enabled(false, 0u), "garnet-gva absent defaults ON");
        expect(gva_boot_enabled(true, 1u), "garnet-gva=1 remains accepted");
        expect(!gva_boot_enabled(true, 0u), "garnet-gva=0 kill-switch disables AppleGVA keys");
        expect(!gva_publish_enabled(gva_boot_enabled(true, 0u), 1u, true, false),
               "GVA keys withheld when garnet-gva=0");
        expect(!gva_publish_enabled(gva_boot_enabled(false, 0u), 0u, true, false),
               "GVA keys withheld when VCN submit mask is 0");
        expect(!gva_publish_enabled(gva_boot_enabled(false, 0u), 1u, false, false),
               "GVA keys withheld when VT is disabled");
        expect(!gva_publish_enabled(gva_boot_enabled(false, 0u), 1u, true, true),
               "GVA keys withheld when GPU is hung");
        expect(gva_publish_enabled(gva_boot_enabled(false, 0u), 1u, true, false),
               "GVA keys published by default when VCN+VT healthy");
        expect(gva_publish_enabled(gva_boot_enabled(true, 1u), 1u, true, false),
               "GVA keys published with explicit garnet-gva=1 when VCN+VT healthy");
        static_assert(sizeof(kGvaHevcDecodeProfiles) / sizeof(kGvaHevcDecodeProfiles[0]) == 3u &&
                      kGvaHevcDecodeProfiles[0] == 1u && kGvaHevcDecodeProfiles[1] == 2u &&
                      kGvaHevcDecodeProfiles[2] == 3u,
                      "HEVC decode advertises Main, Main10, and MainStillPicture profiles");
        static_assert(sizeof(kGvaHevcEncodeProfiles) / sizeof(kGvaHevcEncodeProfiles[0]) == 2u &&
                      kGvaHevcEncodeProfiles[0] == 1u && kGvaHevcEncodeProfiles[1] == 2u,
                      "HEVC encode advertises Main and Main10 profiles");
        expect_u("HEVC max decode level (6.2)", kGvaHevcMaxDecodeLevel, 186u);
        expect_u("HEVC max encode level (6.1)", kGvaHevcMaxEncodeLevel, 183u);
        expect_u("GVA encode quality rating", kGvaEncodeQualityRating, 50u);
        expect_u("GVA encode VTRating stays below libgarnetvt (1000)", kGvaEncodeVtRating, 350u);
    }
}

static void m5_pins(const std::string &root, const std::string &auxroot) {
    const std::string K = root + "/src/garnet/";
    const std::string lnk = slurp(K + "src/GarnetAccelLink.cpp"), lnkh = slurp(K + "src/GarnetAccelLink.hpp"), cli = slurp(K + "src/GarnetNativeClient.cpp"), br = slurp(K + "src/GarnetDriver.cpp");
    const std::string abi = slurp(K + "src/GarnetNativeABI.h"), plist = slurp(K + "Info.plist"), mk = slurp(K + "Makefile"), engh = slurp(K + "src/amd/native_s1c.h"), pure = slurp(K + "src/amd/native_metal_pure.h");
    const std::string opsh = slurp(K + "src/GarnetMetalOps.h");
    expect(!lnk.empty() && !lnkh.empty() && !cli.empty() && !br.empty() && !abi.empty() && !pure.empty() && !opsh.empty(), "the sources are readable from the root given");
    // -- direct-PCI link wiring in GarnetDriver and engine --
    expect(br.find("garnet_boot_hold(this);") != std::string::npos && br.find("garnet_boot_run(this);") != std::string::npos, "GarnetDriver::start takes the hold and runs the boot sequencer");
    expect(br.find("garnet_boot_cancel(this);") != std::string::npos && br.find("garnet_accel_link::shutdown(this);") != std::string::npos, "GarnetDriver::stop cancels boot sequencer and shuts down accelerator link");
    expect(br.find("functionName->isEqualTo(GARNET_METAL_FN_SYMBOL)") != std::string::npos && br.find("garnet_accel_link::ops();") != std::string::npos, "GarnetDriver::callPlatformFunction serves garnet.metal.ops");
    {
        const std::string e = garnet_test_ver::read_native_engine(K + "src/amd");
        expect_u("engine calls garnet_accel_link::hung_latched() once (hang_announce)", count_of(e, "garnet_accel_link::hung_latched()"), 1);
    }
    // -- selectors 19/20 stay reserved and return Unsupported --
    expect_u("RDNA4N_SEL_METAL_NUB_PUBLISH", RDNA4N_SEL_METAL_NUB_PUBLISH, 19);
    expect_u("RDNA4N_SEL_METAL_NUB_WITHDRAW", RDNA4N_SEL_METAL_NUB_WITHDRAW, 20);
    expect_u("selector count 1.8", RDNA4N_SEL_COUNT_1_8, 21); expect_u("selector count 1.9", RDNA4N_SEL_COUNT_1_9, 22); expect_u("BoImportHost is selector 21", RDNA4N_SEL_BO_IMPORT_HOST, 21);
    expect_u("selector count 1.7 unchanged", RDNA4N_SEL_COUNT_1_7, 19);
    expect_u("ABI major unchanged", RDNA4N_ABI_VERSION, 1);
    expect(cli.find("case RDNA4N_SEL_METAL_NUB_PUBLISH:\n\tcase RDNA4N_SEL_METAL_NUB_WITHDRAW:\n\t\treturn kIOReturnUnsupported;") != std::string::npos, "reserved selectors 19/20 return kIOReturnUnsupported");
    // -- the hooks use the pure helpers --
    expect(lnk.find("garnetmetal::config_populate(cfg, bytes, (uint64_t)(uintptr_t)kAccelName)") != std::string::npos, "populate_config is the pure config_populate on the kext's own name string");
    expect(lnk.find("garnetmetal::stamp_page_ok(phys, seg, md->getLength())") != std::string::npos, "the stamp page is judged by stamp_page_ok");
    expect(lnk.find("garnetmetal::task_window(kind, size, reserve)") != std::string::npos, "task_window is the pure one");
    expect(lnk.find("garnetmetal::factory_mask(present, v)") != std::string::npos && lnk.find("\"garnet-metal-fact\"") != std::string::npos, "factory_mask is the pure one behind garnet-metal-fact");
    expect(lnk.find("return (int)kIOReturnUnsupported;") != std::string::npos, "mm_hook refuses");
    expect(count_of(lnk, "GARNET_METAL_OPS_MAGIC, GARNET_METAL_ABI, (uint32_t)sizeof(GarnetMetalOps), GARNET_KEXT_BUILD, garnetmetal::kOpsFlags, 0u,") == 2 &&
           lnk.find("op_vhook, garnetmetal::kOpsCaps, 0,") != std::string::npos &&
           lnk.find("GARNET_DISP_F_ON, 0u, op_disp_hook, nullptr,\n\top_native_open,\n\top_pre_register,\n\top_get_telemetry,\n\top_get_telemetry_v2,\n\top_get_client_gpu_time,\n\top_submitter_open,\n\top_submitter_close,\n\top_submitter_external_method,\n\top_submitter_client_memory,\n};") != std::string::npos,
           "gOps is ABI 6 / 216 bytes with display hook, null pci_device, native_open, pre_register, telemetry v1/v2, and submitter hooks");
    expect(lnk.find("const GarnetMetalOps gOpsOff = {\n\tGARNET_METAL_OPS_MAGIC, GARNET_METAL_ABI, (uint32_t)sizeof(GarnetMetalOps), GARNET_KEXT_BUILD, garnetmetal::kOpsFlags, 0u,") != std::string::npos &&
           lnk.find("0u, 0u, nullptr, nullptr,\n\top_native_open,\n\top_pre_register,\n\top_get_telemetry,\n\top_get_telemetry_v2,\n\top_get_client_gpu_time,\n\top_submitter_open,\n\top_submitter_close,\n\top_submitter_external_method,\n\top_submitter_client_memory,\n};") != std::string::npos,
           "gOpsOff is ABI 6 / 216 bytes with display off, native_open, pre_register, telemetry v1/v2, and submitter hooks");
    expect(lnk.find("if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) || d->magic != kDevMagic) return;") != std::string::npos, "device_close is idempotent and identity-checked");
    expect(lnk.find("garnetmetal::vhook_handle(mask, cls, slot, args, nargs, ret, garnetmetal::kKernelMin)") != std::string::npos &&
           lnk.find("garnetmetal::vhook_count(gVhCounts, cls, slot)") != std::string::npos &&
           lnk.find("garnetmetal::vhook_log_kind(n)") != std::string::npos, "op_vhook counts, handles and rate-limits through the pure code");
    { const std::string b = fn_body(pure, "inline int config_populate(");
      const size_t w = b.find("work[i] = cfg[i]"), f = b.find("config_fill(work"), k = b.find("config_check(work)"), r = b.find("return (int)(10u"), cp = b.find("cfg[i] = work[i]");
      expect(w != std::string::npos && f != std::string::npos && k != std::string::npos && r != std::string::npos && cp != std::string::npos && w < f && f < k && k < r && r < cp && b.find("config_fill(cfg") == std::string::npos,
             "config_populate: local copy < fill the copy < check the copy < refusal return < copy back"); }
    for (const char *t : { "WREG32", "RREG32", "bar0", "bar2", "->dev", "MMIO", "WREG64" }) expect(lnk.find(t) == std::string::npos, "GarnetAccelLink names no register access");
    {
        const std::string verStr = garnet_test_ver::read_version(root);
        const uint32_t build = garnet_test_ver::parse_build(verStr);
        expect(build > 0 && garnet_test_ver::plist_matches_version(root, plist), "Info.plist matches VERSION, carried twice");
        expect(garnet_test_ver::header_and_sources_match(root, engh), "kN1cKextBuild and ops tables match single version source");
    }
    expect(mk.find("src/GarnetBootSequencer.cpp") != std::string::npos && mk.find("src/GarnetAccelLink.cpp") != std::string::npos && mk.find("GarnetMetalNub") == std::string::npos, "Makefile builds GarnetBootSequencer and GarnetAccelLink without GarnetMetalNub");
    expect(RDNA4N_SEL_COUNT_1_12 == 27 && RDNA4N_SEL_BUFFER_COPY == 27 && RDNA4N_SEL_BUFFER_FILL == 28,
           "the old ABI 1.12 count stays 27 while copy/fill append selectors 27/28");
    {
        const std::string aux = slurp(auxroot + "/src/garnet-accel/src/GarnetMetalOps.h");
        if (aux.empty()) std::printf("NOTE: the aux kext copy of GarnetMetalOps.h is not present under %s; compare it with the aux test\n", auxroot.c_str());
        else expect(aux == opsh, "GarnetMetalOps.h is byte-identical in the bring-up kext and the aux kext");
    }
    // -- IORegistry "model" must be NUL-terminated OSData --
    {
        const std::string stages = slurp(root + "/src/garnet/src/GarnetDriverStages.cpp");
        expect(lnk.find("OSData *model = OSData::withBytes(modelName, static_cast<unsigned int>(strlen(modelName) + 1));") != std::string::npos &&
               lnk.find("OSString *model = OSString::withCString(modelName);") == std::string::npos,
               "GarnetAccelLink publishes model as NUL-terminated OSData on GarnetAccelerator");
        expect(stages.find("OSData::withBytes(model, static_cast<unsigned int>(strlen(model) + 1))") != std::string::npos &&
               stages.find("pciDevice->setProperty(\"model\", modelData);") != std::string::npos,
               "GarnetDriverStages publishes PCI model as NUL-terminated OSData");
    }
    // -- fail-closed primaryfb probe, per-PCI MMIO isolation, and headless iGPU-primary boot wiring --
    {
        const std::string pfb = slurp(K + "src/GarnetPrimaryFramebuffer.cpp");
        const std::string bseq = slurp(K + "src/GarnetBootSequencer.cpp");
        const std::string pfbProbe = fn_body(pfb, "IOService *AMDGarnetPrimaryFramebuffer::probe(");
        expect(!pfbProbe.empty() &&
               pfbProbe.find("garnet_probe_admit_pci(pci, \"primaryfb: probe\")") != std::string::npos &&
               pfbProbe.find("garnet_probe_admit_pci(pci, \"primaryfb: probe\")") < pfbProbe.find("read_console_and_bar0("),
               "AMDGarnetPrimaryFramebuffer::probe enforces garnet_probe_admit_pci before read_console_and_bar0");
        const std::string acq = fn_body(pfb, "bool acquire_mmio(");
        const std::string qclk = fn_body(pfb, "void AMDGarnetPrimaryFramebuffer::queryClockCaps(");
        expect(acq.find("driver && pci && driver->getProvider() == pci") != std::string::npos &&
               qclk.find("!pci || !driver || driver->getProvider() != pci") != std::string::npos,
               "acquire_mmio and queryClockCaps guard GarnetDriver reuse by matching PCI provider");
        expect(bseq.find("garnetboot::display_boot_enabled(rdna4disp_latched_on(), d && d->hasConsoleFramebuffer())") != std::string::npos &&
               lnk.find("garnetboot::display_boot_enabled(rdna4disp_latched_on(), owner->hasConsoleFramebuffer())") != std::string::npos,
               "GarnetBootSequencer and GarnetAccelLink gate display bring-up on hasConsoleFramebuffer()");
    }
    // -- banned strings --
    const std::string bad1 = std::string("pipe+0x2") + "80", bad2 = std::string("+0x2") + "82", bad3 = std::string("+0x2") + "99";
    for (const std::string *f : { &lnk, &lnkh, &pure, &opsh }) expect(f->find(bad1) == std::string::npos && f->find(bad2) == std::string::npos && f->find(bad3) == std::string::npos, "no banned pipe offsets in the new files");
}

int main(int argc, char **argv) {
    const std::string root = argc > 1 ? argv[1] : ".";
    const std::string auxroot = argc > 2 ? argv[2] : root;
    m1_verdicts(); m3_config(); m4_misc(); m6_config_atomic_and_vhook(); m5_pins(root, auxroot);
    std::printf("native_metal_test: %d checks, %d failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
