/*
 * garnet_recover_pure.h — Pure freestanding C11 helpers for GarnetRecover.efi.
 *
 * Keeps all NVRAM GUIDs, boot-args token stripping/appending, bounds checks,
 * and UEFI menu key decoding testable on the host under ASan/UBSan.
 */
#ifndef GARNET_RECOVER_PURE_H
#define GARNET_RECOVER_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_BOOT_ARGS_MAX 1023u
#define GARNET_BOOT_ARGS_BUF_SIZE (GARNET_BOOT_ARGS_MAX + 1u)

// Keep GarnetPCIBarCompat.kext active so Full-BAR (16 GiB BAR0) hosts do not hang at PCI configuration.
#define GARNET_DISABLE_BOOT_ARGS "garnet=0 garnet-aux=0"
// Emergency macOS Safe Mode (-x) bypasses AuxiliaryKernelExtensions.kc before OSKext::__start runs.
#define GARNET_SAFE_MODE_BOOT_ARGS "-x garnet=0 garnet-aux=0"
#define GARNET_RECOVER_ACTION_UNINSTALL "uninstall"
#define GARNET_WATCHDOG_VAR_NAME "GarnetBootWatchdog"
#define GARNET_ESP_STATUS_VAR_NAME "GarnetRecoverEspStatus"

#define GARNET_ESP_STATUS_RESTORED "restored"
#define GARNET_ESP_STATUS_SKIPPED_NO_BACKUP "skipped-no-backup"
#define GARNET_ESP_STATUS_SKIPPED_INVALID_BACKUP "skipped-invalid-backup"
#define GARNET_ESP_STATUS_ERROR "error"

#define GARNET_PLIST_MIN_BYTES 64u
#define GARNET_PLIST_MAX_BYTES (4u * 1024u * 1024u)

/* Apple Boot GUID: 7C436110-AB2A-4BBB-A880-FE41995C9F82 */
#define GARNET_APPLE_BOOT_GUID_INIT \
    { 0x7C436110u, 0xAB2Au, 0x4BBBu, { 0xA8u, 0x80u, 0xFEu, 0x41u, 0x99u, 0x5Cu, 0x9Fu, 0x82u } }

/* Garnet Vendor GUID: 6E727447-6172-4E65-9452-65636F766572 */
#define GARNET_VENDOR_GUID_INIT \
    { 0x6E727447u, 0x6172u, 0x4E65u, { 0x94u, 0x52u, 0x65u, 0x63u, 0x6Fu, 0x76u, 0x65u, 0x72u } }

#define GARNET_EFI_SCAN_ESC 0x0017u

typedef enum garnet_recover_choice {
    GARNET_MENU_IGNORE = 0,
    GARNET_MENU_SAFE_BOOT_ONCE = 1,
    GARNET_MENU_SAFE_BOOT_UNINSTALL = 2,
    GARNET_MENU_CANCEL = 3,
    GARNET_MENU_SAFE_MODE_NO_AUXKC = 4
} garnet_recover_choice_t;

static inline bool garnet_recover_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline bool garnet_recover_has_prefix(const char *s, size_t len, const char *prefix, size_t prefix_len) {
    if (len < prefix_len) {
        return false;
    }
    for (size_t i = 0; i < prefix_len; ++i) {
        if (s[i] != prefix[i]) {
            return false;
        }
    }
    return true;
}

/*
 * Strip existing kill-switch targets so newly appended =0 flags are unambiguous
 * regardless of whether XNU picks the first or last occurrence.
 */
static inline bool garnet_recover_is_strip_token(const char *tok, size_t len, bool strip_safe_mode_x) {
    if (strip_safe_mode_x && len == 2u && tok[0] == '-' && tok[1] == 'x') {
        return true;
    }
    return garnet_recover_has_prefix(tok, len, "garnet=", 7u) ||
           garnet_recover_has_prefix(tok, len, "garnet-aux=", 11u);
}

static inline bool garnet_recover_append_bytes(char *out, size_t out_cap, size_t *pos, const char *src, size_t len) {
    if (*pos > out_cap || len >= out_cap - *pos) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        out[*pos + i] = src[i];
    }
    *pos += len;
    out[*pos] = '\0';
    return true;
}

