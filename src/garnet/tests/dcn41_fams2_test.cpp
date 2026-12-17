#include "dcn/dcn41_fams2_pure.h"

#include <cstdio>
#include <cstring>

namespace {
int checks, failures;

void expect(bool ok, const char *desc) {
	++checks;
	if (!ok) {
		++failures;
		std::printf("FAIL: %s\n", desc);
	}
}
}

int main() {
	using namespace rdna4fams2;
	Config config {};
	config.global[0] = 100u;
	config.global[8] = 2u;
	config.global[12] = 1u;
	config.stream[0].base[0] = 4u;
	config.stream[0].base[38] = 1u;
	config.stream[0].base[39] = 1u;
	config.stream[0].base[40] = 1u;
	config.stream[0].sub[13] = 2u;
	config.stream[0].sub[14] = 4u;
	config.stream[0].sub[16] = 4u;
	config.stream[1].base[0] = 1u;
	config.stream[1].base[37] = 1u;
	config.stream[1].base[38] = 2u;
	config.stream[1].base[39] = 1u;
	config.stream[1].base[40] = 2u;
	config.stream[1].sub[0] = 12u;
	ConfigCommands batch {};
	expect(build_config(config, batch) == 5u, "global, two base packets, then two sub packets");
	const dcn41_dmub_cmd expectedConfig[5] = {
		{0x3c02044cu, {100u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 2u, 0u, 0u, 0u, 1u}},
		{0x3c02044cu, {}}, {0x3c02044cu, {}}, {0x3c02044cu, {}}, {0x3c00044cu, {}},
	};
	expect(std::memcmp(&batch[0], &expectedConfig[0], sizeof(batch[0])) == 0, "global wire packet matches Linux ABI");
	expect(batch[1].header == expectedConfig[1].header && batch[1].payload[0] == 4u && batch[1].payload[38] == 1u,
	       "SubVP base packet precedes all subtype payloads");
	expect(batch[2].header == expectedConfig[2].header && batch[2].payload[0] == 1u && batch[2].payload[37] == 1u,
	       "second stream base packet");
	expect(batch[3].header == expectedConfig[3].header && batch[3].payload[13] == 2u && batch[3].payload[14] == 4u,
	       "SubVP subtype packet keeps phantom OTG and pipe mask distinct");
	expect(batch[4].header == expectedConfig[4].header && batch[4].payload[0] == 12u && batch[4].payload[59] == 0u,
	       "last packet terminates the chain and clears padding");
	config.global[9] = 1u;
	expect(build_config(config, batch) == 0u, "reject oversized 32-bit stream count before indexing");
	config.global[9] = 0u;
	config.global[8] = 5u;
	expect(build_config(config, batch) == 0u, "DCN 4.01 cannot program five streams");
	config.global[8] = 2u;
	config.stream[0].sub[14] = 0u;
	expect(build_config(config, batch) == 0u, "a SubVP stream without a mapped phantom must not reach firmware");
	config.stream[0].sub[14] = 4u;
	config.stream[1].base[37] = 0u;
	expect(build_config(config, batch) == 0u, "duplicate OTG assignment must not reach firmware");

	dcn41_dmub_cmd cmd = build_disable_config();
	const dcn41_dmub_cmd expectedDisable {0x3c00044cu, {}};
	expect(std::memcmp(&cmd, &expectedDisable, sizeof(cmd)) == 0, "disable uses empty unchained CONFIG");
	const dcn41_dmub_cmd expectedDrr {
		0x1400054cu, {0x8b, 0x08, 0, 0, 0xc3, 0x09, 0, 0, 0xfb, 0x08, 0, 0, 3, 0, 0, 0, 1, 2},
	};
	expect(build_drr(cmd, 2u, 2187u, 2499u, 2299u, 3u, true) &&
	       std::memcmp(&cmd, &expectedDrr, sizeof(cmd)) == 0, "DRR bytes match Linux OPTC state wire layout");
	expect(!build_drr(cmd, 4u, 2187u, 2499u, 2299u, 3u, true), "out-of-range DRR OTG refused");
	expect(!build_drr(cmd, 2u, 2500u, 2499u, 0u, 0u, false), "inverted DRR range refused");
	expect(build_drr(cmd, 2u, 0u, 0u, 0u, 0u, false) && cmd.payload[17] == 2u, "DRR disable accepted");
	const dcn41_dmub_cmd expectedFlip {
		0x1c00064cu, {1, 2, 4, 0, 0x00, 0x56, 0x34, 0x12, 0, 0, 0, 0, 0x00, 0xef, 0xcd, 0xab,
		              0, 0, 0, 0, 0x83, 0, 0, 0, 0x81, 0},
	};
	expect(build_graphics_flip(cmd, 2u, 4u, 0x8312345600ULL, 0x81abcdef00ULL, true) &&
	       std::memcmp(&cmd, &expectedFlip, sizeof(cmd)) == 0, "graphics flip preserves the 48-bit surface and DCC metadata addresses");
	expect(!build_graphics_flip(cmd, 2u, 4u, 1ULL << 48, 0u, false), "refuse truncated surface address");
	expect(!build_graphics_flip(cmd, 2u, 16u, 256u, 0u, false), "refuse nonexistent pipe");

	expect(supports_subtype(4u) && supports_subtype(5u) && supports_subtype(6u), "2.1 supports CONFIG, DRR_UPDATE and FLIP");
	expect(kIbConfigSubtype == 7u && !supports_subtype(7u), "IB_CONFIG is a major-3 command, not a v2.1 command");

	expect(encode_inbox0_hw_lock(true) == 0x00800001u,
	       "INBOX0 HW lock acquire matches Linux dmub_inbox0_cmd_lock_hw (cmd=1, client=0, lock=1)");
	expect(encode_inbox0_hw_lock(false) == 0x01000001u,
	       "INBOX0 HW lock release matches Linux dmub_inbox0_cmd_lock_hw (cmd=1, client=0, should_release=1)");
	const uint32_t richLock = encode_inbox0_hw_lock(
	    true, 1u, 3u, 2u, 5u, kInbox0LockPipeBit | kInbox0LockCursorBit | kInbox0LockDigBit | kInbox0TripleBufLockBit);
	const uint32_t expectedRichLock = 1u | (1u << 8) | (3u << 10) | (2u << 13) | (5u << 16) |
	                                  (1u << 19) | (1u << 20) | (1u << 21) | (1u << 22) | (1u << 23);
	expect(richLock == expectedRichLock,
	       "INBOX0 HW lock preserves exact bit shifts for client, otg/opp/dig instances, and lock flags");

	// Multi-stream FAMS2 v2.1 (2-stream 2:1 ODM + secondary, 3-stream mixed, 4-stream max, phantom overlap checks)
	{
		// 2-stream: stream 0 uses 2:1 ODM (pipes 0+1, OTG0) VActive + stream 1 uses pipe 2 (OTG2) VBlank.
		Config odmDual {};
		odmDual.global[0] = 90u;
		odmDual.global[8] = 2u;
		odmDual.global[12] = 1u;
		odmDual.stream[0].base[0] = 1u;  // VActive
		odmDual.stream[0].base[37] = 0u; // OTG0
		odmDual.stream[0].base[38] = 0x3u; // pipe_mask = pipes 0+1
		odmDual.stream[0].base[39] = 1u;
		odmDual.stream[0].base[40] = 0x3u; // plane_mask = pipes 0+1
		odmDual.stream[1].base[0] = 2u;  // VBlank
		odmDual.stream[1].base[37] = 2u; // OTG2
		odmDual.stream[1].base[38] = 0x4u;
		odmDual.stream[1].base[39] = 1u;
		odmDual.stream[1].base[40] = 0x4u;
		ConfigCommands odmBatch {};
		expect(build_config(odmDual, odmBatch) == 5u &&
		       (odmBatch[0].header & 0x00020000u) != 0u &&
		       (odmBatch[4].header & 0x00020000u) == 0u,
		       "2:1 ODM primary + secondary stream builds 5-packet chained FAMS2 v2.1 batch");
		// Overlapping partner pipe bit (pipe 1 reused on stream 1) must be rejected.
		odmDual.stream[1].base[38] = 0x2u;
		odmDual.stream[1].base[40] = 0x2u;
		expect(build_config(odmDual, odmBatch) == 0u,
		       "ODM partner pipe overlap across streams rejected before DMUB submission");
	}
	{
		// 3-stream mixed (SubVP on OTG0 + phantom OTG3, VActive on OTG1, DRR on OTG2) -> 1 + 2*3 = 7 cmds.
		Config tri {};
		tri.global[0] = 100u;
		tri.global[8] = 3u;
		tri.global[12] = 1u;
		tri.stream[0].base[0] = 4u;  // SubVP
		tri.stream[0].base[37] = 0u;
		tri.stream[0].base[38] = 0x1u;
		tri.stream[0].base[39] = 1u;
		tri.stream[0].base[40] = 0x1u;
		tri.stream[0].sub[13] = 3u;   // phantom OTG3
		tri.stream[0].sub[14] = 0x8u; // phantom pipe 3
		tri.stream[0].sub[16] = 0x8u;
		tri.stream[1].base[0] = 1u;  // VActive
		tri.stream[1].base[37] = 1u;
		tri.stream[1].base[38] = 0x2u;
		tri.stream[1].base[39] = 1u;
		tri.stream[1].base[40] = 0x2u;
		tri.stream[2].base[0] = 3u;  // DRR
		tri.stream[2].base[37] = 2u;
		tri.stream[2].base[38] = 0x4u;
		tri.stream[2].base[39] = 1u;
		tri.stream[2].base[40] = 0x4u;
		ConfigCommands triBatch {};
		expect(build_config(tri, triBatch) == 7u &&
		       triBatch[1].payload[37] == 0u && triBatch[2].payload[37] == 1u &&
		       triBatch[3].payload[37] == 2u && triBatch[4].payload[13] == 3u &&
		       (triBatch[5].header & 0x00020000u) != 0u &&
		       (triBatch[6].header & 0x00020000u) == 0u,
		       "3-stream mixed SubVP+VActive+DRR builds 7-packet chain with bases before sub-states");
		// SubVP phantom colliding with stream 2's OTG2 must be rejected.
		tri.stream[0].sub[13] = 2u;
		expect(build_config(tri, triBatch) == 0u,
		       "SubVP phantom OTG colliding with sibling stream OTG rejected");
		tri.stream[0].sub[13] = 3u;
		tri.stream[0].sub[14] = 0x4u; // collides with stream 2 pipe 2
		expect(build_config(tri, triBatch) == 0u,
		       "SubVP phantom pipe mask colliding with sibling stream pipe rejected");
	}
	{
		// 4-stream max capacity (VActive/VBlank on OTG0..3) -> 1 + 2*4 = 9 cmds.
		Config quad {};
		quad.global[0] = 80u;
		quad.global[8] = 4u;
		quad.global[12] = 1u;
		for (uint8_t i = 0u; i < 4u; ++i) {
			quad.stream[i].base[0] = (i & 1u) ? 2u : 1u;
			quad.stream[i].base[37] = i;
			quad.stream[i].base[38] = static_cast<uint8_t>(1u << i);
			quad.stream[i].base[39] = 1u;
			quad.stream[i].base[40] = static_cast<uint8_t>(1u << i);
		}
		ConfigCommands quadBatch {};
		expect(build_config(quad, quadBatch) == 9u &&
		       (quadBatch[7].header & 0x00020000u) != 0u &&
		       (quadBatch[8].header & 0x00020000u) == 0u,
		       "4-stream DCN 4.01 capacity builds full 9-packet FAMS2 v2.1 batch");
	}

	std::printf("dcn41_fams2_test: %d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
