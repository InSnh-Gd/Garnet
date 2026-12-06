// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan regression suite for Zero-Trust Kernel Tier 2 IOSurface Shared VRAM Shadow.

#include "iosurface_shadow.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

using namespace amdgpu;
using namespace amdgpu::iosurf_shadow;

int gDalShimLockCount = 0;
int gDalShimLockAllocFail = 0;
extern "C" void dalshim_sleep(unsigned ms) { (void)ms; }

namespace amdgpu {
void rdna4_logf(const char *, ...) {}
} // namespace amdgpu

static int gChecks = 0;
static int gFailures = 0;

static void check(bool cond, const char *desc) {
    ++gChecks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", desc);
        ++gFailures;
    }
}

struct MockPageMapping {
    uint64_t size;
    uint64_t paFirst;
    uint64_t paMid;
    uint64_t paLast;
};

struct TestEnv {
    DeviceContext dev {};
    GMCContext    gmc {};
    IosurfaceShadowManager mgr {};

    uint64_t fakeNowNs { 1000000000ull };
    uint32_t drainCalls { 0u };
    uint64_t lastDrainedSeqno { 0ull };
    bool     drainShouldFail { false };
    bool     sawLockHeldInVerify { false };
    bool     sawLockHeldInDrain { false };
    uint32_t verifyCalls { 0u };
    void   (*onDrainHook)(TestEnv *env) { nullptr };

    // Per-(task, hostVa) physical page table for zero-trust ownership verification.
    std::unordered_map<uint64_t, MockPageMapping> mappings;

    static uint64_t mapKey(ShadowTask task, uint64_t va) {
        return (reinterpret_cast<uintptr_t>(task) * 1315423911ull) ^ va;
    }

    void mapRange(ShadowTask task, uint64_t va, uint64_t size,
                  uint64_t paFirst, uint64_t paMid, uint64_t paLast) {
        mappings[mapKey(task, va)] = MockPageMapping{ size, paFirst, paMid, paLast };
    }

    void unmapRange(ShadowTask task, uint64_t va) {
        mappings.erase(mapKey(task, va));
    }

    static uint64_t clockCb(void *ctx) {
        return static_cast<TestEnv *>(ctx)->fakeNowNs;
    }

    static kern_return_t drainCb(void *ctx, uint64_t seqno) {
        auto *env = static_cast<TestEnv *>(ctx);
        if (env->mgr.isLockHeldForDiagnostics()) {
            env->sawLockHeldInDrain = true;
        }
        env->drainCalls++;
        env->lastDrainedSeqno = seqno;
        if (env->onDrainHook) {
            auto hook = env->onDrainHook;
            env->onDrainHook = nullptr;
            hook(env);
        }
        return env->drainShouldFail ? kIOReturnTimeout : kIOReturnSuccess;
    }

    static kern_return_t verifyCb(void *ctx, ShadowTask task, uint64_t hostVa,
                                  uint64_t allocSize, GarnetShadowPageFingerprint *outFp) {
        auto *env = static_cast<TestEnv *>(ctx);
        env->verifyCalls++;
        if (env->mgr.isLockHeldForDiagnostics()) {
            env->sawLockHeldInVerify = true;
        }
        const auto it = env->mappings.find(mapKey(task, hostVa));
        if (it == env->mappings.end() || it->second.size < allocSize) {
            return kIOReturnBadArgument;
        }
        const uint64_t pages = allocSize / GARNET_SHADOW_PAGE_BYTES;
        if (!garnet_shadow_fingerprint_make(it->second.paFirst, it->second.paMid,
                                            it->second.paLast, pages, outFp)) {
            return kIOReturnBadArgument;
        }
        return kIOReturnSuccess;
    }

    void setup(bool fullBar, uint64_t vramPoolBytes) {
        dev = DeviceContext{};
        mappings.clear();
        fakeNowNs = 1000000000ull;
        drainCalls = 0u;
        lastDrainedSeqno = 0ull;
        drainShouldFail = false;
        sawLockHeldInVerify = false;
        sawLockHeldInDrain = false;
        verifyCalls = 0u;

        dev.bar0Size      = fullBar ? (16ull << 30) : (256ull << 20);
        dev.vramSizeBytes = fullBar ? (16ull << 30) : (16ull << 30);
        dev.vramLimit     = fullBar ? (15ull << 30) : (256ull << 20);
        dev.vramMcBase    = 0x8000000000ull;

        gmc.vram_start = dev.vramMcBase;
        gmc.vram_alloc.init(dev.vramMcBase, vramPoolBytes);

        const kern_return_t kr = mgr.init(dev, gmc, &TestEnv::drainCb, this);
        check(kr == kIOReturnSuccess, "mgr.init succeeds");
        mgr.setClockHook(&TestEnv::clockCb, this);
        mgr.setPageVerifyHook(&TestEnv::verifyCb, this);
    }

    void teardown() {
        mgr.shutdown(dev, gmc);
    }
};

static ShadowCaller makeAppCaller(uint64_t session, uintptr_t taskId) {
    ShadowCaller c{};
    c.session_token  = session;
    c.owning_task    = reinterpret_cast<ShadowTask>(taskId);
    c.current_task   = reinterpret_cast<ShadowTask>(taskId);
    c.route          = GARNET_SHADOW_ROUTE_ACCELERATOR;
    c.is_ws_or_admin = false;
    return c;
}

static ShadowCaller makeWsCaller(uint64_t session, uintptr_t taskId) {
    ShadowCaller c{};
    c.session_token  = session;
    c.owning_task    = reinterpret_cast<ShadowTask>(taskId);
    c.current_task   = reinterpret_cast<ShadowTask>(taskId);
    c.route          = GARNET_SHADOW_ROUTE_BRINGUP;
    c.is_ws_or_admin = true;
    return c;
}

static garnet_iosurf_shadow_bind_in makeProdBind(uint32_t sid, uint64_t hostVa,
                                                 uint32_t w = 1920u, uint32_t h = 1080u,
                                                 uint32_t pitch = 7680u, uint64_t allocSize = 8u << 20) {
    garnet_iosurf_shadow_bind_in in{};
    in.iosurface_id = sid;
    in.width        = w;
    in.height       = h;
    in.pitch_bytes  = pitch;
    in.mtl_format   = 80u; /* MTLPixelFormatBGRA8Unorm */
    in.flags        = GARNET_SHADOW_F_PRODUCER;
    in.host_va      = hostVa;
    in.alloc_size   = allocSize;
    in.reserved     = 0ull;
    return in;
}

