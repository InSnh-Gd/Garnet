// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetNativeClient.hpp: IOAccelGarnetNativeClient ('GRNT' native GPU client).
// Class name MUST begin with "IOAccel" so macOS WindowServer and sandboxed
// applications pass iokit-open profiles.

#ifndef GarnetNativeClient_hpp
#define GarnetNativeClient_hpp

#include <stdint.h>
#include <IOKit/IOUserClient.h>

#include "GarnetNativeABI.h"
#include "amd/native_s1c.h"

class IOAccelGarnetNativeClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelGarnetNativeClient)

public:
    static IOAccelGarnetNativeClient *create(IOService *provider, task_t task,
                                             void *securityID, UInt32 type,
                                             uint32_t route);
    static IOAccelGarnetNativeClient *createDelegated(IOService *provider, task_t task,
                                                      void *securityID, UInt32 type,
                                                      IOUserClient *delegateClient);

    bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void     free(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientDied(void) APPLE_KEXT_OVERRIDE;

    void     closeDelegated(bool releaseSelf);
    bool     readGpuTime(uint64_t *lastSubmittedAbsTime, uint64_t *accumulatedGpuTimeNs) const;

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;

private:
    bool openSession(IOService *provider, task_t task, uint32_t route);
    void closeSession(const char *how);

    task_t          fTask           { nullptr };
    IOUserClient   *fDelegateClient { nullptr };
    uint32_t        fRoute          { 0u };
    uint32_t        fRole           { 0u };
    bool            fOpen           { false };
    bool            fDelegated      { false };
    amdgpu::N1cRef  fRef            {};
};

#endif /* GarnetNativeClient_hpp */
