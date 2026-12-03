#include "ipdiscovery.hpp"
#include "amdgpu_discovery.h"
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <vector>

static unsigned runs = 0, failures = 0;

namespace amdgpu {
void rdna4_logf(const char *, ...) {}
}

static void expect(bool ok, const char *message) {
    ++runs;
    if (!ok) ++failures;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", message);
}
static uint16_t get16(const std::vector<uint8_t> &b, size_t p) {
    return static_cast<uint16_t>(b[p] | (b[p + 1] << 8));
}
static void put16(std::vector<uint8_t> &b, size_t p, uint16_t v) {
    b[p] = v & 255; b[p + 1] = v >> 8;
}
static void put32(std::vector<uint8_t> &b, size_t p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) b[p + i] = (v >> (8 * i)) & 255;
}
static uint16_t sum(const std::vector<uint8_t> &b, size_t p, size_t count) {
    uint16_t result = 0;
    for (size_t i = 0; i < count; ++i) result = static_cast<uint16_t>(result + b[p + i]);
    return result;
}
static void seal(std::vector<uint8_t> &b) {
    const size_t list = get16(b, 4) == 2 ? 16 : 12;
    put16(b, list + 2, sum(b, get16(b, list), get16(b, list + 4)));
    put16(b, 8, sum(b, 10, get16(b, 10) - 10));
}
static std::vector<uint8_t> binary(bool wide = false, uint16_t version = 1) {
    std::vector<uint8_t> b(1024, 0);
    put32(b, 0, 0x28211407);
    put16(b, 4, version); put16(b, 10, 512);
    const size_t list = version == 2 ? 16 : 12;
    if (version == 2) put16(b, 12, 2);
    put16(b, list, 0x80); put16(b, list + 4, 0xc0);
    put32(b, 0x80, 0x53445049); put16(b, 0x84, wide ? 4 : 3);
    put16(b, 0x86, 0xc0); put16(b, 0x8c, 1);
    put16(b, 0x90, 0x100);
    if (wide) b[0xce] = 1;
    put16(b, 0x100, 0); put16(b, 0x102, 2);
    put16(b, 0x104, IpDiscovery::HwGc);
    b[0x107] = 1; b[0x108] = 12;
    put32(b, 0x10c, wide ? 0xc0001260 : 0x1260);
    if (wide) put32(b, 0x110, 0x12345678);
    const size_t second = wide ? 0x114 : 0x110;
    put16(b, second, IpDiscovery::HwMp0);
    b[second + 3] = 1; b[second + 4] = 14; b[second + 6] = 2;
    put32(b, second + 8, 0x16000);
    seal(b);
    return b;
}

static std::vector<uint8_t> videoBinary(uint8_t vcnBases = 5) {
    auto bytes = binary(true, 2);
    put16(bytes, 12, 4);
    put16(bytes, 0x14, 0x168);
    put16(bytes, 0x86, 0x168);
    put16(bytes, 0x102, 10);
    static constexpr uint32_t kVcnBases[5] = {0xc0010000u, 0xc0011000u, 0xc0012000u, 0xc0013000u, 0xc0020000u};
    size_t record = 0x124;
    for (unsigned instance = 0; instance < 2; ++instance) {
        put16(bytes, record, IpDiscovery::HwVcn);
        bytes[record + 2] = instance;
        bytes[record + 3] = vcnBases;
        bytes[record + 4] = 5;
        bytes[record + 6] = instance == 0 ? 0x80 : 0;
        for (uint8_t seg = 0; seg < vcnBases && seg < 5; ++seg)
            put32(bytes, record + 8 + size_t(seg) * 8, kVcnBases[seg] + instance * 0x1000);
        record += 8 + size_t(vcnBases) * 8;
    }
    for (uint16_t hwId : {IpDiscovery::HwMp1, IpDiscovery::HwMmhub, IpDiscovery::HwOsssys,
                          IpDiscovery::HwHdp, IpDiscovery::HwSdma0, IpDiscovery::HwNbif}) {
        put16(bytes, record, hwId);
        bytes[record + 3] = 1;
        put32(bytes, record + 8, 0x3000 + hwId);
        record += 16;
    }
    put16(bytes, 0x20, 0x200);
    put16(bytes, 0x24, 136);
    put32(bytes, 0x200, 0x56524148);
    put16(bytes, 0x208, IpDiscovery::HwVcn);
    bytes[0x20a] = 1;
    put16(bytes, 0x22, sum(bytes, 0x200, 136));
    put16(bytes, 0x28, 0x288);
    put16(bytes, 0x2c, 96);
    put32(bytes, 0x288, 0x004e4356);
    put16(bytes, 0x28c, 1);
    put32(bytes, 0x290, 96);
    put32(bytes, 0x294, 2);
    put32(bytes, 0x298, 1);
    put32(bytes, 0x29c, 2);
    put32(bytes, 0x2ac, 5);
    put16(bytes, 0x2a, sum(bytes, 0x288, 96));
    put16(bytes, 10, 0x300);
    seal(bytes);
    return bytes;
}