static void test_abi_contract_and_pure_helpers() {
    check(RDNA4N_CAP_IOSURF_SHADOW == (1u << 16), "CAP_IOSURF_SHADOW == 1<<16");
    check(RDNA4N_CAP_IOSURF_MULTI_CONS == (1u << 19), "CAP_IOSURF_MULTI_CONS == 1<<19");
    check(RDNA4N_SEL_IOSURF_SHADOW_BIND == 44u, "SEL_IOSURF_SHADOW_BIND == 44");
    check(RDNA4N_SEL_IOSURF_SHADOW_SEED == 45u, "SEL_IOSURF_SHADOW_SEED == 45");
    check(sizeof(garnet_iosurf_shadow_bind_in) == 48u, "bind_in == 48 B");
    check(sizeof(garnet_iosurf_shadow_bind_out) == 64u, "bind_out == 64 B");
    check(sizeof(garnet_iosurf_shadow_seed_in) == 32u, "seed_in == 32 B");
    check(sizeof(garnet_iosurf_shadow_seed_out) == 40u, "seed_out == 40 B");
    check(GARNET_SHADOW_F_PRODUCER == 1u && GARNET_SHADOW_F_CONSUMER_WS == 2u &&
          GARNET_SHADOW_F_UNBIND == 4u && GARNET_SHADOW_F_CONSUMER == 8u &&
          GARNET_SHADOW_F_REFAULT_OK == 16u, "bind flags match contract");
    check(GARNET_SHADOW_SEED_F_BUMP == 1u && GARNET_SHADOW_SEED_F_QUERY == 2u &&
          GARNET_SHADOW_SEED_F_DRAM_SYNCED == 4u && GARNET_SHADOW_SEED_F_WITH_FENCE == 8u,
          "seed flags match contract");

    /* 50 ms quiescence math boundary checks. */
    check(!garnet_shadow_quiescence_elapsed(1000ull, 1000ull + 49999999ull, 0ull),
          "49.999999 ms is not quiescent");
    check(garnet_shadow_quiescence_elapsed(1000ull, 1000ull + 50000000ull, 0ull),
          "50.000000 ms is quiescent");
    check(!garnet_shadow_quiescence_elapsed(5000ull, 4000ull, 0ull),
          "backward clock skew is not quiescent");
}

static void test_zero_trust_page_ownership_and_validation() {
    TestEnv env;
    env.setup(/*fullBar=*/true, 2ull << 30);

    const rdna4native::s1c::PciBar bar0{ 0xE0000000ull, 0x10000000ull };
    env.mgr.setDeviceMemoryGuard(&bar0, 1u, 0x400000000ull);

    ShadowCaller appA = makeAppCaller(101ull, 0xA001u);
    ShadowCaller appB = makeAppCaller(202ull, 0xB002u);

    const uint64_t vaA = 0x100000000ull;
    const uint64_t szA = 8ull << 20;
    env.mapRange(appA.owning_task, vaA, szA, 0x10000000ull, 0x10400000ull, 0x107FF000ull);

    garnet_iosurf_shadow_bind_out out{};

    /* Reject zero IOSurfaceID. */
    auto bad = makeProdBind(0u, vaA);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject zero iosurface_id");

    /* Reject misaligned host_va. */
    bad = makeProdBind(10u, vaA + 128ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject misaligned host_va");

    /* Reject alloc_size < 4 KiB and > 256 MiB. */
    bad = makeProdBind(10u, vaA, 32u, 32u, 128u, 2048ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject alloc_size < 4 KiB");
    bad = makeProdBind(10u, vaA, 1920u, 1080u, 7680u, (256ull << 20) + 4096ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject alloc_size > 256 MiB");

    /* Reject pitch * height > alloc_size (and huge pitch overflow). */
    bad = makeProdBind(10u, vaA, 1920u, 2048u, 8192u, 8ull << 20);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject pitch*height > alloc_size");
    bad = makeProdBind(10u, vaA, 16384u, 16384u, 0xFFFF0000u, 8ull << 20);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject pitch*height overflow");

    /* Reject kernel-half VA. */
    bad = makeProdBind(10u, 0xFFFF800000000000ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject kernel-half host_va");

    /* Reject non-zero reserved. */
    bad = makeProdBind(10u, vaA);
    bad.reserved = 1ull;
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject non-zero reserved");

    /* Reject unmapped host_va (verifier returns BadArgument). */
    bad = makeProdBind(10u, 0x200000000ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject unmapped host_va");

    /* Reject device-BAR physical page (BoImportHost review item A). */
    const uint64_t vaBar = 0x120000000ull;
    env.mapRange(appA.owning_task, vaBar, szA, 0xE0001000ull, 0x10400000ull, 0x107FF000ull);
    bad = makeProdBind(10u, vaBar);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, bad, &out) == kIOReturnBadArgument,
          "reject physical page inside GPU PCI BAR");

    /* Reject task mismatch (Mach port passed to another process). */
    ShadowCaller spoofed = appA;
    spoofed.current_task = appB.owning_task;
    auto okBind = makeProdBind(42u, vaA);
    check(env.mgr.bindShadow(env.dev, env.gmc, spoofed, okBind, &out) == kShadowKrNotPermitted,
          "reject current_task != owning_task");

    /* Valid producer bind succeeds and verifies outside manager lock. */
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, okBind, &out) == kIOReturnSuccess,
          "valid producer bind succeeds");
    check(!env.sawLockHeldInVerify, "page ownership verification ran outside manager lock");
    check(out.bo_handle != 0u && out.shadow_seed == 1ull && out.bo_size == szA && out.status == 0u,
          "producer bind outputs valid handle/seed/size");
    const uint32_t origHandle = out.bo_handle;

    /* Idempotent rebind from same session with matching fingerprint preserves handle & seed. */
    garnet_iosurf_shadow_bind_out out2{};
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, okBind, &out2) == kIOReturnSuccess,
          "same-session matching-fingerprint rebind succeeds");
    check(out2.bo_handle == origHandle && out2.shadow_seed == 1ull,
          "idempotent rebind preserves handle and seed");

    /* Foreign session App B attempting rebind with mismatched fingerprint is hard-refused. */
    const uint64_t vaB = 0x300000000ull;
    env.mapRange(appB.owning_task, vaB, szA, 0x20000000ull, 0x20400000ull, 0x207FF000ull);
    auto foreignBind = makeProdBind(42u, vaB);
    check(env.mgr.bindShadow(env.dev, env.gmc, appB, foreignBind, &out2) == kShadowKrNotPermitted,
          "foreign session mismatched-fingerprint rebind refused");

    /* Even if foreign session maps identical physical pages, live owner hijack is refused. */
    const uint64_t vaBSame = 0x310000000ull;
    env.mapRange(appB.owning_task, vaBSame, szA, 0x10000000ull, 0x10400000ull, 0x107FF000ull);
    foreignBind = makeProdBind(42u, vaBSame);
    check(env.mgr.bindShadow(env.dev, env.gmc, appB, foreignBind, &out2) == kShadowKrNotPermitted,
          "foreign session hijack of active shadow refused");

    /* Same session attempting unchanged-geometry bind with different physical pages is refused. */
    const uint64_t vaAMismatch = 0x150000000ull;
    env.mapRange(appA.owning_task, vaAMismatch, szA, 0x30000000ull, 0x30400000ull, 0x307FF000ull);
    auto mismatchBind = makeProdBind(42u, vaAMismatch);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, mismatchBind, &out2) == kShadowKrNotPermitted,
          "same-session unchanged-geometry fingerprint mismatch refused");

    /* Same session resize rebind replaces backing, bumps seed, and drains old BO outside lock. */
    const uint64_t vaAResize = 0x160000000ull;
    const uint64_t szResize = 16ull << 20;
    env.mapRange(appA.owning_task, vaAResize, szResize, 0x40000000ull, 0x40800000ull, 0x40FFF000ull);
    auto resizeBind = makeProdBind(42u, vaAResize, 2560u, 1440u, 10240u, szResize);
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, resizeBind, &out2) == kIOReturnSuccess,
          "same-session resize rebind succeeds");
    check(out2.bo_handle != origHandle && out2.bo_size == szResize && out2.shadow_seed == 2ull,
          "resize rebind allocates new handle/size and bumps seed");
    check(env.drainCalls == 1u && !env.sawLockHeldInDrain,
          "resize drained old BO outside manager lock");

    env.teardown();
}

