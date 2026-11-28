#include <cstdio>
#include <cstdint>
#include <cstring>

#include "amd/garnet_boot_watchdog_pure.h"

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

	std::printf("garnet_boot_watchdog_test: %d/%d checks passed, %d failed\n",
	            gRun - gFail, gRun, gFail);
	return gFail ? 1 : 0;
}
