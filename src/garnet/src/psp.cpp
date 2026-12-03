// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Freestanding PSP SOS v2.0/v2.1 container parser and bootloader staging.

#include "psp.hpp"

#include <string.h>

namespace rdna4 {

namespace {

constexpr uint16_t kHwIdMp0   = 255u;
constexpr uint16_t kHwIdMmhub = 34u;

constexpr uint32_t kMp0C2pMsg35 = 0x0063u;
constexpr uint32_t kMp0C2pMsg36 = 0x0064u;
constexpr uint32_t kMp0C2pMsg81 = 0x0091u;

constexpr uint32_t kMmhubFbBase = 0x0554u;
constexpr uint32_t kMmhubFbTop  = 0x0555u;

constexpr uint32_t kBlReadyBit = 0x80000000u;
constexpr uint32_t kBlErrMask  = 0x0000FFFFu;

constexpr uint32_t kFwPriAlign = 1u << 20; // 1 MiB
constexpr uint32_t kFwPriCap   = 1u << 20; // 1 MiB

// Bootloader command IDs (psp_gfx_if.h / amdgpu_ip.h)
constexpr uint32_t kCmdLoadSys      = 0x00010000u;
constexpr uint32_t kCmdLoadSos      = 0x00020000u;
constexpr uint32_t kCmdLoadKdb      = 0x00080000u;
constexpr uint32_t kCmdLoadSoc      = 0x000B0000u;
constexpr uint32_t kCmdLoadHad      = 0x000C0000u;
constexpr uint32_t kCmdLoadIntf     = 0x000D0000u;
constexpr uint32_t kCmdLoadRas      = 0x000E0000u;
constexpr uint32_t kCmdLoadIpKeyMgr = 0x000F0000u;
constexpr uint32_t kCmdLoadSpl      = 0x10000000u;

// PSP SOS v2.0/v2.1 firmware entry type IDs (amdgpu_ucode.h psp_fw_bin_type)
constexpr uint32_t kTypeSos   = 1u;
constexpr uint32_t kTypeSys   = 2u;
constexpr uint32_t kTypeKdb   = 3u;
constexpr uint32_t kTypeToc   = 4u;
constexpr uint32_t kTypeSpl   = 5u;
constexpr uint32_t kTypeRl    = 6u;
constexpr uint32_t kTypeSoc   = 7u;
constexpr uint32_t kTypeIntf  = 8u;
constexpr uint32_t kTypeDbg   = 9u;
constexpr uint32_t kTypeRas   = 10u;
constexpr uint32_t kTypeIpKey = 11u;
constexpr uint32_t kTypeSpdm  = 12u;

inline uint16_t load_le16(const uint8_t *p) {
    uint16_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t load_le32(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t align_up_4k_clamped(uint32_t sz, uint32_t cap) {
    if (sz == 0u) return 4096u;
    const uint32_t aligned = (sz + 4095u) & ~4095u;
    return (aligned == 0u || aligned > cap) ? cap : aligned;
}

} // namespace

PspLoader::PspLoader(HwAccess &hw) : mHw(hw) {}

void PspLoader::clearBins() {
    sos = {};
    sys = {};
    kdb = {};
    toc = {};
    spl = {};
    rl = {};
    soc = {};
    intf = {};
    dbg = {};
    ras = {};
    ipkey = {};
    spdm = {};
    mSosVersion = 0u;
}

bool PspLoader::parseContainer(const uint8_t *image, size_t length) {
    clearBins();
    if (!image || length < 36u) return false;

    const uint32_t totalSize    = load_le32(image + 0u);
    const uint32_t headerSize   = load_le32(image + 4u);
    const uint16_t hdrVerMajor  = load_le16(image + 8u);
    const uint16_t hdrVerMinor  = load_le16(image + 10u);
    const uint32_t ucodeSize    = load_le32(image + 20u);
    const uint32_t payloadBase  = load_le32(image + 24u);
    const uint32_t entryCount   = load_le32(image + 32u);

    // v2.0: count at +32, descriptors at +36. v2.1 adds a 4-byte aux index at +36, descriptors at +40.
    const size_t descOff = 36u + (hdrVerMinor >= 1u ? 4u : 0u);
    if (hdrVerMajor != 2u || hdrVerMinor > 1u) return false;
    if (totalSize == 0u || totalSize > length) return false;
    if (headerSize < descOff || payloadBase < descOff || payloadBase > totalSize) return false;
    if (ucodeSize > totalSize - payloadBase) return false;
    if (entryCount == 0u || entryCount > 32u) return false;

    const size_t tableEnd = descOff + static_cast<size_t>(entryCount) * 16u;
    if (tableEnd > payloadBase || tableEnd > length) return false;

    for (uint32_t i = 0u; i < entryCount; ++i) {
        const size_t off = descOff + static_cast<size_t>(i) * 16u;
        const uint32_t binType = load_le32(image + off + 0u);
        const uint32_t binVer  = load_le32(image + off + 4u);
        const uint32_t binOff  = load_le32(image + off + 8u);
        const uint32_t binSize = load_le32(image + off + 12u);

        if (binSize == 0u) continue;
        const uint64_t absOff = static_cast<uint64_t>(payloadBase) + binOff;
        if (absOff > length || binSize > length - absOff) {
            clearBins();
            return false;
        }
        SubBin sb { image + absOff, binSize, binVer };
        switch (binType) {
            case kTypeSos:   sos   = sb; mSosVersion = binVer; break;
            case kTypeSys:   sys   = sb; break;
            case kTypeKdb:   kdb   = sb; break;
            case kTypeToc:   toc   = sb; break;
            case kTypeSpl:   spl   = sb; break;
            case kTypeRl:    rl    = sb; break;
            case kTypeSoc:   soc   = sb; break;
            case kTypeIntf:  intf  = sb; break;
            case kTypeDbg:   dbg   = sb; break;
            case kTypeRas:   ras   = sb; break;
            case kTypeIpKey: ipkey = sb; break;
            case kTypeSpdm:  spdm  = sb; break;
            default: break;
        }
    }

    if (!sos.present()) {
        clearBins();
        return false;
    }
    return true;
}

bool PspLoader::setFwPriOffset(uint64_t vramOffset) {
    if ((vramOffset & (kFwPriAlign - 1u)) != 0u) return false;
    mFwPriOffset = vramOffset;
    if (mFbBaseMc != 0ull) {
        mFwPriMc = mFbBaseMc + mFwPriOffset;
    }
    return true;
}

bool PspLoader::preflight() {
    const uint32_t fbBaseReg = mHw.regReadIp(kHwIdMmhub, 0u, 0u, kMmhubFbBase);
    const uint32_t fbTopReg  = mHw.regReadIp(kHwIdMmhub, 0u, 0u, kMmhubFbTop);
    if (fbBaseReg == 0xFFFFFFFFu || fbTopReg == 0xFFFFFFFFu) return false;
    const uint64_t baseMc = static_cast<uint64_t>(fbBaseReg & 0x00FFFFFFu) << 24;
    const uint64_t topMc  = (static_cast<uint64_t>(fbTopReg & 0x00FFFFFFu) + 1ull) << 24;
    if (topMc <= baseMc) return false;
    const uint64_t vramSpan = topMc - baseMc;
    if (mFwPriOffset >= vramSpan || kFwPriCap > vramSpan - mFwPriOffset) return false;

    mFbBaseMc = baseMc;
    mFwPriMc  = baseMc + mFwPriOffset;

    const uint32_t bl = mHw.regReadIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg35);
    if (bl == 0xFFFFFFFFu || (bl & kBlReadyBit) == 0u) return false;
    return true;
}

bool PspLoader::waitBootloaderReady(uint32_t timeoutMs, uint32_t *outStatus) {
    for (uint32_t ms = 0u; ms <= timeoutMs; ++ms) {
        const uint32_t v = mHw.regReadIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg35);
        if (outStatus) *outStatus = v;
        if (v == 0xFFFFFFFFu) return false;
        if ((v & kBlReadyBit) != 0u) {
            return (v & kBlErrMask) == 0u;
        }
        if (ms < timeoutMs) mHw.delayUs(1000u);
    }
    return false;
}

bool PspLoader::loadComponent(const SubBin &bin, uint32_t blCmd, const char *name) {
    if (!bin.present()) return true;
    if (bin.size > kFwPriCap || mFwPriMc == 0ull) return false;
    if (isSosAlive()) return true;
    if (!waitBootloaderReady(5000u)) return false;

    // Zero only the span covering max(previous component, current component) rounded to 4 KiB
    // so non-ReBAR MMIO fallback avoids ~6M redundant uncached BAR5 writes.
    const uint32_t zeroLen = align_up_4k_clamped(
        bin.size > mPrevStagedSize ? bin.size : mPrevStagedSize, kFwPriCap);
    if (!mHw.vramMemset(mFwPriOffset, 0u, zeroLen)) return false;
    if (!mHw.vramWrite(mFwPriOffset, bin.data, bin.size)) return false;
    mPrevStagedSize = bin.size;

    const uint32_t lo20 = static_cast<uint32_t>(mFwPriMc >> 20);
    if (!mHw.regWriteIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg36, lo20)) return false;
    if (!mHw.regWriteIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg35, blCmd)) return false;

    uint32_t st = 0u;
    if (!waitBootloaderReady(5000u, &st)) {
        mHw.log("psp: bootloader load %s failed (C2PMSG_35=%#010x)", name, st);
        return false;
    }
    return true;
}

