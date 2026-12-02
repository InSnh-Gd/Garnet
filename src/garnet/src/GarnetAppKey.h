// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetAppKey.h: 60-bit FNV-1a process-name key and 64-bit packed verb
// argument encoding shared between the Garnet kernel engine and user CLI.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4A_COMM_MAX     16u
#define RDNA4A_OP_SHIFT     60u
#define RDNA4A_KEY_MASK     ((1ULL << RDNA4A_OP_SHIFT) - 1ULL)

#define RDNA4A_OP_ADD       1u
#define RDNA4A_OP_REMOVE    2u
#define RDNA4A_OP_LIST      3u
#define RDNA4A_OP_STRIKES   4u
#define RDNA4A_OP_CLEAR     5u

static inline uint64_t rdna4a_comm_key(const char *name) {
    uint64_t h = 0xcbf29ce484222325ULL;
    if (name != NULL) {
        for (uint32_t i = 0; i < RDNA4A_COMM_MAX && name[i] != '\0'; ++i) {
            h ^= (uint8_t)name[i];
            h *= 0x100000001b3ULL;
        }
    }
    h &= RDNA4A_KEY_MASK;
    return h != 0ull ? h : 1ull;   /* 0 is the empty slot */
}

static inline uint64_t rdna4a_arg(uint32_t op, uint64_t payload) {
    return (((uint64_t)(op & 0xFu)) << RDNA4A_OP_SHIFT) | (payload & RDNA4A_KEY_MASK);
}

static inline uint32_t rdna4a_op(uint64_t arg) {
    return (uint32_t)(arg >> RDNA4A_OP_SHIFT);
}

static inline uint64_t rdna4a_payload(uint64_t arg) {
    return arg & RDNA4A_KEY_MASK;
}

static const char *const kGarnetDefaultAppAllow[] = {
    "WallpaperAerialsExtension",
    "System Information",
    "system_profiler",
    "System Settings",
    "iconservicesagent",
    "Terminal",
    "com.apple.WebKit",
};

#define kGarnetDefaultAppAllowCount ((uint32_t)(sizeof(kGarnetDefaultAppAllow) / sizeof(kGarnetDefaultAppAllow[0])))

#ifdef __cplusplus
}
#endif
