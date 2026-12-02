// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetNativeClient.cpp: IOAccelGarnetNativeClient implementing 'GRNT'
// (ABI 1.16) open-policy enforcement, role-scoped selector filtering,
// canonical APP selector remapping (30->3, 31->21, 39->27), exact wire
// bounds checking, delegated IOAccelSubmitter2 support, and BAR0/GTT mapping.

#include "GarnetNativeClient.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <string.h>
#include <sys/kauth.h>
#include <sys/proc.h>

#include "GarnetAccelLink.hpp"
#include "GarnetAppKey.h"
#include "GarnetDriver.hpp"
#include "webkit_mmap_hook.hpp"
#include "amd/amdgpu_log.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_open_policy_pure.h"
#include "amd/native_s1c.h"

#define super IOUserClient

OSDefineMetaClassAndStructors(IOAccelGarnetNativeClient, IOUserClient)

namespace {

using namespace rdna4native::policy;

enum ClientRole : uint32_t {
    kRoleNone         = 0u,
    kRoleAdmin        = 1u,
    kRoleWindowServer = 2u,
    kRoleApp          = 3u,
    kRoleVideoHelper  = 4u,
};

bool classify_caller(task_t task, uint32_t route, uint32_t *outRole, uint64_t *outAppKey) {
    if (!outRole || !outAppKey) return false;
    *outRole = kRoleNone;
    *outAppKey = 0ull;

    const bool isAdmin = (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
    const uid_t uid = kauth_getuid();
    char comm[MAXCOMLEN + 1] {};
    garnet_webkit::current_proc_name(comm, sizeof(comm));

    if (isAdmin) {
        *outRole = kRoleAdmin;
        return true;
    }

    if (uid == 88u) {
        *outRole = kRoleWindowServer;
        return true;
    }

    // Video helpers (VTDecoderXPCService*, VTEncoderXPCService*, replayd, GarnetVideoDec*)
    if (video_helper_name(comm)) {
        if (!amdgpu::vcn5::vt_enabled() || amdgpu::vcn5::vt_proc_denied(comm, false)) {
            return false;
        }
        bool struck = false, denied = false, strict = false;
        (void)amdgpu::n1c_app_allowed(comm, &struck, &denied, &strict);
        if (struck || denied) return false;
        *outRole = kRoleVideoHelper;
        *outAppKey = rdna4a_comm_key(comm);
        return true;
    }

    // Ordinary sandboxed/non-root applications must come through the Accelerator route.
    if (route != kRouteAccelerator) return false;

    bool struck = false, denied = false, strict = false;
    if (!amdgpu::n1c_app_allowed(comm, &struck, &denied, &strict)) {
        return false;
    }
    *outRole = kRoleApp;
    *outAppKey = rdna4a_comm_key(comm);
    return true;
}

bool selector_allowed_for_role(uint32_t role, uint32_t sel) {
    if (role == kRoleAdmin) return true;
    if (role == kRoleWindowServer) {
        return sel != RDNA4N_SEL_READREGS;
    }
    if (role == kRoleApp || role == kRoleVideoHelper) {
        switch (sel) {
        case RDNA4N_SEL_HELLO:
        case RDNA4N_SEL_QUERYINFO:
        case RDNA4N_SEL_BOCREATE:
        case RDNA4N_SEL_BOFREE:
        case RDNA4N_SEL_GEMVA:
        case RDNA4N_SEL_CTX:
        case RDNA4N_SEL_SUBMIT:
        case RDNA4N_SEL_WAITSEQ:
        case RDNA4N_SEL_BO_IMPORT_HOST:
        case RDNA4N_SEL_BUFFER_COPY:
        case RDNA4N_SEL_BUFFER_FILL:
        case RDNA4N_SEL_QUERY_VIDEO:
        case RDNA4N_SEL_QUERY_TIMESTAMP:
        case RDNA4N_SEL_SDMA_RING_ALLOC:
        case RDNA4N_SEL_SDMA_RING_FREE:
        case RDNA4N_SEL_SDMA_SUBMIT:
        case RDNA4N_SEL_SDMA_QUERY:
        case RDNA4N_SEL_IOSURF_SHADOW_BIND:
        case RDNA4N_SEL_IOSURF_SHADOW_SEED:
            return true;
        default:
            return false;
        }
    }
    return false;
}

} // namespace

bool IOAccelGarnetNativeClient::openSession(IOService *provider, task_t task, uint32_t route) {
    if (!provider || !task) return false;
    IOService *drvSvc = garnet_driver_service_retained();
    if (!drvSvc) return false;
    GarnetDriver *drv = static_cast<GarnetDriver *>(drvSvc);

    const bool providerOk = rdna4native::policy::start_provider_ok(
        static_cast<rdna4native::policy::Route>(route),
        provider == drv,
        provider == garnet_accel_link::accelerator());
    if (!providerOk) {
        drvSvc->release();
        return false;
    }

    uint32_t role = kRoleNone;
    uint64_t appKey = 0ull;
    if (!classify_caller(task, route, &role, &appKey)) {
        drvSvc->release();
        return false;
    }

    const bool isWs = (role == kRoleWindowServer);
    amdgpu::N1cRef ref {};
    const IOReturn rc = amdgpu::n1c_open(*drv->bringupContext(), isWs, &ref);
    drvSvc->release();
    if (rc != kIOReturnSuccess) return false;

    if (role == kRoleApp || role == kRoleVideoHelper) {
        (void)amdgpu::n1c_mark_app(ref, appKey);
    }

    fTask  = task;
    fRoute = route;
    fRole  = role;
    fRef   = ref;
    fOpen  = true;
    return true;
}

void IOAccelGarnetNativeClient::closeSession(const char *how) {
    if (!fOpen) return;
    fOpen = false;
    IOUserClient *ownerUc = fDelegateClient ? fDelegateClient : this;
    amdgpu::n1c_release_session_aux(fRef);
    amdgpu::n1c_unmap_for_close(fRef, ownerUc);
    amdgpu::n1c_close(fRef, how);
    fRef = amdgpu::N1cRef{};
}

IOAccelGarnetNativeClient *IOAccelGarnetNativeClient::create(IOService *provider, task_t task,
                                                             void *securityID, UInt32 type,
                                                             uint32_t route) {
    if (!provider || !task || type != RDNA4N_UC_TYPE) return nullptr;
    IOAccelGarnetNativeClient *nc = OSTypeAlloc(IOAccelGarnetNativeClient);
    if (!nc) return nullptr;
    if (!nc->initWithTask(task, securityID, type, nullptr)) {
        nc->release();
        return nullptr;
    }
    if (!nc->openSession(provider, task, route)) {
        nc->release();
        return nullptr;
    }
    if (!nc->attach(provider) || !nc->start(provider)) {
        nc->closeSession("start-failed");
        nc->detach(provider);
        nc->release();
        return nullptr;
    }
    return nc;
}

IOAccelGarnetNativeClient *IOAccelGarnetNativeClient::createDelegated(IOService *provider, task_t task,
                                                                      void *securityID, UInt32 type,
                                                                      IOUserClient *delegateClient) {
    if (!provider || !task || !delegateClient) return nullptr;
    IOAccelGarnetNativeClient *nc = OSTypeAlloc(IOAccelGarnetNativeClient);
    if (!nc) return nullptr;
    if (!nc->initWithTask(task, securityID, type, nullptr)) {
        nc->release();
        return nullptr;
    }
    nc->fDelegated = true;
    nc->fDelegateClient = delegateClient;
    if (!nc->openSession(provider, task, rdna4native::policy::kRouteAccelerator)) {
        nc->release();
        return nullptr;
    }
    return nc;
}

void IOAccelGarnetNativeClient::closeDelegated(bool releaseSelf) {
    closeSession("submitter-close");
    fDelegateClient = nullptr;
    if (releaseSelf) release();
}

bool IOAccelGarnetNativeClient::readGpuTime(uint64_t *lastSubmittedAbsTime,
                                            uint64_t *accumulatedGpuTimeNs) const {
    if (!fOpen) return false;
    uint64_t gpuNs = 0ull;
    if (!amdgpu::n1c_read_session_gpu_time(fRef, &gpuNs)) return false;
    if (accumulatedGpuTimeNs) *accumulatedGpuTimeNs = gpuNs;
    if (lastSubmittedAbsTime) {
        uint64_t now = 0ull;
        clock_get_uptime(&now);
        *lastSubmittedAbsTime = now;
    }
    return true;
}

bool IOAccelGarnetNativeClient::start(IOService *provider) {
    return super::start(provider);
}

IOReturn IOAccelGarnetNativeClient::clientClose(void) {
    closeSession("clientClose");
    if (!fDelegated) terminate();
    return kIOReturnSuccess;
}

IOReturn IOAccelGarnetNativeClient::clientDied(void) {
    closeSession("clientDied");
    if (!fDelegated) terminate();
    return kIOReturnSuccess;
}

void IOAccelGarnetNativeClient::stop(IOService *provider) {
    closeSession("stop");
    super::stop(provider);
}

void IOAccelGarnetNativeClient::free(void) {
    closeSession("free");
    super::free();
}

IOReturn IOAccelGarnetNativeClient::externalMethod(uint32_t rawSelector,
                                                   IOExternalMethodArguments *args,
                                                   IOExternalMethodDispatch *, OSObject *, void *) {
    if (!fOpen || !args) return kIOReturnNotOpen;
    if (args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) {
        return kIOReturnBadArgument;
    }

    // Canonical APP selector remapping (WebKit sandbox aliases 30->3, 31->21, 39->27).
    uint32_t sel = rawSelector;
    if (rawSelector == RDNA4N_SEL_BOCREATE_APP) {
        amdgpu::n1c_note_app_sel_alias(rawSelector);
        sel = RDNA4N_SEL_BOCREATE;
    } else if (rawSelector == RDNA4N_SEL_BO_IMPORT_HOST_APP) {
        amdgpu::n1c_note_app_sel_alias(rawSelector);
        sel = RDNA4N_SEL_BO_IMPORT_HOST;
    } else if (rawSelector == RDNA4N_SEL_BUFFER_COPY_APP) {
        amdgpu::n1c_note_app_sel_alias(rawSelector);
        sel = RDNA4N_SEL_BUFFER_COPY;
    }

    if (sel >= RDNA4N_SEL_COUNT_1_17) {
        return kIOReturnUnsupported;
    }

    if (!selector_allowed_for_role(fRole, sel)) {
        return kIOReturnNotPrivileged;
    }

    switch (sel) {
    case RDNA4N_SEL_HELLO: {
        if (args->scalarInputCount < 2u || args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        return amdgpu::n1c_hello(fRef, args->scalarInput[0], args->scalarInput[1], args->scalarOutput);
    }

    case RDNA4N_SEL_QUERYINFO: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(rdna4n_info)) {
            return kIOReturnBadArgument;
        }
        rdna4n_info info {};
        const IOReturn rc = amdgpu::n1c_query_info(fRef, &info);
        if (rc != kIOReturnSuccess) return rc;
        memcpy(args->structureOutput, &info, sizeof(info));
        args->structureOutputSize = sizeof(info);
        return kIOReturnSuccess;
    }

    case RDNA4N_SEL_READREGS: {
        if (args->scalarInputCount < 2u || args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        uint32_t vals[4] {};
        const IOReturn rc = amdgpu::n1c_read_regs(fRef, args->scalarInput[0], args->scalarInput[1], vals);
        if (rc == kIOReturnSuccess) {
            for (uint32_t i = 0u; i < 4u; ++i) args->scalarOutput[i] = vals[i];
        }
        return rc;
    }

    case RDNA4N_SEL_BOCREATE: {
        if (!args->structureInput || args->structureInputSize != sizeof(rdna4n_gem_create_in) ||
            args->scalarOutputCount < 4u) {
            return kIOReturnBadArgument;
        }
        rdna4n_gem_create_in in {};
        memcpy(&in, args->structureInput, sizeof(in));
        return amdgpu::n1c_bo_create(fRef, &in, args->scalarOutput);
    }

    case RDNA4N_SEL_BOFREE: {
        if (args->scalarInputCount < 1u) return kIOReturnBadArgument;
        return amdgpu::n1c_bo_free(fRef, args->scalarInput[0]);
    }

    case RDNA4N_SEL_GEMVA: {
        if (!args->structureInput || args->structureInputSize != sizeof(rdna4n_gem_va)) {
            return kIOReturnBadArgument;
        }
        rdna4n_gem_va in {};
        memcpy(&in, args->structureInput, sizeof(in));
        return amdgpu::n1c_gem_va(fRef, &in);
    }

    case RDNA4N_SEL_CTX: {
        if (!args->structureInput || args->structureInputSize != sizeof(rdna4n_ctx) ||
            args->scalarOutputCount < 1u) {
            return kIOReturnBadArgument;
        }
        rdna4n_ctx in {};
        memcpy(&in, args->structureInput, sizeof(in));
        uint64_t out[4] {};
        const IOReturn rc = amdgpu::n1c_ctx(fRef, &in, out);
        if (rc == kIOReturnSuccess) {
            const uint32_t n = args->scalarOutputCount < 4u ? args->scalarOutputCount : 4u;
            for (uint32_t i = 0u; i < n; ++i) args->scalarOutput[i] = out[i];
        }
        return rc;
    }

    case RDNA4N_SEL_SUBMIT: {
        if (!args->structureInput || args->structureInputSize < sizeof(rdna4n_cs_in) ||
            args->structureInputSize > 4096u || args->scalarOutputCount < 1u) {
            return kIOReturnBadArgument;
        }
        uint64_t out[4] {};
        const IOReturn rc = amdgpu::n1c_submit(
            fRef, args->structureInput, static_cast<uint32_t>(args->structureInputSize), out);
        if (rc == kIOReturnSuccess) {
            const uint32_t n = args->scalarOutputCount < 4u ? args->scalarOutputCount : 4u;
            for (uint32_t i = 0u; i < n; ++i) args->scalarOutput[i] = out[i];
        }
        return rc;
    }

    case RDNA4N_SEL_WAITSEQ: {
        if (args->scalarInputCount < 2u || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
        uint64_t out[4] {};
        const uint64_t seq = args->scalarInput[0];
        const IOReturn rc = (garnet_seq_ring_kind(seq) == GARNET_RING_KIND_SDMA)
                                ? amdgpu::n1c_sdma_wait(fRef, seq, args->scalarInput[1], out)
                                : amdgpu::n1c_wait(fRef, seq, args->scalarInput[1], out);
        const uint32_t n = args->scalarOutputCount < 4u ? args->scalarOutputCount : 4u;
        for (uint32_t i = 0u; i < n; ++i) args->scalarOutput[i] = out[i];
        return rc;
    }

    case RDNA4N_SEL_SCAN_QUERY: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        return amdgpu::n1c_scan_query(fRef, args->scalarOutput);
    }

    case RDNA4N_SEL_SCAN_ACQUIRE: {
        if (args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        return amdgpu::n1c_scan_acquire(fRef, args->scalarOutput);
    }

    case RDNA4N_SEL_SCAN_REGISTER: {
        if (args->scalarInputCount < 6u || args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        return amdgpu::n1c_scan_register(
            fRef,
            static_cast<uint32_t>(args->scalarInput[0]),
            static_cast<uint32_t>(args->scalarInput[1]),
            static_cast<uint32_t>(args->scalarInput[2]),
            static_cast<uint32_t>(args->scalarInput[3]),
            static_cast<uint32_t>(args->scalarInput[4]),
            static_cast<uint32_t>(args->scalarInput[5]),
            args->scalarOutput);
    }

    case RDNA4N_SEL_SCAN_PRESENT: {
        if (args->scalarInputCount < 3u || args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        return amdgpu::n1c_scan_present(
            fRef,
            static_cast<uint32_t>(args->scalarInput[0]),
            args->scalarInput[1],
            static_cast<uint32_t>(args->scalarInput[2]),
            args->scalarOutput);
    }

    case RDNA4N_SEL_SCAN_STATUS: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        return amdgpu::n1c_scan_status(fRef, args->scalarOutput);
    }

    case RDNA4N_SEL_SCAN_RELEASE: {
        if (args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        return amdgpu::n1c_scan_release(fRef, args->scalarOutput);
    }

    case RDNA4N_SEL_BO_IMPORT_HOST: {
        if (args->scalarInputCount != 4u || args->scalarOutputCount != 4u ||
            args->structureInputSize != 0u || args->structureOutputSize != 0u) {
            return kIOReturnBadArgument;
        }
        if (!rdna4native::policy::import_caller_ok(current_task(), fTask)) {
            return kIOReturnNotPrivileged;
        }
        return amdgpu::n1c_bo_import_host(
            fRef, fTask,
            args->scalarInput[0], args->scalarInput[1],
            args->scalarInput[2], args->scalarInput[3],
            args->scalarOutput);
    }

    case RDNA4N_SEL_BUFFER_COPY:
    case RDNA4N_SEL_BUFFER_FILL: {
        if (!args->structureInput || args->structureInputSize != sizeof(rdna4n_buffer_op) ||
            args->scalarOutputCount < 2u) {
            return kIOReturnBadArgument;
        }
        rdna4n_buffer_op in {};
        memcpy(&in, args->structureInput, sizeof(in));
        return amdgpu::n1c_buffer_op(fRef, &in, sel == RDNA4N_SEL_BUFFER_FILL, args->scalarOutput);
    }

    case RDNA4N_SEL_QUERY_VIDEO: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(rdna4n_video_info)) {
            return kIOReturnBadArgument;
        }
        rdna4n_video_info vi {};
        const IOReturn rc = amdgpu::n1c_query_video(fRef, &vi);
        if (rc != kIOReturnSuccess) return rc;
        memcpy(args->structureOutput, &vi, sizeof(vi));
        args->structureOutputSize = sizeof(vi);
        return kIOReturnSuccess;
    }

    case RDNA4N_SEL_QUERY_TIMESTAMP: {
        if (args->scalarOutputCount < 4u) return kIOReturnBadArgument;
        return amdgpu::n1c_query_timestamp(fRef, args->scalarOutput);
    }

    case RDNA4N_SEL_SDMA_RING_ALLOC: {
        if (!args->structureInput || args->structureInputSize != sizeof(rdna4n_sdma_ring_alloc_in) ||
            !args->structureOutput || args->structureOutputSize < sizeof(rdna4n_sdma_ring_alloc_out)) {
            return kIOReturnBadArgument;
        }
        rdna4n_sdma_ring_alloc_in in {};
        rdna4n_sdma_ring_alloc_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::n1c_sdma_ring_alloc(fRef, &in, &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_SDMA_RING_FREE: {
        if (args->scalarInputCount < 1u) return kIOReturnBadArgument;
        return amdgpu::n1c_sdma_ring_free(fRef, static_cast<uint32_t>(args->scalarInput[0]));
    }

    case RDNA4N_SEL_SDMA_SUBMIT: {
        if (!args->structureInput || args->structureInputSize < sizeof(rdna4n_sdma_submit_in) ||
            args->structureInputSize > 4096u ||
            !args->structureOutput || args->structureOutputSize < sizeof(rdna4n_sdma_submit_out)) {
            return kIOReturnBadArgument;
        }
        rdna4n_sdma_submit_out out {};
        const IOReturn rc = amdgpu::n1c_sdma_submit(
            fRef, args->structureInput, static_cast<uint32_t>(args->structureInputSize), &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_SDMA_QUERY: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(rdna4n_sdma_query_out)) {
            return kIOReturnBadArgument;
        }
        rdna4n_sdma_query_out out {};
        const IOReturn rc = amdgpu::n1c_sdma_query(fRef, &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_IOSURF_SHADOW_BIND: {
        if (!args->structureInput || args->structureInputSize != sizeof(rdna4n_iosurf_shadow_bind_in) ||
            !args->structureOutput || args->structureOutputSize < sizeof(rdna4n_iosurf_shadow_bind_out)) {
            return kIOReturnBadArgument;
        }
        rdna4n_iosurf_shadow_bind_in in {};
        rdna4n_iosurf_shadow_bind_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const bool isWsOrAdmin = (fRole == kRoleWindowServer || fRole == kRoleAdmin);
        const IOReturn rc = amdgpu::n1c_iosurf_shadow_bind(fRef, fTask, fRoute, isWsOrAdmin, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    case RDNA4N_SEL_IOSURF_SHADOW_SEED: {
        if (!args->structureInput || args->structureInputSize != sizeof(rdna4n_iosurf_shadow_seed_in) ||
            !args->structureOutput || args->structureOutputSize < sizeof(rdna4n_iosurf_shadow_seed_out)) {
            return kIOReturnBadArgument;
        }
        rdna4n_iosurf_shadow_seed_in in {};
        rdna4n_iosurf_shadow_seed_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const bool isWsOrAdmin = (fRole == kRoleWindowServer || fRole == kRoleAdmin);
        const IOReturn rc = amdgpu::n1c_iosurf_shadow_seed(fRef, fTask, fRoute, isWsOrAdmin, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    case RDNA4N_SEL_METAL_NUB_PUBLISH:
    case RDNA4N_SEL_METAL_NUB_WITHDRAW:
        return kIOReturnUnsupported;

    default:
        return kIOReturnUnsupported;
    }
}

IOReturn IOAccelGarnetNativeClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                        IOMemoryDescriptor **memory) {
    if (!fOpen || !memory) return kIOReturnBadArgument;
    *memory = nullptr;
    if (options) *options = kIOMapWriteCombineCache;
    return amdgpu::n1c_memory_for_handle(fRef, type, memory);
}
