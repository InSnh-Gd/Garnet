/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "garnet_gl_denylist.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <crt_externs.h>
#include <mach-o/dyld.h>
#endif

typedef struct json_cursor {
    const char *data;
    size_t len;
    size_t pos;
    int depth;
} json_cursor;

#define JSON_MAX_DEPTH 32
#define GARNET_GL_PATH_CAP (PATH_MAX > 4096 ? PATH_MAX : 4096)

static void
skip_ws(json_cursor *c)
{
    while (c->pos < c->len) {
        unsigned char ch = (unsigned char)c->data[c->pos];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            c->pos++;
        else
            break;
    }
}

static bool
consume_char(json_cursor *c, char expected)
{
    skip_ws(c);
    if (c->pos < c->len && c->data[c->pos] == expected) {
        c->pos++;
        return true;
    }
    return false;
}

static int
hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F')
        return 10 + (ch - 'A');
    return -1;
}

static bool
append_utf8(char *out, size_t cap, size_t *len, uint32_t cp, bool *truncated)
{
    char buf[4];
    size_t n = 0;

    if (cp <= 0x7Fu) {
        buf[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FFu) {
        buf[0] = (char)(0xC0u | (cp >> 6));
        buf[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp <= 0xFFFFu) {
        buf[0] = (char)(0xE0u | (cp >> 12));
        buf[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        buf[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else if (cp <= 0x10FFFFu) {
        buf[0] = (char)(0xF0u | (cp >> 18));
        buf[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        buf[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        buf[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    } else {
        return false;
    }

    if (out && cap > 0) {
        /* Reject embedded NULs from truncating decoded C-string comparisons. */
        if (cp == 0u || *len + n >= cap) {
            if (truncated)
                *truncated = true;
        } else {
            memcpy(out + *len, buf, n);
            *len += n;
        }
    }
    return true;
}

/* Parse a JSON string starting at '"'. Writes decoded UTF-8 into out (if non-NULL),
 * always NUL-terminated when cap > 0. Returns true on valid JSON string syntax.
 */
static bool
parse_string(json_cursor *c, char *out, size_t cap, bool *truncated)
{
    size_t out_len = 0;

    if (truncated)
        *truncated = false;
    if (!consume_char(c, '"'))
        return false;

    while (c->pos < c->len) {
        unsigned char ch = (unsigned char)c->data[c->pos++];
        if (ch == '"') {
            if (out && cap > 0)
                out[out_len] = '\0';
            return true;
        }
        if (ch < 0x20u)
            return false;

        if (ch == '\\') {
            if (c->pos >= c->len)
                return false;
            char esc = c->data[c->pos++];
            char decoded = 0;
            switch (esc) {
            case '"':  decoded = '"'; break;
            case '\\': decoded = '\\'; break;
            case '/':  decoded = '/'; break;
            case 'b':  decoded = '\b'; break;
            case 'f':  decoded = '\f'; break;
            case 'n':  decoded = '\n'; break;
            case 'r':  decoded = '\r'; break;
            case 't':  decoded = '\t'; break;
            case 'u': {
                if (c->pos + 4 > c->len)
                    return false;
                uint32_t cp = 0;
                for (int i = 0; i < 4; i++) {
                    int d = hex_digit(c->data[c->pos++]);
                    if (d < 0)
                        return false;
                    cp = (cp << 4) | (uint32_t)d;
                }
                if (cp >= 0xD800u && cp <= 0xDBFFu) {
                    if (c->pos + 6 <= c->len &&
                        c->data[c->pos] == '\\' &&
                        c->data[c->pos + 1] == 'u') {
                        uint32_t low = 0;
                        c->pos += 2;
                        for (int i = 0; i < 4; i++) {
                            int d = hex_digit(c->data[c->pos++]);
                            if (d < 0)
                                return false;
                            low = (low << 4) | (uint32_t)d;
                        }
                        if (low < 0xDC00u || low > 0xDFFFu)
                            return false;
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    } else {
                        return false;
                    }
                } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                    return false;
                }
                if (!append_utf8(out, cap, &out_len, cp, truncated))
                    return false;
                continue;
            }
            default:
                return false;
            }
            if (out && cap > 0) {
                if (out_len + 1 < cap)
                    out[out_len++] = decoded;
                else if (truncated)
                    *truncated = true;
            }
        } else {
            if (out && cap > 0) {
                if (out_len + 1 < cap)
                    out[out_len++] = (char)ch;
                else if (truncated)
                    *truncated = true;
            }
        }
    }

    return false;
}

static bool
parse_int(json_cursor *c, int64_t *out)
{
    skip_ws(c);
    if (c->pos >= c->len)
        return false;

    size_t start = c->pos;
    bool neg = false;
    if (c->data[c->pos] == '-') {
        neg = true;
        c->pos++;
    }
    if (c->pos >= c->len || !isdigit((unsigned char)c->data[c->pos]))
        return false;

    int64_t val = 0;
    while (c->pos < c->len && isdigit((unsigned char)c->data[c->pos])) {
        int digit = c->data[c->pos++] - '0';
        if (val > (INT64_MAX - digit) / 10)
            return false;
        val = val * 10 + digit;
    }

    /* Reject fractional or exponent numbers for integer fields like version. */
    if (c->pos < c->len &&
        (c->data[c->pos] == '.' || c->data[c->pos] == 'e' || c->data[c->pos] == 'E')) {
        c->pos = start;
        return false;
    }

    *out = neg ? -val : val;
    return true;
}

static bool skip_value(json_cursor *c);

static bool
skip_number(json_cursor *c)
{
    skip_ws(c);
    if (c->pos >= c->len)
        return false;

    if (c->data[c->pos] == '-')
        c->pos++;
    if (c->pos >= c->len || !isdigit((unsigned char)c->data[c->pos]))
        return false;
    if (c->data[c->pos] == '0') {
        c->pos++;
    } else {
        while (c->pos < c->len && isdigit((unsigned char)c->data[c->pos]))
            c->pos++;
    }
    if (c->pos < c->len && c->data[c->pos] == '.') {
        c->pos++;
        if (c->pos >= c->len || !isdigit((unsigned char)c->data[c->pos]))
            return false;
        while (c->pos < c->len && isdigit((unsigned char)c->data[c->pos]))
            c->pos++;
    }
    if (c->pos < c->len && (c->data[c->pos] == 'e' || c->data[c->pos] == 'E')) {
        c->pos++;
        if (c->pos < c->len && (c->data[c->pos] == '+' || c->data[c->pos] == '-'))
            c->pos++;
        if (c->pos >= c->len || !isdigit((unsigned char)c->data[c->pos]))
            return false;
        while (c->pos < c->len && isdigit((unsigned char)c->data[c->pos]))
            c->pos++;
    }
    return true;
}

static bool
skip_literal(json_cursor *c, const char *lit)
{
    size_t n = strlen(lit);
    skip_ws(c);
    if (c->pos + n <= c->len && memcmp(c->data + c->pos, lit, n) == 0) {
        c->pos += n;
        return true;
    }
    return false;
}

static bool
parse_bool(json_cursor *c, bool *out)
{
    if (skip_literal(c, "true")) {
        *out = true;
        return true;
    }
    if (skip_literal(c, "false")) {
        *out = false;
        return true;
    }
    return false;
}

static bool
skip_object(json_cursor *c)
{
    if (!consume_char(c, '{'))
        return false;
    if (++c->depth > JSON_MAX_DEPTH)
        return false;

    if (consume_char(c, '}')) {
        c->depth--;
        return true;
    }

    for (;;) {
        if (!parse_string(c, NULL, 0, NULL))
            return false;
        if (!consume_char(c, ':'))
            return false;
        if (!skip_value(c))
            return false;
        if (consume_char(c, ','))
            continue;
        if (consume_char(c, '}')) {
            c->depth--;
            return true;
        }
        return false;
    }
}

static bool
skip_array(json_cursor *c)
{
    if (!consume_char(c, '['))
        return false;
    if (++c->depth > JSON_MAX_DEPTH)
        return false;

    if (consume_char(c, ']')) {
        c->depth--;
        return true;
    }

    for (;;) {
        if (!skip_value(c))
            return false;
        if (consume_char(c, ','))
            continue;
        if (consume_char(c, ']')) {
            c->depth--;
            return true;
        }
        return false;
    }
}

static bool
skip_value(json_cursor *c)
{
    skip_ws(c);
    if (c->pos >= c->len)
        return false;

    char ch = c->data[c->pos];
    if (ch == '"')
        return parse_string(c, NULL, 0, NULL);
    if (ch == '{')
        return skip_object(c);
    if (ch == '[')
        return skip_array(c);
    if (ch == 't')
        return skip_literal(c, "true");
    if (ch == 'f')
        return skip_literal(c, "false");
    if (ch == 'n')
        return skip_literal(c, "null");
    if (ch == '-' || isdigit((unsigned char)ch))
        return skip_number(c);
    return false;
}

static bool
str_nonempty_eq(const char *a, const char *b)
{
    return a && b && a[0] != '\0' && b[0] != '\0' && strcmp(a, b) == 0;
}

static bool
str_nonempty_ascii_caseeq(const char *a, const char *b)
{
    if (!a || !b || a[0] == '\0' || b[0] == '\0')
        return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Match pattern against candidate. Supports a trailing '*' prefix wildcard
 * (requiring at least one literal prefix character and at least one trailing
 * character in candidate, so "*" alone never matches everything).
 */
static bool
str_nonempty_pattern_match(const char *pattern, const char *candidate,
                           bool case_insensitive)
{
    if (!pattern || !candidate || pattern[0] == '\0' || candidate[0] == '\0')
        return false;

    size_t plen = strlen(pattern);
    if (pattern[plen - 1u] == '*') {
        if (plen < 2u)
            return false;
        size_t prefix_len = plen - 1u;
        size_t clen = strlen(candidate);
        if (clen <= prefix_len)
            return false;
        if (case_insensitive) {
            for (size_t i = 0; i < prefix_len; i++) {
                if (tolower((unsigned char)pattern[i]) !=
                    tolower((unsigned char)candidate[i])) {
                    return false;
                }
            }
            return true;
        }
        return memcmp(pattern, candidate, prefix_len) == 0;
    }

    return case_insensitive
        ? str_nonempty_ascii_caseeq(pattern, candidate)
        : str_nonempty_eq(pattern, candidate);
}

static bool
parse_entry_object(json_cursor *c, const garnet_gl_process_identity *proc,
                   bool *matched_out)
{
    char key[64];
    char val[GARNET_GL_PATH_CAP];
    bool entry_matched = false;

    if (!consume_char(c, '{'))
        return false;
    if (++c->depth > JSON_MAX_DEPTH)
        return false;

    if (consume_char(c, '}')) {
        c->depth--;
        return true;
    }

    for (;;) {
        bool key_trunc = false;
        if (!parse_string(c, key, sizeof(key), &key_trunc))
            return false;
        if (!consume_char(c, ':'))
            return false;

        skip_ws(c);
        if (!key_trunc && c->pos < c->len && c->data[c->pos] == '"' &&
            (strcmp(key, "bundleId") == 0 ||
             strcmp(key, "executablePath") == 0 ||
             strcmp(key, "basename") == 0)) {
            bool val_trunc = false;
            if (!parse_string(c, val, sizeof(val), &val_trunc))
                return false;
            if (!val_trunc && proc) {
                if (strcmp(key, "bundleId") == 0 &&
                    str_nonempty_pattern_match(val, proc->bundle_id, true)) {
                    entry_matched = true;
                } else if (strcmp(key, "executablePath") == 0 &&
                           str_nonempty_pattern_match(val, proc->executable_path, false)) {
                    entry_matched = true;
                } else if (strcmp(key, "basename") == 0 &&
                           str_nonempty_pattern_match(val, proc->basename, false)) {
                    entry_matched = true;
                }
            }
        } else {
            if (!skip_value(c))
                return false;
        }

        if (consume_char(c, ','))
            continue;
        if (consume_char(c, '}')) {
            c->depth--;
            if (entry_matched && matched_out)
                *matched_out = true;
            return true;
        }
        return false;
    }
}

static bool
parse_entry_array(json_cursor *c, const garnet_gl_process_identity *proc,
                  bool allow_string_entries, bool *matched_out)
{
    if (!consume_char(c, '['))
        return false;
    if (++c->depth > JSON_MAX_DEPTH)
        return false;

    if (consume_char(c, ']')) {
        c->depth--;
        return true;
    }

    for (;;) {
        skip_ws(c);
        if (allow_string_entries && c->pos < c->len && c->data[c->pos] == '"') {
            char val[GARNET_GL_PATH_CAP];
            bool val_trunc = false;
            if (!parse_string(c, val, sizeof(val), &val_trunc))
                return false;
            if (!val_trunc && proc && val[0] != '\0') {
                if (val[0] == '/') {
                    if (str_nonempty_pattern_match(val, proc->executable_path, false) &&
                        matched_out) {
                        *matched_out = true;
                    }
                } else if ((str_nonempty_pattern_match(val, proc->bundle_id, true) ||
                            str_nonempty_pattern_match(val, proc->basename, false)) &&
                           matched_out) {
                    *matched_out = true;
                }
            }
        } else {
            if (!parse_entry_object(c, proc, matched_out))
                return false;
        }
        if (consume_char(c, ','))
            continue;
        if (consume_char(c, ']')) {
            c->depth--;
            return true;
        }
        return false;
    }
}

static char *
read_regular_file_bounded(const char *path, size_t *out_len)
{
    if (out_len)
        *out_len = 0;
    if (!path || path[0] == '\0')
        return NULL;

    struct stat st;
    if (lstat(path, &st) != 0)
        return NULL;
    if (!S_ISREG(st.st_mode))
        return NULL;
    if (st.st_size <= 0 ||
        (uint64_t)st.st_size > (uint64_t)GARNET_GL_DENYLIST_MAX_FILE_BYTES) {
        return NULL;
    }

    int flags = O_RDONLY;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags);
    if (fd < 0)
        return NULL;

    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) ||
        fst.st_size <= 0 ||
        (uint64_t)fst.st_size > (uint64_t)GARNET_GL_DENYLIST_MAX_FILE_BYTES) {
        close(fd);
        return NULL;
    }

    size_t size = (size_t)fst.st_size;
    char *buf = (char *)malloc(size + 1u);
    if (!buf) {
        close(fd);
        return NULL;
    }

    size_t total = 0;
    while (total < size) {
        ssize_t n = read(fd, buf + total, size - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    if (out_len)
        *out_len = total;
    return buf;
}

static bool
parse_legacy_denylist_json_internal(const char *json, size_t len,
                                    const garnet_gl_process_identity *proc,
                                    bool *valid_out, bool *matched_out)
{
    if (valid_out)
        *valid_out = false;
    if (matched_out)
        *matched_out = false;
    if (!json || len == 0)
        return false;

    json_cursor c = {
        .data = json,
        .len = len,
        .pos = 0,
        .depth = 0,
    };

    if (c.len >= 3 &&
        (unsigned char)c.data[0] == 0xEFu &&
        (unsigned char)c.data[1] == 0xBBu &&
        (unsigned char)c.data[2] == 0xBFu) {
        c.pos = 3;
    }

    if (!consume_char(&c, '{'))
        return false;

    bool has_version = false;
    int64_t version = 0;
    bool matched = false;

    if (!consume_char(&c, '}')) {
        for (;;) {
            char key[64];
            bool key_trunc = false;
            if (!parse_string(&c, key, sizeof(key), &key_trunc))
                return false;
            if (!consume_char(&c, ':'))
                return false;

            if (!key_trunc && strcmp(key, "version") == 0) {
                if (!parse_int(&c, &version))
                    return false;
                has_version = true;
            } else if (!key_trunc && strcmp(key, "denied") == 0) {
                if (!parse_entry_array(&c, proc, false, &matched))
                    return false;
            } else {
                if (!skip_value(&c))
                    return false;
            }

            if (consume_char(&c, ','))
                continue;
            if (consume_char(&c, '}'))
                break;
            return false;
        }
    }

    skip_ws(&c);
    if (c.pos != c.len)
        return false;

    if (has_version && version != GARNET_GL_DENYLIST_SCHEMA_VERSION)
        return false;

    if (valid_out)
        *valid_out = true;
    if (matched_out)
        *matched_out = matched;
    return true;
}

bool
garnet_gl_denylist_match_json(const char *json, size_t len,
                              const garnet_gl_process_identity *proc)
{
    if (!proc)
        return false;
    bool valid = false;
    bool matched = false;
    if (!parse_legacy_denylist_json_internal(json, len, proc, &valid, &matched))
        return false;
    return valid && matched;
}

static bool
parse_legacy_denylist_file_internal(const char *path,
                                    const garnet_gl_process_identity *proc,
                                    bool *valid_out, bool *matched_out)
{
    if (valid_out)
        *valid_out = false;
    if (matched_out)
        *matched_out = false;
    size_t len = 0;
    char *buf = read_regular_file_bounded(path, &len);
    if (!buf)
        return false;
    bool ok = parse_legacy_denylist_json_internal(buf, len, proc, valid_out, matched_out);
    free(buf);
    return ok;
}

bool
garnet_gl_denylist_match_file(const char *path,
                              const garnet_gl_process_identity *proc)
{
    if (!proc)
        return false;
    bool valid = false;
    bool matched = false;
    if (!parse_legacy_denylist_file_internal(path, proc, &valid, &matched))
        return false;
    return valid && matched;
}

static bool
is_java_basename(const char *basename)
{
    return str_nonempty_eq(basename, "java") || str_nonempty_eq(basename, "javaw");
}

static bool
token_has_lwjgl_zink_libname(const char *tok, size_t tok_len)
{
    static const char prefix[] = "-Dorg.lwjgl.opengl.libname=";
    const size_t prefix_len = sizeof(prefix) - 1u;

    while (tok_len >= 2u &&
           ((tok[0] == '"' && tok[tok_len - 1u] == '"') ||
            (tok[0] == '\'' && tok[tok_len - 1u] == '\''))) {
        tok++;
        tok_len -= 2u;
    }

    if (tok_len <= prefix_len || memcmp(tok, prefix, prefix_len) != 0)
        return false;

    const char *val = tok + prefix_len;
    size_t val_len = tok_len - prefix_len;
    while (val_len >= 2u &&
           ((val[0] == '"' && val[val_len - 1u] == '"') ||
            (val[0] == '\'' && val[val_len - 1u] == '\''))) {
        val++;
        val_len -= 2u;
    }

    if (val_len == 0)
        return false;

    /* Match explicit GarnetZinkGLDriver bundle or libGLzink shim path/name. */
    static const char needle_bundle[] = "GarnetZinkGLDriver";
    static const char needle_shim[] = "libGLzink";
    const size_t n1 = sizeof(needle_bundle) - 1u;
    const size_t n2 = sizeof(needle_shim) - 1u;

    for (size_t i = 0; i < val_len; i++) {
        if (i + n1 <= val_len && memcmp(val + i, needle_bundle, n1) == 0)
            return true;
        if (i + n2 <= val_len && memcmp(val + i, needle_shim, n2) == 0)
            return true;
    }
    return false;
}

bool
garnet_gl_has_explicit_lwjgl_zink_arg(const char *args_or_token)
{
    if (!args_or_token || args_or_token[0] == '\0')
        return false;

    const char *p = args_or_token;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            p++;
        if (*p == '\0')
            break;

        const char *start = p;
        char quote = 0;
        while (*p != '\0') {
            if (quote != 0) {
                if (*p == quote)
                    quote = 0;
                p++;
            } else if (*p == '"' || *p == '\'') {
                quote = *p++;
            } else if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
                break;
            } else {
                p++;
            }
        }
        if (token_has_lwjgl_zink_libname(start, (size_t)(p - start)))
            return true;
    }
    return false;
}

bool
garnet_gl_is_builtin_whitelisted(const garnet_gl_process_identity *proc,
                                 const char *java_tool_options)
{
    if (!proc)
        return false;

    /* Validated OpenGL 4.6 bundle targets: Minecraft/LWJGL launchers and Blender. */
    static const char *const kBuiltinBundlePatterns[] = {
        "org.prismlauncher.*",
        "net.minecraft.*",
        "com.mojang.*",
        "org.blenderfoundation.blender",
    };
    for (size_t i = 0;
         i < sizeof(kBuiltinBundlePatterns) / sizeof(kBuiltinBundlePatterns[0]);
         i++) {
        if (str_nonempty_pattern_match(kBuiltinBundlePatterns[i], proc->bundle_id, true))
            return true;
    }

    /* CLI or unwrapped Blender executable launches without a main bundle ID. */
    if (str_nonempty_eq(proc->basename, "Blender") &&
        (!proc->bundle_id || proc->bundle_id[0] == '\0' ||
         str_nonempty_ascii_caseeq(proc->bundle_id, "org.blenderfoundation.blender"))) {
        return true;
    }

    /* Java/LWJGL processes explicitly loading GarnetZinkGLDriver via -Dorg.lwjgl.opengl.libname. */
    if (is_java_basename(proc->basename)) {
        if (proc->explicit_lwjgl_zink ||
            garnet_gl_has_explicit_lwjgl_zink_arg(java_tool_options)) {
            return true;
        }
    }

    return false;
}

bool
garnet_gl_routing_parse_json(const char *json, size_t len,
                             const garnet_gl_process_identity *proc,
                             garnet_gl_routing_parse_result *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    out->enabled = true;
    out->mode = GARNET_GL_MODE_WHITELIST;

    if (!json || len == 0)
        return false;

    json_cursor c = {
        .data = json,
        .len = len,
        .pos = 0,
        .depth = 0,
    };

    if (c.len >= 3 &&
        (unsigned char)c.data[0] == 0xEFu &&
        (unsigned char)c.data[1] == 0xBBu &&
        (unsigned char)c.data[2] == 0xBFu) {
        c.pos = 3;
    }

    if (!consume_char(&c, '{'))
        return false;

    int64_t version = 0;
    garnet_gl_routing_parse_result parsed;
    memset(&parsed, 0, sizeof(parsed));
    parsed.enabled = true;
    parsed.mode = GARNET_GL_MODE_WHITELIST;

    if (!consume_char(&c, '}')) {
        for (;;) {
            char key[64];
            bool key_trunc = false;
            if (!parse_string(&c, key, sizeof(key), &key_trunc))
                return false;
            if (!consume_char(&c, ':'))
                return false;

            if (!key_trunc && strcmp(key, "version") == 0) {
                if (!parse_int(&c, &version))
                    return false;
                parsed.has_version = true;
            } else if (!key_trunc && strcmp(key, "enabled") == 0) {
                if (!parse_bool(&c, &parsed.enabled))
                    return false;
                parsed.has_enabled = true;
            } else if (!key_trunc && strcmp(key, "mode") == 0) {
                char mode_str[32];
                bool mode_trunc = false;
                if (!parse_string(&c, mode_str, sizeof(mode_str), &mode_trunc))
                    return false;
                if (mode_trunc)
                    return false;
                if (str_nonempty_ascii_caseeq(mode_str, "whitelist")) {
                    parsed.mode = GARNET_GL_MODE_WHITELIST;
                    parsed.has_mode = true;
                } else if (str_nonempty_ascii_caseeq(mode_str, "denylist")) {
                    parsed.mode = GARNET_GL_MODE_DENYLIST;
                    parsed.has_mode = true;
                } else {
                    return false;
                }
            } else if (!key_trunc && strcmp(key, "allowed") == 0) {
                if (!parse_entry_array(&c, proc, true, &parsed.allowed_matched))
                    return false;
            } else if (!key_trunc && strcmp(key, "denied") == 0) {
                if (!parse_entry_array(&c, proc, true, &parsed.denied_matched))
                    return false;
            } else {
                if (!skip_value(&c))
                    return false;
            }

            if (consume_char(&c, ','))
                continue;
            if (consume_char(&c, '}'))
                break;
            return false;
        }
    }

    skip_ws(&c);
    if (c.pos != c.len)
        return false;

    if (parsed.has_version) {
        if (version < GARNET_GL_DENYLIST_SCHEMA_VERSION ||
            version > GARNET_GL_ROUTING_SCHEMA_VERSION) {
            return false;
        }
        parsed.version = (int)version;
    }

    parsed.valid = true;
    *out = parsed;
    return true;
}

bool
garnet_gl_routing_parse_file(const char *path,
                             const garnet_gl_process_identity *proc,
                             garnet_gl_routing_parse_result *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    out->enabled = true;
    out->mode = GARNET_GL_MODE_WHITELIST;

    size_t len = 0;
    char *buf = read_regular_file_bounded(path, &len);
    if (!buf)
        return false;

    bool ok = garnet_gl_routing_parse_json(buf, len, proc, out);
    free(buf);
    return ok;
}

static bool
env_forces_fallback(const garnet_gl_env_overrides *env)
{
    if (!env)
        return false;
    if (env->garnet_gl_zink && strcmp(env->garnet_gl_zink, "0") == 0)
        return true;
    if (env->garnet_gl_fallback && strcmp(env->garnet_gl_fallback, "1") == 0)
        return true;
    if (env->glfw_zink_egl && strcmp(env->glfw_zink_egl, "0") == 0)
        return true;
    return false;
}

static bool
is_v2_routing_policy(const garnet_gl_routing_parse_result *r)
{
    return r && r->valid &&
           ((r->has_version && r->version >= GARNET_GL_ROUTING_SCHEMA_VERSION) ||
            r->has_mode);
}

bool
garnet_gl_should_fallback_v2(const garnet_gl_env_overrides *env,
                             const garnet_gl_process_identity *proc,
                             const char *system_routing_path,
                             const char *system_denylist_path)
{
    if (env_forces_fallback(env))
        return true;

    if (!proc)
        return true;

    const char *java_opts = env ? env->java_tool_options : NULL;

    /* Explicit v2 routing config path override. */
    if (env && env->routing_path_override && env->routing_path_override[0] != '\0') {
        garnet_gl_routing_parse_result ov;
        if (garnet_gl_routing_parse_file(env->routing_path_override, proc, &ov) &&
            is_v2_routing_policy(&ov)) {
            if (ov.has_enabled && !ov.enabled)
                return true;
            if (ov.mode == GARNET_GL_MODE_DENYLIST)
                return ov.denied_matched;
            if (ov.denied_matched)
                return true;
            return !(ov.allowed_matched ||
                     garnet_gl_is_builtin_whitelisted(proc, java_opts));
        }
        /* Missing or malformed override fails safe to built-in whitelist mode. */
        return !garnet_gl_is_builtin_whitelisted(proc, java_opts);
    }

    /* Backwards-compatible explicit legacy v1 denylist path override. */
    if (env && env->denylist_path_override && env->denylist_path_override[0] != '\0') {
        return garnet_gl_denylist_match_file(env->denylist_path_override, proc);
    }

    garnet_gl_routing_parse_result sys_cfg;
    garnet_gl_routing_parse_result user_cfg;
    memset(&sys_cfg, 0, sizeof(sys_cfg));
    memset(&user_cfg, 0, sizeof(user_cfg));

    if (system_routing_path && system_routing_path[0] != '\0')
        (void)garnet_gl_routing_parse_file(system_routing_path, proc, &sys_cfg);

    if (env && env->home_dir && env->home_dir[0] != '\0') {
        char user_routing_path[GARNET_GL_PATH_CAP];
        int n = snprintf(user_routing_path, sizeof(user_routing_path), "%s%s",
                         env->home_dir, GARNET_GL_USER_ROUTING_SUFFIX);
        if (n > 0 && (size_t)n < sizeof(user_routing_path))
            (void)garnet_gl_routing_parse_file(user_routing_path, proc, &user_cfg);
    }

    /* Respect explicit disabled state even in legacy v1 opengl-routing.json. */
    if ((sys_cfg.valid && sys_cfg.has_enabled && !sys_cfg.enabled) ||
        (user_cfg.valid && user_cfg.has_enabled && !user_cfg.enabled)) {
        return true;
    }

    bool sys_legacy_valid = false;
    bool sys_legacy_denied = false;
    if (system_denylist_path && system_denylist_path[0] != '\0') {
        (void)parse_legacy_denylist_file_internal(system_denylist_path, proc,
                                                  &sys_legacy_valid,
                                                  &sys_legacy_denied);
    }

    bool user_legacy_valid = false;
    bool user_legacy_denied = false;
    if (env && env->home_dir && env->home_dir[0] != '\0') {
        char user_deny_path[GARNET_GL_PATH_CAP];
        int n = snprintf(user_deny_path, sizeof(user_deny_path), "%s%s",
                         env->home_dir, GARNET_GL_USER_DENYLIST_SUFFIX);
        if (n > 0 && (size_t)n < sizeof(user_deny_path)) {
            (void)parse_legacy_denylist_file_internal(user_deny_path, proc,
                                                      &user_legacy_valid,
                                                      &user_legacy_denied);
        }
    }

    bool sys_is_v2 = is_v2_routing_policy(&sys_cfg);
    bool user_is_v2 = is_v2_routing_policy(&user_cfg);

    if (sys_is_v2 || user_is_v2) {
        garnet_gl_routing_mode mode = GARNET_GL_MODE_WHITELIST;
        if (sys_is_v2 && sys_cfg.has_mode)
            mode = sys_cfg.mode;
        if (user_is_v2 && user_cfg.has_mode)
            mode = user_cfg.mode;

        bool denied = (sys_is_v2 && sys_cfg.denied_matched) ||
                      (user_is_v2 && user_cfg.denied_matched) ||
                      sys_legacy_denied || user_legacy_denied;
        if (mode == GARNET_GL_MODE_DENYLIST)
            return denied;

        if (denied)
            return true;

        bool allowed = (sys_is_v2 && sys_cfg.allowed_matched) ||
                       (user_is_v2 && user_cfg.allowed_matched) ||
                       garnet_gl_is_builtin_whitelisted(proc, java_opts);
        return !allowed;
    }

    /* No v2 opengl-routing.json exists: fall back to legacy opengl-denylist.json
     * in denylist mode when a valid legacy denylist file is present.
     */
    if (sys_legacy_valid || user_legacy_valid)
        return sys_legacy_denied || user_legacy_denied;

    /* Default policy when no config exists: whitelist mode with built-in targets. */
    return !garnet_gl_is_builtin_whitelisted(proc, java_opts);
}

bool
garnet_gl_should_fallback_ex(const garnet_gl_env_overrides *env,
                             const garnet_gl_process_identity *proc,
                             const char *system_denylist_path)
{
    /* When a caller supplies an explicit system_denylist_path (such as unit tests),
     * avoid reading the host's live system opengl-routing.json unless overridden.
     */
    const char *sys_routing = system_denylist_path ? "" : GARNET_GL_SYSTEM_ROUTING_PATH;
    const char *sys_denylist = system_denylist_path
        ? system_denylist_path
        : GARNET_GL_SYSTEM_DENYLIST_PATH;
    return garnet_gl_should_fallback_v2(env, proc, sys_routing, sys_denylist);
}

static const char *
path_basename_ptr(const char *path)
{
    if (!path || path[0] == '\0')
        return NULL;
    const char *slash = strrchr(path, '/');
    if (!slash)
        return path;
    return slash[1] != '\0' ? (slash + 1) : NULL;
}

static bool
current_process_has_explicit_lwjgl_zink_argv(void)
{
#ifdef __APPLE__
    int *argc_p = _NSGetArgc();
    char ***argv_p = _NSGetArgv();
    if (argc_p && argv_p && *argv_p) {
        int argc = *argc_p;
        char **argv = *argv_p;
        for (int i = 1; i < argc; i++) {
            if (argv[i] && garnet_gl_has_explicit_lwjgl_zink_arg(argv[i]))
                return true;
        }
    }
    return false;
#else
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0)
        return false;

    char buf[65536];
    size_t total = 0;
    while (total < sizeof(buf) - 1u) {
        ssize_t n = read(fd, buf + total, sizeof(buf) - 1u - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';

    size_t pos = 0;
    bool first = true;
    while (pos < total) {
        const char *arg = buf + pos;
        size_t alen = strlen(arg);
        if (!first && alen > 0 && garnet_gl_has_explicit_lwjgl_zink_arg(arg))
            return true;
        first = false;
        pos += alen + 1u;
    }
    return false;
#endif
}

bool
garnet_gl_should_fallback_current_process(void)
{
    const char *java_tool_opts = getenv("JAVA_TOOL_OPTIONS");
    const char *underscore_java_opts = getenv("_JAVA_OPTIONS");

    garnet_gl_env_overrides env = {
        .garnet_gl_fallback = getenv("GARNET_GL_FALLBACK"),
        .glfw_zink_egl = getenv("GLFW_ZINK_EGL"),
        .denylist_path_override = getenv("GARNET_GL_DENYLIST_PATH"),
        .home_dir = getenv("HOME"),
        .garnet_gl_zink = getenv("GARNET_GL_ZINK"),
        .routing_path_override = getenv("GARNET_GL_ROUTING_PATH"),
        .java_tool_options = java_tool_opts,
    };

    if (env_forces_fallback(&env))
        return true;

    char exec_buf[GARNET_GL_PATH_CAP];
    exec_buf[0] = '\0';
    char *heap_exec = NULL;
    char *heap_resolved = NULL;
    const char *raw_exec = NULL;
    char bundle_buf[512];
    bundle_buf[0] = '\0';

#ifdef __APPLE__
    uint32_t exec_size = (uint32_t)sizeof(exec_buf);
    if (_NSGetExecutablePath(exec_buf, &exec_size) == 0) {
        raw_exec = exec_buf;
    } else if (exec_size > sizeof(exec_buf) && exec_size <= 65536u) {
        heap_exec = (char *)malloc(exec_size);
        if (heap_exec && _NSGetExecutablePath(heap_exec, &exec_size) == 0)
            raw_exec = heap_exec;
    }

    CFBundleRef main_bundle = CFBundleGetMainBundle();
    if (main_bundle) {
        CFStringRef bid = CFBundleGetIdentifier(main_bundle);
        if (bid) {
            if (!CFStringGetCString(bid, bundle_buf, (CFIndex)sizeof(bundle_buf),
                                    kCFStringEncodingUTF8)) {
                bundle_buf[0] = '\0';
            }
        }
    }
#else
    ssize_t n = readlink("/proc/self/exe", exec_buf, sizeof(exec_buf) - 1u);
    if (n > 0 && (size_t)n < sizeof(exec_buf) - 1u) {
        exec_buf[(size_t)n] = '\0';
        raw_exec = exec_buf;
    } else if (n > 0) {
        size_t cap = 16384u;
        heap_exec = (char *)malloc(cap);
        if (heap_exec) {
            ssize_t hn = readlink("/proc/self/exe", heap_exec, cap - 1u);
            if (hn > 0 && (size_t)hn < cap) {
                heap_exec[(size_t)hn] = '\0';
                raw_exec = heap_exec;
            }
        }
    }
#endif

    const char *exec_path = NULL;
    if (raw_exec && raw_exec[0] != '\0') {
        heap_resolved = realpath(raw_exec, NULL);
        exec_path = heap_resolved ? heap_resolved : raw_exec;
    }

    bool explicit_lwjgl = current_process_has_explicit_lwjgl_zink_argv() ||
                          garnet_gl_has_explicit_lwjgl_zink_arg(java_tool_opts) ||
                          garnet_gl_has_explicit_lwjgl_zink_arg(underscore_java_opts);

    garnet_gl_process_identity proc = {
        .bundle_id = bundle_buf[0] != '\0' ? bundle_buf : NULL,
        .executable_path = exec_path,
        .basename = path_basename_ptr(exec_path),
        .explicit_lwjgl_zink = explicit_lwjgl,
    };

    bool res = garnet_gl_should_fallback_v2(&env, &proc,
                                            GARNET_GL_SYSTEM_ROUTING_PATH,
                                            GARNET_GL_SYSTEM_DENYLIST_PATH);
    free(heap_resolved);
    free(heap_exec);
    return res;
}