static inline bool garnet_recover_build_boot_args_mode(
    const char *in,
    size_t in_len,
    bool bypass_auxkc_safe_mode,
    char *out,
    size_t out_cap,
    size_t *out_len
) {
    static const char kDisable[] = GARNET_DISABLE_BOOT_ARGS;
    static const char kSafeMode[] = GARNET_SAFE_MODE_BOOT_ARGS;
    const char *suffix = bypass_auxkc_safe_mode ? kSafeMode : kDisable;
    const size_t suffix_len = bypass_auxkc_safe_mode ? (sizeof(kSafeMode) - 1u) : (sizeof(kDisable) - 1u);

    if (out == NULL || out_cap == 0u || out_len == NULL) {
        return false;
    }
    out[0] = '\0';
    *out_len = 0u;

    const size_t effective_cap = (out_cap > GARNET_BOOT_ARGS_BUF_SIZE) ? GARNET_BOOT_ARGS_BUF_SIZE : out_cap;
    size_t pos = 0u;

    if (in != NULL && in_len > 0u) {
        size_t actual_len = 0u;
        while (actual_len < in_len && in[actual_len] != '\0') {
            actual_len++;
        }

        size_t i = 0u;
        while (i < actual_len) {
            while (i < actual_len && garnet_recover_is_space(in[i])) {
                i++;
            }
            if (i >= actual_len) {
                break;
            }
            const size_t start = i;
            while (i < actual_len && !garnet_recover_is_space(in[i])) {
                i++;
            }
            const size_t tok_len = i - start;
            if (garnet_recover_is_strip_token(in + start, tok_len, bypass_auxkc_safe_mode)) {
                continue;
            }
            if (pos > 0u) {
                if (!garnet_recover_append_bytes(out, effective_cap, &pos, " ", 1u)) {
                    out[0] = '\0';
                    return false;
                }
            }
            if (!garnet_recover_append_bytes(out, effective_cap, &pos, in + start, tok_len)) {
                out[0] = '\0';
                return false;
            }
        }
    }

    if (pos > 0u) {
        if (!garnet_recover_append_bytes(out, effective_cap, &pos, " ", 1u)) {
            out[0] = '\0';
            return false;
        }
    }
    if (!garnet_recover_append_bytes(out, effective_cap, &pos, suffix, suffix_len)) {
        out[0] = '\0';
        return false;
    }

    *out_len = pos;
    return true;
}

/*
 * Build safe boot-args from raw NVRAM bytes (may or may not be NUL-terminated).
 * Preserves unrelated tokens, strips conflicting Garnet kill-switch tokens,
 * and appends GARNET_DISABLE_BOOT_ARGS within out_cap (and GARNET_BOOT_ARGS_MAX).
 */
static inline bool garnet_recover_build_safe_boot_args(
    const char *in,
    size_t in_len,
    char *out,
    size_t out_cap,
    size_t *out_len
) {
    return garnet_recover_build_boot_args_mode(in, in_len, false, out, out_cap, out_len);
}

static inline bool garnet_recover_build_safe_mode_boot_args(
    const char *in,
    size_t in_len,
    char *out,
    size_t out_cap,
    size_t *out_len
) {
    return garnet_recover_build_boot_args_mode(in, in_len, true, out, out_cap, out_len);
}

static inline garnet_recover_choice_t garnet_recover_decode_key(uint16_t scan_code, uint16_t unicode_char) {
    if (scan_code == GARNET_EFI_SCAN_ESC || unicode_char == 0x001Bu ||
        unicode_char == (uint16_t)'q' || unicode_char == (uint16_t)'Q') {
        return GARNET_MENU_CANCEL;
    }
    if (unicode_char == (uint16_t)'1') {
        return GARNET_MENU_SAFE_BOOT_ONCE;
    }
    if (unicode_char == (uint16_t)'2') {
        return GARNET_MENU_SAFE_BOOT_UNINSTALL;
    }
    if (unicode_char == (uint16_t)'3') {
        return GARNET_MENU_SAFE_MODE_NO_AUXKC;
    }
    return GARNET_MENU_IGNORE;
}

static inline size_t garnet_recover_find_bytes(
    const uint8_t *buf,
    size_t len,
    const uint8_t *needle,
    size_t needle_len
) {
    if (needle_len == 0u || len < needle_len) {
        return len;
    }
    for (size_t i = 0; i <= len - needle_len; ++i) {
        size_t j = 0u;
        while (j < needle_len && buf[i + j] == needle[j]) {
            j++;
        }
        if (j == needle_len) {
            return i;
        }
    }
    return len;
}

static inline bool garnet_recover_validate_plist_bytes(const uint8_t *buf, size_t len) {
    static const uint8_t kOpen[] = { '<', 'p', 'l', 'i', 's', 't' };
    static const uint8_t kClose[] = { '<', '/', 'p', 'l', 'i', 's', 't', '>' };

    if (buf == NULL || len < GARNET_PLIST_MIN_BYTES || len > GARNET_PLIST_MAX_BYTES) {
        return false;
    }
    for (size_t i = 0u; i < len; ++i) {
        if (buf[i] == 0u) {
            return false;
        }
    }
    const size_t open = garnet_recover_find_bytes(buf, len, kOpen, sizeof(kOpen));
    if (open >= len) {
        return false;
    }
    const size_t close = garnet_recover_find_bytes(buf, len, kClose, sizeof(kClose));
    return close < len && close > open;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RECOVER_PURE_H */
