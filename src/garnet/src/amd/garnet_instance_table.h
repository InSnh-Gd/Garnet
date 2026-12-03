// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Bounded per-GPU instance registry supporting up to 4 concurrent RDNA 4 GPUs
// keyed by PCI registry entry ID and device index without cross-GPU global leakage.

#pragma once

#include <stdint.h>

namespace garnet_inst {

constexpr uint32_t kMaxGarnetGpus   = 4u;
constexpr uint32_t kInvalidGpuIndex = 0xFFFFFFFFu;

enum class SlotState : uint32_t {
    Free   = 0u,
    Active = 1u,
};

struct GarnetGpuInstance {
    uint32_t    state         { static_cast<uint32_t>(SlotState::Free) };
    uint32_t    deviceIndex   { kInvalidGpuIndex };
    uint64_t    pciRegistryId { 0ull };
    uint16_t    pciVendorId   { 0u };
    uint16_t    pciDeviceId   { 0u };
    uint8_t     pciRevId      { 0u };
    uint8_t     _pad[3]       {};
    uint64_t    generation    { 0ull };

    void       *driver        { nullptr }; // GarnetDriver *
    void       *primaryFb     { nullptr }; // AMDGarnetPrimaryFramebuffer *
    void       *dcnState      { nullptr }; // rdna4dcn::DcnState *
    void       *bringupCtx    { nullptr }; // amdgpu::BringupContext *
    const void *asicInfo      { nullptr }; // const amdgpu::AsicInfo *
    void       *accelService  { nullptr }; // IOService * (GarnetAccelerator)
};

// Bounded 4-GPU instance table. Caller serializes mutations with an IOLock or mutex;
// lock-free readers may inspect published primaryIndex or use the locked wrappers.
class GarnetInstanceRegistry {
public:
    void reset() {
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            slots_[i] = GarnetGpuInstance{};
        }
        primaryDriverIdx_ = kInvalidGpuIndex;
        primaryFbIdx_     = kInvalidGpuIndex;
        nextGeneration_   = 1ull;
    }

