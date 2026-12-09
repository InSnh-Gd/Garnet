// GarnetHDAUUserClient.h: single-client control surface for GarnetHDAU.
// The HAL plug-in uses it to start/stop the stream and map the PCM ring plus
// the read-only seqlock telemetry page. No other kernel state is exposed.
#pragma once

#include <IOKit/IOUserClient.h>

#include "dcn/GarnetHDAUABI.h"

class GarnetHDAU;

class GarnetHDAUUserClient : public IOUserClient {
	OSDeclareDefaultStructors(GarnetHDAUUserClient)

public:
	static GarnetHDAUUserClient *withHDAU(GarnetHDAU *dev, task_t task);

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
	                  OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	IOReturn clientDied() APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	                        IOExternalMethodDispatch *dispatch, OSObject *target,
	                        void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	                             IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;

private:
	void closeHDAU();

	GarnetHDAU *fHDAU { nullptr };
	volatile uint32_t fClosed { 0u };
};
