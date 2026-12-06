// garnet_logstate.m - Host MTLLogState implementation, ring-buffer lease pool,
// and completion-time drain into addLogHandler: callbacks or os_log_with_type.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#import <os/log.h>
#include "garnet_logstate.h"

#if __has_include(<Metal/MTLLogState.h>)
#import <Metal/MTLLogState.h>
#endif

#define RDNA4_LOGSTATE_EXTRA_POOL_MAX     3u
#define RDNA4_LOGSTATE_POOL_SIZE_LIMIT    (16u * 1024u * 1024u)
#define RDNA4_LOGSTATE_OSLOG_CACHE_LIMIT  32u

static NSError * _Nonnull rdna4_logstate_make_error(uint32_t code, NSString * _Nullable message) {
    NSString *domain = @"MTLLogStateErrorDomain";
#if __has_include(<Metal/MTLLogState.h>)
    if (@available(macOS 15.0, *)) {
        if (MTLLogStateErrorDomain) domain = MTLLogStateErrorDomain;
    }
#endif
    return [NSError errorWithDomain:domain
                               code:(NSInteger)(code ? code : RDNA4_LOGSTATE_ERR_INVALID)
                           userInfo:@{ NSLocalizedDescriptionKey: message ?: @"Invalid log state descriptor" }];
}

static os_log_type_t rdna4_logstate_to_os_log_type(uint32_t level) {
    switch (level) {
    case RDNA4_LOG_LEVEL_DEBUG:  return OS_LOG_TYPE_DEBUG;
    case RDNA4_LOG_LEVEL_INFO:   return OS_LOG_TYPE_INFO;
    case RDNA4_LOG_LEVEL_NOTICE: return OS_LOG_TYPE_DEFAULT;
    case RDNA4_LOG_LEVEL_ERROR:  return OS_LOG_TYPE_ERROR;
    case RDNA4_LOG_LEVEL_FAULT:  return OS_LOG_TYPE_FAULT;
    default:                     return OS_LOG_TYPE_DEFAULT;
    }
}

@implementation RDNA4LogDictionary {
    rdna4_logstate_owned_dict_set_t _set;
}

- (nullable instancetype)initWithMetadataJSON:(nonnull NSData *)jsonData {
    self = [super init];
    if (!self) return nil;
    if (!jsonData.length ||
        rdna4_logstate_dict_set_parse_json((const char *)jsonData.bytes, jsonData.length, &_set) != 0 ||
        _set.count == 0u) {
        rdna4_logstate_dict_set_free(&_set);
        return nil;
    }
    return self;
}

- (void)dealloc {
    rdna4_logstate_dict_set_free(&_set);
}

- (nullable const rdna4_logstate_dict_t *)rdna4Dicts {
    return _set.views;
}

- (size_t)rdna4DictCount {
    return _set.count;
}
@end

typedef struct {
    __unsafe_unretained RDNA4LogState * _Nullable state;
    __unsafe_unretained NSArray * _Nullable handlers;
} RDNA4LogEmitCtx;

typedef void (^RDNA4LogHandlerBlock)(NSString * _Nullable, NSString * _Nullable, NSInteger, NSString * _Nonnull);

@interface RDNA4LogState ()
- (nonnull os_log_t)rdna4OSLogForSubsystem:(nullable const char *)sub category:(nullable const char *)cat;
@end

static void rdna4_logstate_emit_callback(
    const char * _Nullable subsystem,
    const char * _Nullable category,
    uint32_t level,
    const char * _Nullable message,
    void * _Nullable ctx)
{
    const RDNA4LogEmitCtx *ec = (const RDNA4LogEmitCtx *)ctx;
    if (!ec || !message) return;
    if (ec->handlers.count > 0u) {
        NSString *subStr = subsystem ? [NSString stringWithUTF8String:subsystem] : nil;
        NSString *catStr = category ? [NSString stringWithUTF8String:category] : nil;
        NSString *msgStr = [NSString stringWithUTF8String:message] ?: @"";
        for (id blk in ec->handlers) {
            RDNA4LogHandlerBlock handler = (RDNA4LogHandlerBlock)blk;
            handler(subStr, catStr, (NSInteger)level, msgStr);
        }
        return;
    }
    os_log_t log = [ec->state rdna4OSLogForSubsystem:subsystem category:category];
    os_log_with_type(log, rdna4_logstate_to_os_log_type(level), "%{public}s", message);
}

