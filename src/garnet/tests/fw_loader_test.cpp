#include "fw_loader.h"
#include "garnet_fw_loader_pure.h"
#include "amdgpu_ucode_extract.h"
#include "amdgpu_ucode_psp.h"
#include "../src/fw/fw_table.h"
#include "psp.hpp"

#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace amdgpu;

namespace {
constexpr FwId requiredFiles[] = {
    FwId::SMU, FwId::GC_IMU, FwId::GC_RLC, FwId::GC_PFP,
    FwId::GC_ME, FwId::GC_MEC, FwId::GC_UNI_MES, FwId::SDMA,
};
constexpr uint32_t requiredTypes[] = {
    PSPGfxFwType::SMU, PSPGfxFwType::IMU_I, PSPGfxFwType::IMU_D,
    PSPGfxFwType::RLC_G, PSPGfxFwType::RS64_PFP, PSPGfxFwType::RS64_PFP_P0,
    PSPGfxFwType::RS64_ME, PSPGfxFwType::RS64_ME_P0, PSPGfxFwType::RS64_MEC,
    PSPGfxFwType::RS64_MEC_P0, PSPGfxFwType::RS64_MEC_P1,
    PSPGfxFwType::CP_MES, PSPGfxFwType::CP_MES_DATA,
    PSPGfxFwType::CP_MES_KIQ, PSPGfxFwType::MES_KIQ_STACK,
    PSPGfxFwType::SDMA_UCODE_TH0,
};
constexpr size_t fileCount = static_cast<size_t>(FwId::Count);
constexpr uint64_t stageBase = 0x100000;
unsigned failures = 0;
const char *scenario = nullptr;

void check(bool ok, const char *expr, int line) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", scenario, line, expr);
        ++failures;
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

struct Fixture {
    uint8_t bytes[fileCount][512] {};
    FwBlob blobs[fileCount] {};
    bool absent[fileCount] {};
    DeviceContext dev {};
    PSPContext psp {};
    FwLoaderState state {};
    unsigned stageCalls = 0;
    kern_return_t stageResult = kIOReturnSuccess;
    const void *stagedBytes = nullptr;
    uint32_t stagedSize = 0;

    static size_t index(FwId id) { return static_cast<size_t>(id); }

    template<class Header> void store(FwId id, const Header &header) {
        const size_t i = index(id);
        std::memcpy(bytes[i], &header, sizeof(header));
        for (size_t j = sizeof(header); j < sizeof(header) + 8; ++j)
            bytes[i][j] = static_cast<uint8_t>(j + i);
        blobs[i] = {bytes[i], sizeof(header) + 8, "synthetic", id};
    }

    template<class Header, class Edit> void edit(FwId id, Edit change) {
        Header header {};
        std::memcpy(&header, bytes[index(id)], sizeof(header));
        change(header);
        std::memcpy(bytes[index(id)], &header, sizeof(header));
    }

    template<class Header> static common_firmware_header common(uint16_t major,
                                                                 uint16_t minor = 0) {
        common_firmware_header h {};
        h.size_bytes = sizeof(Header) + 8;
        h.header_size_bytes = sizeof(Header);
        h.header_version_major = major;
        h.header_version_minor = minor;
        h.ucode_size_bytes = 8;
        h.ucode_array_offset_bytes = sizeof(Header);
        return h;
    }

    Fixture() {
        store(FwId::SMU, common<common_firmware_header>(1));
        imu_firmware_header_v1_0 imu {};
        imu.header = common<decltype(imu)>(1);
        imu.imu_iram_ucode_size_bytes = imu.imu_dram_ucode_size_bytes = 4;
        store(FwId::GC_IMU, imu);

        rlc_firmware_header_v2_4 rlc {};
        rlc.v2_3.v2_2.v2_1.v2_0.header = common<decltype(rlc)>(2, 4);
        store(FwId::GC_RLC, rlc);

        gfx_firmware_header_v2_0 cp {};
        cp.header = common<decltype(cp)>(2);
        cp.ucode_size_bytes = cp.data_size_bytes = 4;
        cp.ucode_offset_bytes = cp.header.ucode_array_offset_bytes;
        cp.data_offset_bytes = cp.ucode_offset_bytes + 4;
        for (FwId id : {FwId::GC_PFP, FwId::GC_ME, FwId::GC_MEC}) store(id, cp);

        mes_firmware_header_v1_0 mes {};
        mes.header = common<decltype(mes)>(1);
        mes.mes_ucode_size_bytes = mes.mes_ucode_data_size_bytes = 4;
        mes.mes_ucode_offset_bytes = sizeof(mes);
        mes.mes_ucode_data_offset_bytes = sizeof(mes) + 4;
        store(FwId::GC_UNI_MES, mes);

        sdma_firmware_header_v3_0 sdma {};
        sdma.header = common<decltype(sdma)>(3);
        sdma.ucode_size_bytes = 8;
        store(FwId::SDMA, sdma);
        psp.fwBufBumpOffset = 0x5000;
    }

