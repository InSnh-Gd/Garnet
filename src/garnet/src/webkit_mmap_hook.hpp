//
//  webkit_mmap_hook.hpp — Modular seam for Garnet's WebKit executable-mmap hook.
//
//  Backed by Garnet's standalone version-independent MACF hook
//  (webkit_mmap_hook.cpp), keeping hook installation separate from
//  GarnetDriver and policy logic.
//
#ifndef Garnet_webkit_mmap_hook_hpp
#define Garnet_webkit_mmap_hook_hpp

#include <stddef.h>
#include <stdint.h>

class IOService;

namespace garnet_webkit {

// Install the _mac_file_check_mmap hook (unless disabled by garnet-webkitgpu=0)
// and publish IORegistry telemetry on `owner`. Safe to call once in start();
// fails closed on any verification error without breaking driver startup.
void install(IOService *owner);

// Retry installation once root VFS / SysKC is ready when early BootKC start deferred.
void retry_deferred(IOService *owner);

// Restore original _mac_file_check_mmap bytes and drain active hook calls.
// Safe to call unconditionally in stop().
void uninstall();

// Runtime switch for VT XPC / replayd exact-binary executable mmap exemption
// (defaults ON unless garnet-gva=0 or garnet-webkitgpu=0 disables it).
void set_vt_xpc_mmap(bool enabled);
bool vt_xpc_mmap_enabled();

// Telemetry counters for status queries.
uint64_t allow_count();
uint64_t vt_xpc_allow_count();

// Copy current process name using resolved proc_best_name() when available, falling back to proc_name().
void current_proc_name(char *buf, size_t cap);

} // namespace garnet_webkit

#endif // Garnet_webkit_mmap_hook_hpp
