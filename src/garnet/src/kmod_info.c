/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */

#include <mach/mach_types.h>
#include <libkern/OSKextLib.h>
#include "garnet_version.h"

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

static kern_return_t garnet_driver_kmod_start(kmod_info_t *ki, void *data) {
    (void)ki;
    (void)data;
    return KERN_SUCCESS;
}

static kern_return_t garnet_driver_kmod_stop(kmod_info_t *ki, void *data) {
    (void)ki;
    (void)data;
    return KERN_SUCCESS;
}

__attribute__((visibility("default")))
KMOD_EXPLICIT_DECL(org.garnet.driver, GARNET_KEXT_VERSION_STR, _start, _stop)

/* libkmod c_start/c_stop dereference these globals as function pointers. */
__private_extern__ kmod_start_func_t *_realmain = garnet_driver_kmod_start;
__private_extern__ kmod_stop_func_t  *_antimain = garnet_driver_kmod_stop;
__private_extern__ int                _kext_apple_cc = __APPLE_CC__;