bool PspLoader::loadPreSos() {
    if (isSosAlive()) return true;
    if (!loadComponent(kdb,   kCmdLoadKdb,      "kdb"))      return false;
    if (!loadComponent(spl,   kCmdLoadSpl,      "spl"))      return false;
    if (!loadComponent(sys,   kCmdLoadSys,      "sys"))      return false;
    if (!loadComponent(soc,   kCmdLoadSoc,      "soc"))      return false;
    if (!loadComponent(intf,  kCmdLoadIntf,     "intf"))     return false;
    if (!loadComponent(dbg,   kCmdLoadHad,      "had"))      return false;
    if (!loadComponent(ras,   kCmdLoadRas,      "ras"))      return false;
    if (!loadComponent(ipkey, kCmdLoadIpKeyMgr, "ipkeymgr")) return false;
    return true;
}

bool PspLoader::loadSos() {
    if (isSosAlive()) return true;
    if (!sos.present() || sos.size > kFwPriCap || mFwPriMc == 0ull) return false;
    if (!waitBootloaderReady(5000u)) return false;

    const uint32_t zeroLen = align_up_4k_clamped(
        sos.size > mPrevStagedSize ? sos.size : mPrevStagedSize, kFwPriCap);
    if (!mHw.vramMemset(mFwPriOffset, 0u, zeroLen)) return false;
    if (!mHw.vramWrite(mFwPriOffset, sos.data, sos.size)) return false;
    mPrevStagedSize = sos.size;

    const uint32_t solBefore = mHw.regReadIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg81);
    const uint32_t lo20 = static_cast<uint32_t>(mFwPriMc >> 20);
    if (!mHw.regWriteIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg36, lo20)) return false;
    if (!mHw.regWriteIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg35, kCmdLoadSos)) return false;

    // Once LOAD_SOSDRV starts, SOS replaces the bootloader — poll C2PMSG_81 (sign-of-life),
    // never C2PMSG_35 bit 31.
    mHw.delayUs(20000u);
    for (uint32_t ms = 0u; ms < 5000u; ++ms) {
        const uint32_t v = mHw.regReadIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg81);
        if (v != solBefore && v != 0u && v != 0xFFFFFFFFu) {
            return true;
        }
        mHw.delayUs(1000u);
    }
    mHw.log("psp: SOS sign-of-life timeout (C2PMSG_81=%#010x C2PMSG_35=%#010x)",
            mHw.regReadIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg81),
            mHw.regReadIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg35));
    return false;
}

bool PspLoader::loadAll() {
    mPrevStagedSize = 0u;
    if (isSosAlive()) return true;
    if (!preflight()) return false;
    if (!loadPreSos()) return false;
    return loadSos();
}

bool PspLoader::isSosAlive() {
    const uint32_t v = mHw.regReadIp(kHwIdMp0, 0u, 0u, kMp0C2pMsg81);
    return v != 0u && v != 0xFFFFFFFFu;
}

} // namespace rdna4
