#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "garnet_pcie_atomic_pure.h"

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %#llx want %#llx\n",
                    what, (unsigned long long)got, (unsigned long long)want);
    }
}

void expect_str(const char *what, const char *got, const char *want) {
    ++gRun;
    if (!got || std::strcmp(got, want) != 0) {
        ++gFail;
        std::printf("FAIL: %s: got '%s' want '%s'\n", what, got ? got : "(null)", want);
    }
}

constexpr uint16_t make_pcie_cap(uint8_t version, uint8_t portType) {
    return static_cast<uint16_t>((version & 0xFu) | ((portType & 0xFu) << 4));
}

constexpr amdgpu::PcieAtomicHop make_endpoint(uint16_t devCtl2 = 0x0005u, uint8_t ver = 2u) {
    return amdgpu::PcieAtomicHop{ true, make_pcie_cap(ver, amdgpu::kPciePortEndpoint), 0u, devCtl2 };
}

constexpr amdgpu::PcieAtomicHop make_switch(uint8_t portType, bool route, bool egressBlock, uint8_t ver = 2u) {
    return amdgpu::PcieAtomicHop{
        true,
        make_pcie_cap(ver, portType),
        route ? amdgpu::kPcieDevCap2AtomicRoute : 0u,
        egressBlock ? amdgpu::kPcieDevCtl2AtomicEgressBlock : static_cast<uint16_t>(0u),
    };
}

constexpr amdgpu::PcieAtomicHop make_root(bool comp32, bool comp64, bool egressBlock = false, uint8_t ver = 2u) {
    return amdgpu::PcieAtomicHop{
        true,
        make_pcie_cap(ver, amdgpu::kPciePortRootPort),
        (comp32 ? amdgpu::kPcieDevCap2AtomicComp32 : 0u) | (comp64 ? amdgpu::kPcieDevCap2AtomicComp64 : 0u),
        egressBlock ? amdgpu::kPcieDevCtl2AtomicEgressBlock : static_cast<uint16_t>(0u),
    };
}

void test_boot_arg_gate() {
    using namespace amdgpu;
    expect(!garnet_pcie_atomic_boot_enabled(false, 0u), "absent boot-arg defaults OFF");
    expect(!garnet_pcie_atomic_boot_enabled(false, 1u), "absent boot-arg with stale value defaults OFF");
    expect(!garnet_pcie_atomic_boot_enabled(true, 0u), "garnet-pcie-atomic=0 is OFF");
    expect(!garnet_pcie_atomic_boot_enabled(true, 2u), "garnet-pcie-atomic=2 is OFF (only =1 opts in)");
    expect(garnet_pcie_atomic_boot_enabled(true, 1u), "garnet-pcie-atomic=1 enables opt-in");
}

void test_default_off_zero_writes() {
    using namespace amdgpu;
    const PcieAtomicHop chain3264[] = {
        make_endpoint(0x0015u),
        make_switch(kPciePortDownstreamSwitch, true, false),
        make_switch(kPciePortUpstreamSwitch, true, false),
        make_root(true, true),
    };
    const PcieAtomicResult r1 = garnet_pcie_eval_atomic_chain(chain3264, 4u, false);
    expect_u("default OFF verdict", r1.verdict, kAtomicDisabledByDefault);
    expect(!r1.shouldEnableEndpoint, "default OFF authorizes zero DEVCTL2 writes");
    expect(r1.capable32 && r1.capable64, "default OFF still reports 32+64 capability");
    expect_u("default OFF preserves DEVCTL2", r1.newEndpointDevCtl2, 0x0015u);
    expect_str("default OFF status 32+64", garnet_pcie_atomic_status_str(r1), "off (capable: 32+64)");

    const PcieAtomicHop chain32[] = {
        make_endpoint(0x0002u),
        make_root(true, false),
    };
    const PcieAtomicResult r2 = garnet_pcie_eval_atomic_chain(chain32, 2u, false);
    expect_u("default OFF 32-only verdict", r2.verdict, kAtomicDisabledByDefault);
    expect(!r2.shouldEnableEndpoint, "default OFF 32-only authorizes zero writes");
    expect(r2.capable32 && !r2.capable64, "default OFF reports 32-only capability");
    expect_str("default OFF status 32", garnet_pcie_atomic_status_str(r2), "off (capable: 32)");
}