    bool noFlags() const {
        return !state.smuPresent && !state.imuPresent && !state.rlcPresent &&
               !state.cpPresent && !state.mesPresent && !state.sdmaPresent;
    }

    void rejected(kern_return_t expected) {
        const unsigned calls = stageCalls;
        const uint64_t bump = psp.fwBufBumpOffset;
        CHECK(fw_loader_prepare(dev, psp, state) == expected);
        CHECK(state.count == 0);
        CHECK(noFlags());
        CHECK(psp.fwBufBumpOffset == bump);
        auto loader = fw_loader_make(state);
        for (uint32_t type : requiredTypes) {
            CHECK(fw_loader_find(state, type) == nullptr);
            uint64_t bus = 0;
            uint32_t size = 0;
            CHECK(loader.get_payload(type, bus, size) == kIOReturnUnsupported);
        }
        CHECK(stageCalls == calls);
    }
};
Fixture *active = nullptr;

void valid_and_lazy_stage() {
    Fixture f;
    active = &f;
    CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
    CHECK(f.state.count == sizeof(requiredTypes) / sizeof(requiredTypes[0]));
    CHECK(f.state.smuPresent && f.state.imuPresent && f.state.rlcPresent &&
          f.state.cpPresent && f.state.mesPresent && f.state.sdmaPresent);
    CHECK(f.state.dev == &f.dev && f.state.psp == &f.psp);
    CHECK(f.stageCalls == 0 && f.psp.fwBufBumpOffset == 0);
    auto loader = fw_loader_make(f.state);
    for (uint32_t type : requiredTypes) {
        const auto *entry = fw_loader_find(f.state, type);
        CHECK(entry != nullptr);
        if (!entry) continue;
        CHECK(!entry->staged && entry->mc == 0);
        uint64_t bus = 0;
        uint32_t size = 0;
        const unsigned before = f.stageCalls;
        CHECK(loader.get_payload(type, bus, size) == kIOReturnSuccess);
        CHECK(f.stageCalls == before + 1);
        CHECK(f.stagedBytes == entry->src && f.stagedSize == entry->size);
        CHECK(bus == stageBase + before * 0x1000 && size == entry->size);
        CHECK(entry->staged && entry->mc == bus);
        CHECK(loader.get_payload(type, bus, size) == kIOReturnSuccess);
        CHECK(f.stageCalls == before + 1);
    }
    CHECK(fw_loader_find(f.state, PSPGfxFwType::RS64_PFP_P1) == nullptr);
    CHECK(fw_loader_find(f.state, PSPGfxFwType::RS64_ME_P1) == nullptr);
    CHECK(fw_loader_find(f.state, PSPGfxFwType::RS64_MEC_P2) == nullptr);
}

void missing_files() {
    for (FwId id : requiredFiles) {
        for (unsigned kind = 0; kind < 3; ++kind) {
            Fixture f;
            active = &f;
            if (kind == 0) f.absent[Fixture::index(id)] = true;
            if (kind == 1) f.blobs[Fixture::index(id)].data = nullptr;
            if (kind == 2) f.blobs[Fixture::index(id)].size = 0;
            f.rejected(kIOReturnNotFound);
        }
    }
    for (FwId kept : requiredFiles) {
        Fixture f;
        active = &f;
        for (FwId id : requiredFiles) f.absent[Fixture::index(id)] = id != kept;
        f.rejected(kIOReturnNotFound);
    }
}

void malformed_files() {
    for (FwId id : requiredFiles) {
        for (unsigned kind = 0; kind < 2; ++kind) {
            Fixture f;
            active = &f;
            if (kind == 0) f.blobs[Fixture::index(id)].size = sizeof(common_firmware_header) - 1;
            else std::memset(f.bytes[Fixture::index(id)], 0, sizeof(common_firmware_header));
            f.rejected(kIOReturnBadArgument);
        }
    }
    for (FwId id : {FwId::SMU, FwId::SDMA}) {
        Fixture f;
        active = &f;
        f.edit<common_firmware_header>(id, [](auto &h) {
            h.ucode_array_offset_bytes = 0xffffffffu;
        });
        f.rejected(kIOReturnBadArgument);
    }
}

void partial_imu() {
    for (unsigned part = 0; part < 2; ++part) {
        for (bool outOfBounds : {false, true}) {
            Fixture f;
            active = &f;
            f.edit<imu_firmware_header_v1_0>(FwId::GC_IMU, [=](auto &h) {
                const uint32_t bad = outOfBounds ? 0xffffffffu : 0;
                if (part == 0) h.imu_iram_ucode_size_bytes = bad;
                else h.imu_dram_ucode_size_bytes = bad;
            });
            f.rejected(kIOReturnBadArgument);
        }
    }
}

void partial_rs64() {
    for (FwId id : {FwId::GC_PFP, FwId::GC_ME, FwId::GC_MEC}) {
        for (unsigned part = 0; part < 2; ++part) {
            for (bool outOfBounds : {false, true}) {
                Fixture f;
                active = &f;
                f.edit<gfx_firmware_header_v2_0>(id, [=](auto &h) {
                    const uint32_t bad = outOfBounds ? 0xffffffffu : 0;
                    if (part == 0) h.ucode_size_bytes = bad;
                    else h.data_size_bytes = bad;
                });
                f.rejected(kIOReturnBadArgument);
            }
        }
    }
}

void partial_mes() {
    for (unsigned part = 0; part < 2; ++part) {
        for (bool outOfBounds : {false, true}) {
            Fixture f;
            active = &f;
            f.edit<mes_firmware_header_v1_0>(FwId::GC_UNI_MES, [=](auto &h) {
                const uint32_t bad = outOfBounds ? 0xffffffffu : 0;
                if (part == 0) h.mes_ucode_size_bytes = bad;
                else h.mes_ucode_data_size_bytes = bad;
            });
            f.rejected(kIOReturnBadArgument);
        }
    }
}

void rlc_requires_g() {
    for (bool outOfBounds : {false, true}) {
        Fixture f;
        active = &f;
        f.edit<rlc_firmware_header_v2_4>(FwId::GC_RLC, [=](auto &h) {
            h.v2_3.v2_2.v2_1.v2_0.header.ucode_size_bytes = outOfBounds ? 0xffffffffu : 0;
            h.global_tap_delays_ucode_size_bytes = 4;
            h.global_tap_delays_ucode_offset_bytes = sizeof(h);
        });
        f.rejected(kIOReturnBadArgument);
    }
}

void optional_rlc() {
    for (uint16_t minor = 0; minor <= 4; ++minor) {
        Fixture f;
        active = &f;
        const uint32_t headerSizes[] = {
            sizeof(rlc_firmware_header_v2_0), sizeof(rlc_firmware_header_v2_1),
            sizeof(rlc_firmware_header_v2_2), sizeof(rlc_firmware_header_v2_3),
            sizeof(rlc_firmware_header_v2_4),
        };
        const uint32_t headerSize = headerSizes[minor];
        f.edit<common_firmware_header>(FwId::GC_RLC, [=](auto &h) {
            h.header_version_minor = minor;
            h.size_bytes = headerSize + 8;
            h.header_size_bytes = headerSize;
            h.ucode_array_offset_bytes = headerSize;
        });
        f.blobs[Fixture::index(FwId::GC_RLC)].size = headerSize + 8;
        CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
        CHECK(f.state.rlcPresent);
        CHECK(fw_loader_find(f.state, PSPGfxFwType::RLC_G) != nullptr);
        CHECK(fw_loader_find(f.state, PSPGfxFwType::RLC_IRAM) == nullptr);
        CHECK(fw_loader_find(f.state, PSPGfxFwType::GLOBAL_TAP_DELAYS) == nullptr);
        CHECK(f.stageCalls == 0);
    }
    Fixture f;
    active = &f;
    f.edit<rlc_firmware_header_v2_4>(FwId::GC_RLC, [](auto &h) {
        h.global_tap_delays_ucode_size_bytes = 4;
        h.global_tap_delays_ucode_offset_bytes = sizeof(h);
    });
    CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
    CHECK(fw_loader_find(f.state, PSPGfxFwType::GLOBAL_TAP_DELAYS) != nullptr);
    CHECK(fw_loader_find(f.state, PSPGfxFwType::RLC_G) != nullptr);
}

void reuse() {
    Fixture f;
    active = &f;
    CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
    auto loader = fw_loader_make(f.state);
    uint64_t bus = 0;
    uint32_t size = 0;
    CHECK(loader.get_payload(PSPGfxFwType::SMU, bus, size) == kIOReturnSuccess);
    f.absent[Fixture::index(FwId::SMU)] = true;
    f.rejected(kIOReturnNotFound);
    for (FwId id : requiredFiles) f.absent[Fixture::index(id)] = true;
    f.rejected(kIOReturnNotFound);
    for (FwId id : requiredFiles) f.absent[Fixture::index(id)] = false;
    CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
    CHECK(f.psp.fwBufBumpOffset == 0);
    const auto *entry = fw_loader_find(f.state, PSPGfxFwType::SMU);
    CHECK(entry && !entry->staged && entry->mc == 0);
    const unsigned calls = f.stageCalls;
    CHECK(loader.get_payload(PSPGfxFwType::SMU, bus, size) == kIOReturnSuccess);
    CHECK(f.stageCalls == calls + 1 && bus == stageBase);
}

void stage_failure_retry() {
    Fixture f;
    active = &f;
    CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
    auto loader = fw_loader_make(f.state);
    f.stageResult = kIOReturnIOError;
    uint64_t bus = 123;
    uint32_t size = 456;
    CHECK(loader.get_payload(PSPGfxFwType::IMU_D, bus, size) == kIOReturnIOError);
    CHECK(bus == 123 && size == 456);
    const auto *entry = fw_loader_find(f.state, PSPGfxFwType::IMU_D);
    CHECK(entry && !entry->staged);
    f.stageResult = kIOReturnSuccess;
    CHECK(loader.get_payload(PSPGfxFwType::IMU_D, bus, size) == kIOReturnSuccess);
    CHECK(f.stageCalls == 2 && bus == stageBase && size == 4);
}

void optional_dmub() {
    Fixture f;
    active = &f;
    CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
    CHECK(!f.state.dmubPresent);
    constexpr uint32_t offset = 0x100;
    constexpr uint32_t signedBytes = 0x300;
    uint8_t image[offset + signedBytes] {};
    dmcub_firmware_header_v1_0 wrapper {};
    wrapper.header = Fixture::common<decltype(wrapper)>(1);
    wrapper.header.ip_version_major = 4;
    wrapper.header.size_bytes = sizeof(image);
    wrapper.header.ucode_array_offset_bytes = offset;
    wrapper.header.ucode_size_bytes = wrapper.inst_const_bytes = signedBytes;
    std::memcpy(image, &wrapper, sizeof(wrapper));
    f.blobs[Fixture::index(FwId::DCN_DMUB)] = {image, sizeof(image), "synthetic-dmub", FwId::DCN_DMUB};
    CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
    CHECK(f.state.dmubPresent && f.stageCalls == 0);
    auto loader = fw_loader_make(f.state);
    uint64_t bus = 0;
    uint32_t size = 0;
    CHECK(loader.get_payload(PSPGfxFwType::DMUB, bus, size) == kIOReturnSuccess);
    CHECK(bus == stageBase && size == signedBytes && f.stagedBytes == image + offset);

    const auto reject = [&](auto corrupt) {
        auto bad = wrapper;
        corrupt(bad);
        std::memcpy(image, &bad, sizeof(bad));
        CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
        CHECK(!f.state.dmubPresent);
        CHECK(loader.get_payload(PSPGfxFwType::DMUB, bus, size) == kIOReturnUnsupported);
        CHECK(f.stageCalls == 1);
    };
    reject([](auto &h) { ++h.header.header_version_minor; });
    reject([](auto &h) { ++h.header.ip_version_major; });
    reject([](auto &h) { --h.header.header_size_bytes; });
    reject([](auto &h) { h.header.header_size_bytes = h.header.ucode_array_offset_bytes + 1; });
    reject([](auto &h) { h.header.ucode_array_offset_bytes = 0; });
    reject([](auto &h) { --h.header.size_bytes; });
    reject([](auto &h) { --h.header.ucode_size_bytes; });
    reject([](auto &h) { h.inst_const_bytes = 0xfffffffcu; });
    reject([](auto &h) { h.bss_data_bytes = 4; });
    reject([](auto &h) {
        h.header.ucode_size_bytes = h.inst_const_bytes = 512;
        h.header.ucode_array_offset_bytes = h.header.size_bytes - h.inst_const_bytes;
    });
}
void navi48_sos_container() {
    struct PspRegs : rdna4::HwAccess {
        uint32_t regReadIp(uint16_t, uint8_t, uint8_t, uint32_t reg) override {
            if (reg == 0x0554 || reg == 0x0475 || reg == 0x04c7) return 0x8000;
            if (reg == 0x0555) return 0x82ff;
            return 0x80000000u;
        }
        bool regWriteIp(uint16_t, uint8_t, uint8_t, uint32_t, uint32_t) override { return false; }
        bool vramWrite(uint64_t, const void *, size_t) override { return false; }
        bool vramMemset(uint64_t, uint8_t, size_t) override { return false; }
    } regs;
    rdna4::PspLoader psp(regs);
    constexpr unsigned entries = 11, payloadOffset = 256;
    uint8_t image[payloadOffset + entries * 4] {};
    const auto put32 = [&](unsigned offset, uint32_t value) { std::memcpy(image + offset, &value, sizeof(value)); };
    put32(0, sizeof(image));
    put32(4, payloadOffset);
    put32(8, 2);
    put32(12, 14);
    put32(16, 0x003a0e14);
    put32(20, entries * 4);
    put32(24, payloadOffset);
    put32(32, entries);
    for (unsigned index = 0; index < entries; ++index) {
        const unsigned offset = 36 + index * 16;
        put32(offset, index + 1);
        put32(offset + 4, index == 0 ? 0x003a0e14 : index + 1);
        put32(offset + 8, index * 4);
        put32(offset + 12, 4);
    }
    CHECK(psp.parseContainer(image, sizeof(image)));
    const rdna4::SubBin components[] = {psp.sos, psp.sys, psp.kdb, psp.toc, psp.spl, psp.rl,
                                      psp.soc, psp.intf, psp.dbg, psp.ras, psp.ipkey};
    for (unsigned index = 0; index < entries; ++index)
        CHECK(components[index].size == 4 && components[index].data == image + payloadOffset + index * 4);
    CHECK(!psp.spdm.present() && psp.sosVersion() == 0x003a0e14);
    CHECK(psp.setFwPriOffset(2u << 20) && psp.preflight() && psp.fwPriMC() == 0x8000200000ull);
    CHECK(!psp.parseContainer(image, sizeof(image) - 1));

    // Verify PSP v2.1 container (major=2, minor=1, descriptors at +40) + loadAll() chain:
    // HAD_DRV (0x000C0000) must load, SOS must poll C2PMSG_81 instead of C2PMSG_35,
    // and trimmed zeroing must stay well below 1 MiB per component.
    struct PspChainHw : rdna4::HwAccess {
        uint32_t cmds[16] {};
        unsigned cmdCount = 0;
        size_t totalMemsetBytes = 0;
        bool sosBooted = false;
        uint32_t regReadIp(uint16_t, uint8_t, uint8_t, uint32_t reg) override {
            if (reg == 0x0554) return 0x8000;
            if (reg == 0x0555) return 0x82ff;
            if (reg == 0x0091) return sosBooted ? 0x00000001u : 0u;
            if (reg == 0x0063) return sosBooted ? 0u : 0x80000000u; // BL busy/gone after SOS boots
            return 0u;
        }
        bool regWriteIp(uint16_t, uint8_t, uint8_t, uint32_t reg, uint32_t val) override {
            if (reg == 0x0063 && cmdCount < 16) {
                cmds[cmdCount++] = val;
                if (val == 0x00020000u) sosBooted = true;
            }
            return true;
        }
        bool vramWrite(uint64_t, const void *, size_t) override { return true; }
        bool vramMemset(uint64_t, uint8_t, size_t len) override {
            totalMemsetBytes += len;
            return true;
        }
    } chainHw;
    rdna4::PspLoader psp21(chainHw);
    uint8_t img21[payloadOffset + entries * 4] {};
    const auto put16_21 = [&](unsigned offset, uint16_t value) { std::memcpy(img21 + offset, &value, sizeof(value)); };
    const auto put32_21 = [&](unsigned offset, uint32_t value) { std::memcpy(img21 + offset, &value, sizeof(value)); };
    put32_21(0, sizeof(img21));
    put32_21(4, payloadOffset);
    put16_21(8, 2);
    put16_21(10, 1); // v2.1 -> descriptors at +40
    put32_21(12, 14);
    put32_21(16, 0x003a0e15);
    put32_21(20, entries * 4);
    put32_21(24, payloadOffset);
    put32_21(32, entries);
    put32_21(36, 0); // aux index
    for (unsigned index = 0; index < entries; ++index) {
        const unsigned offset = 40 + index * 16;
        put32_21(offset, index + 1);
        put32_21(offset + 4, index == 0 ? 0x003a0e15 : index + 1);
        put32_21(offset + 8, index * 4);
        put32_21(offset + 12, 4);
    }
    CHECK(psp21.parseContainer(img21, sizeof(img21)));
    CHECK(psp21.sosVersion() == 0x003a0e15);
    CHECK(psp21.setFwPriOffset(2u << 20) && psp21.loadAll());
    CHECK(chainHw.cmdCount == 9);
    CHECK(chainHw.cmds[5] == 0x000C0000u); // HAD_DRV loaded between INTF and RAS
    CHECK(chainHw.cmds[8] == 0x00020000u); // SOS loaded last and verified via C2PMSG_81
    CHECK(chainHw.totalMemsetBytes == 9u * 4096u); // trimmed 4 KiB per 4-byte component (not 9 MiB)
}

void vcn_firmware_header() {
    Fixture fixture;
    auto header = Fixture::common<common_firmware_header>(1);
    header.ip_version_major = 5;
    header.ucode_version = 0x0910d021;
    fixture.store(FwId::VCN, header);
    const auto &blob = fixture.blobs[Fixture::index(FwId::VCN)];
    VcnFirmware firmware {};
    CHECK(vcn_firmware_parse(blob.data, blob.size, firmware));
    CHECK(firmware.version == header.ucode_version &&
          firmware.payload == blob.data + sizeof(header) && firmware.size == header.ucode_size_bytes);

    header.ucode_size_bytes++;
    std::memcpy(fixture.bytes[Fixture::index(FwId::VCN)], &header, sizeof(header));
    CHECK(!vcn_firmware_parse(blob.data, blob.size, firmware) && !firmware.payload);
    header.ucode_size_bytes--;
    header.ucode_array_offset_bytes = sizeof(header) - 4;
    std::memcpy(fixture.bytes[Fixture::index(FwId::VCN)], &header, sizeof(header));
    CHECK(!vcn_firmware_parse(blob.data, blob.size, firmware));
}

void optional_vcn_payloads() {
    Fixture fixture;
    active = &fixture;
    fixture.dev.vcnDiscovery.activeMask = 2;
    auto loader = fw_loader_make(fixture.state);
    uint64_t bus = 0;
    uint32_t size = 0;
    CHECK(fw_loader_prepare(fixture.dev, fixture.psp, fixture.state) == kIOReturnSuccess);
    CHECK(loader.get_payload(58, bus, size) == kIOReturnUnsupported);

    auto header = Fixture::common<common_firmware_header>(1);
    header.ip_version_major = 5;
    header.ucode_version = 0x0910d021;
    fixture.store(FwId::VCN, header);
    CHECK(fw_loader_prepare(fixture.dev, fixture.psp, fixture.state) == kIOReturnSuccess);
    CHECK(fixture.state.vcnVersion == 0x0910d021 && fixture.stageCalls == 0);
    CHECK(loader.get_payload(13, bus, size) == kIOReturnUnsupported);
    CHECK(loader.get_payload(58, bus, size) == kIOReturnSuccess && size == 8);
    CHECK(bus == stageBase && fixture.stagedBytes == fixture.bytes[Fixture::index(FwId::VCN)] + sizeof(header));

    fixture.edit<common_firmware_header>(FwId::VCN, [](auto &bad) { bad.ucode_size_bytes = 12; });
    CHECK(fw_loader_prepare(fixture.dev, fixture.psp, fixture.state) == kIOReturnSuccess);
    CHECK(fixture.state.vcnVersion == 0 && loader.get_payload(58, bus, size) == kIOReturnUnsupported);
}

void fw_status_bringup_gate() {
    using garnet_fw::FwLoadStatus;
    using garnet_fw::fw_status_blocks_bringup;
    const FwLoadStatus allStatuses[] = {
        FwLoadStatus::NotLoaded,
        FwLoadStatus::ReadyEmbedded,
        FwLoadStatus::ReadyExternal,
        FwLoadStatus::NoChipSelected,
        FwLoadStatus::ManifestIncomplete,
        FwLoadStatus::DirMissing,
        FwLoadStatus::DirBadAttrs,
        FwLoadStatus::BlobBadPath,
        FwLoadStatus::BlobMissing,
        FwLoadStatus::BlobSymlink,
        FwLoadStatus::BlobBadAttrs,
        FwLoadStatus::BlobSizeMismatch,
        FwLoadStatus::BlobAllocFailed,
        FwLoadStatus::BlobReadFailed,
        FwLoadStatus::BlobHashMismatch,
    };
    for (FwLoadStatus st : allStatuses) {
        const bool expectedBlock =
            (st != FwLoadStatus::ReadyEmbedded && st != FwLoadStatus::ReadyExternal);
        CHECK(fw_status_blocks_bringup(st) == expectedBlock);
    }
}

void optional_psp_ta() {
    auto writeLe32 = [](uint8_t *p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); };
    auto writeLe16 = [](uint8_t *p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); };

    // 1. Absent PSP_TA leaves GPU boot intact and psp.ta_fw_blob null (fail-closed).
    {
        Fixture f;
        active = &f;
        f.absent[Fixture::index(FwId::PSP_TA)] = true;
        CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
        CHECK(!f.state.pspTaPresent && !f.state.pspTaHdcpPresent && !f.state.pspTaDtmPresent);
        CHECK(f.psp.ta_fw_blob == nullptr && f.psp.ta_fw_blob_size == 0ull);
    }

    // 2. Corrupt / unsigned PSP_TA fails closed without blocking GPU bringup.
    {
        Fixture f;
        active = &f;
        uint8_t junk[128] {};
        f.blobs[Fixture::index(FwId::PSP_TA)] = { junk, sizeof(junk), "bad_ta", FwId::PSP_TA };
        f.absent[Fixture::index(FwId::PSP_TA)] = false;
        CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
        CHECK(!f.state.pspTaPresent && f.psp.ta_fw_blob == nullptr && f.psp.ta_fw_blob_size == 0ull);
    }

    // 3. Valid signed ta_firmware_header_v2_0 container with HDCP (4) + DTM (5) binds psp.ta_fw_blob.
    {
        constexpr uint32_t kUcodeOff = 256u;
        constexpr uint32_t kSubSize  = 576u; // 256 B hdr + 64 B body + 256 B sig
        constexpr uint32_t kTotal    = kUcodeOff + 2u * kSubSize;
        uint8_t taImg[kTotal] {};
        writeLe32(taImg + 0u, kTotal);
        writeLe32(taImg + 4u, 36u);
        writeLe16(taImg + 8u, 2u);
        writeLe16(taImg + 10u, 0u);
        writeLe16(taImg + 12u, 14u);
        writeLe16(taImg + 14u, 0u);
        writeLe32(taImg + 20u, 2u * kSubSize);
        writeLe32(taImg + 24u, kUcodeOff);
        writeLe32(taImg + 32u, 2u); // 2 TOC entries

        // Entry 0: HDCP (type 4)
        writeLe32(taImg + 36u + 0u, static_cast<uint32_t>(psp_ta::TaFwType::Hdcp));
        writeLe32(taImg + 36u + 4u, 0x17000053u);
        writeLe32(taImg + 36u + 8u, 0u);
        writeLe32(taImg + 36u + 12u, kSubSize);

        // Entry 1: DTM (type 5)
        writeLe32(taImg + 52u + 0u, static_cast<uint32_t>(psp_ta::TaFwType::Dtm));
        writeLe32(taImg + 52u + 4u, 0x1200001Fu);
        writeLe32(taImg + 52u + 8u, kSubSize);
        writeLe32(taImg + 52u + 12u, kSubSize);

        for (uint32_t e = 0u; e < 2u; ++e) {
            uint8_t *sub = taImg + kUcodeOff + e * kSubSize;
            writeLe32(sub + psp_ta::kPspSignedMagicOff, psp_ta::kPspSignedMagicPs1);
            writeLe32(sub + psp_ta::kPspSignedSizeOff, 64u);
            writeLe32(sub + psp_ta::kPspSignedFlagOff, 1u);
        }

        Fixture f;
        active = &f;
        f.blobs[Fixture::index(FwId::PSP_TA)] = { taImg, sizeof(taImg), "psp_ta", FwId::PSP_TA };
        f.absent[Fixture::index(FwId::PSP_TA)] = false;
        CHECK(fw_loader_prepare(f.dev, f.psp, f.state) == kIOReturnSuccess);
        CHECK(f.state.pspTaPresent && f.state.pspTaHdcpPresent && f.state.pspTaDtmPresent);
        CHECK(f.state.pspTaHdcpVersion == 0x17000053u);
        CHECK(f.state.pspTaDtmVersion == 0x1200001Fu);
        CHECK(f.psp.ta_fw_blob == taImg && f.psp.ta_fw_blob_size == sizeof(taImg));
    }
}
} // namespace

