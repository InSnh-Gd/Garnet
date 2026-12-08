#include <cstdio>
#include <cstdint>
#include <cstring>

#include "amd/garnet_boot_watchdog_pure.h"
#define GARNET_HDAU_PURE_ONLY
#include "dcn/GarnetHDAU.h"

static int gRun = 0;
static int gFail = 0;

static void check(bool ok, const char *name) {
	gRun++;
	if (!ok) {
		gFail++;
		std::printf("FAIL  %s\n", name);
	}
}

static uint32_t parse(const char *text) {
	return garnet_watchdog_parse_count(
		reinterpret_cast<const uint8_t *>(text),
		text ? std::strlen(text) : 0u
	);
}

int main() {
	check(std::strcmp(GARNET_WATCHDOG_VENDOR_GUID, "6E727447-6172-4E65-9452-65636F766572") == 0,
	      "vendor GUID");
	check(std::strcmp(GARNET_WATCHDOG_NVRAM_KEY,
	                  "6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog") == 0,
	      "NVRAM key");
	check(kWatchdogParkThreshold == 2u, "park threshold");
	check(kWatchdogMaxCount == 99u, "maximum count");

	check(garnet_watchdog_parse_count(nullptr, 0u) == 0u, "NULL fails open");
	check(garnet_watchdog_parse_count(nullptr, 4u) == 0u, "NULL with length fails open");
	check(garnet_watchdog_parse_count(reinterpret_cast<const uint8_t *>(""), 0u) == 0u,
	      "empty fails open");
	check(parse("0") == 0u, "zero");
	check(parse("1") == 1u, "one");
	check(parse("2") == 2u, "two");
	check(parse("42") == 42u, "two digits");
	check(parse("99") == 99u, "maximum");
	check(parse("100") == 0u, "three digits fail open");
	check(parse("01") == 1u, "leading zero");
	check(parse(" 2 ") == 2u, "surrounding ASCII spaces");
	check(parse("\t\r\n7\n") == 7u, "surrounding whitespace");
	check(parse("9x") == 0u, "trailing garbage fails open");
	check(parse("x9") == 0u, "leading garbage fails open");
	check(parse("1 2") == 0u, "interior space fails open");
	check(parse("-1") == 0u, "negative fails open");
	check(parse("+1") == 0u, "plus sign fails open");
	check(parse("999999999999") == 0u, "overflow fails open");

	const uint8_t trailingNul[] = { '3', '\0' };
	check(garnet_watchdog_parse_count(trailingNul, sizeof(trailingNul)) == 3u,
	      "trailing NUL");
	const uint8_t trailingNulAndSpace[] = { '4', '\0', ' ', '\t' };
	check(garnet_watchdog_parse_count(trailingNulAndSpace, sizeof(trailingNulAndSpace)) == 4u,
	      "trailing NUL and whitespace");
	const uint8_t interiorNul[] = { '1', '\0', '2' };
	check(garnet_watchdog_parse_count(interiorNul, sizeof(interiorNul)) == 0u,
	      "interior NUL fails open");

	char text[4] = {};
	check(garnet_watchdog_format_count(0u, text, sizeof(text)) == 1u && std::strcmp(text, "0") == 0,
	      "format zero");
	check(garnet_watchdog_format_count(7u, text, sizeof(text)) == 1u && std::strcmp(text, "7") == 0,
	      "format one digit");
	check(garnet_watchdog_format_count(42u, text, sizeof(text)) == 2u && std::strcmp(text, "42") == 0,
	      "format two digits");
	check(garnet_watchdog_format_count(99u, text, sizeof(text)) == 2u && std::strcmp(text, "99") == 0,
	      "format maximum");
	check(garnet_watchdog_format_count(100u, text, sizeof(text)) == 0u, "format rejects >99");
	check(garnet_watchdog_format_count(5u, nullptr, 4u) == 0u, "format rejects NULL");
	check(garnet_watchdog_format_count(5u, text, 1u) == 0u, "format needs room for NUL");
	check(garnet_watchdog_format_count(42u, text, 2u) == 0u, "two digits need three bytes");

	WatchdogDecisionResult d = garnet_watchdog_decide(false, false, 0u);
	check(d.decision == kWatchdogDisabled && d.nextCount == 0u, "driver disabled");
	d = garnet_watchdog_decide(true, true, 2u);
	check(d.decision == kWatchdogBypassed && d.nextCount == 0u, "boot-arg bypass");
	d = garnet_watchdog_decide(true, false, 2u);
	check(d.decision == kWatchdogPark && d.nextCount == 0u, "park at threshold");
	d = garnet_watchdog_decide(true, false, 0u);
	check(d.decision == kWatchdogArm && d.nextCount == 1u, "arm 0 -> 1");
	d = garnet_watchdog_decide(true, false, 1u);
	check(d.decision == kWatchdogArm && d.nextCount == 2u, "arm 1 -> 2");

	check(garnet_boot_deadline_ms(false, 0u, false) == kBootDeadlineDefaultSec * 1000u,
	      "boot deadline default 30s");
	check(garnet_boot_deadline_ms(true, 0u, false) == 0u,
	      "boot deadline explicit 0 disables");
	check(garnet_boot_deadline_ms(false, 30u, true) == 0u,
	      "boot deadline bypassed when garnet-watchdog=0");
	check(garnet_boot_deadline_ms(true, 3u, false) == kBootDeadlineMinSec * 1000u,
	      "boot deadline clamps low to 10s");
	check(garnet_boot_deadline_ms(true, 999u, false) == kBootDeadlineMaxSec * 1000u,
	      "boot deadline clamps high to 120s");
	check(garnet_boot_deadline_ms(true, 45u, false) == 45000u,
	      "boot deadline passes through in-range value");

	check(garnet_boot_hang_reboot_enabled(false, 0u, false) == true,
	      "boot hang reboot default on");
	check(garnet_boot_hang_reboot_enabled(true, 1u, false) == true,
	      "boot hang reboot explicit on");
	check(garnet_boot_hang_reboot_enabled(true, 0u, false) == false,
	      "boot hang reboot explicit off");
	check(garnet_boot_hang_reboot_enabled(false, 1u, true) == false,
	      "boot hang reboot disabled by watchdog bypass");

	check(std::strcmp(garnet_boot_phase_name(kBootPhaseFbStart), "fb-start") == 0,
	      "phase name fb-start");
	check(std::strcmp(garnet_boot_phase_name(kBootPhaseStagePsp), "stage-psp") == 0,
	      "phase name stage-psp");
	check(std::strcmp(garnet_boot_phase_name(kBootPhaseComplete), "complete") == 0,
	      "phase name complete");
	check(std::strcmp(garnet_boot_phase_name(999u), "unknown") == 0,
	      "phase name out of range");

	check(garnet_watchdog_should_write_on_start(0u, false, false) == false,
	      "zero-wear steady state skips NVRAM write on normal boot");
	check(garnet_watchdog_should_write_on_start(0u, true, false) == true,
	      "eager boot-arg enables NVRAM write on boot");
	check(garnet_watchdog_should_write_on_start(1u, false, false) == true,
	      "prior armed count 1 still bumps 1 -> 2 on start");
	check(garnet_watchdog_should_write_on_start(2u, true, false) == false,
	      "parked count never writes on start");
	check(garnet_watchdog_should_write_on_start(1u, true, true) == false,
	      "bypass never writes on start");

	// GarnetHDAU probe/start boot gate: default ON; declines garnet=0, garnet-audio=0, or parked watchdog.
	check(rdna4hda::probe_gate(false, 1u, false, 1u, false) == rdna4hda::ProbeDeclineReason::None,
	      "HDAU admits default boot");
	check(rdna4hda::probe_gate(true, 1u, true, 1u, false) == rdna4hda::ProbeDeclineReason::None,
	      "HDAU admits explicit garnet=1 garnet-audio=1");
	check(rdna4hda::probe_gate(true, 0u, false, 1u, false) == rdna4hda::ProbeDeclineReason::GarnetDisabled,
	      "HDAU declines garnet=0");
	check(rdna4hda::probe_gate(false, 1u, true, 0u, false) == rdna4hda::ProbeDeclineReason::AudioDisabled,
	      "HDAU declines garnet-audio=0");
	check(rdna4hda::probe_gate(false, 1u, false, 1u, true) == rdna4hda::ProbeDeclineReason::WatchdogParked,
	      "HDAU declines watchdog-parked boot");
	check(rdna4hda::probe_gate(true, 0u, true, 0u, true) == rdna4hda::ProbeDeclineReason::GarnetDisabled,
	      "HDAU garnet=0 takes precedence over audio/watchdog");
	check(rdna4hda::probe_gate(false, 1u, true, 0u, true) == rdna4hda::ProbeDeclineReason::AudioDisabled,
	      "HDAU garnet-audio=0 takes precedence over watchdog");

	std::printf("garnet_boot_watchdog_test: %d/%d checks passed, %d failed\n",
	            gRun - gFail, gRun, gFail);
	return gFail ? 1 : 0;
}
