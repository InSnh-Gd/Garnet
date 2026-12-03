// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Freestanding PSP SOS v2.0/v2.1 container parser and bootloader loader.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna4 {

struct HwAccess {
    /* Non-virtual dtor + default methods avoid __ZdlPv / ___cxa_pure_virtual in XNU kexts. */
    ~HwAccess() = default;
    virtual uint32_t regReadIp(uint16_t hwId, uint8_t instance, uint8_t seg, uint32_t reg) {
        (void)hwId; (void)instance; (void)seg; (void)reg; return 0u;
    }
    virtual bool     regWriteIp(uint16_t hwId, uint8_t instance, uint8_t seg, uint32_t reg, uint32_t val) {
        (void)hwId; (void)instance; (void)seg; (void)reg; (void)val; return false;
    }
    virtual bool     vramWrite(uint64_t vramOffset, const void *src, size_t len) {
        (void)vramOffset; (void)src; (void)len; return false;
    }
    virtual bool     vramMemset(uint64_t vramOffset, uint8_t val, size_t len) {
        (void)vramOffset; (void)val; (void)len; return false;
    }
    virtual void     delayUs(uint32_t us) { (void)us; }
    virtual void     log(const char *fmt, ...) { (void)fmt; }
};

struct SubBin {
    const uint8_t *data    = nullptr;
    uint32_t       size    = 0;
    uint32_t       version = 0;

    bool present() const { return data != nullptr && size != 0u; }
};

class PspLoader {
public:
    explicit PspLoader(HwAccess &hw);

    bool parseContainer(const uint8_t *image, size_t length);
    bool setFwPriOffset(uint64_t vramOffset);
    bool preflight();
    bool loadPreSos();
    bool loadSos();
    bool loadAll();
    bool isSosAlive();

    uint64_t fwPriMC() const { return mFwPriMc; }
    uint64_t fwPriOffset() const { return mFwPriOffset; }
    uint32_t sosVersion() const { return mSosVersion; }

    SubBin sos {};
    SubBin sys {};
    SubBin kdb {};
    SubBin toc {};
    SubBin spl {};
    SubBin rl {};
    SubBin soc {};
    SubBin intf {};
    SubBin dbg {};
    SubBin ras {};
    SubBin ipkey {};
    SubBin spdm {};

private:
    bool loadComponent(const SubBin &bin, uint32_t blCmd, const char *name);
    bool waitBootloaderReady(uint32_t timeoutMs, uint32_t *outStatus = nullptr);
    void clearBins();

    HwAccess &mHw;
    uint64_t  mFbBaseMc       = 0;
    uint64_t  mFwPriOffset    = 0;
    uint64_t  mFwPriMc        = 0;
    uint32_t  mSosVersion     = 0;
    uint32_t  mPrevStagedSize = 0;
};

} // namespace rdna4
