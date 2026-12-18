/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_sync.mm - Hidden-visibility Objective-C++ MTLEvent,
 * MTLSharedEvent, and MTLFence implementations.
 */
#import "gm_native_objc_sync.h"
#import "gm_native_objc_objects.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

static std::atomic<uint64_t> gNextEventID{1ull};

struct ListenerEntry {
    dispatch_queue_t queue = nil;
    MTLSharedEventNotificationBlock block = nil;
    uint64_t targetValue = 0ull;
};

} // namespace

@implementation GarnetNativeEvent {
    uint64_t _eventID;
    gm::native::mtl::TimelineEventState _state;
    std::mutex _listenerMutex;
    std::unordered_map<uint64_t, ListenerEntry> _listeners;
}

- (instancetype)initWithDevice:(GarnetDevice *)device initialValue:(uint64_t)initialValue {
    self = [super init];
    if (!self) {
        return nil;
    }
    _device = device;
    _eventID = gNextEventID.fetch_add(1ull, std::memory_order_relaxed);
    if (initialValue != 0ull) {
        std::vector<uint64_t> ready;
        std::string err;
        (void)_state.signal(initialValue, ready, err);
    }
    return self;
}

- (uint64_t)gmEventID {
    return _eventID;
}

- (uint64_t)gmSignaledValue {
    return _state.value();
}

- (void)gmDispatchListenerIDs:(const std::vector<uint64_t> &)ids value:(uint64_t)value {
    if (ids.empty()) {
        return;
    }
    std::vector<ListenerEntry> fire;
    fire.reserve(ids.size());
    {
        std::lock_guard<std::mutex> lock(_listenerMutex);
        for (uint64_t lid : ids) {
            auto it = _listeners.find(lid);
            if (it != _listeners.end()) {
                fire.push_back(std::move(it->second));
                _listeners.erase(it);
            }
        }
    }
    id<MTLSharedEvent> selfEvent = reinterpret_cast<id<MTLSharedEvent>>(self);
    for (auto &entry : fire) {
        if (!entry.block) {
            continue;
        }
        dispatch_queue_t q = entry.queue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        MTLSharedEventNotificationBlock blk = entry.block;
        dispatch_async(q, ^{
            blk(selfEvent, value);
        });
    }
}

- (BOOL)gmSignalValue:(uint64_t)value error:(NSError * _Nullable * _Nullable)error {
    std::vector<uint64_t> ready;
    std::string err;
    const auto st = _state.signal(value, ready, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                (st == gm::native::mtl::MtlStatus::InvalidArgument) ? 5 : 4,
                [NSString stringWithUTF8String:err.c_str()]);
        }
        return NO;
    }
    [self gmDispatchListenerIDs:ready value:value];
    return YES;
}

- (gm::native::mtl::EventWaitResult)gmWaitForValue:(uint64_t)value
                                         timeoutMS:(uint64_t)timeoutMS
                                             error:(NSError * _Nullable * _Nullable)error {
    uint64_t observed = 0ull;
    const auto res = _state.wait_until(value, timeoutMS, observed);
    if (res == gm::native::mtl::EventWaitResult::Poisoned) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"event poisoned before reaching %llu (observed %llu): %s",
                                              static_cast<unsigned long long>(value),
                                              static_cast<unsigned long long>(observed),
                                              _state.poison_reason().c_str()]);
        }
    } else if (res == gm::native::mtl::EventWaitResult::Timeout) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"event wait timeout waiting for %llu (observed %llu, timeout %llums)",
                                              static_cast<unsigned long long>(value),
                                              static_cast<unsigned long long>(observed),
                                              static_cast<unsigned long long>(timeoutMS)]);
        }
    }
    return res;
}