static void test_windowserver_only_enforcement_and_seeds() {
    TestEnv env;
    env.setup(/*fullBar=*/true, 2ull << 30);

    ShadowCaller appA = makeAppCaller(101ull, 0xA001u);
    ShadowCaller appB = makeAppCaller(202ull, 0xB002u);
    ShadowCaller ws   = makeWsCaller(88ull, 0x8800u);

    const uint64_t vaA = 0x100000000ull;
    const uint64_t szA = 8ull << 20;
    env.mapRange(appA.owning_task, vaA, szA, 0x10000000ull, 0x10400000ull, 0x107FF000ull);

    garnet_iosurf_shadow_bind_out bout{};
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, makeProdBind(77u, vaA), &bout) == kIOReturnSuccess,
          "appA binds shadow 77");
    const uint32_t prodHandle = bout.bo_handle;

    /* Foreign App B attempting CONSUMER_WS is hard-refused (kIOReturnNotPermitted). */
    garnet_iosurf_shadow_bind_in cIn{};
    cIn.iosurface_id = 77u;
    cIn.flags = GARNET_SHADOW_F_CONSUMER_WS;
    check(env.mgr.bindShadow(env.dev, env.gmc, appB, cIn, &bout) == kShadowKrNotPermitted,
          "App B CONSUMER_WS refused with kIOReturnNotPermitted");

    /* Spoofed route (kRouteAccelerator even if flag set) is hard-refused. */
    ShadowCaller spoofWs = ws;
    spoofWs.route = GARNET_SHADOW_ROUTE_ACCELERATOR;
    check(env.mgr.bindShadow(env.dev, env.gmc, spoofWs, cIn, &bout) == kShadowKrNotPermitted,
          "kRouteAccelerator CONSUMER_WS refused");

    /* Foreign App B attempting SHADOW_SEED(QUERY/BUMP/DRAM_SYNCED) on App A's ID is refused. */
    garnet_iosurf_shadow_seed_in sIn{};
    garnet_iosurf_shadow_seed_out sOut{};
    sIn.iosurface_id = 77u;
    sIn.flags = GARNET_SHADOW_SEED_F_QUERY;
    check(env.mgr.handleSeed(env.dev, appB, sIn, &sOut) == kShadowKrNotPermitted,
          "App B SHADOW_SEED(QUERY) on App A surface refused");
    sIn.flags = GARNET_SHADOW_SEED_F_BUMP;
    sIn.seqno = 10ull;
    check(env.mgr.handleSeed(env.dev, appB, sIn, &sOut) == kShadowKrNotPermitted,
          "App B SHADOW_SEED(BUMP) on App A surface refused");
    sIn.flags = GARNET_SHADOW_SEED_F_DRAM_SYNCED;
    check(env.mgr.handleSeed(env.dev, appB, sIn, &sOut) == kShadowKrNotPermitted,
          "App B SHADOW_SEED(DRAM_SYNCED) on App A surface refused");

    /* Foreign App B attempting UNBIND on App A's surface is refused. */
    garnet_iosurf_shadow_bind_in uIn{};
    uIn.iosurface_id = 77u;
    uIn.flags = GARNET_SHADOW_F_UNBIND;
    check(env.mgr.bindShadow(env.dev, env.gmc, appB, uIn, &bout) == kShadowKrNotPermitted,
          "App B UNBIND on App A surface refused");

    /* WindowServer on kRouteBringup succeeds on QUERY and CONSUMER_WS. */
    sIn.flags = GARNET_SHADOW_SEED_F_QUERY;
    sIn.seqno = 0ull;
    check(env.mgr.handleSeed(env.dev, ws, sIn, &sOut) == kIOReturnSuccess,
          "WindowServer SHADOW_SEED(QUERY) succeeds");
    check(sOut.shadow_seed == 1ull && sOut.dram_coherent == 0u, "initial seed == 1, dram_coherent == 0");

    check(env.mgr.bindShadow(env.dev, env.gmc, ws, cIn, &bout) == kIOReturnSuccess,
          "WindowServer CONSUMER_WS bind succeeds");
    check(bout.bo_handle != 0u && bout.bo_handle != prodHandle && bout.bo_size == szA,
          "WindowServer gets distinct read-only consumer handle");
    const uint32_t wsHandle = bout.bo_handle;

    /* Idempotent same-session WS rebind (e.g. per-frame seed update) never leaks consumer_refcnt. */
    for (int k = 0; k < 5; ++k) {
        garnet_iosurf_shadow_bind_out reOut{};
        check(env.mgr.bindShadow(env.dev, env.gmc, ws, cIn, &reOut) == kIOReturnSuccess,
              "repeated same-session CONSUMER_WS rebind succeeds");
        check(reOut.bo_handle == wsHandle, "same-session CONSUMER_WS preserves consumer_bo_handle");
    }
    const uint32_t slot77 = garnet_shadow_find_by_iosurface(&env.mgr.tableState(), 77u);
    check(slot77 != GARNET_SHADOW_SLOT_NONE &&
          env.mgr.tableState().entries[slot77].consumer_refcnt == 1u &&
          env.mgr.tableState().entries[slot77].consumer_session == ws.session_token,
          "consumer_refcnt stays pinned at 1 across same-session rebinds");

    /* Conflicting distinct 2nd WindowServer consumer session must be refused (kShadowKrBusy),
     * never overwriting the active consumer_session token. */
    ShadowCaller ws2 = makeWsCaller(89ull, 0x8900u);
    garnet_iosurf_shadow_bind_out conflictOut{};
    check(env.mgr.bindShadow(env.dev, env.gmc, ws2, cIn, &conflictOut) == kShadowKrBusy,
          "conflicting 2nd WS consumer session refused with kShadowKrBusy");
    check(env.mgr.tableState().entries[slot77].consumer_session == ws.session_token &&
          env.mgr.tableState().entries[slot77].consumer_refcnt == 1u,
          "original WS consumer_session and refcnt preserved after conflict");

    /* WindowServer cannot BUMP producer's seed. */
    sIn.flags = GARNET_SHADOW_SEED_F_BUMP;
    sIn.seqno = 5ull;
    check(env.mgr.handleSeed(env.dev, ws, sIn, &sOut) == kShadowKrNotPermitted,
          "WindowServer cannot BUMP producer seed");

    /* Producer bumps seed monotonically with updated timestamp. */
    env.fakeNowNs = 2000000000ull;
    sIn.flags = GARNET_SHADOW_SEED_F_BUMP;
    sIn.seqno = 100ull;
    check(env.mgr.handleSeed(env.dev, appA, sIn, &sOut) == kIOReturnSuccess, "producer BUMP #1 succeeds");
    check(sOut.shadow_seed == 2ull && sOut.last_submit_ns == 2000000000ull && sOut.dram_coherent == 0u,
          "seed bumped to 2 with timestamp");

    env.fakeNowNs = 2016000000ull;
    sIn.seqno = 105ull;
    check(env.mgr.handleSeed(env.dev, appA, sIn, &sOut) == kIOReturnSuccess, "producer BUMP #2 succeeds");
    check(sOut.shadow_seed == 3ull && sOut.last_submit_ns == 2016000000ull,
          "seed bumped monotonically to 3");

    /* Stale DRAM_SYNCED seqno (100 < 105) must NOT falsely set dram_coherent = 1. */
    sIn.flags = GARNET_SHADOW_SEED_F_DRAM_SYNCED;
    sIn.seqno = 100ull;
    check(env.mgr.handleSeed(env.dev, ws, sIn, &sOut) == kIOReturnSuccess, "stale DRAM_SYNCED accepted");
    check(sOut.dram_coherent == 0u, "stale DRAM_SYNCED keeps dram_coherent == 0");

    /* Current DRAM_SYNCED seqno (105 >= 105) sets dram_coherent = 1. */
    sIn.seqno = 105ull;
    check(env.mgr.handleSeed(env.dev, ws, sIn, &sOut) == kIOReturnSuccess, "current DRAM_SYNCED accepted");
    check(sOut.dram_coherent == 1u, "current DRAM_SYNCED sets dram_coherent == 1");

    /* Next producer BUMP clears dram_coherent back to 0. */
    env.fakeNowNs = 2032000000ull;
    sIn.flags = GARNET_SHADOW_SEED_F_BUMP;
    sIn.seqno = 106ull;
    check(env.mgr.handleSeed(env.dev, appA, sIn, &sOut) == kIOReturnSuccess, "producer BUMP #3 succeeds");
    check(sOut.shadow_seed == 4ull && sOut.dram_coherent == 0u, "BUMP resets dram_coherent to 0");

    /* WindowServer UNBIND detaches consumer cleanly with a single call, allowing ws2 to bind next. */
    check(env.mgr.bindShadow(env.dev, env.gmc, ws, uIn, &bout) == kIOReturnSuccess,
          "WindowServer consumer UNBIND succeeds");
    check(env.mgr.activeCount() == 1u &&
          env.mgr.tableState().entries[slot77].consumer_refcnt == 0u &&
          env.mgr.tableState().entries[slot77].consumer_session == 0ull,
          "producer shadow stays active and consumer state cleanly cleared after single WS unbind");
    check(env.mgr.bindShadow(env.dev, env.gmc, ws2, cIn, &bout) == kIOReturnSuccess,
          "2nd WS consumer can bind after 1st WS consumer unbound");
    check(env.mgr.bindShadow(env.dev, env.gmc, ws2, uIn, &bout) == kIOReturnSuccess,
          "2nd WS consumer UNBIND succeeds");

    /* Producer UNBIND removes shadow and frees VRAM. */
    check(env.mgr.bindShadow(env.dev, env.gmc, appA, uIn, &bout) == kIOReturnSuccess,
          "producer UNBIND succeeds");
    check(env.mgr.activeCount() == 0u && env.gmc.vram_alloc.bytes_used() == 0ull,
          "producer UNBIND drops entry and frees VRAM");

    env.teardown();
}