namespace amdgpu {
const FwBlob *fw_get(FwId id) {
    const size_t i = Fixture::index(id);
    return active->absent[i] ? nullptr : &active->blobs[i];
}

kern_return_t psp_fw_buf_stage(DeviceContext &dev, PSPContext &psp,
                               const void *bytes, uint32_t size, uint64_t *out) {
    CHECK(&dev == &active->dev && &psp == &active->psp);
    ++active->stageCalls;
    active->stagedBytes = bytes;
    active->stagedSize = size;
    if (active->stageResult != kIOReturnSuccess) return active->stageResult;
    *out = stageBase + psp.fwBufBumpOffset;
    psp.fwBufBumpOffset += 0x1000;
    return kIOReturnSuccess;
}

void rdna4_logf(const char *, ...) {}
} // namespace amdgpu

int main(int argc, char **argv) {
    struct Test { const char *name; void (*run)(); };
    const Test tests[] = {
        {"valid_and_lazy_stage", valid_and_lazy_stage},
        {"missing_files", missing_files}, {"malformed_files", malformed_files},
        {"partial_imu", partial_imu}, {"partial_rs64", partial_rs64},
        {"partial_mes", partial_mes}, {"rlc_requires_g", rlc_requires_g},
        {"optional_rlc", optional_rlc}, {"reuse", reuse},
        {"stage_failure_retry", stage_failure_retry},
        {"optional_dmub", optional_dmub},
        {"navi48_sos_container", navi48_sos_container},
        {"vcn_firmware_header", vcn_firmware_header},
        {"optional_vcn_payloads", optional_vcn_payloads},
        {"fw_status_bringup_gate", fw_status_bringup_gate},
        {"optional_psp_ta", optional_psp_ta},
    };
    unsigned ran = 0;
    for (const Test &test : tests) {
        if (argc > 1 && std::strcmp(argv[1], test.name) != 0) continue;
        scenario = test.name;
        const unsigned before = failures;
        test.run();
        std::printf("%s %s\n", before == failures ? "PASS" : "FAIL", test.name);
        ++ran;
    }
    std::printf("%u scenarios, %u failed checks\n", ran, failures);
    return ran && !failures ? 0 : 1;
}