int main(int argc, char **argv) {
    if (argc > 2) return 2;
    IpDiscovery d;
    IpDiscovery::IpEntry ip {};
    uint32_t address = 0;
    auto b = binary();
    expect(d.init(b.data(), b.size()), "valid binary v1 / IPDS v3");
    expect(d.binaryLength() == 512, "binary length excludes trailing TMR bytes");
    expect(d.findIp(IpDiscovery::HwGc, 0, ip) && ip.major == 12 && ip.revision == 0 && ip.bases[0] == 0x1260,
           "Navi44 GC record and base decoded");
    expect(d.regByteOffset(IpDiscovery::HwMp0, 0, 0, 0x63, address) && address == (0x16000 + 0x63) * 4,
           "PSP register dword-to-byte address");
    expect(!d.ipAt(2, ip), "out-of-range IP index rejected");
    expect(!d.regByteOffset(IpDiscovery::HwGc, 0, 1, 0, address), "missing base segment rejected");
    b = binary(false, 2);
    expect(d.init(b.data(), b.size()), "binary v2 table list decoded");
    put16(b, 12, 0); seal(b);
    expect(!d.init(b.data(), b.size()), "v2 empty table directory rejected");
    b = binary(); put16(b, 4, 3); seal(b);
    expect(!d.init(b.data(), b.size()), "unknown binary header version rejected");
    b = binary(); put16(b, 0x84, 5); seal(b);
    expect(!d.init(b.data(), b.size()), "unknown IPDS record layout rejected");
    b = binary(); b[0x98] ^= 1;
    put16(b, 8, sum(b, 10, get16(b, 10) - 10));
    expect(!d.init(b.data(), b.size()), "IPDS checksum checked independently of binary checksum");
    b = binary(); put16(b, 0x90, 0x280); put16(b, 0x282, 1); seal(b);
    expect(!d.init(b.data(), b.size()), "die outside declared binary rejected despite readable trailing bytes");
    b = binary(); put16(b, 16, 80); put16(b, 0x86, 80); seal(b);
    expect(!d.init(b.data(), b.size()), "die outside declared IPDS table rejected");
    b = binary(); b[0x113] = 255; seal(b);
    expect(!d.init(b.data(), b.size()), "entire record array validated before accepting discovery");
    b = binary(); put16(b, 0x8c, 17); seal(b);
    expect(!d.init(b.data(), b.size()), "die count exceeding header capacity rejected");
    b = binary(); put16(b, 0x100, 1); seal(b);
    expect(!d.init(b.data(), b.size()), "die header ID must match selected die");
    b = binary(); put16(b, 0x8e, 1); seal(b);
    expect(!d.init(b.data(), b.size()), "a table without die zero is not a supported single-die GPU");
    b = binary(true);
    expect(d.init(b.data(), b.size()) && d.findIp(IpDiscovery::HwGc, 0, ip) && ip.bases[0] == 0x1260,
           "IPDS v4 64-bit base normalized as Linux lower32 & 0x3fffffff");
    expect(d.findIp(IpDiscovery::HwMp0, 0, ip) && ip.major == 14 && ip.revision == 2 && ip.bases[0] == 0x16000,
           "64-bit record stride preserves the following PSP record");
    b = binary(); put32(b, 0x10c, 0x3fffffff); seal(b);
    expect(d.init(b.data(), b.size()) && !d.regByteOffset(IpDiscovery::HwGc, 0, 0, 1, address),
           "byte address overflow rejected");
    b = binary(); seal(b);
    expect(d.init(b.data(), b.size()) && !d.regByteOffset(IpDiscovery::HwGc, 0, 0, UINT32_MAX, address),
           "base plus register overflow rejected");
    b = binary();
    std::vector<uint8_t> rom(2048, 0);
    for (size_t i = 0; i < b.size(); ++i) rom[256 + i] = b[i];
    expect(d.init(rom.data(), rom.size()) && d.binaryOffset() == 256 && d.binaryLength() == 512,
           "embedded ROM binary uses its own declared extent");
    expect(!d.init(nullptr, 0) && !d.isValid() && !d.binary() && d.binaryLength() == 0,
           "failed reinitialization clears previous parser state");
    auto video = videoBinary();
    IpDiscovery::VcnInfo info {};
    expect(d.init(video.data(), video.size()) && d.readVcn5(info) &&
           info.activeMask == 1 && info.harvestMask == 2 && info.numInstances == 1 &&
           info.instances[0].ip.revision == 0 && info.instances[0].directionDisableMask == 0x80 &&
           info.instances[0].ip.bases[0] == 0x10000 && info.instances[0].ip.bases[1] == 0x11000 &&
           info.instances[0].ip.bases[2] == 0x12000 && info.instances[0].ip.bases[3] == 0x13000 &&
           info.instances[0].ip.bases[4] == 0x20000 &&
           info.instances[0].codecDisableMask == 5 && info.instances[1].codecDisableMask == 2,
           "VCN bases, harvest, direction bits and reordered per-instance codec fuses decoded");
    amdgpu::IPBaseTable bases;
    expect(amdgpu::fill_ip_base_table(d, bases, info) && info.activeMask == 1 &&
           bases.get(amdgpu::IPBlock::MMHUB) == 0x3022 &&
           !bases.isResolved(amdgpu::IPBlock::THM, 0),
           "bring-up receives VCN topology along with required graphics bases (missing optional THM stays unresolved)");
    // Add an optional THM (HWID 15) record and verify dynamic base resolution (never hardcoded).
    {
        auto withThm = videoBinary();
        put16(withThm, 0x102, 11);
        const size_t thmRec = 0x124 + 2 * (8 + 5 * 8) + 6 * 16;
        put16(withThm, thmRec, IpDiscovery::HwThm);
        withThm[thmRec + 3] = 1;
        withThm[thmRec + 4] = 14;
        withThm[thmRec + 6] = 2;
        put32(withThm, thmRec + 8, 0xc0014200u);
        put16(withThm, 0x14, 0x178);
        put16(withThm, 0x86, 0x178);
        seal(withThm);
        amdgpu::IPBaseTable thmBases;
        IpDiscovery::VcnInfo thmVcn {};
        expect(d.init(withThm.data(), withThm.size()) &&
               amdgpu::fill_ip_base_table(d, thmBases, thmVcn) &&
               thmBases.isResolved(amdgpu::IPBlock::THM, 0) &&
               thmBases.getBase(amdgpu::IPBlock::THM, 0) == 0x14200u,
               "THM_HWID (15) resolves dynamically into IPBlock::THM base segment 0");
    }
    video[0x2ac] ^= 1;
    seal(video);
    expect(d.init(video.data(), video.size()) && amdgpu::fill_ip_base_table(d, bases, info) && info.activeMask == 0,
           "bad VCN_INFO checksum clears bring-up topology without rejecting graphics discovery");
    video = videoBinary();
    put32(video, 0x2a8, 1);
    put16(video, 0x2a, sum(video, 0x288, 96));
    seal(video);
    expect(d.init(video.data(), video.size()) && !d.readVcn5(info),
           "duplicate codec fuse entries fail closed");
    video = videoBinary();
    put16(video, 0x28, 0x300);
    seal(video);
    expect(d.init(video.data(), video.size()) && !d.readVcn5(info),
           "VCN_INFO cannot extend into readable bytes past the discovery binary");
    video = videoBinary(2);
    expect(d.init(video.data(), video.size()) && d.readVcn5(info) && info.instances[0].ip.numBases == 2,
           "VCN 5.0.0 accepts two base segments as shipped on single-instance RDNA4 hardware");
    video = videoBinary(1);
    expect(d.init(video.data(), video.size()) && !d.readVcn5(info),
           "VCN 5.0.0 rejects records missing BASE_IDX 1");

    // Missing optional HARVEST_INFO (offset 0) degrades gracefully to harvestMask=0 while preserving VCN_INFO fuses.
    video = videoBinary();
    put16(video, 0x20, 0); put16(video, 0x22, 0); put16(video, 0x24, 0);
    seal(video);
    expect(d.init(video.data(), video.size()) && d.readVcn5(info) &&
           info.activeMask == 3 && info.harvestMask == 0 && info.numInstances == 2 &&
           info.instances[0].codecDisableMask == 5 && info.instances[1].codecDisableMask == 2,
           "missing HARVEST_INFO (offset 0) degrades to harvestMask=0 and preserves VCN_INFO");

    // Missing optional VCN_INFO (offset 0) degrades gracefully to codecDisableMask=0 while preserving HARVEST_INFO.
    video = videoBinary();
    put16(video, 0x28, 0); put16(video, 0x2a, 0); put16(video, 0x2c, 0);
    seal(video);
    expect(d.init(video.data(), video.size()) && d.readVcn5(info) &&
           info.activeMask == 1 && info.harvestMask == 2 && info.numInstances == 1 &&
           info.instances[0].codecDisableMask == 0 && info.instances[1].codecDisableMask == 0,
           "missing VCN_INFO (offset 0) degrades to codecDisableMask=0 and preserves HARVEST_INFO");

    // Both optional tables absent (offset 0, or short table directory numTables=2) still enable valid VCN 5.0.0 instances.
    video = videoBinary();
    put16(video, 0x20, 0); put16(video, 0x22, 0); put16(video, 0x24, 0);
    put16(video, 0x28, 0); put16(video, 0x2a, 0); put16(video, 0x2c, 0);
    seal(video);
    expect(d.init(video.data(), video.size()) && d.readVcn5(info) &&
           info.activeMask == 3 && info.harvestMask == 0 && info.numInstances == 2 &&
           info.instances[0].codecDisableMask == 0 && info.instances[1].codecDisableMask == 0,
           "both HARVEST_INFO and VCN_INFO absent degrades gracefully for valid VCN 5.0.0 IP");

    video = videoBinary();
    put16(video, 12, 2); // directory has only IPDS + GC_INFO slots
    seal(video);
    expect(d.init(video.data(), video.size()) && d.readVcn5(info) &&
           info.activeMask == 3 && info.harvestMask == 0 && info.numInstances == 2 &&
           info.instances[0].codecDisableMask == 0 && info.instances[1].codecDisableMask == 0,
           "short v2 directory omitting HARVEST_INFO/VCN_INFO slots degrades gracefully");

    // Corrupt present tables or offset-0 with nonzero checksum still fail closed.
    video = videoBinary();
    put16(video, 0x20, 0); put16(video, 0x22, 0x1234); put16(video, 0x24, 0);
    seal(video);
    expect(d.init(video.data(), video.size()) && !d.readVcn5(info),
           "HARVEST_INFO offset 0 with nonzero checksum fails closed");

    video = videoBinary();
    put32(video, 0x200, 0xDEADBEEFu);
    put16(video, 0x22, sum(video, 0x200, 136));
    seal(video);
    expect(d.init(video.data(), video.size()) && !d.readVcn5(info),
           "present HARVEST_INFO with bad signature still fails closed");

    video = videoBinary();
    put16(video, 0x28, 0x288); put16(video, 0x2c, 64);
    put16(video, 0x2a, sum(video, 0x288, 64));
    seal(video);
    expect(d.init(video.data(), video.size()) && !d.readVcn5(info),
           "present VCN_INFO with truncated size still fails closed");
    if (argc == 2) {
        std::ifstream file(argv[1], std::ios::binary);
        const std::vector<uint8_t> captured((std::istreambuf_iterator<char>(file)), {});
        const bool parsed = d.init(captured.data(), captured.size()) && amdgpu::fill_ip_base_table(d, bases, info) &&
                            info.numInstances > 0;
        expect(parsed, "captured binary supplies graphics and active VCN 5.0.0 topology");
        if (parsed) {
            std::printf("Active instances: %u, harvest mask: %#x\n", info.numInstances, info.harvestMask);
            for (unsigned index = 0; index < IpDiscovery::VcnInfo::MaxInstances; ++index) {
                const auto &instance = info.instances[index];
                if (!instance.ip.numBases) continue;
                std::printf("VCN %u: dword bases", index);
                for (unsigned segment = 0; segment < instance.ip.numBases; ++segment)
                    std::printf(" %#x", instance.ip.bases[segment]);
                std::printf(", direction disable: %#x, codec disable: %#x\n",
                            instance.directionDisableMask, instance.codecDisableMask);
            }
        }
    }
    std::printf("%u/%u checks passed\n", runs - failures, runs);
    return failures ? 1 : 0;
}