static void test_small_bar_and_headroom_gate() {
    /* Small-BAR must fail closed with Unsupported. */
    {
        TestEnv env;
        env.setup(/*fullBar=*/false, 2ull << 30);
        check(!env.mgr.isCapable() && !env.mgr.isFullBar(), "Small-BAR disables shadow capability");

        ShadowCaller app = makeAppCaller(10ull, 0x100u);
        env.mapRange(app.owning_task, 0x100000000ull, 4ull << 20,
                     0x10000000ull, 0x10200000ull, 0x103FF000ull);
        garnet_iosurf_shadow_bind_out out{};
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(1u, 0x100000000ull, 1024u, 1024u, 4096u, 4ull << 20),
                                 &out) == kIOReturnUnsupported,
              "Small-BAR refuses producer bind with kIOReturnUnsupported");
        env.teardown();
    }

    /* Full-BAR with < 512 MiB free VRAM must fail closed with NoMemory. */
    {
        TestEnv env;
        /* Only 520 MiB total pool -> 4 MiB bind succeeds (516 MiB free >= 512), 8 MiB bind fails (508 < 512). */
        env.setup(/*fullBar=*/true, 520ull << 20);
        check(env.mgr.isCapable(), "Full-BAR enables shadow capability");

        ShadowCaller app = makeAppCaller(10ull, 0x100u);
        env.mapRange(app.owning_task, 0x100000000ull, 4ull << 20,
                     0x10000000ull, 0x10200000ull, 0x103FF000ull);
        env.mapRange(app.owning_task, 0x110000000ull, 8ull << 20,
                     0x20000000ull, 0x20400000ull, 0x207FF000ull);

        garnet_iosurf_shadow_bind_out out{};
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(1u, 0x100000000ull, 1024u, 1024u, 4096u, 4ull << 20),
                                 &out) == kIOReturnSuccess,
              "bind leaving >= 512 MiB headroom succeeds");
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(2u, 0x110000000ull, 1920u, 1080u, 7680u, 8ull << 20),
                                 &out) == kIOReturnNoMemory,
              "bind dipping below 512 MiB headroom refused with kIOReturnNoMemory");
        check(env.mgr.tableState().total_refusals_headroom == 1ull,
              "headroom refusal counter incremented");
        env.teardown();
    }
}

static void test_lru_bounds_per_session_and_global() {
    TestEnv env;
    env.setup(/*fullBar=*/true, 2ull << 30);

    /* Per-session cap = 8: bind 8 surfaces, touch sid=1, then bind 9th -> sid=2 evicted. */
    ShadowCaller app1 = makeAppCaller(1ull, 0x1001u);
    const uint64_t boSz = 4ull << 20;
    garnet_iosurf_shadow_bind_out out{};

    for (uint32_t i = 1u; i <= 8u; ++i) {
        const uint64_t va = 0x100000000ull + (uint64_t)i * 0x1000000ull;
        const uint64_t pa = 0x10000000ull + (uint64_t)i * 0x1000000ull;
        env.mapRange(app1.owning_task, va, boSz, pa, pa + (2ull << 20), pa + boSz - 4096ull);
        check(env.mgr.bindShadow(env.dev, env.gmc, app1,
                                 makeProdBind(i, va, 1024u, 1024u, 4096u, boSz), &out) == kIOReturnSuccess,
              "per-session bind 1..8 succeeds");
    }
    check(env.mgr.activeCount() == 8u, "8 active shadows for app1");

    /* Touch sid=1 so sid=2 becomes the oldest LRU entry. */
    garnet_iosurf_shadow_seed_in qIn{};
    garnet_iosurf_shadow_seed_out qOut{};
    qIn.iosurface_id = 1u;
    qIn.flags = GARNET_SHADOW_SEED_F_QUERY;
    check(env.mgr.handleSeed(env.dev, app1, qIn, &qOut) == kIOReturnSuccess, "touch sid=1");

    /* Bind 9th surface for app1 -> evicts sid=2 (not sid=1!). */
    const uint64_t va9 = 0x109000000ull;
    env.mapRange(app1.owning_task, va9, boSz, 0x19000000ull, 0x19200000ull, 0x193FF000ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, app1,
                             makeProdBind(9u, va9, 1024u, 1024u, 4096u, boSz), &out) == kIOReturnSuccess,
          "9th bind triggers per-session LRU eviction");
    check(env.mgr.activeCount() == 8u, "per-session count stays capped at 8");
    check(env.mgr.tableState().total_evictions == 1ull, "1 eviction recorded");
    check(env.gmc.vram_alloc.bytes_used() == 8ull * boSz, "evicted BO VRAM freed cleanly");
    check(garnet_shadow_find_by_iosurface(&env.mgr.tableState(), 1u) != GARNET_SHADOW_SLOT_NONE,
          "recently touched sid=1 retained");
    check(garnet_shadow_find_by_iosurface(&env.mgr.tableState(), 2u) == GARNET_SHADOW_SLOT_NONE,
          "oldest LRU sid=2 evicted");

    /* Global cap = 32: fill 3 more sessions (8 each -> 32 total), then 5th session triggers global eviction. */
    for (uint32_t s = 2u; s <= 4u; ++s) {
        ShadowCaller app = makeAppCaller(s, 0x1000u + s);
        for (uint32_t j = 0u; j < 8u; ++j) {
            const uint32_t sid = s * 100u + j;
            const uint64_t va = 0x200000000ull + (uint64_t)sid * 0x1000000ull;
            const uint64_t pa = 0x20000000ull + (uint64_t)sid * 0x1000000ull;
            env.mapRange(app.owning_task, va, boSz, pa, pa + (2ull << 20), pa + boSz - 4096ull);
            check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                     makeProdBind(sid, va, 1024u, 1024u, 4096u, boSz), &out) == kIOReturnSuccess,
                  "global fill up to 32 succeeds");
        }
    }
    check(env.mgr.activeCount() == GARNET_SHADOW_MAX_GLOBAL, "global cap reached at 32");
    check(env.gmc.vram_alloc.bytes_used() == 32ull * boSz, "32 BOs allocated in VRAM");

    ShadowCaller app5 = makeAppCaller(5ull, 0x1005u);
    const uint64_t va33 = 0x500000000ull;
    env.mapRange(app5.owning_task, va33, boSz, 0x50000000ull, 0x50200000ull, 0x503FF000ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, app5,
                             makeProdBind(500u, va33, 1024u, 1024u, 4096u, boSz), &out) == kIOReturnSuccess,
          "33rd bind triggers global LRU eviction");
    check(env.mgr.activeCount() == GARNET_SHADOW_MAX_GLOBAL, "global count stays capped at 32");
    check(env.mgr.tableState().total_evictions == 2ull, "global eviction counter incremented");
    check(env.gmc.vram_alloc.bytes_used() == 32ull * boSz, "global eviction freed victim VRAM");
    check(garnet_shadow_find_by_iosurface(&env.mgr.tableState(), 3u) == GARNET_SHADOW_SLOT_NONE,
          "globally oldest sid=3 evicted");
    check(!env.sawLockHeldInDrain, "eviction drain always ran outside manager lock");

    /* clientClose cleanup (releaseSession): drops all shadows of session 2 cleanly. */
    env.mgr.releaseSession(env.gmc, 2ull);
    check(env.mgr.activeCount() == 24u, "releaseSession(2) dropped 8 entries");
    check(env.gmc.vram_alloc.bytes_used() == 24ull * boSz, "releaseSession(2) freed 8 VRAM BOs");
    check(garnet_shadow_session_count(&env.mgr.tableState(), 2ull) == 0u, "session 2 has 0 remaining shadows");

    env.teardown();
}