@implementation RDNA4LogState {
    id _dev;
    uint32_t _capacity;
    uint32_t _allocBytes;
    uint32_t _minLevel;
    pthread_mutex_t _lock;
    NSMutableArray *_handlers;
    RDNA4Buffer *_primaryRing;
    uint32_t _primaryRefs;
    BOOL _primaryHadDrain;
    NSMutableArray<RDNA4LogDictionary *> *_primaryDicts;
    NSMutableArray<RDNA4Buffer *> *_freeRings;
    uint32_t _extraCount;
    NSMutableDictionary<NSString *, id> *_osLogCache;
}

- (nullable instancetype)initWithDevice:(nonnull id)device
                             bufferSize:(NSInteger)bufferSize
                                  level:(NSInteger)level
                                  error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!device) {
        if (error) *error = rdna4_logstate_make_error(RDNA4_LOGSTATE_ERR_INVALID, @"MTLLogState requires a valid device");
        return nil;
    }
    rdna4_logstate_plan_t plan;
    if (!rdna4_logstate_validate_descriptor((int64_t)bufferSize, (int64_t)level, 0ull, &plan)) {
        if (error) {
            NSString *msg = (plan.err_code == RDNA4_LOGSTATE_ERR_INVALID_SIZE)
                ? [NSString stringWithFormat:@"Invalid MTLLogStateDescriptor bufferSize %ld (must be >= %u and <= %u bytes)",
                   (long)bufferSize, RDNA4_LOGSTATE_MIN_BUFFER_SIZE, RDNA4_LOGSTATE_MAX_BUFFER_SIZE]
                : [NSString stringWithFormat:@"Invalid MTLLogStateDescriptor level %ld", (long)level];
            *error = rdna4_logstate_make_error(plan.err_code, msg);
        }
        return nil;
    }
    NSError *openErr = nil;
    if (!rdna4_radv_open(&openErr)) {
        if (error) *error = rdna4_logstate_make_error(RDNA4_LOGSTATE_ERR_INVALID,
                                                      openErr.localizedDescription ?: @"GPU backend unavailable");
        return nil;
    }
    const rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4_logstate_validate_descriptor((int64_t)bufferSize, (int64_t)level,
                                            (uint64_t)caps.buffer_length, &plan)) {
        if (error) {
            *error = rdna4_logstate_make_error(plan.err_code,
                [NSString stringWithFormat:@"MTLLogStateDescriptor bufferSize %ld exceeds device limit %llu",
                 (long)bufferSize, (unsigned long long)caps.buffer_length]);
        }
        return nil;
    }
    NSError *bufErr = nil;
    RDNA4Buffer *ring = [[RDNA4Buffer alloc] initWithDevice:device
                                                     length:(NSUInteger)plan.alloc_bytes
                                                    options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                                      error:&bufErr];
    if (!ring || ![ring contents] || ![ring gpuAddress]) {
        if (error) *error = rdna4_logstate_make_error(RDNA4_LOGSTATE_ERR_INVALID_SIZE,
                                                      bufErr.localizedDescription ?: @"Failed to allocate shader log buffer");
        return nil;
    }
    if (!rdna4_logstate_ring_init([ring contents], (size_t)plan.alloc_bytes,
                                  plan.capacity, plan.min_level, 0u)) {
        if (error) *error = rdna4_logstate_make_error(RDNA4_LOGSTATE_ERR_INVALID, @"Failed to initialize shader log ring header");
        return nil;
    }

    self = [super init];
    if (!self) return nil;
    _dev = device;
    _capacity = plan.capacity;
    _allocBytes = plan.alloc_bytes;
    _minLevel = plan.min_level;
    pthread_mutex_init(&_lock, NULL);
    _handlers = [NSMutableArray array];
    _primaryRing = ring;
    _primaryRefs = 0u;
    _primaryHadDrain = NO;
    _primaryDicts = [NSMutableArray array];
    _freeRings = [NSMutableArray array];
    _extraCount = 0u;
    _osLogCache = [NSMutableDictionary dictionary];
    return self;
}

- (void)dealloc {
    pthread_mutex_destroy(&_lock);
}

- (nonnull id)device { return _dev; }
- (uint32_t)rdna4MinLevel { return _minLevel; }
- (uint32_t)rdna4Capacity { return _capacity; }

#if __has_include(<Metal/MTLLogState.h>)
- (void)addLogHandler:(void (^ _Nonnull)(NSString * _Nullable subSystem,
                                         NSString * _Nullable category,
                                         MTLLogLevel logLevel,
                                         NSString * _Nonnull message))block API_AVAILABLE(macos(15.0)) {
    if (!block) return;
    id copied = [block copy];
    pthread_mutex_lock(&_lock);
    [_handlers addObject:copied];
    pthread_mutex_unlock(&_lock);
}
#else
- (void)addLogHandler:(void (^ _Nonnull)(NSString * _Nullable subSystem,
                                         NSString * _Nullable category,
                                         NSInteger logLevel,
                                         NSString * _Nonnull message))block {
    if (!block) return;
    id copied = [block copy];
    pthread_mutex_lock(&_lock);
    [_handlers addObject:copied];
    pthread_mutex_unlock(&_lock);
}
#endif

