#ifndef GarnetAccelLink_hpp
#define GarnetAccelLink_hpp

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOService.h>
#include "GarnetMetalOps.h"

class GarnetDriver;

namespace garnet_accel_link {

const GarnetMetalOps *ops();                                      // gOps / gOpsOff by rdna4disp latch (ABI 4 both)
IOReturn offer(GarnetDriver *d);                                  // set Garnet,AccelLink on pci + async rematch
void rematch(GarnetDriver *d);                                    // async rematch on pci after KPI kext load fallback
void withdraw_offer(GarnetDriver *d);                             // remove Garnet,AccelLink on pci
IOService *accelerator();                                         // identity only (native client start check)
void hung_latched();                                              // sticky Garnet,Ready = 0 on accelerator
bool set_accel_data(const char *key, const void *b, uint32_t n);
bool set_accel_number(const char *key, uint64_t v);
bool ready();                                                     // RDNA4N_INFO_READY
bool ever_linked();                                               // fbpublish interlock
void shutdown(GarnetDriver *d);                                   // stop()

} // namespace garnet_accel_link

#endif /* GarnetAccelLink_hpp */
