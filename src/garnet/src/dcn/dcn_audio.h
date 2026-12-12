// dcn_audio.h: Kernel runtime controller and IORegistry telemetry publisher for
// DCN 4.01 DP/HDMI display audio (default ON; `garnet-audio=0` disables).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "dcn_audio_pure.h"

class IOService;

namespace rdna4dcn {

struct AudioRuntimeState {
	bool gateEnabled { false };
	bool active { false };
	bool azaliaProgrammed { false };
	bool hasOverride { false };
	bool requestedValid { false };
	uint32_t endpoint { 0u };
	uint32_t dig { 0u };
	uint32_t sampleRateHz { 0u };
	uint8_t overrideChannels { 0u };
	uint32_t overrideRateHz { 0u };
	uint32_t requestedRateHz { 0u };
	uint32_t requestedChannels { 0u };
	uint32_t requestedEndpoint { 0xFFFFFFFFu };
	uint32_t acrN { 0u };
	uint32_t acrCts { 0u };
	uint32_t dpAudN { 0u };
	rdna4audio::EdidAudioCaps caps {};
	rdna4audio::EldPacket eld {};
	rdna4audio::LiveAudioKey liveKey {};
	char stateText[96] { "off" };
};

// Parse EDID audio capabilities, build HDA ELD v2 packet, and refresh IORegistry properties.
void audioRefreshCapabilities(IOService *fb, AudioRuntimeState &st,
                              const uint8_t *edid, size_t edidLen,
                              const rdna4aux::ActiveOutput &out);

// Program DCN 4.01 audio hardware when `garnet-audio` is enabled (default) and
// the output supports audio. `overrideCfg` lets the HDA rate-reprogram message
// replace the default 48 kHz/EDID-derived format while preserving ELD checks.
bool audioApply(IOService *fb, AudioRuntimeState &st,
                const rdna4audio::AudioHw &hw, const rdna4aux::ActiveOutput &out,
                uint64_t pixelClockHz, uint8_t dpLinkRateCode,
                const rdna4audio::AudioConfig *overrideCfg = nullptr);

// Cleanly disable DCN 4.01 display audio on modeset, DPMS off, sleep, or driver stop.
void audioTeardown(IOService *fb, AudioRuntimeState &st,
                   const rdna4audio::AudioHw &hw, const rdna4aux::ActiveOutput &out,
                   const char *reason);

// Publish `Garnet,AudioState`, `Garnet,AudioEndpoint`, `Garnet,AudioEld`, and rate capabilities.
void audioPublishProperties(IOService *fb, const AudioRuntimeState &st);

// Cancel and drain any queued async property-change notification for `fb` before stop().
void audioCancelPropertyNotify(IOService *fb);

}  // namespace rdna4dcn
