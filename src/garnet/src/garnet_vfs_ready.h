// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pre-bsd_init / pre-mountroot VFS readiness gate for BootKC kext paths.
// On x86_64 macOS, PE_init_iokit() starts BootKC kext matching with preemption
// enabled before bsd_init() runs fdt_init(kernproc). Calling vnode_open()/namei()
// before kernproc->p_fd.fd_dirs_lock is initialized panics XNU with
// "Taking non-sleepable RW lock with preemption enabled".
#pragma once

#ifdef KERNEL
#include <IOKit/IOService.h>
#include <sys/vnode.h>
#endif

namespace garnet_vfs {

inline bool root_mounted_check(bool hasIobsd, bool hasRootVnode) {
    return hasIobsd && hasRootVnode;
}

#ifdef KERNEL
inline bool root_mounted() {
    IOService *res = IOService::getResourceService();
    if (!res) return false;
    OSObject *bsd = res->copyProperty("IOBSD");
    if (!bsd) return false;
    bsd->release();

    vnode_t rvp = vfs_rootvnode();
    if (!rvp) return false;
    vnode_put(rvp);
    return true;
}
#endif

} // namespace garnet_vfs