- (nonnull os_log_t)rdna4OSLogForSubsystem:(nullable const char *)sub category:(nullable const char *)cat {
    if (!sub && !cat) return OS_LOG_DEFAULT;
    const char *s = sub ? sub : "org.garnet.metal";
    const char *c = cat ? cat : "shader";
    NSString *key = [NSString stringWithFormat:@"%s\x1f%s", s, c];
    pthread_mutex_lock(&_lock);
    os_log_t log = (os_log_t)_osLogCache[key];
    if (!log) {
        log = os_log_create(s, c);
        if (log) {
            if (_osLogCache.count >= RDNA4_LOGSTATE_OSLOG_CACHE_LIMIT)
                [_osLogCache removeAllObjects];
            _osLogCache[key] = log;
        }
    }
    pthread_mutex_unlock(&_lock);
    return log ?: OS_LOG_DEFAULT;
}

- (nullable RDNA4Buffer *)rdna4AcquireRingBuffer {
    if (_minLevel == RDNA4_LOG_LEVEL_UNDEFINED) return nil;
    BOOL needAlloc = NO;
    pthread_mutex_lock(&_lock);
    if (_primaryRefs == 0u) {
        _primaryRefs = 1u;
        RDNA4Buffer *ring = _primaryRing;
        pthread_mutex_unlock(&_lock);
        return ring;
    }
    if (_freeRings.count > 0u) {
        RDNA4Buffer *ring = [_freeRings lastObject];
        [_freeRings removeLastObject];
        pthread_mutex_unlock(&_lock);
        return ring;
    }
    if (_allocBytes <= RDNA4_LOGSTATE_POOL_SIZE_LIMIT && _extraCount < RDNA4_LOGSTATE_EXTRA_POOL_MAX) {
        _extraCount++;
        needAlloc = YES;
    } else {
        _primaryRefs++;
        RDNA4Buffer *ring = _primaryRing;
        pthread_mutex_unlock(&_lock);
        return ring;
    }
    pthread_mutex_unlock(&_lock);

    if (needAlloc) {
        RDNA4Buffer *extra = [[RDNA4Buffer alloc] initWithDevice:_dev
                                                          length:(NSUInteger)_allocBytes
                                                         options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                                           error:NULL];
        if (extra && [extra contents] && [extra gpuAddress] &&
            rdna4_logstate_ring_init([extra contents], (size_t)_allocBytes, _capacity, _minLevel, 0u)) {
            return extra;
        }
        pthread_mutex_lock(&_lock);
        if (_extraCount > 0u) _extraCount--;
        _primaryRefs++;
        RDNA4Buffer *ring = _primaryRing;
        pthread_mutex_unlock(&_lock);
        return ring;
    }
    return nil;
}

