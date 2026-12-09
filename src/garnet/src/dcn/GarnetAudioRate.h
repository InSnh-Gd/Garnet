// GarnetAudioRate.h: kernel-internal message used by GarnetHDAU to ask the
// active framebuffer to reprogram DCN AFMT/DP timing for a new PCM rate.
#pragma once

#include <IOKit/IOMessage.h>
#include <stdint.h>

constexpr uint32_t kGarnetAudioSetRateMessage = iokit_vendor_specific_msg(0x1200);
constexpr uint32_t kGarnetAudioRateMagic = 0x47415231u; // 'GAR1'
constexpr uint32_t kGarnetAudioRateVersion = 1u;

struct GarnetAudioRateRequest {
	uint32_t magic;
	uint32_t version;
	uint32_t sample_rate_hz;
	uint32_t channels;
	uint32_t endpoint;
	uint32_t reserved;
};