static void test_s3_quiesce_resume_and_hang_quarantine() {
    TestEnv env;
    env.setup(/*fullBar=*/true, 2ull << 30);

    ShadowCaller app = makeAppCaller(50ull, 0x5000u);
    const uint64_t va1 = 0x100000000ull;
    const uint64_t va2 = 0x110000000ull;
    const uint64_t boSz = 8ull << 20;
    env.mapRange(app.owning_task, va1, boSz, 0x10000000ull, 0x10400000ull, 0x107FF000ull);
    env.mapRange(app.owning_task, va2, boSz, 0x20000000ull, 0x20400000ull, 0x207FF000ull);

    garnet_iosurf_shadow_bind_out out{};
    check(env.mgr.bindShadow(env.dev, env.gmc, app, makeProdBind(11u, va1), &out) == kIOReturnSuccess,
          "bind before S3 succeeds");
    check(env.mgr.activeCount() == 1u && env.gmc.vram_alloc.bytes_used() == boSz, "1 active shadow before S3");

    /* S3 quiesce drops transient shadows and frees VRAM cleanly. */
    const uint64_t genBefore = env.mgr.tableState().generation;
    check(env.mgr.s3Quiesce(env.dev, env.gmc, 50000u) == kIOReturnSuccess, "s3Quiesce succeeds");
    check(env.mgr.isS3Quiesced() && !env.mgr.isCapable(), "manager quiesced during S3");
    check(env.mgr.activeCount() == 0u && env.gmc.vram_alloc.bytes_used() == 0ull,
          "s3Quiesce dropped transient shadows and freed VRAM");
    check(env.mgr.bindShadow(env.dev, env.gmc, app, makeProdBind(12u, va2), &out) == kIOReturnNotReady,
          "binds rejected with kIOReturnNotReady while S3-quiesced");

    /* S3 resume re-enables cleanly and bumps generation. */
    check(env.mgr.s3Resume(env.dev) == kIOReturnSuccess, "s3Resume succeeds");
    check(!env.mgr.isS3Quiesced() && env.mgr.isCapable(), "manager active after s3Resume");
    check(env.mgr.tableState().generation == genBefore + 1ull, "s3Resume bumped generation");

    /* Bind fresh shadow after S3, then trigger GPU hang quarantine. */
    check(env.mgr.bindShadow(env.dev, env.gmc, app, makeProdBind(12u, va2), &out) == kIOReturnSuccess,
          "bind after S3 resume succeeds");
    check(env.gmc.vram_alloc.bytes_used() == boSz, "VRAM allocated before hang");

    env.mgr.quarantineOnHang();
    check(env.mgr.isQuarantined() && !env.mgr.isCapable(), "quarantineOnHang latches quarantined");
    check(env.mgr.activeCount() == 0u, "table cleared on hang");
    check(env.gmc.vram_alloc.bytes_used() == boSz,
          "quarantineOnHang intentionally leaks active VRAM BO (zero UAF)");
    check(env.mgr.bindShadow(env.dev, env.gmc, app, makeProdBind(11u, va1), &out) == kShadowKrAborted,
          "bind refused with kIOReturnAborted after hang");
    garnet_iosurf_shadow_seed_in sIn{ 12u, GARNET_SHADOW_SEED_F_QUERY, 0ull, 0u, 0u, 0ull };
    garnet_iosurf_shadow_seed_out sOut{};
    check(env.mgr.handleSeed(env.dev, app, sIn, &sOut) == kShadowKrAborted,
          "seed refused with kIOReturnAborted after hang");
    check(env.mgr.s3Resume(env.dev) == kShadowKrAborted,
          "s3Resume stays latched aborted after hang");

    env.teardown();
}

static void test_drain_failure_leaks_bo_safely() {
    TestEnv env;
    env.setup(/*fullBar=*/true, 2ull << 30);

    ShadowCaller app = makeAppCaller(60ull, 0x6000u);
    const uint64_t va = 0x100000000ull;
    const uint64_t boSz = 8ull << 20;
    env.mapRange(app.owning_task, va, boSz, 0x10000000ull, 0x10400000ull, 0x107FF000ull);

    garnet_iosurf_shadow_bind_out out{};
    check(env.mgr.bindShadow(env.dev, env.gmc, app, makeProdBind(99u, va), &out) == kIOReturnSuccess,
          "bind before drain-fail test succeeds");

    /* Simulate GPU wait timeout during unbind drain -> BO must be leaked safely, not freed. */
    env.drainShouldFail = true;
    garnet_iosurf_shadow_bind_in uIn{};
    uIn.iosurface_id = 99u;
    uIn.flags = GARNET_SHADOW_F_UNBIND;
    check(env.mgr.bindShadow(env.dev, env.gmc, app, uIn, &out) == kIOReturnSuccess,
          "unbind completes table removal even when drain times out");
    check(env.mgr.activeCount() == 0u, "entry removed from table");
    check(env.gmc.vram_alloc.bytes_used() == boSz,
          "VRAM BO safely leaked when drain failed (prevents GPU UAF)");

    env.teardown();
}

