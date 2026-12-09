// GarnetHDAUABI.h: shared ABI between GarnetHDAU and the userspace HAL
// plug-in. The plug-in maps the cyclic PCM buffer and the read-only control
// page, then writes 16-bit little-endian 2..8-channel frames at the CoreAudio
// output sample time. The control page is seqlock-protected because
// playSampleTime and playHostTime must be read as one pair.
#pragma once

#include <stdint.h>

#define GARNET_HDA_UC_MAGIC 0x47484155u /* 'GHAU' */
#define GARNET_HDA_UC_VERSION 1u

enum {
	kGarnetHDASelGetInfo = 0,
	kGarnetHDASelStart = 1,
	kGarnetHDASelStop = 2,
	kGarnetHDASelGetStatus = 3,
};

enum {
	kGarnetHDAUMemoryPcm = 0,
	kGarnetHDAUMemoryControl = 1,
	kGarnetHDAUPcmBufferBytes = 196608u,
	kGarnetHDAUPeriodBytes = 24576u,
	kGarnetHDAUBdlEntries = 8u,
};

struct garnet_hda_info {
	uint32_t magic;
	uint32_t version;
	uint32_t sample_rate_hz;
	uint32_t channels;
	uint32_t bytes_per_frame;
	uint32_t buffer_frames;
	uint32_t buffer_bytes;
	uint32_t bdl_entries;
	uint32_t stream_index;
	uint32_t format;
	uint32_t stream_tag;
	uint32_t codec_vendor_id;
	uint32_t afg_nid;
	uint32_t pin_nid;
	uint32_t cvt_nid;
	uint32_t reserved[5];
};

// Request passed to kGarnetHDASelStart. endpoint_hint is the DCN DIG/port
// index from Garnet,AudioEndpoint (0..7); UINT32_MAX asks the driver to pick
// the first present pin. bits_per_sample must be 16 for the shared-memory
// plug-in conversion path.
struct garnet_hda_start {
	uint32_t magic;
	uint32_t version;
	uint32_t sample_rate_hz;
	uint32_t channels;
	uint32_t bits_per_sample;
	uint32_t endpoint_hint;
	uint32_t reserved[2];
};

struct garnet_hda_status {
	uint32_t magic;
	uint32_t version;
	uint32_t stream_state;
	uint32_t lpib_bytes;
	uint32_t play_frame;
	uint32_t stream_status;
	uint32_t errors;
	uint32_t generation;
	uint64_t play_sample_time;
	uint64_t play_host_time;
	uint64_t frames_played;
	uint64_t total_wraps;
	uint32_t reserved[4];
};

struct garnet_hda_control {
	uint32_t magic;
	uint32_t version;
	volatile uint32_t seq;
	volatile uint32_t generation;
	volatile uint32_t stream_state;
	volatile uint32_t lpib_bytes;
	volatile uint32_t play_frame;
	volatile uint32_t stream_status;
	volatile uint32_t errors;
	volatile uint32_t reserved0;
	volatile uint64_t play_sample_time;
	volatile uint64_t play_host_time;
	volatile uint64_t frames_played;
	volatile uint64_t total_wraps;
	volatile uint64_t zero_sample_time;
	volatile uint64_t zero_host_time;
	volatile uint64_t reserved1[2];
};
