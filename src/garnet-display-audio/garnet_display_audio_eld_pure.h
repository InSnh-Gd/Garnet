// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
// Pure CEA-861 / HDA 1.0a ELD v2 monitor name fallback helpers (zero heap allocation).

#ifndef GARNET_DISPLAY_AUDIO_ELD_PURE_H
#define GARNET_DISPLAY_AUDIO_ELD_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	GARNET_AUDIO_ELD_HEADER_BYTES = 4u,
	GARNET_AUDIO_ELD_MONITOR_NAME_OFFSET = 20u,
	GARNET_AUDIO_ELD_MONITOR_NAME_MAX = 16u,
	GARNET_AUDIO_ELD_VERSION_V2 = 2u,
};

static inline bool garnet_audio_name_needs_eld_fallback(const char *name) {
	if (name == NULL) {
		return true;
	}
	const char *start = name;
	while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') {
		start++;
	}
	if (*start == '\0') {
		return true;
	}
	size_t len = strlen(start);
	while (len > 0u &&
	       (start[len - 1u] == ' ' || start[len - 1u] == '\t' ||
	        start[len - 1u] == '\r' || start[len - 1u] == '\n')) {
		len--;
	}
	if (len == 0u) {
		return true;
	}
	static const char k_unknown[] = "Unknown Display";
	return len == (sizeof(k_unknown) - 1u) && memcmp(start, k_unknown, len) == 0;
}

static inline bool garnet_audio_parse_eld_monitor_name(const uint8_t *eld, size_t eld_len,
                                                       char *out_name, size_t out_size) {
	if (out_name != NULL && out_size > 0u) {
		out_name[0] = '\0';
	}
	if (eld == NULL || out_name == NULL || out_size < 2u) {
		return false;
	}
	if (eld_len < GARNET_AUDIO_ELD_MONITOR_NAME_OFFSET) {
		return false;
	}

	const uint8_t eld_ver = (uint8_t)((eld[0] >> 3) & 0x1Fu);
	if (eld_ver != GARNET_AUDIO_ELD_VERSION_V2) {
		return false;
	}

	const size_t mnl = (size_t)(eld[4] & 0x1Fu);
	if (mnl == 0u || mnl > GARNET_AUDIO_ELD_MONITOR_NAME_MAX) {
		return false;
	}

	const size_t name_end = GARNET_AUDIO_ELD_MONITOR_NAME_OFFSET + mnl;
	if (name_end > eld_len) {
		return false;
	}

	const size_t baseline_dwords = (size_t)eld[2];
	if (baseline_dwords != 0u) {
		const size_t baseline_end = GARNET_AUDIO_ELD_HEADER_BYTES + baseline_dwords * 4u;
		if (name_end > baseline_end) {
			return false;
		}
	}

	const uint8_t *raw = eld + GARNET_AUDIO_ELD_MONITOR_NAME_OFFSET;
	size_t raw_len = 0u;
	while (raw_len < mnl) {
		const uint8_t b = raw[raw_len];
		if (b == 0x00u || b == 0x0Au || b == 0x0Du) {
			break;
		}
		if (b < 0x20u || b > 0x7Eu) {
			return false;
		}
		raw_len++;
	}

	size_t start = 0u;
	while (start < raw_len && raw[start] == (uint8_t)' ') {
		start++;
	}
	size_t end = raw_len;
	while (end > start && raw[end - 1u] == (uint8_t)' ') {
		end--;
	}
	if (end <= start) {
		return false;
	}

	size_t copy_len = end - start;
	if (copy_len >= out_size) {
		copy_len = out_size - 1u;
	}
	memcpy(out_name, raw + start, copy_len);
	out_name[copy_len] = '\0';
	return true;
}

static inline bool garnet_audio_apply_eld_name_fallback(char *name, size_t name_size,
                                                        const uint8_t *eld, size_t eld_len) {
	if (name == NULL || name_size < 2u || !garnet_audio_name_needs_eld_fallback(name)) {
		return false;
	}
	char parsed[GARNET_AUDIO_ELD_MONITOR_NAME_MAX + 1u];
	if (!garnet_audio_parse_eld_monitor_name(eld, eld_len, parsed, sizeof(parsed))) {
		return false;
	}
	size_t len = strlen(parsed);
	if (len >= name_size) {
		len = name_size - 1u;
	}
	memcpy(name, parsed, len);
	name[len] = '\0';
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_DISPLAY_AUDIO_ELD_PURE_H */
