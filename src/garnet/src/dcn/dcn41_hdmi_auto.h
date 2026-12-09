// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_hdmi_auto.h: Automatic AtomBIOS-routed secondary DP/HDMI display
// bringup, HPD hotplug, and S3 lifecycle declarations.
#pragma once

#include <stdint.h>

#include "agdc_types.h"

class GarnetDriver;

namespace rdna4dcn {

void autoBringupSecondary(GarnetDriver *owner);
void autoSecondaryOnHpd(GarnetDriver *owner, uint32_t hpd, bool senseHigh, bool isShortPulse);
void autoSecondarySuspendForS3(GarnetDriver *owner);
void autoSecondaryResumeFromS3(GarnetDriver *owner);
bool autoSecondaryIsActive();
void autoSecondaryResetStop();
void autoSecondaryShutdown();
bool querySecondaryAgdcPortState(uint32_t displayIndex, rdna4_agdc_port_state *out);

} // namespace rdna4dcn