    uint32_t findByPciRegId(uint64_t pciRegId) const {
        if (pciRegId == 0ull) return kInvalidGpuIndex;
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state == static_cast<uint32_t>(SlotState::Active) &&
                slots_[i].pciRegistryId == pciRegId) {
                return i;
            }
        }
        return kInvalidGpuIndex;
    }

    uint32_t findByDriver(const void *driver) const {
        if (!driver) return kInvalidGpuIndex;
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state == static_cast<uint32_t>(SlotState::Active) &&
                slots_[i].driver == driver) {
                return i;
            }
        }
        return kInvalidGpuIndex;
    }

    uint32_t findByPrimaryFb(const void *fb) const {
        if (!fb) return kInvalidGpuIndex;
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state == static_cast<uint32_t>(SlotState::Active) &&
                slots_[i].primaryFb == fb) {
                return i;
            }
        }
        return kInvalidGpuIndex;
    }

    uint32_t findByAccelService(const void *accel) const {
        if (!accel) return kInvalidGpuIndex;
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state == static_cast<uint32_t>(SlotState::Active) &&
                slots_[i].accelService == accel) {
                return i;
            }
        }
        return kInvalidGpuIndex;
    }

    // Claim or join a GPU slot for GarnetDriver::start(). Joins an existing slot
    // if AMDGarnetPrimaryFramebuffer already attached to the same PCI registry ID.
    bool claimDriver(uint64_t pciRegId,
                     uint16_t vendorId,
                     uint16_t deviceId,
                     uint8_t revId,
                     void *driver,
                     void *bringupCtx,
                     const void *asicInfo,
                     uint32_t *outIndex) {
        if (outIndex) *outIndex = kInvalidGpuIndex;
        if (pciRegId == 0ull || !driver) return false;
        if (findByDriver(driver) != kInvalidGpuIndex) return false;

        uint32_t slotIdx = findByPciRegId(pciRegId);
        if (slotIdx != kInvalidGpuIndex) {
            if (slots_[slotIdx].driver != nullptr) return false;
        } else {
            slotIdx = firstFreeSlot();
            if (slotIdx == kInvalidGpuIndex) return false;
            slots_[slotIdx] = GarnetGpuInstance{};
            slots_[slotIdx].state = static_cast<uint32_t>(SlotState::Active);
            slots_[slotIdx].deviceIndex = slotIdx;
            slots_[slotIdx].pciRegistryId = pciRegId;
            slots_[slotIdx].generation = nextGeneration_++;
        }

        GarnetGpuInstance &inst = slots_[slotIdx];
        inst.pciVendorId = vendorId;
        inst.pciDeviceId = deviceId;
        inst.pciRevId    = revId;
        inst.driver      = driver;
        inst.bringupCtx  = bringupCtx;
        inst.asicInfo    = asicInfo;
        recomputePrimaries();
        if (outIndex) *outIndex = slotIdx;
        return true;
    }

    // Claim or join a GPU slot for AMDGarnetPrimaryFramebuffer::start().
    bool claimPrimaryFb(uint64_t pciRegId, void *fb, uint32_t *outIndex) {
        if (outIndex) *outIndex = kInvalidGpuIndex;
        if (pciRegId == 0ull || !fb) return false;
        if (findByPrimaryFb(fb) != kInvalidGpuIndex) return false;

        uint32_t slotIdx = findByPciRegId(pciRegId);
        if (slotIdx != kInvalidGpuIndex) {
            if (slots_[slotIdx].primaryFb != nullptr) return false;
        } else {
            slotIdx = firstFreeSlot();
            if (slotIdx == kInvalidGpuIndex) return false;
            slots_[slotIdx] = GarnetGpuInstance{};
            slots_[slotIdx].state = static_cast<uint32_t>(SlotState::Active);
            slots_[slotIdx].deviceIndex = slotIdx;
            slots_[slotIdx].pciRegistryId = pciRegId;
            slots_[slotIdx].generation = nextGeneration_++;
        }

        slots_[slotIdx].primaryFb = fb;
        recomputePrimaries();
        if (outIndex) *outIndex = slotIdx;
        return true;
    }

    bool attachDcnState(uint32_t idx, void *dcnState) {
        if (idx >= kMaxGarnetGpus || slots_[idx].state != static_cast<uint32_t>(SlotState::Active)) {
            return false;
        }
        slots_[idx].dcnState = dcnState;
        return true;
    }

    bool attachAccelService(uint32_t idx, void *accelService) {
        if (idx >= kMaxGarnetGpus || slots_[idx].state != static_cast<uint32_t>(SlotState::Active)) {
            return false;
        }
        slots_[idx].accelService = accelService;
        return true;
    }

    // Release driver ownership on stop()/free(). Frees the slot completely once
    // both driver and primaryFb are detached so the slot can be cleanly reused.
    bool releaseDriver(const void *driver) {
        const uint32_t idx = findByDriver(driver);
        if (idx == kInvalidGpuIndex) return false;
        GarnetGpuInstance &inst = slots_[idx];
        inst.driver       = nullptr;
        inst.dcnState     = nullptr;
        inst.bringupCtx   = nullptr;
        inst.asicInfo     = nullptr;
        inst.accelService = nullptr;
        if (inst.primaryFb == nullptr) {
            inst = GarnetGpuInstance{};
        }
        recomputePrimaries();
        return true;
    }

    bool releasePrimaryFb(const void *fb) {
        const uint32_t idx = findByPrimaryFb(fb);
        if (idx == kInvalidGpuIndex) return false;
        GarnetGpuInstance &inst = slots_[idx];
        inst.primaryFb = nullptr;
        if (inst.driver == nullptr) {
            inst = GarnetGpuInstance{};
        }
        recomputePrimaries();
        return true;
    }

    GarnetGpuInstance *get(uint32_t idx) {
        if (idx >= kMaxGarnetGpus || slots_[idx].state != static_cast<uint32_t>(SlotState::Active)) {
            return nullptr;
        }
        return &slots_[idx];
    }

    const GarnetGpuInstance *get(uint32_t idx) const {
        if (idx >= kMaxGarnetGpus || slots_[idx].state != static_cast<uint32_t>(SlotState::Active)) {
            return nullptr;
        }
        return &slots_[idx];
    }

    void *driverAt(uint32_t idx) const {
        const GarnetGpuInstance *inst = get(idx);
        return inst ? inst->driver : nullptr;
    }

    void *primaryFbAt(uint32_t idx) const {
        const GarnetGpuInstance *inst = get(idx);
        return inst ? inst->primaryFb : nullptr;
    }

    void *driverForPciRegId(uint64_t pciRegId) const {
        const uint32_t idx = findByPciRegId(pciRegId);
        return idx != kInvalidGpuIndex ? slots_[idx].driver : nullptr;
    }

    void *primaryFbForPciRegId(uint64_t pciRegId) const {
        const uint32_t idx = findByPciRegId(pciRegId);
        return idx != kInvalidGpuIndex ? slots_[idx].primaryFb : nullptr;
    }

    uint32_t primaryDriverIndex() const { return primaryDriverIdx_; }
    uint32_t primaryFbIndex() const { return primaryFbIdx_; }

    void *primaryDriver() const {
        return primaryDriverIdx_ < kMaxGarnetGpus ? slots_[primaryDriverIdx_].driver : nullptr;
    }

    void *primaryFb() const {
        return primaryFbIdx_ < kMaxGarnetGpus ? slots_[primaryFbIdx_].primaryFb : nullptr;
    }

    uint32_t activeDriverCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state == static_cast<uint32_t>(SlotState::Active) &&
                slots_[i].driver != nullptr) {
                ++n;
            }
        }
        return n;
    }

    uint32_t occupiedSlotCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state == static_cast<uint32_t>(SlotState::Active)) {
                ++n;
            }
        }
        return n;
    }

private:
    uint32_t firstFreeSlot() const {
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state == static_cast<uint32_t>(SlotState::Free)) {
                return i;
            }
        }
        return kInvalidGpuIndex;
    }

    void recomputePrimaries() {
        primaryDriverIdx_ = kInvalidGpuIndex;
        primaryFbIdx_     = kInvalidGpuIndex;
        for (uint32_t i = 0u; i < kMaxGarnetGpus; ++i) {
            if (slots_[i].state != static_cast<uint32_t>(SlotState::Active)) continue;
            if (primaryDriverIdx_ == kInvalidGpuIndex && slots_[i].driver != nullptr) {
                primaryDriverIdx_ = i;
            }
            if (primaryFbIdx_ == kInvalidGpuIndex && slots_[i].primaryFb != nullptr) {
                primaryFbIdx_ = i;
            }
        }
    }

    GarnetGpuInstance slots_[kMaxGarnetGpus] {};
    uint32_t          primaryDriverIdx_ { kInvalidGpuIndex };
    uint32_t          primaryFbIdx_     { kInvalidGpuIndex };
    uint64_t          nextGeneration_   { 1ull };
};

} // namespace garnet_inst
