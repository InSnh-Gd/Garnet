/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */

#include <mach/mach_types.h>
#include <libkern/OSKextLib.h>
#include "garnet_version.h"

kern_return_t _start(kmod_info_t *ki, void *data);
kern_return_t _stop(kmod_info_t *ki, void *data);

__private_extern__ kern_return_t _realmain(void);
__private_extern__ kern_return_t _antimain(void);

__private_extern__ kern_return_t _realmain(void) {
    return KERN_SUCCESS;
}

__private_extern__ kern_return_t _antimain(void) {
    return KERN_SUCCESS;
}

KMOD_EXPLICIT_DECL(org.garnet.driver, GARNET_KEXT_VERSION_STR, _start, _stop)

__private_extern__ kmod_start_func_t *_realmain_ptr = (kmod_start_func_t *)_realmain;
__private_extern__ kmod_stop_func_t  *_antimain_ptr = (kmod_stop_func_t *)_antimain;