void test_valid_chains_opt_in() {
    using namespace amdgpu;
    // Direct [endpoint, root_port] 32+64.
    {
        const PcieAtomicHop chain[] = { make_endpoint(0x0015u), make_root(true, true) };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 2u, true);
        expect_u("direct 32+64 verdict", r.verdict, kAtomicEnabled32And64);
        expect(r.shouldEnableEndpoint && r.capable32 && r.capable64, "direct 32+64 enabled");
        expect_u("sets ATOMIC_REQ preserving existing DEVCTL2 bits", r.newEndpointDevCtl2, 0x0015u | kPcieDevCtl2AtomicReq);
        expect_str("direct 32+64 status", garnet_pcie_atomic_status_str(r), "enabled (32+64)");
    }
    // Multi-switch [endpoint, DS, US, root_port] 32+64.
    {
        const PcieAtomicHop chain[] = {
            make_endpoint(0x0000u),
            make_switch(kPciePortDownstreamSwitch, true, false),
            make_switch(kPciePortUpstreamSwitch, true, false),
            make_root(true, true),
        };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 4u, true);
        expect_u("switch 32+64 verdict", r.verdict, kAtomicEnabled32And64);
        expect(r.shouldEnableEndpoint, "switch 32+64 enabled");
        expect_u("new DEVCTL2 has ATOMIC_REQ", r.newEndpointDevCtl2, kPcieDevCtl2AtomicReq);
    }
    // 32-bit-only root port.
    {
        const PcieAtomicHop chain[] = {
            make_endpoint(0x0003u),
            make_switch(kPciePortDownstreamSwitch, true, false),
            make_root(true, false),
        };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 3u, true);
        expect_u("32-only verdict", r.verdict, kAtomicEnabled32Only);
        expect(r.shouldEnableEndpoint && r.capable32 && !r.capable64, "32-only enabled");
        expect_u("32-only DEVCTL2", r.newEndpointDevCtl2, 0x0003u | kPcieDevCtl2AtomicReq);
        expect_str("32-only status", garnet_pcie_atomic_status_str(r), "enabled (32)");
    }
    // Exact max hop boundary (16 hops = endpoint + 14 switch ports + root port).
    {
        PcieAtomicHop chain[kPcieAtomicMaxHops] {};
        chain[0] = make_endpoint(0x0000u);
        for (size_t i = 1; i + 1 < kPcieAtomicMaxHops; ++i) {
            chain[i] = make_switch((i & 1u) ? kPciePortDownstreamSwitch : kPciePortUpstreamSwitch, true, false);
        }
        chain[kPcieAtomicMaxHops - 1] = make_root(true, true);
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, kPcieAtomicMaxHops, true);
        expect_u("16-hop boundary accepted", r.verdict, kAtomicEnabled32And64);
        expect(r.shouldEnableEndpoint, "16-hop boundary enabled");
    }
}

