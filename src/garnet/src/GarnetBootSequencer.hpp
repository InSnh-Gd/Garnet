#ifndef GarnetBootSequencer_hpp
#define GarnetBootSequencer_hpp

#include <stdint.h>
#include "amd/garnet_boot_seq_pure.h"

class GarnetDriver;

void garnet_boot_hold(GarnetDriver *d);          // start(): adjustBusy(1) + 15 s cap, right before registerService()
void garnet_boot_run(GarnetDriver *d);           // start(): after "start: ready"; spawn failure releases hold
void garnet_boot_cancel(GarnetDriver *d);        // stop()/willTerminate(): Stopped, wake, <= 1 s wait, release_once, cancel cap
bool garnet_boot_linking(void);                  // link_admits(state, holdHeld)
bool garnet_boot_accel_unavailable(void);        // true once sequencer finishes non-Armed (SKIPPED/FAILED/TIMEOUT)
void garnet_boot_on_primary_fb_ready(void);      // from GarnetDriver::registerPrimaryFramebuffer()
void garnet_boot_on_accel_started(bool ok);      // from op_trace(GARNET_TR_STARTED)
void garnet_boot_note_pre_register(garnetboot::Reason failReason, uint64_t msArm, uint32_t pipes);

#endif /* GarnetBootSequencer_hpp */