static void test_verifier_concurrency_and_resize_headroom_regressions() {
    /* 1. Producer resize headroom floor: must NOT dip below 512 MiB during old+new BO overlap. */
    {
        TestEnv env;
        /* 528 MiB pool -> 8 MiB shadow leaves 520 MiB free (>= 512 MiB). */
        env.setup(/*fullBar=*/true, 528ull << 20);
        ShadowCaller app = makeAppCaller(70ull, 0x7000u);
        const uint64_t va8  = 0x100000000ull;
        const uint64_t va12 = 0x110000000ull;
        const uint64_t va6  = 0x120000000ull;
        env.mapRange(app.owning_task, va8,  8ull << 20,  0x10000000ull, 0x10400000ull, 0x107FF000ull);
        env.mapRange(app.owning_task, va12, 12ull << 20, 0x20000000ull, 0x20600000ull, 0x20BFF000ull);
        env.mapRange(app.owning_task, va6,  6ull << 20,  0x30000000ull, 0x30300000ull, 0x305FF000ull);

        garnet_iosurf_shadow_bind_out out{};
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(700u, va8, 1920u, 1080u, 7680u, 8ull << 20), &out) == kIOReturnSuccess,
              "initial 8 MiB shadow succeeds leaving 520 MiB free");
        const uint32_t origHandle = out.bo_handle;

        /* Resizing to 12 MiB would dip free VRAM to 508 MiB < 512 MiB before old 8 MiB frees -> refused! */
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(700u, va12, 2048u, 1536u, 8192u, 12ull << 20), &out) == kIOReturnNoMemory,
              "resize dipping below 512 MiB headroom during dual-alloc refused with NoMemory");
        check(env.gmc.vram_alloc.bytes_free() == (520ull << 20),
              "failed resize preserved existing 8 MiB shadow and free VRAM");

        /* Resizing to 6 MiB keeps 514 MiB >= 512 MiB during transition -> succeeds! */
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(700u, va6, 1280u, 1024u, 5120u, 6ull << 20), &out) == kIOReturnSuccess,
              "resize keeping >= 512 MiB headroom during transition succeeds");
        check(out.bo_handle != origHandle && out.bo_size == (6ull << 20) &&
              env.gmc.vram_alloc.bytes_free() == (522ull << 20),
              "successful resize swapped BO and freed old 8 MiB backing");
        env.teardown();
    }

    /* 2. Per-session cap (8) re-check after victim-eviction lock drop. */
    {
        TestEnv env;
        env.setup(/*fullBar=*/true, 2ull << 30);
        ShadowCaller app = makeAppCaller(80ull, 0x8000u);
        const uint64_t boSz = 4ull << 20;
        garnet_iosurf_shadow_bind_out out{};
        for (uint32_t i = 1u; i <= 8u; ++i) {
            const uint64_t va = 0x100000000ull + (uint64_t)i * 0x1000000ull;
            const uint64_t pa = 0x10000000ull + (uint64_t)i * 0x1000000ull;
            env.mapRange(app.owning_task, va, boSz, pa, pa + (2ull << 20), pa + boSz - 4096ull);
            check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                     makeProdBind(i, va, 1024u, 1024u, 4096u, boSz), &out) == kIOReturnSuccess,
                  "cap-race setup bind 1..8 succeeds");
        }
        /* During the 9th bind's victim drain (lock dropped), simulate a concurrent same-session
         * bind sneaking into the vacated 8th slot -> outer bind MUST return kShadowKrBusy! */
        const uint64_t vaRace = 0x199000000ull;
        const uint64_t va9    = 0x109000000ull;
        env.mapRange(app.owning_task, vaRace, boSz, 0x99000000ull, 0x99200000ull, 0x993FF000ull);
        env.mapRange(app.owning_task, va9,    boSz, 0x19000000ull, 0x19200000ull, 0x193FF000ull);
        env.onDrainHook = [](TestEnv *e) {
            ShadowCaller racer = makeAppCaller(80ull, 0x8000u);
            garnet_iosurf_shadow_bind_out rOut{};
            const kern_return_t rkr = e->mgr.bindShadow(
                e->dev, e->gmc, racer,
                makeProdBind(99u, 0x199000000ull, 1024u, 1024u, 4096u, 4ull << 20), &rOut);
            check(rkr == kIOReturnSuccess, "concurrent same-session bind filled vacated slot");
        };
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(9u, va9, 1024u, 1024u, 4096u, boSz), &out) == kShadowKrBusy,
              "outer 9th bind refused with kShadowKrBusy when cap refilled during lock drop");
        check(garnet_shadow_session_count(&env.mgr.tableState(), app.session_token) == GARNET_SHADOW_MAX_PER_SESSION,
              "per-session shadow count never exceeds 8");
        env.teardown();
    }

    /* 3. releaseSession() participates in Dekker inFlight_ barrier against s3Quiesce(). */
    {
        TestEnv env;
        env.setup(/*fullBar=*/true, 2ull << 30);
        ShadowCaller app = makeAppCaller(90ull, 0x9000u);
        const uint64_t va = 0x100000000ull;
        const uint64_t boSz = 4ull << 20;
        env.mapRange(app.owning_task, va, boSz, 0x10000000ull, 0x10200000ull, 0x103FF000ull);
        garnet_iosurf_shadow_bind_out out{};
        check(env.mgr.bindShadow(env.dev, env.gmc, app,
                                 makeProdBind(900u, va, 1024u, 1024u, 4096u, boSz), &out) == kIOReturnSuccess,
              "bind before releaseSession Dekker check succeeds");

        /* Inside releaseSession's drain callback, s3Quiesce(timeout=0) MUST observe inFlight_ > 0
         * and return kIOReturnTimeout instead of freeing lock_ / tearing down under active releaseSession. */
        static bool s3BlockedByRelease = false;
        s3BlockedByRelease = false;
        env.onDrainHook = [](TestEnv *e) {
            const kern_return_t qkr = e->mgr.s3Quiesce(e->dev, e->gmc, 0u);
            s3BlockedByRelease = (qkr == kIOReturnTimeout);
        };
        env.mgr.releaseSession(env.gmc, app.session_token);
        check(s3BlockedByRelease, "s3Quiesce observed releaseSession inFlight_ Dekker barrier");
        /* After releaseSession exits, inFlight_ == 0 and s3Quiesce completes cleanly. */
        check(env.mgr.s3Quiesce(env.dev, env.gmc, 0u) == kIOReturnSuccess,
              "s3Quiesce succeeds immediately after releaseSession completes");
        env.teardown();
    }
}