void test_refusals_and_guards() {
    using namespace amdgpu;
    // Missing switch AtomicOp Routing.
    {
        const PcieAtomicHop chain[] = {
            make_endpoint(0x0005u),
            make_switch(kPciePortDownstreamSwitch, true, false),
            make_switch(kPciePortUpstreamSwitch, false, false),
            make_root(true, true),
        };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 4u, true);
        expect_u("missing switch routing verdict", r.verdict, kAtomicUnsupportedSwitch);
        expect(!r.shouldEnableEndpoint, "missing switch routing refuses writes");
        expect_u("missing switch failingHop", r.failingHop, 2u);
        expect_str("missing switch status", garnet_pcie_atomic_status_str(r), "unsupported-switch");
    }
    // ATOMIC_EGRESS_BLOCK on switch port.
    {
        const PcieAtomicHop chain[] = {
            make_endpoint(0x0005u),
            make_switch(kPciePortDownstreamSwitch, true, true),
            make_root(true, true),
        };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 3u, true);
        expect_u("switch egress block verdict", r.verdict, kAtomicEgressBlocked);
        expect(!r.shouldEnableEndpoint, "switch egress block refuses writes");
        expect_u("switch egress failingHop", r.failingHop, 1u);
        expect_str("switch egress status", garnet_pcie_atomic_status_str(r), "egress-blocked");
    }
    // ATOMIC_EGRESS_BLOCK on root port.
    {
        const PcieAtomicHop chain[] = {
            make_endpoint(0x0005u),
            make_root(true, true, true),
        };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 2u, true);
        expect_u("root egress block verdict", r.verdict, kAtomicEgressBlocked);
        expect(!r.shouldEnableEndpoint, "root egress block refuses writes");
        expect_u("root egress failingHop", r.failingHop, 1u);
    }
    // Missing root completer (neither 32 nor 64) and non-compliant 64-without-32.
    {
        const PcieAtomicHop chain[] = { make_endpoint(0x0005u), make_root(false, false) };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 2u, true);
        expect_u("missing root completer verdict", r.verdict, kAtomicUnsupportedRoot);
        expect(!r.shouldEnableEndpoint, "missing root completer refuses writes");
        expect_u("missing root failingHop", r.failingHop, 1u);
        expect_str("missing root status", garnet_pcie_atomic_status_str(r), "unsupported-root");
    }
    {
        const PcieAtomicHop chain[] = { make_endpoint(0x0005u), make_root(false, true) };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(chain, 2u, true);
        expect_u("64-bit without 32-bit baseline refused", r.verdict, kAtomicUnsupportedRoot);
        expect(!r.shouldEnableEndpoint, "64-only root refuses writes");
    }
    // PCIe v1 capability refusal on endpoint, switch, and root port.
    {
        const PcieAtomicHop epV1[] = { make_endpoint(0u, 1u), make_root(true, true) };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(epV1, 2u, true);
        expect_u("endpoint PCIe v1 refused", r.verdict, kAtomicMalformedChain);
        expect(!r.shouldEnableEndpoint && r.failingHop == 0u, "endpoint v1 fails at hop 0");
    }
    {
        const PcieAtomicHop swV1[] = {
            make_endpoint(), make_switch(kPciePortDownstreamSwitch, true, false, 1u), make_root(true, true)
        };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(swV1, 3u, true);
        expect_u("switch PCIe v1 refused", r.verdict, kAtomicMalformedChain);
        expect(!r.shouldEnableEndpoint && r.failingHop == 1u, "switch v1 fails at hop 1");
    }
    {
        const PcieAtomicHop rpV1[] = { make_endpoint(), make_root(true, true, false, 1u) };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(rpV1, 2u, true);
        expect_u("root PCIe v1 refused", r.verdict, kAtomicMalformedChain);
        expect(!r.shouldEnableEndpoint && r.failingHop == 1u, "root v1 fails at hop 1");
    }
    // Missing PCIe cap and detached 0xFFFF reads.
    {
        const PcieAtomicHop noCap[] = { PcieAtomicHop{ false, 0u, 0u, 0u }, make_root(true, true) };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(noCap, 2u, true);
        expect_u("endpoint missing PCIe cap refused", r.verdict, kAtomicMalformedChain);
        expect(!r.shouldEnableEndpoint && r.failingHop == 0u, "missing cap fails at hop 0");
    }
    {
        const PcieAtomicHop detached[] = {
            make_endpoint(),
            PcieAtomicHop{ true, make_pcie_cap(2u, kPciePortRootPort), 0xFFFFFFFFu, 0u }
        };
        const PcieAtomicResult r = garnet_pcie_eval_atomic_chain(detached, 2u, true);
        expect_u("detached 0xFFFFFFFF devCap2 refused", r.verdict, kAtomicMalformedChain);
        expect(!r.shouldEnableEndpoint, "detached read refuses writes");
    }
    // Hop-count overflow guard and malformed chain shapes (must not read out of bounds under ASan).
    {
        const PcieAtomicHop small[2] = { make_endpoint(), make_root(true, true) };
        const PcieAtomicResult rOver = garnet_pcie_eval_atomic_chain(small, kPcieAtomicMaxHops + 1u, true);
        expect_u("hop overflow (>16) refused", rOver.verdict, kAtomicMalformedChain);
        expect(!rOver.shouldEnableEndpoint, "hop overflow refuses writes");
        expect_u("hop overflow failingHop == 16", rOver.failingHop, kPcieAtomicMaxHops);

        const PcieAtomicResult rEmpty = garnet_pcie_eval_atomic_chain(nullptr, 0u, true);
        expect_u("empty chain refused", rEmpty.verdict, kAtomicMalformedChain);
        expect(!rEmpty.shouldEnableEndpoint, "empty chain refuses writes");

        const PcieAtomicHop epOnly[] = { make_endpoint() };
        const PcieAtomicResult rNoRoot = garnet_pcie_eval_atomic_chain(epOnly, 1u, true);
        expect_u("endpoint-only chain refused", rNoRoot.verdict, kAtomicMalformedChain);
        expect(!rNoRoot.shouldEnableEndpoint, "missing root refuses writes");

        const PcieAtomicHop nonRootEnd[] = {
            make_endpoint(), make_switch(kPciePortDownstreamSwitch, true, false)
        };
        const PcieAtomicResult rBadEnd = garnet_pcie_eval_atomic_chain(nonRootEnd, 2u, true);
        expect_u("chain ending in switch refused", rBadEnd.verdict, kAtomicMalformedChain);
        expect(!rBadEnd.shouldEnableEndpoint && rBadEnd.failingHop == 1u, "non-root tail fails at last hop");

        const PcieAtomicHop midRoot[] = {
            make_endpoint(), make_root(true, true), make_root(true, true)
        };
        const PcieAtomicResult rMidRoot = garnet_pcie_eval_atomic_chain(midRoot, 3u, true);
        expect_u("premature root port mid-chain refused", rMidRoot.verdict, kAtomicMalformedChain);
        expect(!rMidRoot.shouldEnableEndpoint && rMidRoot.failingHop == 1u, "mid-chain root fails at hop 1");
    }
}

} // namespace

int main() {
    test_boot_arg_gate();
    test_default_off_zero_writes();
    test_valid_chains_opt_in();
    test_refusals_and_guards();
    std::printf("garnet_pcie_atomic: %d checks, %d failed\n", gRun, gFail);
    return gFail == 0 ? 0 : 1;
}