- (void)gmPoisonWithReason:(NSString *)reason {
    std::vector<uint64_t> cancelled;
    _state.poison(reason ? std::string(reason.UTF8String) : std::string("event poisoned"), cancelled);
    /* Clear cancelled pending listeners cleanly without fabricating a satisfied signal. */
    if (!cancelled.empty()) {
        std::lock_guard<std::mutex> lock(_listenerMutex);
        for (uint64_t lid : cancelled) {
            _listeners.erase(lid);
        }
    }
}

- (void)gmRegisterListener:(MTLSharedEventListener *)listener
                   atValue:(uint64_t)value
                     block:(MTLSharedEventNotificationBlock)block {
    if (!block) {
        return;
    }
    dispatch_queue_t q = (listener && listener.dispatchQueue)
                             ? listener.dispatchQueue
                             : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    MTLSharedEventNotificationBlock copyBlock = [block copy];
    uint64_t lid = 0ull;
    bool alreadySatisfied = false;
    bool poisoned = false;
    {
        /* Lock order: _listenerMutex -> _state.mutex_ (via register_listener). */
        std::lock_guard<std::mutex> lock(_listenerMutex);
        (void)_state.register_listener(value, lid, alreadySatisfied, poisoned);
        if (!alreadySatisfied && !poisoned) {
            _listeners.emplace(lid, ListenerEntry{q, copyBlock, value});
        }
    }
    if (alreadySatisfied) {
        const uint64_t curVal = _state.value();
        id<MTLSharedEvent> selfEvent = reinterpret_cast<id<MTLSharedEvent>>(self);
        dispatch_async(q, ^{
            copyBlock(selfEvent, curVal);
        });
    }
}

@end

@implementation GarnetNativeSharedEvent

- (uint64_t)signaledValue {
    return [self gmSignaledValue];
}

- (void)setSignaledValue:(uint64_t)signaledValue {
    (void)[self gmSignalValue:signaledValue error:nil];
}

- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block {
    [self gmRegisterListener:listener atValue:value block:block];
}

- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    const auto res = [self gmWaitForValue:value timeoutMS:milliseconds error:nil];
    return (res == gm::native::mtl::EventWaitResult::Satisfied) ? YES : NO;
}

- (nullable id)newSharedEventHandle {
    /* Cross-process Mach-port handle export is not yet wired; fail closed honestly. */
    return nil;
}

@end

@implementation GarnetNativeFence {
    std::atomic<uint64_t> _pendingGen;
    gm::native::mtl::FenceState _state;
}

- (instancetype)initWithDevice:(GarnetDevice *)device {
    self = [super init];
    if (!self) {
        return nil;
    }
    _device = device;
    _pendingGen.store(0ull, std::memory_order_relaxed);
    return self;
}

- (uint64_t)gmReserveNextGeneration {
    return _pendingGen.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
}

- (uint64_t)gmPendingGeneration {
    return _pendingGen.load(std::memory_order_acquire);
}

- (uint64_t)gmCompletedGeneration {
    return _state.generation();
}

- (void)gmMarkCompletedGeneration:(uint64_t)gen {
    while (_state.generation() < gen) {
        _state.update();
    }
}

- (gm::native::mtl::EventWaitResult)gmWaitForGeneration:(uint64_t)targetGen
                                              timeoutMS:(uint64_t)timeoutMS
                                                  error:(NSError * _Nullable * _Nullable)error {
    uint64_t observed = 0ull;
    const auto res = _state.wait_generation(targetGen, timeoutMS, observed);
    if (res == gm::native::mtl::EventWaitResult::Poisoned) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"fence poisoned due to command buffer error");
        }
    } else if (res == gm::native::mtl::EventWaitResult::Timeout) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"fence wait timeout waiting for gen %llu (observed %llu, timeout %llums)",
                                              static_cast<unsigned long long>(targetGen),
                                              static_cast<unsigned long long>(observed),
                                              static_cast<unsigned long long>(timeoutMS)]);
        }
    }
    return res;
}

- (void)gmPoisonWithReason:(NSString *)reason {
    _state.poison(reason ? std::string(reason.UTF8String) : std::string("fence poisoned"));
}

@end