- (void)rdna4FinishRingBuffer:(nullable RDNA4Buffer *)ring
                        drain:(BOOL)drain
                 dictionaries:(nullable NSArray<RDNA4LogDictionary *> *)dictionaries {
    if (!ring) return;
    NSData *snapshot = nil;
    NSArray *handlers = nil;
    NSArray<RDNA4LogDictionary *> *dictsToUse = nil;

    pthread_mutex_lock(&_lock);
    if (ring == _primaryRing) {
        if (drain) {
            _primaryHadDrain = YES;
            for (RDNA4LogDictionary *d in dictionaries) {
                if (![_primaryDicts containsObject:d]) [_primaryDicts addObject:d];
            }
        }
        if (_primaryRefs > 0u) _primaryRefs--;
        if (_primaryRefs > 0u) {
            pthread_mutex_unlock(&_lock);
            return;
        }
        const BOOL shouldDrain = _primaryHadDrain;
        _primaryHadDrain = NO;
        if (shouldDrain) {
            dictsToUse = [_primaryDicts copy];
            [_primaryDicts removeAllObjects];
            void *mem = [ring contents];
            if (mem) {
                rdna4_logstate_ring_header_t hdr;
                memcpy(&hdr, mem, sizeof hdr);
                const uint32_t cap = hdr.capacity <= _capacity ? hdr.capacity : _capacity;
                const uint32_t used = hdr.write_offset <= cap ? hdr.write_offset : cap;
                if (used > 0u || hdr.dropped_count > 0u) {
                    snapshot = [NSData dataWithBytes:mem length:(NSUInteger)RDNA4_LOGSTATE_HEADER_BYTES + (NSUInteger)used];
                    handlers = [_handlers copy];
                }
                rdna4_logstate_ring_reset(mem, (size_t)_allocBytes);
            }
        } else {
            [_primaryDicts removeAllObjects];
            void *mem = [ring contents];
            if (mem) rdna4_logstate_ring_reset(mem, (size_t)_allocBytes);
        }
    } else {
        void *mem = [ring contents];
        if (drain && mem) {
            rdna4_logstate_ring_header_t hdr;
            memcpy(&hdr, mem, sizeof hdr);
            const uint32_t cap = hdr.capacity <= _capacity ? hdr.capacity : _capacity;
            const uint32_t used = hdr.write_offset <= cap ? hdr.write_offset : cap;
            if (used > 0u || hdr.dropped_count > 0u) {
                snapshot = [NSData dataWithBytes:mem length:(NSUInteger)RDNA4_LOGSTATE_HEADER_BYTES + (NSUInteger)used];
                handlers = [_handlers copy];
                dictsToUse = [dictionaries copy];
            }
            rdna4_logstate_ring_reset(mem, (size_t)_allocBytes);
        } else if (mem) {
            rdna4_logstate_ring_reset(mem, (size_t)_allocBytes);
        }
        [_freeRings addObject:ring];
    }
    pthread_mutex_unlock(&_lock);

    if (!snapshot.length) return;

    rdna4_logstate_dict_t stackDicts[16];
    size_t totalDicts = 0u;
    for (RDNA4LogDictionary *d in dictsToUse) totalDicts += [d rdna4DictCount];

    rdna4_logstate_dict_t *allDicts = stackDicts;
    rdna4_logstate_dict_t *heapDicts = NULL;
    if (totalDicts > 16u) {
        heapDicts = (rdna4_logstate_dict_t *)calloc(totalDicts, sizeof(*heapDicts));
        allDicts = heapDicts ? heapDicts : stackDicts;
        if (!heapDicts) totalDicts = 16u;
    }
    size_t cur = 0u;
    for (RDNA4LogDictionary *d in dictsToUse) {
        const rdna4_logstate_dict_t *dv = [d rdna4Dicts];
        const size_t dc = [d rdna4DictCount];
        for (size_t i = 0u; i < dc && cur < totalDicts; i++)
            allDicts[cur++] = dv[i];
    }

    RDNA4LogEmitCtx emitCtx = { .state = self, .handlers = handlers };
    (void)rdna4_logstate_decode_ring(snapshot.bytes, snapshot.length, _minLevel,
                                     cur ? allDicts : NULL, cur,
                                     rdna4_logstate_emit_callback, &emitCtx);
    free(heapDicts);
}
@end

GARNET_INTERNAL id _Nullable rdna4_device_new_log_state(
    id _Nonnull dev, id _Nullable descriptor, NSError * _Nullable * _Nullable error)
{
    if (error) *error = nil;
    if (!descriptor) {
        if (error) *error = rdna4_logstate_make_error(RDNA4_LOGSTATE_ERR_INVALID, @"MTLLogStateDescriptor must not be nil");
        return nil;
    }
    NSInteger bufSize = (NSInteger)RDNA4_LOGSTATE_DEFAULT_BUFFER_SIZE;
    NSInteger level = (NSInteger)RDNA4_LOG_LEVEL_DEBUG;
#if __has_include(<Metal/MTLLogState.h>)
    if (@available(macOS 15.0, *)) {
        if (![descriptor isKindOfClass:[MTLLogStateDescriptor class]]) {
            if (error) *error = rdna4_logstate_make_error(RDNA4_LOGSTATE_ERR_INVALID, @"Invalid MTLLogStateDescriptor class");
            return nil;
        }
        MTLLogStateDescriptor *d = (MTLLogStateDescriptor *)descriptor;
        bufSize = d.bufferSize;
        level = (NSInteger)d.level;
    } else
#endif
    {
        if ([descriptor respondsToSelector:@selector(bufferSize)])
            bufSize = ((NSInteger (*)(id, SEL))objc_msgSend)(descriptor, @selector(bufferSize));
        if ([descriptor respondsToSelector:@selector(level)])
            level = ((NSInteger (*)(id, SEL))objc_msgSend)(descriptor, @selector(level));
    }
    return [[RDNA4LogState alloc] initWithDevice:dev bufferSize:bufSize level:level error:error];
}
