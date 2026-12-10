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

static bool
parse_denied_entry(json_cursor *c, const garnet_gl_process_identity *proc,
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
                    str_nonempty_ascii_caseeq(val, proc->bundle_id)) {
                    entry_matched = true;
                } else if (strcmp(key, "executablePath") == 0 &&
                           str_nonempty_eq(val, proc->executable_path)) {
                    entry_matched = true;
                } else if (strcmp(key, "basename") == 0 &&
                           str_nonempty_eq(val, proc->basename)) {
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
parse_denied_array(json_cursor *c, const garnet_gl_process_identity *proc,
                   bool *matched_out)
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
        if (!parse_denied_entry(c, proc, matched_out))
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

bool
garnet_gl_denylist_match_json(const char *json, size_t len,
                              const garnet_gl_process_identity *proc)
{
    if (!json || len == 0 || !proc)
        return false;

    json_cursor c = {
        .data = json,
        .len = len,
        .pos = 0,
        .depth = 0,
    };

    /* Skip UTF-8 BOM if present. */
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
                if (!parse_denied_array(&c, proc, &matched))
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

    return matched;
}

bool
garnet_gl_denylist_match_file(const char *path,
                              const garnet_gl_process_identity *proc)
{
    if (!path || path[0] == '\0' || !proc)
        return false;

    struct stat st;
    if (lstat(path, &st) != 0)
        return false;
    if (!S_ISREG(st.st_mode))
        return false;
    if (st.st_size <= 0 ||
        (uint64_t)st.st_size > (uint64_t)GARNET_GL_DENYLIST_MAX_FILE_BYTES) {
        return false;
    }

    int flags = O_RDONLY;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags);
    if (fd < 0)
        return false;

    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) ||
        fst.st_size <= 0 ||
        (uint64_t)fst.st_size > (uint64_t)GARNET_GL_DENYLIST_MAX_FILE_BYTES) {
        close(fd);
        return false;
    }

    size_t size = (size_t)fst.st_size;
    char *buf = (char *)malloc(size + 1u);
    if (!buf) {
        close(fd);
        return false;
    }

    size_t total = 0;
    while (total < size) {
        ssize_t n = read(fd, buf + total, size - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            close(fd);
            return false;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';

    bool matched = garnet_gl_denylist_match_json(buf, total, proc);
    free(buf);
    return matched;
}

bool
garnet_gl_should_fallback_ex(const garnet_gl_env_overrides *env,
                             const garnet_gl_process_identity *proc,
                             const char *system_denylist_path)
{
    if (env) {
        if (env->garnet_gl_fallback && strcmp(env->garnet_gl_fallback, "1") == 0)
            return true;
        if (env->glfw_zink_egl && strcmp(env->glfw_zink_egl, "0") == 0)
            return true;
    }

    if (!proc)
        return false;

    if (env && env->denylist_path_override && env->denylist_path_override[0] != '\0') {
        return garnet_gl_denylist_match_file(env->denylist_path_override, proc);
    }

    const char *sys_path = system_denylist_path
        ? system_denylist_path
        : GARNET_GL_SYSTEM_DENYLIST_PATH;
    if (sys_path[0] != '\0' && garnet_gl_denylist_match_file(sys_path, proc))
        return true;

    if (env && env->home_dir && env->home_dir[0] != '\0') {
        char user_path[GARNET_GL_PATH_CAP];
        int n = snprintf(user_path, sizeof(user_path), "%s%s",
                         env->home_dir, GARNET_GL_USER_DENYLIST_SUFFIX);
        if (n > 0 && (size_t)n < sizeof(user_path)) {
            if (garnet_gl_denylist_match_file(user_path, proc))
                return true;
        }
    }

    return false;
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

bool
garnet_gl_should_fallback_current_process(void)
{
    garnet_gl_env_overrides env = {
        .garnet_gl_fallback = getenv("GARNET_GL_FALLBACK"),
        .glfw_zink_egl = getenv("GLFW_ZINK_EGL"),
        .denylist_path_override = getenv("GARNET_GL_DENYLIST_PATH"),
        .home_dir = getenv("HOME"),
    };

    if ((env.garnet_gl_fallback && strcmp(env.garnet_gl_fallback, "1") == 0) ||
        (env.glfw_zink_egl && strcmp(env.glfw_zink_egl, "0") == 0)) {
        return true;
    }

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

    garnet_gl_process_identity proc = {
        .bundle_id = bundle_buf[0] != '\0' ? bundle_buf : NULL,
        .executable_path = exec_path,
        .basename = path_basename_ptr(exec_path),
    };

    bool res = garnet_gl_should_fallback_ex(&env, &proc, GARNET_GL_SYSTEM_DENYLIST_PATH);
    free(heap_resolved);
    free(heap_exec);
    return res;
}
