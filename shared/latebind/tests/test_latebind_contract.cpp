// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host unit tests for shared/latebind/ Darwin 24/25 offset profile resolution,
// deterministic 128-bit GARNET_BUILD_UUID handshake, and BootKC 3+1 manifest
// validation.

#include "garnet_build_uuid_handshake.h"
#include "garnet_disp_offset_profile.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

namespace {

using namespace garnet::latebind;

int gPass = 0;
int gFail = 0;

void check(const char *name, bool cond) {
    if (cond) {
        ++gPass;
    } else {
        ++gFail;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

void push_le32(std::vector<uint8_t> &buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

void push_le64(std::vector<uint8_t> &buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

std::vector<uint8_t> build_macho_header(const uint8_t uuid[kUuidSize],
                                        bool includeUuid,
                                        bool includeSymtab,
                                        uint32_t symoff = 0x1000u,
                                        uint32_t nsyms = 16u,
                                        uint32_t stroff = 0x2000u,
                                        uint32_t strsize = 0x400u,
                                        bool duplicateUuid = false) {
    std::vector<uint8_t> cmds;
    uint32_t ncmds = 0u;
    if (includeUuid) {
        push_le32(cmds, kLcUuid);
        push_le32(cmds, 24u);
        for (size_t i = 0u; i < kUuidSize; ++i) cmds.push_back(uuid[i]);
        ++ncmds;
        if (duplicateUuid) {
            push_le32(cmds, kLcUuid);
            push_le32(cmds, 24u);
            for (size_t i = 0u; i < kUuidSize; ++i) cmds.push_back(uuid[i]);
            ++ncmds;
        }
    }
    if (includeSymtab) {
        push_le32(cmds, kLcSymtab);
        push_le32(cmds, 24u);
        push_le32(cmds, symoff);
        push_le32(cmds, nsyms);
        push_le32(cmds, stroff);
        push_le32(cmds, strsize);
        ++ncmds;
    }

    std::vector<uint8_t> hdr;
    push_le32(hdr, kMachMagic64);
    push_le32(hdr, kCpuTypeX86_64);
    push_le32(hdr, 3u); // cpusubtype
    push_le32(hdr, kFileTypeKextBundle);
    push_le32(hdr, ncmds);
    push_le32(hdr, static_cast<uint32_t>(cmds.size()));
    push_le32(hdr, 0u); // flags
    push_le32(hdr, 0u); // reserved
    hdr.insert(hdr.end(), cmds.begin(), cmds.end());
    return hdr;
}

struct MockSymtab {
    std::vector<uint8_t> nlist;
    std::vector<uint8_t> strtab;
    uint32_t             nsyms { 0u };

    MockSymtab() { strtab.push_back(0u); }

    void add(const char *name, uint64_t diskAddr, uint8_t ntype = 0x0Fu) {
        const uint32_t strx = static_cast<uint32_t>(strtab.size());
        const size_t len = strlen(name);
        for (size_t i = 0u; i <= len; ++i) {
            strtab.push_back(static_cast<uint8_t>(name[i]));
        }
        push_le32(nlist, strx);
        nlist.push_back(ntype);
        nlist.push_back(1u); // n_sect
        nlist.push_back(0u); // n_desc lo
        nlist.push_back(0u); // n_desc hi
        push_le64(nlist, diskAddr);
        ++nsyms;
    }

    SymtabSlice slice() const {
        SymtabSlice s {};
        s.nlistBuf = nlist.empty() ? nullptr : nlist.data();
        s.nsyms = nsyms;
        s.strBuf = strtab.empty() ? nullptr : strtab.data();
        s.strsize = static_cast<uint32_t>(strtab.size());
        return s;
    }
};

struct DarwinProfileFixture {
    DarwinKernelVersion version { 25u, 7u, 0u };
    uint64_t            slide   { 0x00200000ULL };

    uint8_t gfxUuid[kUuidSize] = {
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x57u, 0x88u,
        0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xF0u, 0x01u,
    };
    uint8_t accUuid[kUuidSize] = {
        0xA1u, 0xB2u, 0xC3u, 0xD4u, 0xE5u, 0xF6u, 0x57u, 0x18u,
        0x89u, 0x9Au, 0xABu, 0xBCu, 0xCDu, 0xDEu, 0xEFu, 0x02u,
    };

    uint64_t diskGfxBase { 0xFFFFFF7F95900000ULL };
    uint64_t diskAccBase { 0xFFFFFF7F95800000ULL };

    uint32_t fbClassSize       { 0x01D0u };
    uint32_t fbNSlots          { 350u };
    uint16_t fbEnableSlot      { 311u };
    uint16_t fbSetModeSlot     { 319u };

    uint32_t accClassSize      { 0x0DD8u };
    uint32_t accNSlots         { 350u };
    uint32_t dispMachClassSize { 0x0178u };
    uint32_t dispMachNSlots    { 284u };
    uint32_t pipeClassSize     { 0x0318u };
    uint32_t pipeNSlots        { 306u };
    uint16_t pipePerformSlot   { 277u };

    MockSymtab             gfxSym;
    MockSymtab             accSym;
    std::vector<uintptr_t> fbVt;
    std::vector<uintptr_t> accVt;
    std::vector<uintptr_t> dispMachVt;
    std::vector<uintptr_t> pipeVt;
    DispOffsetProbeInput   input {};

    void build() {
        gfxSym = MockSymtab {};
        accSym = MockSymtab {};

        const uint64_t diskGfxMeta = diskGfxBase + 0x1000ULL;
        const uint64_t diskFbVt    = diskGfxBase + 0x2000ULL;
        const uint64_t diskFbEn    = diskGfxBase + 0x4000ULL + static_cast<uint64_t>(fbEnableSlot) * 0x10ULL;
        const uint64_t diskFbSet   = diskGfxBase + 0x4000ULL + static_cast<uint64_t>(fbSetModeSlot) * 0x10ULL;

        const uint64_t diskAccMeta    = diskAccBase + 0x1000ULL;
        const uint64_t diskAccVt      = diskAccBase + 0x2000ULL;
        const uint64_t diskDispMachVt = diskAccBase + 0x3000ULL;
        const uint64_t diskPipeVt     = diskAccBase + 0x4000ULL;
        const uint64_t diskPipeTxn    = diskAccBase + 0x8000ULL + static_cast<uint64_t>(pipePerformSlot) * 0x10ULL;

        gfxSym.add(kSymIOFramebufferMeta, diskGfxMeta);
        gfxSym.add(kSymIOFramebufferVtable, diskFbVt);
        gfxSym.add(kSymIOFramebufferEnableController, diskFbEn);
        gfxSym.add(kSymIOFramebufferSetDisplayMode, diskFbSet);

        accSym.add(kSymIOGraphicsAccel2Meta, diskAccMeta);
        accSym.add(kSymIOGraphicsAccel2Vtable, diskAccVt);
        accSym.add(kSymIOAccelDisplayMachineVtable, diskDispMachVt);
        accSym.add(kSymIOAccelDisplayPipeVtable, diskPipeVt);
        accSym.add(kSymIOAccelDisplayPipePerformTxn, diskPipeTxn);

        auto fillVt = [&](std::vector<uintptr_t> &vt, uint32_t nslots, uint64_t diskSlotBase) {
            vt.assign(nslots + kVtableHeaderPtrs + 1u, 0u);
            vt[0] = 0u;
            vt[1] = 0u;
            for (uint32_t s = 0u; s < nslots; ++s) {
                vt[kVtableHeaderPtrs + s] =
                    static_cast<uintptr_t>(diskSlotBase + slide + static_cast<uint64_t>(s) * 0x10ULL);
            }
            vt[kVtableHeaderPtrs + nslots] = 0u;
        };

        fillVt(fbVt, fbNSlots, diskGfxBase + 0x4000ULL);
        fillVt(accVt, accNSlots, diskAccBase + 0x5000ULL);
        fillVt(dispMachVt, dispMachNSlots, diskAccBase + 0x6000ULL);
        fillVt(pipeVt, pipeNSlots, diskAccBase + 0x8000ULL);

        const auto gfxDiskHdr = build_macho_header(gfxUuid, true, true);
        const auto gfxLiveHdr = build_macho_header(gfxUuid, true, false);
        const auto accDiskHdr = build_macho_header(accUuid, true, true);
        const auto accLiveHdr = build_macho_header(accUuid, true, false);

        input = DispOffsetProbeInput {};
        input.darwinVersion = version;
        (void)build_uuid_proof_from_headers(gfxDiskHdr.data(), gfxDiskHdr.size(),
                                            gfxLiveHdr.data(), gfxLiveHdr.size(),
                                            input.gfxUuid);
        (void)build_uuid_proof_from_headers(accDiskHdr.data(), accDiskHdr.size(),
                                            accLiveHdr.data(), accLiveHdr.size(),
                                            input.accUuid);
        input.gfxSymtab = gfxSym.slice();
        input.accSymtab = accSym.slice();
        input.liveGfxMetaAddr = diskGfxMeta + slide;
        input.liveAccMetaAddr = diskAccMeta + slide;

        input.ioFramebuffer = { fbClassSize, diskFbVt + slide, fbVt.data() };
        input.ioGraphicsAccel2 = { accClassSize, diskAccVt + slide, accVt.data() };
        input.ioAccelDisplayMachine = { dispMachClassSize, diskDispMachVt + slide, dispMachVt.data() };
        input.ioAccelDisplayPipe = { pipeClassSize, diskPipeVt + slide, pipeVt.data() };
    }
};

void assert_profile_fail_closed(const char *label,
                                const DispOffsetResolution &res,
                                DispProfileStatus expectedStatus) {
    check(label,
          res.status == expectedStatus &&
          !res.activated &&
          res.fallback == FallbackMode::kVesaAndSsh &&
          !res.nvram_write_allowed &&
          res.fbEnableControllerOff == 0u &&
          res.pipePerformTxnOff == 0u);
}

void assert_handshake_fail_closed(const char *label,
                                  const BuildUuidHandshakeResult &res,
                                  HandshakeStatus expectedStatus,
                                  KextRole expectedFailingRole) {
    check(label,
          res.status == expectedStatus &&
          !res.accepted &&
          res.fallback == FallbackMode::kVesaAndSsh &&
          !res.nvram_write_allowed &&
          res.failingRole == expectedFailingRole);
}

void assert_manifest_fail_closed(const char *label,
                                 const BootKcManifestResult &res,
                                 BootKcManifestStatus expectedStatus) {
    check(label,
          res.status == expectedStatus &&
          !res.valid &&
          res.fallback == FallbackMode::kVesaAndSsh &&
          !res.nvram_write_allowed);
}

constexpr BuildUuid128 kSampleBuildUuid = { {
    0x3Au, 0x7Cu, 0x91u, 0x20u, 0x4Bu, 0xE2u, 0x58u, 0x1Du,
    0x94u, 0x6Fu, 0x12u, 0x88u, 0xC3u, 0x09u, 0xA4u, 0x7Eu,
} };

constexpr const char *kCleanBootKcLibs[] = {
    "com.apple.iokit.IOPCIFamily",
    "com.apple.kpi.bsd",
    "com.apple.kpi.iokit",
    "com.apple.kpi.libkern",
    "com.apple.kpi.mach",
    "com.apple.kpi.unsupported",
};

constexpr const char *kCleanUndefSyms[] = {
    "_IOLog",
    "_IOMalloc",
    "_IOFree",
    "_OSKextLoadKextWithIdentifier",
    "_PE_parse_boot_argn",
    "__ZN8OSObjectnwEm",
    "__ZN11OSMetaClass20getMetaClassWithNameEPK8OSSymbol",
};

BootKcKextManifestEntry make_clean_entry(KextRole role, const char *bundleName, const char *bundleId,
                                         bool lateBind = true) {
    BootKcKextManifestEntry e {};
    e.role = role;
    e.bundleName = bundleName;
    e.bundleId = bundleId;
    e.buildUuid = kSampleBuildUuid;
    e.bundleBuild = 30000u;
    e.minKernel = kBootKcMinKernel;
    e.maxKernel = kBootKcMaxKernel;
    e.enabled = true;
    e.osBundleRequiredRoot = true;
    e.bootkcLateBind = lateBind;
    e.declaredLibraries = kCleanBootKcLibs;
    e.declaredLibraryCount = sizeof(kCleanBootKcLibs) / sizeof(kCleanBootKcLibs[0]);
    e.undefinedSymbols = kCleanUndefSyms;
    e.undefinedSymbolCount = sizeof(kCleanUndefSyms) / sizeof(kCleanUndefSyms[0]);
    return e;
}

void test_darwin_version_and_macho_parsing() {
    DarwinKernelVersion v {};
    check("parse Darwin 24.4.0", parse_darwin_version("24.4.0", v) && v.major == 24u && v.minor == 4u && v.patch == 0u);
    check("parse Darwin 25.99.99", parse_darwin_version("25.99.99", v) && v.major == 25u && v.minor == 99u && v.patch == 99u);
    check("reject malformed version strings",
          !parse_darwin_version("", v) &&
          !parse_darwin_version("24.4", v) &&
          !parse_darwin_version("24.4.0.1", v) &&
          !parse_darwin_version("24.a.0", v) &&
          !parse_darwin_version("10000.0.0", v));

    const DispOffsetProfile *p24 = find_disp_offset_profile({ 24u, 2u, 0u });
    const DispOffsetProfile *p25 = find_disp_offset_profile({ 25u, 7u, 2u });
    check("Darwin 24.x resolves to macOS 15 profile",
          p24 != nullptr && p24->darwinMajor == 24u && strcmp(p24->profileId, "darwin24-macos15") == 0);
    check("Darwin 25.x resolves to macOS 26 profile",
          p25 != nullptr && p25->darwinMajor == 25u && strcmp(p25->profileId, "darwin25-macos26") == 0);
    check("unsupported Darwin 23 and 26 return nullptr",
          find_disp_offset_profile({ 23u, 6u, 0u }) == nullptr &&
          find_disp_offset_profile({ 26u, 0u, 0u }) == nullptr);

    const uint8_t validUuid[kUuidSize] = {
        0x22u, 0x77u, 0x71u, 0xC6u, 0xADu, 0xC2u, 0x30u, 0xC7u,
        0x84u, 0x08u, 0x26u, 0x3Fu, 0x72u, 0x3Cu, 0xF8u, 0x1Cu,
    };
    uint8_t parsed[kUuidSize] {};
    auto goodHdr = build_macho_header(validUuid, true, true, 0x1000u, 8u, 0x2000u, 0x100u);
    check("parse_macho_subimage_uuid extracts valid LC_UUID",
          parse_macho_subimage_uuid(goodHdr.data(), goodHdr.size(), parsed) == DispProfileStatus::kOk &&
          uuid_equal_ct(validUuid, parsed));

    MachoSymtabRange symRange {};
    check("parse_macho_subimage_symtab validates in-bounds LC_SYMTAB",
          parse_macho_subimage_symtab(goodHdr.data(), goodHdr.size(), 0x4000ULL, symRange) == DispProfileStatus::kOk &&
          symRange.symoff == 0x1000u && symRange.nsyms == 8u && symRange.stroff == 0x2000u && symRange.strsize == 0x100u);
    check("parse_macho_subimage_symtab rejects out-of-file LC_SYMTAB",
          parse_macho_subimage_symtab(goodHdr.data(), goodHdr.size(), 0x1050ULL, symRange) == DispProfileStatus::kInvalidMachO);

    const uint8_t zeroUuid[kUuidSize] {};
    const uint8_t ffUuid[kUuidSize] = {
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    };
    auto zeroHdr = build_macho_header(zeroUuid, true, false);
    auto ffHdr   = build_macho_header(ffUuid, true, false);
    auto noUuid  = build_macho_header(validUuid, false, true);
    auto dupUuid = build_macho_header(validUuid, true, false, 0u, 0u, 0u, 0u, /*duplicateUuid=*/true);
    check("reject all-zero LC_UUID in Mach-O header",
          parse_macho_subimage_uuid(zeroHdr.data(), zeroHdr.size(), parsed) == DispProfileStatus::kMalformedUuid);
    check("reject all-0xFF LC_UUID in Mach-O header",
          parse_macho_subimage_uuid(ffHdr.data(), ffHdr.size(), parsed) == DispProfileStatus::kMalformedUuid);
    check("reject missing LC_UUID in Mach-O header",
          parse_macho_subimage_uuid(noUuid.data(), noUuid.size(), parsed) == DispProfileStatus::kMalformedUuid);
    check("reject duplicate LC_UUID in Mach-O header",
          parse_macho_subimage_uuid(dupUuid.data(), dupUuid.size(), parsed) == DispProfileStatus::kInvalidMachO);

    auto badMagic = goodHdr;
    badMagic[0] ^= 0xFFu;
    check("reject corrupted Mach-O magic",
          parse_macho_subimage_uuid(badMagic.data(), badMagic.size(), parsed) == DispProfileStatus::kInvalidMachO);
    check("reject truncated Mach-O buffer",
          parse_macho_subimage_uuid(goodHdr.data(), 20u, parsed) == DispProfileStatus::kInvalidMachO);
}

void test_disp_offset_profile_resolution() {
    // 1. Valid Darwin 24.x (macOS 15) profile resolution with shifted slot indices.
    {
        DarwinProfileFixture fx;
        fx.version = { 24u, 4u, 0u };
        fx.slide = 0x00400000ULL;
        fx.fbNSlots = 344u;
        fx.fbEnableSlot = 305u;
        fx.fbSetModeSlot = 313u;
        fx.accNSlots = 336u;
        fx.dispMachNSlots = 272u;
        fx.pipeNSlots = 296u;
        fx.pipePerformSlot = 271u;
        fx.build();

        const DispOffsetResolution res = resolve_disp_offset_profile(fx.input);
        check("Darwin 24.x valid profile activates with live LC_UUID + LC_SYMTAB proof",
              res.status == DispProfileStatus::kOk &&
              res.activated &&
              res.fallback == FallbackMode::kNone &&
              !res.nvram_write_allowed &&
              res.profile != nullptr &&
              res.profile->darwinMajor == 24u &&
              res.kaslrSlide == fx.slide &&
              res.fbSlotEnableController == 305u &&
              res.fbSlotSetDisplayMode == 313u &&
              res.fbEnableControllerOff == 305u * 8u &&
              res.fbSetDisplayModeOff == 313u * 8u &&
              res.pipeSlotPerformTxn == 271u &&
              res.pipePerformTxnOff == 271u * 8u);
    }

    // 2. Valid Darwin 25.x (macOS 26) profile resolution.
    {
        DarwinProfileFixture fx;
        fx.version = { 25u, 7u, 2u };
        fx.slide = 0x00200000ULL;
        fx.build();

        const DispOffsetResolution res = resolve_disp_offset_profile(fx.input);
        check("Darwin 25.x valid profile activates with verified offsets",
              res.status == DispProfileStatus::kOk &&
              res.activated &&
              res.fallback == FallbackMode::kNone &&
              !res.nvram_write_allowed &&
              res.profile != nullptr &&
              res.profile->darwinMajor == 25u &&
              res.kaslrSlide == fx.slide &&
              res.fbSlotEnableController == 311u &&
              res.fbSlotSetDisplayMode == 319u &&
              res.pipeSlotPerformTxn == 277u &&
              res.pipePerformTxnOff == 277u * 8u);
    }

    // 3. Valid shifted Darwin 25.x build resolved dynamically via LC_SYMTAB (+2 slots).
    {
        DarwinProfileFixture fx;
        fx.version = { 25u, 9u, 0u };
        fx.slide = 0x00600000ULL;
        fx.pipeNSlots = 308u;
        fx.pipePerformSlot = 279u;
        fx.build();

        const DispOffsetResolution res = resolve_disp_offset_profile(fx.input);
        check("Darwin 25.x shifted build resolves performTransaction slot 279 dynamically",
              res.status == DispProfileStatus::kOk &&
              res.activated &&
              res.pipeSlotPerformTxn == 279u &&
              res.pipePerformTxnOff == 279u * 8u &&
              !res.nvram_write_allowed);
    }

    // 4. Negative controls: every mismatch fails closed to VESA+SSH with 0 NVRAM writes.
    {
        DarwinProfileFixture fx;
        fx.version = { 23u, 6u, 0u };
        fx.build();
        assert_profile_fail_closed("unsupported Darwin 23.x fails closed to VESA+SSH",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kUnsupportedDarwinVersion);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        memset(fx.input.gfxUuid.liveUuid, 0, kUuidSize);
        assert_profile_fail_closed("malformed all-zero IOGraphicsFamily live UUID fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kMalformedUuid);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.accUuid.livePresent = false;
        assert_profile_fail_closed("missing IOAcceleratorFamily2 live UUID fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kMalformedUuid);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.gfxUuid.liveUuid[15] ^= 0x01u;
        assert_profile_fail_closed("mismatched IOGraphicsFamily disk vs live LC_UUID fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kLiveUuidMismatch);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.accUuid.liveUuid[0] ^= 0x80u;
        assert_profile_fail_closed("mismatched IOAcceleratorFamily2 disk vs live LC_UUID fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kLiveUuidMismatch);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.liveAccMetaAddr += 0x1000ULL; // break dual-anchor agreement
        assert_profile_fail_closed("dual-anchor KASLR slide mismatch fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kDualAnchorSlideMismatch);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.liveGfxMetaAddr += 0x200ULL;
        fx.input.liveAccMetaAddr += 0x200ULL;
        assert_profile_fail_closed("non-page-aligned KASLR slide fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kSlideUnaligned);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.liveGfxMetaAddr = 0x00007FFF00001000ULL;
        assert_profile_fail_closed("non-canonical anchor address fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kNonCanonicalAddress);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.accSymtab = SymtabSlice {}; // missing dual-anchor / accel symtab
        assert_profile_fail_closed("missing IOAcceleratorFamily2 LC_SYMTAB fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kMissingAnchorSymbol);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        // Duplicate symbol in LC_SYMTAB must be rejected as ambiguous.
        fx.accSym.add(kSymIOAccelDisplayPipePerformTxn, fx.diskAccBase + 0x9000ULL);
        fx.input.accSymtab = fx.accSym.slice();
        assert_profile_fail_closed("ambiguous duplicate LC_SYMTAB symbol fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kMissingAnchorSymbol);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.ioAccelDisplayPipe.liveVtKernelAddr += 0x100ULL;
        assert_profile_fail_closed("live vtable address mismatch against slid __ZTV* fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kVtableAddressMismatch);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.input.ioFramebuffer.classSize = 0x01D4u; // unaligned
        assert_profile_fail_closed("unaligned IOFramebuffer class size fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kClassSizeOutOfBounds);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        fx.fbVt[1] = 0x1234u; // corrupt Itanium RTTI header slot
        assert_profile_fail_closed("corrupted Itanium vtable header fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kVtableInvalid);
    }
    {
        DarwinProfileFixture fx;
        fx.build();
        // Unterminated vtable exceeding kMaxVtableSlots (allocated to full scan bound for ASan).
        std::vector<uintptr_t> overlong(kMaxVtableSlots + kVtableHeaderPtrs + 2u, 0u);
        for (uint32_t s = 0u; s <= kMaxVtableSlots; ++s) {
            overlong[kVtableHeaderPtrs + s] =
                static_cast<uintptr_t>(fx.diskGfxBase + fx.slide + 0x4000ULL + s * 0x10ULL);
        }
        fx.input.ioFramebuffer.liveVtWithHdr = overlong.data();
        assert_profile_fail_closed("unterminated vtable exceeding max slots fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kVtableInvalid);
    }
    {
        DarwinProfileFixture fx;
        fx.fbSetModeSlot = fx.fbEnableSlot + 7u; // breaks +8 pure-virtual structural delta
        fx.build();
        assert_profile_fail_closed("broken enableController->setDisplayMode delta fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kSymbolSlotMismatch);
    }
    {
        DarwinProfileFixture fx;
        fx.pipePerformSlot = 200u; // below Darwin 25 profile slot window [260..340]
        fx.build();
        assert_profile_fail_closed("performTransaction slot outside profile window fails closed",
                                   resolve_disp_offset_profile(fx.input),
                                   DispProfileStatus::kSlotOffsetOutOfRange);
    }
}

void test_build_uuid_handshake() {
    BuildUuid128 parsed {};
    check("parse canonical RFC 4122 v5 GARNET_BUILD_UUID string",
          parse_build_uuid_str("3a7c9120-4be2-581d-946f-1288c309a47e", parsed) &&
          build_uuid_equal_ct(parsed, kSampleBuildUuid));
    check("parse uppercase RFC 4122 v5 GARNET_BUILD_UUID string",
          parse_build_uuid_str("3A7C9120-4BE2-581D-946F-1288C309A47E", parsed) &&
          build_uuid_equal_ct(parsed, kSampleBuildUuid));

    check("reject malformed GARNET_BUILD_UUID strings",
          !parse_build_uuid_str(nullptr, parsed) &&
          !parse_build_uuid_str("", parsed) &&
          !parse_build_uuid_str("00000000-0000-0000-0000-000000000000", parsed) &&
          !parse_build_uuid_str("3a7c9120-4be2-481d-946f-1288c309a47e", parsed) && // v4, not v5
          !parse_build_uuid_str("3a7c9120-4be2-581d-046f-1288c309a47e", parsed) && // bad variant
          !parse_build_uuid_str("3a7c91204be2581d946f1288c309a47e", parsed) &&     // missing hyphens
          !parse_build_uuid_str("3a7c9120-4be2-581d-946f-1288c309a47g", parsed) && // non-hex
          !parse_build_uuid_str("3a7c9120-4be2-581d-946f-1288c309a47e0", parsed)); // trailing char

    const KextBuildIdentity core    { KextRole::kGarnetCore,    kSampleBuildUuid, 1u, 30000u, true };
    const KextBuildIdentity display { KextRole::kGarnetDisplay, kSampleBuildUuid, 3u, 30000u, true };
    const KextBuildIdentity accel   { KextRole::kGarnetAccel,   kSampleBuildUuid, 6u, 30000u, true };

    const BuildUuidHandshakeResult ok =
        validate_core_display_accel_handshake(core, display, accel, 1u, 3u, 6u, true);
    check("valid GarnetCore <-> GarnetDisplay <-> GarnetAccel handshake succeeds",
          ok.status == HandshakeStatus::kOk &&
          ok.accepted &&
          ok.fallback == FallbackMode::kNone &&
          !ok.nvram_write_allowed);

    // GARNET_BUILD_UUID mismatch on GarnetDisplay -> fail-closed VESA+SSH, nvram_write_allowed == false.
    {
        KextBuildIdentity badDisplay = display;
        badDisplay.buildUuid.bytes[15] ^= 0x01u;
        assert_handshake_fail_closed(
            "GARNET_BUILD_UUID mismatch on GarnetDisplay fails closed with nvram_write_allowed==false",
            validate_core_display_accel_handshake(core, badDisplay, accel, 1u, 3u, 6u, true),
            HandshakeStatus::kBuildUuidMismatch,
            KextRole::kGarnetDisplay);
    }

    // GARNET_BUILD_UUID mismatch on GarnetAccel -> fail-closed VESA+SSH, nvram_write_allowed == false.
    {
        KextBuildIdentity badAccel = accel;
        badAccel.buildUuid.bytes[0] ^= 0x02u;
        assert_handshake_fail_closed(
            "GARNET_BUILD_UUID mismatch on GarnetAccel fails closed with nvram_write_allowed==false",
            validate_core_display_accel_handshake(core, display, badAccel, 1u, 3u, 6u, true),
            HandshakeStatus::kBuildUuidMismatch,
            KextRole::kGarnetAccel);
    }

    // Malformed all-zero UUID on GarnetCore.
    {
        KextBuildIdentity zeroCore = core;
        zeroCore.buildUuid = BuildUuid128 {};
        assert_handshake_fail_closed(
            "all-zero GARNET_BUILD_UUID on GarnetCore fails closed",
            validate_core_display_accel_handshake(zeroCore, display, accel, 1u, 3u, 6u, true),
            HandshakeStatus::kMalformedBuildUuid,
            KextRole::kGarnetCore);
    }

    // Bundle build mismatch.
    {
        KextBuildIdentity staleAccel = accel;
        staleAccel.bundleBuild = 29999u;
        assert_handshake_fail_closed(
            "bundleBuild mismatch on GarnetAccel fails closed",
            validate_core_display_accel_handshake(core, display, staleAccel, 1u, 3u, 6u, true),
            HandshakeStatus::kBundleBuildMismatch,
            KextRole::kGarnetAccel);
    }

    // ABI mismatch on GarnetDisplay.
    {
        KextBuildIdentity oldDisplay = display;
        oldDisplay.abiVersion = 2u;
        assert_handshake_fail_closed(
            "ABI mismatch on GarnetDisplay fails closed",
            validate_core_display_accel_handshake(core, oldDisplay, accel, 1u, 3u, 6u, true),
            HandshakeStatus::kAbiVersionMismatch,
            KextRole::kGarnetDisplay);
    }

    // Missing BootKC late-bind flag on GarnetAccel (prevents AuxKC/BootKC mixing).
    {
        KextBuildIdentity auxAccel = accel;
        auxAccel.bootkcLateBind = false;
        assert_handshake_fail_closed(
            "missing bootkcLateBind flag on GarnetAccel fails closed",
            validate_core_display_accel_handshake(core, display, auxAccel, 1u, 3u, 6u, true),
            HandshakeStatus::kLateBindFlagMissing,
            KextRole::kGarnetAccel);
    }

    // Swapped role rejection.
    {
        assert_handshake_fail_closed(
            "swapped GarnetDisplay/GarnetAccel roles fail closed",
            validate_core_display_accel_handshake(core, accel, display, 1u, 3u, 6u, true),
            HandshakeStatus::kInvalidRole,
            KextRole::kGarnetDisplay);
    }
}

void test_bootkc_3plus1_manifest() {
    const auto pciCompat = make_clean_entry(KextRole::kGarnetPciBarCompat, "GarnetPCIBarCompat.kext", "org.garnet.pcibarcompat", false);
    const auto core      = make_clean_entry(KextRole::kGarnetCore,         "GarnetCore.kext",         "org.garnet.core",         true);
    const auto display   = make_clean_entry(KextRole::kGarnetDisplay,      "GarnetDisplay.kext",      "org.garnet.display",      true);
    const auto accel     = make_clean_entry(KextRole::kGarnetAccel,        "GarnetAccel.kext",        "org.garnet.accel",        true);
    const auto audio     = make_clean_entry(KextRole::kGarnetAudio,        "GarnetAudio.kext",        "org.garnet.audio",        false);

    // 1. Valid 3-core BootKC manifest.
    {
        const BootKcKextManifestEntry list[] = { core, display, accel };
        const BootKcManifestResult res = validate_bootkc_3plus1_manifest(list, 3u);
        check("valid 3-core BootKC manifest passes",
              res.status == BootKcManifestStatus::kOk &&
              res.valid &&
              res.fallback == FallbackMode::kNone &&
              !res.nvram_write_allowed &&
              res.enabledKextCount == 3u &&
              !res.hasPciBarCompat &&
              !res.hasAudio);
    }

    // 2. Valid 3+1 manifest with pre-PCI GarnetPCIBarCompat first.
    {
        const BootKcKextManifestEntry list[] = { pciCompat, core, display, accel };
        const BootKcManifestResult res = validate_bootkc_3plus1_manifest(list, 4u);
        check("valid 3+1 BootKC manifest (PCIBarCompat + Core + Display + Accel) passes",
              res.status == BootKcManifestStatus::kOk &&
              res.valid &&
              !res.nvram_write_allowed &&
              res.enabledKextCount == 4u &&
              res.hasPciBarCompat &&
              !res.hasAudio);
    }

    // 3. Valid 3+1 manifest with optional GarnetAudio last.
    {
        const BootKcKextManifestEntry list[] = { core, display, accel, audio };
        const BootKcManifestResult res = validate_bootkc_3plus1_manifest(list, 4u);
        check("valid 3+1 BootKC manifest (Core + Display + Accel + Audio) passes",
              res.status == BootKcManifestStatus::kOk &&
              res.valid &&
              !res.nvram_write_allowed &&
              res.enabledKextCount == 4u &&
              !res.hasPciBarCompat &&
              res.hasAudio);
    }

    // 4. Valid 3+1 with optional GarnetAudio present but disabled.
    {
        BootKcKextManifestEntry disabledAudio = audio;
        disabledAudio.enabled = false;
        const BootKcKextManifestEntry list[] = { pciCompat, core, display, accel, disabledAudio };
        const BootKcManifestResult res = validate_bootkc_3plus1_manifest(list, 5u);
        check("disabled optional GarnetAudio entry does not block valid 3+1 manifest",
              res.status == BootKcManifestStatus::kOk &&
              res.valid &&
              res.enabledKextCount == 4u &&
              res.hasPciBarCompat &&
              !res.hasAudio);
    }

    // 5. Load-order negative controls.
    {
        const BootKcKextManifestEntry badOrder1[] = { display, core, accel };
        assert_manifest_fail_closed("GarnetDisplay before GarnetCore fails closed",
                                    validate_bootkc_3plus1_manifest(badOrder1, 3u),
                                    BootKcManifestStatus::kInvalidLoadOrder);

        const BootKcKextManifestEntry badOrder2[] = { core, accel, display };
        assert_manifest_fail_closed("GarnetAccel before GarnetDisplay fails closed",
                                    validate_bootkc_3plus1_manifest(badOrder2, 3u),
                                    BootKcManifestStatus::kInvalidLoadOrder);

        const BootKcKextManifestEntry badOrder3[] = { core, pciCompat, display, accel };
        assert_manifest_fail_closed("GarnetPCIBarCompat after GarnetCore fails closed",
                                    validate_bootkc_3plus1_manifest(badOrder3, 4u),
                                    BootKcManifestStatus::kInvalidLoadOrder);

        const BootKcKextManifestEntry badOrder4[] = { core, display, audio, accel };
        assert_manifest_fail_closed("GarnetAudio before GarnetAccel fails closed",
                                    validate_bootkc_3plus1_manifest(badOrder4, 4u),
                                    BootKcManifestStatus::kInvalidLoadOrder);
    }

    // 6. Completeness, duplicate, UUID, kernel range, and flag negative controls.
    {
        assert_manifest_fail_closed("empty manifest fails closed",
                                    validate_bootkc_3plus1_manifest(nullptr, 0u),
                                    BootKcManifestStatus::kEmptyManifest);

        const BootKcKextManifestEntry missingDisp[] = { core, accel };
        assert_manifest_fail_closed("missing GarnetDisplay core kext fails closed",
                                    validate_bootkc_3plus1_manifest(missingDisp, 2u),
                                    BootKcManifestStatus::kMissingCoreKext);

        const BootKcKextManifestEntry dupRole[] = { core, display, accel, make_clean_entry(KextRole::kGarnetAccel, "GarnetAccel2.kext", "org.garnet.accel2", true) };
        assert_manifest_fail_closed("duplicate role in manifest fails closed",
                                    validate_bootkc_3plus1_manifest(dupRole, 4u),
                                    BootKcManifestStatus::kDuplicateRole);

        BootKcKextManifestEntry mismatchedUuidAccel = accel;
        mismatchedUuidAccel.buildUuid.bytes[3] ^= 0x10u;
        const BootKcKextManifestEntry uuidMismatch[] = { core, display, mismatchedUuidAccel };
        assert_manifest_fail_closed("manifest GARNET_BUILD_UUID mismatch fails closed with nvram_write_allowed==false",
                                    validate_bootkc_3plus1_manifest(uuidMismatch, 3u),
                                    BootKcManifestStatus::kBuildUuidMismatch);

        BootKcKextManifestEntry badRange = display;
        badRange.minKernel = { 25u, 0u, 0u };
        const BootKcKextManifestEntry rangeList[] = { core, badRange, accel };
        assert_manifest_fail_closed("manifest kernel range narrower than 24.0.0..25.99.99 fails closed",
                                    validate_bootkc_3plus1_manifest(rangeList, 3u),
                                    BootKcManifestStatus::kInvalidKernelRange);

        BootKcKextManifestEntry noRoot = core;
        noRoot.osBundleRequiredRoot = false;
        const BootKcKextManifestEntry noRootList[] = { noRoot, display, accel };
        assert_manifest_fail_closed("missing OSBundleRequired=Root fails closed",
                                    validate_bootkc_3plus1_manifest(noRootList, 3u),
                                    BootKcManifestStatus::kMissingRootRequired);

        BootKcKextManifestEntry noLateBind = display;
        noLateBind.bootkcLateBind = false;
        const BootKcKextManifestEntry noLbList[] = { core, noLateBind, accel };
        assert_manifest_fail_closed("missing GarnetBootKCLateBind=true on GarnetDisplay fails closed",
                                    validate_bootkc_3plus1_manifest(noLbList, 3u),
                                    BootKcManifestStatus::kMissingLateBindFlag);
    }

    // 7. Zero-static-SysKC-library and zero-static-SysKC-symbol negative controls.
    {
        const char *badLibsGfx[] = { "com.apple.kpi.iokit", "com.apple.iokit.IOGraphicsFamily" };
        BootKcKextManifestEntry badDisp = display;
        badDisp.declaredLibraries = badLibsGfx;
        badDisp.declaredLibraryCount = 2u;
        const BootKcKextManifestEntry listGfx[] = { core, badDisp, accel };
        const BootKcManifestResult resGfx = validate_bootkc_3plus1_manifest(listGfx, 3u);
        assert_manifest_fail_closed("static IOGraphicsFamily library link fails closed",
                                    resGfx, BootKcManifestStatus::kForbiddenSysKcLibrary);
        check("forbidden library reports offending token",
              resGfx.offendingToken != nullptr &&
              strcmp(resGfx.offendingToken, "com.apple.iokit.IOGraphicsFamily") == 0);

        const char *badLibsAcc[] = { "com.apple.kpi.iokit", "com.apple.iokit.IOAcceleratorFamily2" };
        BootKcKextManifestEntry badAcc = accel;
        badAcc.declaredLibraries = badLibsAcc;
        badAcc.declaredLibraryCount = 2u;
        const BootKcKextManifestEntry listAcc[] = { core, display, badAcc };
        assert_manifest_fail_closed("static IOAcceleratorFamily2 library link fails closed",
                                    validate_bootkc_3plus1_manifest(listAcc, 3u),
                                    BootKcManifestStatus::kForbiddenSysKcLibrary);

        const char *badLibsLilu[] = { "com.apple.kpi.iokit", "as.vit9696.Lilu" };
        BootKcKextManifestEntry badCore = core;
        badCore.declaredLibraries = badLibsLilu;
        badCore.declaredLibraryCount = 2u;
        const BootKcKextManifestEntry listLilu[] = { badCore, display, accel };
        assert_manifest_fail_closed("static Lilu library dependency in BootKC kext fails closed",
                                    validate_bootkc_3plus1_manifest(listLilu, 3u),
                                    BootKcManifestStatus::kForbiddenSysKcLibrary);

        const char *leakedFbSyms[] = { "_IOLog", "__ZTV13IOFramebuffer" };
        BootKcKextManifestEntry leakDisp = display;
        leakDisp.undefinedSymbols = leakedFbSyms;
        leakDisp.undefinedSymbolCount = 2u;
        const BootKcKextManifestEntry listLeakDisp[] = { core, leakDisp, accel };
        const BootKcManifestResult resLeakDisp = validate_bootkc_3plus1_manifest(listLeakDisp, 3u);
        assert_manifest_fail_closed("leaked static IOFramebuffer symbol fails closed",
                                    resLeakDisp, BootKcManifestStatus::kLeakedStaticSysKcSymbol);
        check("leaked symbol reports offending symbol name",
              resLeakDisp.offendingToken != nullptr &&
              strcmp(resLeakDisp.offendingToken, "__ZTV13IOFramebuffer") == 0);

        const char *leakedAccSyms[] = {
            "_IOLog",
            "__ZN22IOGraphicsAccelerator225initializeConfigStructureEv",
        };
        BootKcKextManifestEntry leakAcc = accel;
        leakAcc.undefinedSymbols = leakedAccSyms;
        leakAcc.undefinedSymbolCount = 2u;
        const BootKcKextManifestEntry listLeakAcc[] = { core, display, leakAcc };
        assert_manifest_fail_closed("leaked static IOGraphicsAccelerator2 symbol fails closed",
                                    validate_bootkc_3plus1_manifest(listLeakAcc, 3u),
                                    BootKcManifestStatus::kLeakedStaticSysKcSymbol);

        const char *leakedTaskSyms[] = {
            "__ZN11IOAccelTask4initEP22IOGraphicsAccelerator2jPP16IORangeAllocator",
        };
        BootKcKextManifestEntry leakTask = accel;
        leakTask.undefinedSymbols = leakedTaskSyms;
        leakTask.undefinedSymbolCount = 1u;
        const BootKcKextManifestEntry listLeakTask[] = { core, display, leakTask };
        assert_manifest_fail_closed("leaked static IOAccelTask symbol fails closed",
                                    validate_bootkc_3plus1_manifest(listLeakTask, 3u),
                                    BootKcManifestStatus::kLeakedStaticSysKcSymbol);
    }
}

} // anonymous namespace

int main() {
    test_darwin_version_and_macho_parsing();
    test_disp_offset_profile_resolution();
    test_build_uuid_handshake();
    test_bootkc_3plus1_manifest();

    printf("test_latebind_contract: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
