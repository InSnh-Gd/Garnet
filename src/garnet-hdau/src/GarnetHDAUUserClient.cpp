// GarnetHDAUUserClient.cpp: external-method and memory-mapping dispatch.

#include "GarnetHDAUUserClient.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <string.h>

#include "GarnetHDAU.h"

#define super IOUserClient

OSDefineMetaClassAndStructors(GarnetHDAUUserClient, IOUserClient)

GarnetHDAUUserClient *GarnetHDAUUserClient::withHDAU(GarnetHDAU *dev, task_t task) {
	if (!dev || !task) return nullptr;
	GarnetHDAUUserClient *client = OSTypeAlloc(GarnetHDAUUserClient);
	if (!client) return nullptr;
	if (!client->initWithTask(task, nullptr, 0u, nullptr)) {
		client->release();
		return nullptr;
	}
	dev->retain();
	client->fHDAU = dev;
	return client;
}

bool GarnetHDAUUserClient::initWithTask(task_t owningTask, void *securityID,
                                        UInt32 type, OSDictionary *properties) {
	return super::initWithTask(owningTask, securityID, type, properties);
}

bool GarnetHDAUUserClient::start(IOService *provider) {
	if (!super::start(provider)) return false;
	if (!fHDAU) {
		GarnetHDAU *dev = OSDynamicCast(GarnetHDAU, provider);
		if (!dev) return false;
		dev->retain();
		fHDAU = dev;
	}
	return true;
}

void GarnetHDAUUserClient::closeHDAU() {
	if (__atomic_exchange_n(&fClosed, 1u, __ATOMIC_ACQ_REL) != 0u) return;
	if (fHDAU) {
		fHDAU->userClientClosed();
		fHDAU->release();
		fHDAU = nullptr;
	}
}

void GarnetHDAUUserClient::stop(IOService *provider) {
	closeHDAU();
	super::stop(provider);
}

void GarnetHDAUUserClient::free() {
	closeHDAU();
	super::free();
}

IOReturn GarnetHDAUUserClient::clientClose() {
	closeHDAU();
	terminate();
	return kIOReturnSuccess;
}

IOReturn GarnetHDAUUserClient::clientDied() {
	return clientClose();
}

IOReturn GarnetHDAUUserClient::externalMethod(uint32_t selector,
                                              IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *dispatch,
                                              OSObject *target, void *reference) {
	(void)dispatch;
	(void)target;
	(void)reference;
	if (!args) return kIOReturnBadArgument;
	if (!fHDAU || __atomic_load_n(&fClosed, __ATOMIC_ACQUIRE) != 0u) {
		return kIOReturnNotOpen;
	}
	if (args->asyncReferenceCount != 0u ||
	    args->scalarInputCount != 0u ||
	    args->scalarOutputCount != 0u ||
	    args->structureInputDescriptor != nullptr ||
	    args->structureOutputDescriptor != nullptr) {
		return kIOReturnUnsupported;
	}
	switch (selector) {
	case kGarnetHDASelGetInfo: {
		if (args->structureInputSize != 0u ||
		    !args->structureOutput ||
		    args->structureOutputSize < sizeof(struct garnet_hda_info)) {
			return kIOReturnBadArgument;
		}
		if (!fHDAU->userInfo(static_cast<struct garnet_hda_info *>(args->structureOutput))) {
			return kIOReturnNotReady;
		}
		args->structureOutputSize = sizeof(struct garnet_hda_info);
		return kIOReturnSuccess;
	}
	case kGarnetHDASelStart: {
		if (!args->structureInput ||
		    args->structureInputSize != sizeof(struct garnet_hda_start) ||
		    !args->structureOutput ||
		    args->structureOutputSize < sizeof(struct garnet_hda_info)) {
			return kIOReturnBadArgument;
		}
		struct garnet_hda_start request {};
		memcpy(&request, args->structureInput, sizeof(request));
		if (request.reserved[0] != 0u || request.reserved[1] != 0u) {
			return kIOReturnBadArgument;
		}
		if (!fHDAU->userStart(&request,
		                      static_cast<struct garnet_hda_info *>(args->structureOutput))) {
			return kIOReturnNotReady;
		}
		args->structureOutputSize = sizeof(struct garnet_hda_info);
		return kIOReturnSuccess;
	}
	case kGarnetHDASelStop:
		if (args->structureInputSize != 0u || args->structureOutputSize != 0u) {
			return kIOReturnBadArgument;
		}
		fHDAU->userStop();
		return kIOReturnSuccess;
	case kGarnetHDASelGetStatus: {
		if (args->structureInputSize != 0u ||
		    !args->structureOutput ||
		    args->structureOutputSize < sizeof(struct garnet_hda_status)) {
			return kIOReturnBadArgument;
		}
		if (!fHDAU->userStatus(static_cast<struct garnet_hda_status *>(args->structureOutput))) {
			return kIOReturnNotReady;
		}
		args->structureOutputSize = sizeof(struct garnet_hda_status);
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

IOReturn GarnetHDAUUserClient::clientMemoryForType(UInt32 type,
                                                   IOOptionBits *options,
                                                   IOMemoryDescriptor **memory) {
	if (!memory || !options) return kIOReturnBadArgument;
	*memory = nullptr;
	if (!fHDAU || __atomic_load_n(&fClosed, __ATOMIC_ACQUIRE) != 0u) {
		return kIOReturnNotOpen;
	}
	IOMemoryDescriptor *md = nullptr;
	if (type == kGarnetHDAUMemoryPcm) {
		md = fHDAU->copyPcmMemory();
		*options = (*options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
	} else if (type == kGarnetHDAUMemoryControl) {
		md = fHDAU->copyControlMemory();
		*options |= kIOMapReadOnly;
	} else {
		return kIOReturnUnsupported;
	}
	if (!md) return kIOReturnNotReady;
	*memory = md;
	return kIOReturnSuccess;
}