static void test_multi_consumer_zero_trust_refault_and_fence() {
    TestEnv env;
    env.setup(/*fullBar=*/true, 2ull << 30);

    bool sawLockInFence = false;
    uint32_t fenceResolveCalls = 0u;
    struct FenceCtx {
        TestEnv *env;
        bool *sawLock;
        uint32_t *calls;
    } fctx{ &env, &sawLockInFence, &fenceResolveCalls };
    env.mgr.setFenceResolveHook([](void *ctx, uint64_t sessionToken, uint32_t syncobjHandle,
                                   uint64_t *outToken) -> kern_return_t {
        auto *c = static_cast<FenceCtx *>(ctx);
        (*c->calls)++;
        if (c->env->mgr.isLockHeldForDiagnostics()) *c->sawLock = true;
        if (sessionToken != 101ull || syncobjHandle != 7u) return kShadowKrNotPermitted;
        *outToken = 0x5A5A000000000077ull;
        return kIOReturnSuccess;
    }, &fctx);

    ShadowCaller producer = makeAppCaller(101ull, 0xA001u);
    ShadowCaller premiere = makeAppCaller(301ull, 0xC001u);
    ShadowCaller safari   = makeAppCaller(302ull, 0xC002u);
    ShadowCaller attacker = makeAppCaller(666ull, 0xD666u);
    ShadowCaller ws       = makeWsCaller(88ull, 0x8800u);

    const uint64_t sz = 8ull << 20;
    const uint64_t vaProd = 0x100000000ull;
    const uint64_t vaPrem = 0x200000000ull;
    const uint64_t vaSaf  = 0x300000000ull;
    const uint64_t vaAtk  = 0x400000000ull;

    // Producer, Premiere, and Safari map the exact same physical IOSurface pages; Attacker maps different pages.
    env.mapRange(producer.owning_task, vaProd, sz, 0x11000000ull, 0x11400000ull, 0x117FF000ull);
    env.mapRange(premiere.owning_task, vaPrem, sz, 0x11000000ull, 0x11400000ull, 0x117FF000ull);
    env.mapRange(safari.owning_task,   vaSaf,  sz, 0x11000000ull, 0x11400000ull, 0x117FF000ull);
    env.mapRange(attacker.owning_task, vaAtk,  sz, 0x99000000ull, 0x99400000ull, 0x997FF000ull);

    garnet_iosurf_shadow_bind_out pOut{};
    check(env.mgr.bindShadow(env.dev, env.gmc, producer, makeProdBind(500u, vaProd), &pOut) == kIOReturnSuccess,
          "producer binds IOSurface 500");
    const uint64_t gen1 = pOut.generation;
    check(gen1 >= 1ull, "bind_out reports non-zero generation");

    // 1. Spoofed raw iosurface_id without host_va/alloc_size is refused!
    garnet_iosurf_shadow_bind_in cBad{};
    cBad.iosurface_id = 500u;
    cBad.flags = GARNET_SHADOW_F_CONSUMER;
    garnet_iosurf_shadow_bind_out cOut{};
    check(env.mgr.bindShadow(env.dev, env.gmc, attacker, cBad, &cOut) == kIOReturnBadArgument,
          "non-WS CONSUMER without host_va/alloc_size refused");

    // 2. Spoofed iosurface_id with attacker's own pages fails physical fingerprint check!
    cBad.host_va = vaAtk;
    cBad.alloc_size = sz;
    check(env.mgr.bindShadow(env.dev, env.gmc, attacker, cBad, &cOut) == kShadowKrNotPermitted,
          "non-WS CONSUMER with mismatched physical pages refused with NotPermitted");

    // 3. Spoofed alloc_size mismatch refused!
    cBad.host_va = vaPrem;
    cBad.alloc_size = sz / 2ull;
    check(env.mgr.bindShadow(env.dev, env.gmc, premiere, cBad, &cOut) == kShadowKrNotPermitted,
          "non-WS CONSUMER with mismatched alloc_size refused");

    // 4. Verified non-WS consumers (Premiere + Safari) AND WindowServer all attach concurrently!
    garnet_iosurf_shadow_bind_in cPrem{};
    cPrem.iosurface_id = 500u;
    cPrem.flags = GARNET_SHADOW_F_CONSUMER;
    cPrem.host_va = vaPrem;
    cPrem.alloc_size = sz;
    garnet_iosurf_shadow_bind_out premOut{};
    check(env.mgr.bindShadow(env.dev, env.gmc, premiere, cPrem, &premOut) == kIOReturnSuccess,
          "verified non-WS consumer Premiere attaches");
    check(premOut.bo_handle != 0u && premOut.bo_handle != pOut.bo_handle && premOut.generation == gen1,
          "Premiere gets distinct read-only BO handle and matching generation");

    garnet_iosurf_shadow_bind_in cSaf = cPrem;
    cSaf.host_va = vaSaf;
    garnet_iosurf_shadow_bind_out safOut{};
    check(env.mgr.bindShadow(env.dev, env.gmc, safari, cSaf, &safOut) == kIOReturnSuccess,
          "verified non-WS consumer Safari attaches concurrently");
    check(safOut.bo_handle != 0u && safOut.bo_handle != premOut.bo_handle,
          "Safari gets distinct read-only BO handle");

    garnet_iosurf_shadow_bind_in cWs{};
    cWs.iosurface_id = 500u;
    cWs.flags = GARNET_SHADOW_F_CONSUMER_WS;
    garnet_iosurf_shadow_bind_out wsOut{};
    check(env.mgr.bindShadow(env.dev, env.gmc, ws, cWs, &wsOut) == kIOReturnSuccess,
          "WindowServer attaches concurrently alongside non-WS consumers");

    // Verify VM pin enforces read-only for consumers and read-write for producer.
    uint64_t vmGpuVa = 0ull, vmSz = 0ull;
    bool ro = false;
    check(env.mgr.pinBoForVm(premiere.session_token, premOut.bo_handle, &vmGpuVa, &vmSz, &ro) && ro,
          "non-WS consumer BO pins strictly read-only");
    env.mgr.unpinBoForVm(env.gmc, premOut.bo_handle, 1u);
    check(env.mgr.pinBoForVm(producer.session_token, pOut.bo_handle, &vmGpuVa, &vmSz, &ro) && !ro,
          "producer BO pins read-write");
    env.mgr.unpinBoForVm(env.gmc, pOut.bo_handle, 1u);
    // Foreign session cannot pin Premiere's handle.
    check(!env.mgr.pinBoForVm(attacker.session_token, premOut.bo_handle, &vmGpuVa, &vmSz, &ro),
          "attacker cannot pin Premiere's consumer BO handle");

    // 5. Producer BUMP with timeline fence binding + dram_coherent preservation!
    garnet_iosurf_shadow_seed_in sIn{};
    garnet_iosurf_shadow_seed_out sOut{};
    sIn.iosurface_id = 500u;
    sIn.flags = GARNET_SHADOW_SEED_F_BUMP | GARNET_SHADOW_SEED_F_WITH_FENCE;
    sIn.seqno = 42ull;
    sIn.syncobj_handle = 7u;
    sIn.timeline_value = 9001ull;
    check(env.mgr.handleSeed(env.dev, producer, sIn, &sOut) == kIOReturnSuccess,
          "producer BUMP with WITH_FENCE succeeds");
    check(!sawLockInFence && fenceResolveCalls == 1u &&
          sOut.fence_export_token == 0x5A5A000000000077ull &&
          sOut.fence_timeline_value == 9001ull &&
          sOut.dram_coherent == 0u,
          "fence resolved outside lock and attached to shadow entry");

    // Verified consumer Premiere queries seed and receives fence token + value; attacker is refused.
    garnet_iosurf_shadow_seed_in qIn{};
    qIn.iosurface_id = 500u;
    qIn.flags = GARNET_SHADOW_SEED_F_QUERY;
    garnet_iosurf_shadow_seed_out qOut{};
    check(env.mgr.handleSeed(env.dev, premiere, qIn, &qOut) == kIOReturnSuccess &&
          qOut.fence_export_token == 0x5A5A000000000077ull &&
          qOut.fence_timeline_value == 9001ull,
          "verified consumer receives attached timeline fence metadata on QUERY");
    check(env.mgr.handleSeed(env.dev, attacker, qIn, &qOut) == kShadowKrNotPermitted,
          "unverified attacker refused QUERY on multi-consumer shadow");

    // Consumer DRAM_SYNCED marks dram_coherent=1 while keeping fence metadata intact.
    garnet_iosurf_shadow_seed_in dIn{};
    dIn.iosurface_id = 500u;
    dIn.flags = GARNET_SHADOW_SEED_F_DRAM_SYNCED;
    dIn.seqno = 42ull;
    check(env.mgr.handleSeed(env.dev, premiere, dIn, &qOut) == kIOReturnSuccess &&
          qOut.dram_coherent == 1u && qOut.fence_export_token == 0x5A5A000000000077ull,
          "verified consumer DRAM_SYNCED preserves dram_coherent and fence metadata");

    // 6. IOSurfaceSetPurgeable / page re-fault refresh (REFAULT_OK): updates fingerprint,
    // bumps seed + generation, and detaches stale consumers.
    const uint64_t vaRefault = 0x180000000ull;
    env.mapRange(producer.owning_task, vaRefault, sz, 0x55000000ull, 0x55400000ull, 0x557FF000ull);
    auto rfBind = makeProdBind(500u, vaRefault);
    rfBind.flags = GARNET_SHADOW_F_PRODUCER | GARNET_SHADOW_F_REFAULT_OK;
    garnet_iosurf_shadow_bind_out rfOut{};
    check(env.mgr.bindShadow(env.dev, env.gmc, producer, rfBind, &rfOut) == kIOReturnSuccess,
          "producer REFAULT_OK rebind after purge/re-fault succeeds");
    check(rfOut.generation > gen1 && rfOut.shadow_seed > sOut.shadow_seed,
          "REFAULT_OK bumps generation and shadow_seed");
    // Stale consumer Premiere is now detached and cannot QUERY until re-verifying against new pages!
    check(env.mgr.handleSeed(env.dev, premiere, qIn, &qOut) == kShadowKrNotPermitted,
          "stale consumer detached on REFAULT_OK until re-verification");
    // Premiere re-binding with stale physical pages fails; re-binding with new re-faulted pages succeeds.
    check(env.mgr.bindShadow(env.dev, env.gmc, premiere, cPrem, &premOut) == kShadowKrNotPermitted,
          "consumer attempting rebind with pre-purge physical pages rejected");
    env.mapRange(premiere.owning_task, vaPrem, sz, 0x55000000ull, 0x55400000ull, 0x557FF000ull);
    check(env.mgr.bindShadow(env.dev, env.gmc, premiere, cPrem, &premOut) == kIOReturnSuccess &&
          premOut.generation == rfOut.generation,
          "consumer re-verifying new re-faulted pages re-attaches cleanly");

    // 7. Atomic 64 B bind_out metadata, global monotonic seeds across UNBIND->BIND,
    // and 256B linear stride over 64B host IOSurface backing (1000x800 BGRA).
    {
        env.fakeNowNs = 3456789000ull;
        sIn.flags = GARNET_SHADOW_SEED_F_BUMP | GARNET_SHADOW_SEED_F_WITH_FENCE;
        sIn.seqno = 99ull;
        sIn.syncobj_handle = 7u;
        sIn.timeline_value = 9002ull;
        check(env.mgr.handleSeed(env.dev, producer, sIn, &sOut) == kIOReturnSuccess,
              "producer BUMP #2 with WITH_FENCE succeeds");
        const uint64_t seedBeforeUnbind = sOut.shadow_seed;

        garnet_iosurf_shadow_bind_out wsAtomic{};
        check(env.mgr.bindShadow(env.dev, env.gmc, ws, cWs, &wsAtomic) == kIOReturnSuccess,
              "WS CONSUMER_WS bind returns atomic 64 B metadata");
        check(wsAtomic.shadow_seed == seedBeforeUnbind &&
              wsAtomic.fence_export_token == 0x5A5A000000000077ull &&
              wsAtomic.fence_timeline_value == 9002ull &&
              wsAtomic.last_submit_ns == 3456789000ull &&
              wsAtomic.pitch_bytes == 7680u &&
              wsAtomic.dram_coherent == 0u,
              "WS bind_out carries atomic seed, fence token/value, timestamp, pitch, and dram_coherent");

        garnet_iosurf_shadow_bind_in unbindIn{};
        unbindIn.iosurface_id = 500u;
        unbindIn.flags = GARNET_SHADOW_F_UNBIND;
        garnet_iosurf_shadow_bind_out unbindOut{};
        check(env.mgr.bindShadow(env.dev, env.gmc, producer, unbindIn, &unbindOut) == kIOReturnSuccess,
              "producer UNBIND succeeds");

        garnet_iosurf_shadow_bind_out rebindOut{};
        check(env.mgr.bindShadow(env.dev, env.gmc, producer, makeProdBind(500u, vaProd), &rebindOut) == kIOReturnSuccess,
              "fresh producer BIND after UNBIND succeeds");
        check(rebindOut.shadow_seed > seedBeforeUnbind,
              "BIND->BUMP->UNBIND->BIND produces strictly monotonic global shadow_seed");

        const uint64_t va1000 = 0x500000000ull;
        const uint64_t hostAlloc1000 = 3227648ull; /* align4096(4032 * 800) */
        env.mapRange(producer.owning_task, va1000, hostAlloc1000, 0x61000000ull, 0x61180000ull, 0x61313000ull);
        auto non256Bind = makeProdBind(501u, va1000, 1000u, 800u, 4096u, hostAlloc1000);
        garnet_iosurf_shadow_bind_out non256Out{};
        check(env.mgr.bindShadow(env.dev, env.gmc, producer, non256Bind, &non256Out) == kIOReturnSuccess,
              "1000x800 256B-aligned shadow stride over 64B host IOSurface succeeds");
        check(non256Out.bo_size == 3276800ull && non256Out.pitch_bytes == 4096u,
              "non-256B shadow allocates bo_size=align64K(max(alloc_size, linearBytes)) and reports pitch_bytes");

        const uint64_t va4k = 0x510000000ull;
        env.mapRange(producer.owning_task, va4k, 4096ull, 0x62000000ull, 0x62000000ull, 0x62000000ull);
        auto ampBind = makeProdBind(502u, va4k, 1024u, 1024u, 4096u, 4096ull);
        garnet_iosurf_shadow_bind_out ampOut{};
        check(env.mgr.bindShadow(env.dev, env.gmc, producer, ampBind, &ampOut) == kIOReturnBadArgument,
              "4 KiB host alloc cannot amplify into 4 MiB linear shadow BO");
        auto tinyPitch = makeProdBind(503u, va1000, 1000u, 800u, 512u, hostAlloc1000);
        check(env.mgr.bindShadow(env.dev, env.gmc, producer, tinyPitch, &ampOut) == kIOReturnBadArgument,
              "pitch_bytes < width rejected");
    }

    env.teardown();
}

int main() {
    test_abi_contract_and_pure_helpers();
    test_zero_trust_page_ownership_and_validation();
    test_windowserver_only_enforcement_and_seeds();
    test_multi_consumer_zero_trust_refault_and_fence();
    test_small_bar_and_headroom_gate();
    test_lru_bounds_per_session_and_global();
    test_s3_quiesce_resume_and_hang_quarantine();
    test_drain_failure_leaks_bo_safely();
    test_verifier_concurrency_and_resize_headroom_regressions();

    std::printf("iosurface_shadow_test: %d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
