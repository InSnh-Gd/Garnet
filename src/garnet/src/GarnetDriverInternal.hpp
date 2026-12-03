//
//  GarnetDriverInternal.hpp — private internal bridge between GarnetDriver.cpp
//  and sibling core implementation modules (dcn/scanout_sdma.cpp, etc.).
//
#ifndef GarnetDriverInternal_hpp
#define GarnetDriverInternal_hpp

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <stdint.h>

class IOPCIDevice;

namespace amdgpu {
struct AsicInfo;
struct BringupContext;
}

extern IOLock *gVramMmLock;
extern IOLock *gMmIndexWindowLock;

amdgpu::BringupContext &garnet_bringup_ctx(void);
IOService *garnet_driver_pci(void);
IOService *garnet_driver_service(void);
bool garnet_probe_admit_pci(IOPCIDevice *pci, const char *who,
                            const amdgpu::AsicInfo **outAsic = nullptr,
                            uint16_t *outDevice = nullptr,
                            uint8_t *outRev = nullptr);
bool garnet_arm_boot_watchdog_once(IOService *owner);
bool garnet_park_boot_watchdog_nvram(void);
void garnet_boot_deadline_arm(uint32_t phase);
void garnet_boot_deadline_mark(uint32_t phase);
void garnet_boot_deadline_disarm(void);

uint32_t rdna4_gc_base(void);
uint32_t rdna4_reg_read32(uint32_t reg);
bool     rdna4_vram_read_mm(uint64_t vramOffset, uint32_t *dst, uint32_t dwords);
bool     rdna4_vram_write_mm(uint64_t vramOffset, const uint32_t *src, uint32_t dwords);
uint32_t rdna4_vram_apple_dest_check(uint64_t off, uint64_t len);
void     rdna4_sdmadcc_default(void);
bool     rdna4_console_region(uint64_t *off, uint64_t *len, uint32_t *w, uint32_t *h, uint32_t *rowBytes);
bool     rdna4_bar0_write_combined(void);
bool     rdna4_console_write(uint64_t consoleOff, const void *src, size_t len);

#endif /* GarnetDriverInternal_hpp */

