// garnet_logstate.h - Objective-C host runtime declarations for MTLLogState.
#ifndef GARNET_LOGSTATE_H
#define GARNET_LOGSTATE_H

#include "garnet_logstate_pure.h"

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "garnet_metal_internal.h"

@class RDNA4Buffer;

@interface RDNA4LogDictionary : NSObject
- (nullable instancetype)initWithMetadataJSON:(nonnull NSData *)jsonData;
- (nullable const rdna4_logstate_dict_t *)rdna4Dicts;
- (size_t)rdna4DictCount;
@end

@interface RDNA4LogState : NSObject
- (nullable instancetype)initWithDevice:(nonnull id)device
                             bufferSize:(NSInteger)bufferSize
                                  level:(NSInteger)level
                                  error:(NSError * _Nullable * _Nullable)error;
- (nonnull id)device;
- (uint32_t)rdna4MinLevel;
- (uint32_t)rdna4Capacity;
- (nullable RDNA4Buffer *)rdna4AcquireRingBuffer;
- (void)rdna4FinishRingBuffer:(nullable RDNA4Buffer *)ring
                        drain:(BOOL)drain
                 dictionaries:(nullable NSArray<RDNA4LogDictionary *> *)dictionaries;
#if __has_include(<Metal/MTLLogState.h>)
- (void)addLogHandler:(void (^ _Nonnull)(NSString * _Nullable subSystem,
                                         NSString * _Nullable category,
                                         MTLLogLevel logLevel,
                                         NSString * _Nonnull message))block API_AVAILABLE(macos(15.0));
#else
- (void)addLogHandler:(void (^ _Nonnull)(NSString * _Nullable subSystem,
                                         NSString * _Nullable category,
                                         NSInteger logLevel,
                                         NSString * _Nonnull message))block;
#endif
@end

GARNET_INTERNAL_EXTERN id _Nullable rdna4_device_new_log_state(
    id _Nonnull dev, id _Nullable descriptor, NSError * _Nullable * _Nullable error);

#endif /* __OBJC__ */
#endif /* GARNET_LOGSTATE_H */
