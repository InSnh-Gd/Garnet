#pragma once

#include <stddef.h>
#include <stdint.h>

#define GARNET_WATCHDOG_VENDOR_GUID "6E727447-6172-4E65-9452-65636F766572"
#define GARNET_WATCHDOG_NVRAM_KEY \
	GARNET_WATCHDOG_VENDOR_GUID ":GarnetBootWatchdog"

constexpr uint32_t kWatchdogParkThreshold = 2u;
constexpr uint32_t kWatchdogMaxCount = 99u;

enum WatchdogDecision : uint8_t {
	kWatchdogDisabled = 0u,
	kWatchdogBypassed = 1u,
	kWatchdogPark = 2u,
	kWatchdogArm = 3u,
};

struct WatchdogDecisionResult {
	WatchdogDecision decision;
	uint32_t nextCount;
};

inline bool garnet_watchdog_is_space(uint8_t c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline uint32_t garnet_watchdog_parse_count(const uint8_t *bytes, size_t len) {
	if (!bytes || len == 0u) return 0u;

	size_t begin = 0u;
	size_t end = len;
	while (begin < end && garnet_watchdog_is_space(bytes[begin])) begin++;
	while (end > begin && (bytes[end - 1u] == '\0' || garnet_watchdog_is_space(bytes[end - 1u]))) end--;
	if (begin == end) return 0u;

	uint32_t count = 0u;
	size_t digits = 0u;
	for (size_t i = begin; i < end; i++) {
		const uint8_t c = bytes[i];
		if (c < '0' || c > '9' || ++digits > 2u) return 0u;
		count = count * 10u + static_cast<uint32_t>(c - '0');
	}
	return count <= kWatchdogMaxCount ? count : 0u;
}

inline size_t garnet_watchdog_format_count(uint32_t count, char *out, size_t outCap) {
	if (!out || outCap == 0u || count > kWatchdogMaxCount) return 0u;
	if (count >= 10u) {
		if (outCap < 3u) return 0u;
		out[0] = static_cast<char>('0' + count / 10u);
		out[1] = static_cast<char>('0' + count % 10u);
		out[2] = '\0';
		return 2u;
	}
	if (outCap < 2u) return 0u;
	out[0] = static_cast<char>('0' + count);
	out[1] = '\0';
	return 1u;
}

constexpr WatchdogDecisionResult garnet_watchdog_decide(
	bool driverEnabled,
	bool bypassArg,
	uint32_t storedCount
) {
	if (!driverEnabled) return { kWatchdogDisabled, 0u };
	if (bypassArg) return { kWatchdogBypassed, 0u };
	if (storedCount >= kWatchdogParkThreshold) return { kWatchdogPark, 0u };
	return {
		kWatchdogArm,
		storedCount < kWatchdogMaxCount ? storedCount + 1u : kWatchdogMaxCount,
	};
}
