// Exercise the production resource snapshot and descriptor-byte producer without a GPU.
#include "GarnetDevice.m"

static unsigned checks, updates;
static NSUInteger descriptorBytes;
static void require(BOOL value, const char *message) {
    ++checks;
    if (!value) { fprintf(stderr, "BUFFER_REGISTRY_NATIVE_FAIL %s\n", message); exit(1); }
}
@interface RegistryBuffer : RDNA4Buffer {
@public
    uint64_t base, extent;
    BOOL readonly, aliasable;
    id testDevice;
}
@end
@implementation RegistryBuffer
- (uint64_t)gpuAddress { return base; }
- (NSUInteger)length { return (NSUInteger)extent; }
- (BOOL)rdna4HostReadOnly { return readonly; }
- (BOOL)isAliasable { return aliasable; }
- (id)device { return testDevice; }
- (VkBuffer)vkBuffer { return (VkBuffer)(uintptr_t)123; }
- (VkDeviceSize)rdna4VkOffset { return 0; }
@end
@interface RegistryHeap : RDNA4Heap {
@public
    NSArray *members;
}
@end
@implementation RegistryHeap
- (NSArray *)rdna4LiveResources { return members; }
@end
@interface RegistryCommandBuffer : RDNA4CommandBuffer {
@public
    NSData *captured;
    RegistryBuffer *upload;
    id testDevice;
}
- (void)configure;
- (RDNA4CommandSegment *)nextSegment;
- (NSUInteger)activeCount;
@end
@implementation RegistryCommandBuffer
- (void)configure {
    _dslot = -1;
    _segments = [NSMutableArray array];
    upload = [RegistryBuffer alloc];
    [self nextSegment];
}
- (RDNA4CommandSegment *)nextSegment {
    RDNA4CommandSegment *old = _curSegment;
    _curSegment = [RDNA4CommandSegment new];
    [_segments addObject:_curSegment];
    return old;
}
- (NSUInteger)activeCount { return _bufferAddressResources.count; }
- (id)device { return testDevice; }
- (BOOL)rdna4Bytes:(const void *)bytes length:(NSUInteger)length
        buffer:(RDNA4Buffer *__strong *)buffer offset:(NSUInteger *)offset {
    captured = [NSData dataWithBytes:bytes length:length];
    *buffer = upload; *offset = 0;
    return YES;
}
@end
static RegistryBuffer *makeBuffer(id device, uint64_t address, uint64_t length, BOOL readonly) {
    RegistryBuffer *buffer = [RegistryBuffer alloc];
    buffer->testDevice = device; buffer->base = address;
    buffer->extent = length; buffer->readonly = readonly;
    return buffer;
}
static void VKAPI_CALL update(VkDevice device, uint32_t count, const VkWriteDescriptorSet *writes,
        uint32_t copies, const VkCopyDescriptorSet *copy) {
    (void)device; (void)copies; (void)copy;
    require(count == 1 && writes[0].dstBinding == 651 && writes[0].descriptorCount == 1 &&
        writes[0].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        "producer changed the existing descriptor binding");
    descriptorBytes = writes[0].pBufferInfo[0].range;
    ++updates;
}
static void prepare(RegistryCommandBuffer *command, NSSet *resources) {
    RDNA4ArgumentTables inactive = {0};
    RDNA4ArgumentScanPrepared scan = {0};
    require([command rdna4PrepareArguments:&inactive resources:resources writable:[NSSet set]
        scan:&scan textures:^(RDNA4Texture *texture, VkImageLayout layout, BOOL writable) {
            (void)texture; (void)layout; (void)writable;
        }], "inactive image tables lost buffer declarations");
}
static BOOL fillDeclared(RegistryCommandBuffer *command, const RDNA4StageState *state,
        const char *stage, BOOL hasDeclared, uint32_t declaredSlots) {
    RDNA4PB binding = {.binding = 651, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .count = 1, .addressTable = YES, .addressTableVersion = 3,
        .hasDeclaredBufferSlots = hasDeclared, .declaredBufferSlots = declaredSlots};
    return [command rdna4FillSet:(VkDescriptorSet)(uintptr_t)1 bindings:&binding count:1
                          state:state stage:stage];
}
static BOOL fill(RegistryCommandBuffer *command, const RDNA4StageState *state, const char *stage) {
    return fillDeclared(command, state, stage, NO, 0);
}
static rdna4_buffer_registry_header header(NSData *data) {
    rdna4_buffer_registry_header value;
    require(data.length >= 800, "missing v3 header");
    memcpy(&value, (const uint8_t *)data.bytes + 768, sizeof value);
    require(value.row_stride_bytes == 24 && value.reserved == 0 &&
        value.table_bytes == data.length && value.row_count == (data.length - 800) / 24,
        "header does not describe exact descriptor extent");
    return value;
}
static BOOL contains(NSData *data, uint64_t base, uint64_t length, uint64_t access) {
    rdna4_buffer_registry_header h = header(data);
    for (uint64_t i = 0; i < h.row_count; ++i) {
        rdna4_buffer_registry_row row;
        memcpy(&row, (const uint8_t *)data.bytes + 800 + i * 24, sizeof row);
        if (row.base == base && row.length == length && row.access == access) return YES;
    }
    return NO;
}
int main(void) {
    @autoreleasepool {
        vkUpdateDescriptorSets = update;
        RDNA4R.lim.maxStorageBufferRange = UINT32_MAX;
        id device = [NSObject new];
        RegistryCommandBuffer *command = [RegistryCommandBuffer alloc];
        command->testDevice = device; [command configure];
        RegistryBuffer *direct = makeBuffer(device, UINT64_C(0x1800000000), UINT64_C(0x200000000), YES);
        RegistryBuffer *overlap = makeBuffer(device, direct->base + 32, 128, NO);
        RegistryBuffer *alias = makeBuffer(device, direct->base + 1024, 128, NO);
        alias->aliasable = YES;
        RegistryBuffer *undeclared = makeBuffer(device, UINT64_C(0x2200000000), 256, NO);
        RegistryHeap *heap = [RegistryHeap alloc]; heap->members = @[overlap, alias];
        NSMutableSet *resources = [NSMutableSet setWithObjects:direct, heap, nil];
        for (unsigned i = 0; i < 257; ++i)
            [resources addObject:makeBuffer(device, UINT64_C(0x3000000000) + i * 256, 64, i & 1)];
        prepare(command, resources);
        require([command activeCount] == 259, "actual buffer count was truncated or heap children lost");
        RDNA4StageState state = {0}; state.buf[7] = (RDNA4BufSlot){.b = direct, .off = 256};
        const char *stages[] = {"vertex", "fragment", "compute"};
        for (unsigned i = 0; i < 3; ++i) {
            require(fill(command, &state, stages[i]), "stage registry production failed");
            require(header(command->captured).row_count == 259 && descriptorBytes == 800 + 259 * 24,
                "descriptor extent or row count differs from actual resources");
            rdna4_buffer_table prefix;
            memcpy(&prefix, command->captured.bytes, sizeof prefix);
            require(prefix.address[7] == direct->base + 256 && prefix.length[7] == direct->extent - 256 &&
                prefix.access[7] == RDNA4_BUFFER_READ, "direct prefix lost view offset or readonly");
            require(contains(command->captured, direct->base, direct->extent, RDNA4_BUFFER_READ),
                "registry lost full 64-bit declared extent or readonly");
            require(contains(command->captured, overlap->base, overlap->extent, 3),
                "overlapping range permissions were merged");
            require(!contains(command->captured, alias->base, alias->extent, 3) &&
                !contains(command->captured, undeclared->base, undeclared->extent, 3),
                "aliasable or undeclared buffer entered the registry");
        }
        @autoreleasepool {
            prepare(command, [NSSet setWithSet:resources]);
        }
        require([command activeCount] == 259,
            "duplicate snapshot in same segment lost active buffer declarations");
        require(fill(command, &state, "compute") &&
            header(command->captured).row_count == 259 &&
            contains(command->captured, overlap->base, overlap->extent, 3),
            "duplicate snapshot in same segment dropped indirect registry rows");
        RDNA4CommandSegment *first = [command nextSegment];
        prepare(command, [NSSet set]);
        require([command activeCount] == 0, "previous draw declarations leaked into current registry");
        require([first->argumentRefs containsObject:overlap], "consuming segment did not retain heap child");
        RDNA4StageState empty = {0};
        require(fill(command, &empty, "compute") && header(command->captured).row_count == 0,
            "empty registry retains old command history");

        RegistryCommandBuffer *resident = [RegistryCommandBuffer alloc];
        resident->testDevice = device; [resident configure];
        RegistryBuffer *retiredChild = makeBuffer(device, UINT64_C(0x2300000000), 256, NO);
        RegistryBuffer *retiredAllocation = makeBuffer(device, UINT64_C(0x2400000000), 256, NO);
        RegistryHeap *residentHeap = [RegistryHeap alloc];
        residentHeap->members = @[retiredChild];
        [resident rdna4AttachResidencySnapshot:[[RDNA4ResidencySnapshot alloc]
            initWithAllocations:@[residentHeap, retiredAllocation, direct] allocatedSize:0 generation:1]];
        prepare(resident, [NSSet set]);
        require(fill(resident, &empty, "compute") && header(resident->captured).row_count == 3,
            "resident allocations missing before heap retirement");
        RDNA4CommandSegment *beforeRetirement = [resident nextSegment];
        retiredChild->aliasable = YES;
        retiredAllocation->aliasable = YES;
        prepare(resident, [NSSet set]);
        require(fill(resident, &empty, "compute") && header(resident->captured).row_count == 1 &&
            contains(resident->captured, direct->base, direct->extent, RDNA4_BUFFER_READ),
            "retired residency entries rejected a dispatch using live resources");
        require([beforeRetirement->argumentRefs containsObject:retiredChild] &&
            [beforeRetirement->argumentRefs containsObject:retiredAllocation],
            "heap retirement released resources retained by the previous segment");

        enum { aliasedAtBind, retiredAfterBind, declaredOnly };
        for (unsigned scenario = aliasedAtBind; scenario <= declaredOnly; ++scenario) {
            RegistryCommandBuffer *rejected = [RegistryCommandBuffer alloc];
            rejected->testDevice = device; [rejected configure];
            RegistryBuffer *retired = makeBuffer(device, UINT64_C(0x2500000000), 256, NO);
            RDNA4StageState bound = {0};
            retired->aliasable = scenario == aliasedAtBind;
            if (scenario != declaredOnly) rdna4_stage_set_buf(&bound, 7, retired, 0);
            retired->aliasable = YES;
            prepare(rejected, scenario == declaredOnly ? [NSSet setWithObject:retired] : [NSSet set]);
            require(bound.aliasableAtBindMask == (scenario == aliasedAtBind ? 1u << 7 : 0),
                "bind-time aliasability did not distinguish new binds from later retirement");
            unsigned beforeRejection = updates;
            require(!fill(rejected, &bound, "compute") && [rejected rdna4Error] &&
                updates == beforeRejection && rejected->captured == nil,
                "aliasable bound or explicitly declared buffer entered the registry");
            rdna4_stage_set_buf(&bound, 7, direct, 0);
            require(bound.aliasableAtBindMask == 0, "rebinding retained a retired slot's bit");
        }

        {
            RegistryCommandBuffer *staleCmd = [RegistryCommandBuffer alloc];
            staleCmd->testDevice = device; [staleCmd configure];
            RegistryBuffer *stale = makeBuffer(device, UINT64_C(0x2600000000), 256, NO);
            RDNA4StageState staleState = {0};
            rdna4_stage_set_buf(&staleState, 0, direct, 0);
            rdna4_stage_set_buf(&staleState, 4, stale, 0);
            stale->aliasable = YES;
            prepare(staleCmd, [NSSet set]);
            require(fillDeclared(staleCmd, &staleState, "compute", YES, 1u << 0) &&
                header(staleCmd->captured).row_count == 1 &&
                contains(staleCmd->captured, direct->base, direct->extent, RDNA4_BUFFER_READ) &&
                !contains(staleCmd->captured, stale->base, stale->extent, 3),
                "stale aliasable buffer in undeclared slot was not omitted cleanly");
            rdna4_buffer_table stalePrefix;
            memcpy(&stalePrefix, staleCmd->captured.bytes, sizeof stalePrefix);
            require(stalePrefix.address[4] == 0 && stalePrefix.address[0] == direct->base,
                "omitted stale slot still leaked into address table prefix");

            RegistryCommandBuffer *declaredAlias = [RegistryCommandBuffer alloc];
            declaredAlias->testDevice = device; [declaredAlias configure];
            prepare(declaredAlias, [NSSet set]);
            unsigned beforeDecl = updates;
            require(!fillDeclared(declaredAlias, &staleState, "compute", YES, (1u << 0) | (1u << 4)) &&
                [declaredAlias rdna4Error] && updates == beforeDecl && declaredAlias->captured == nil,
                "aliasable buffer in a declared slot escaped fail-closed rejection");

            RegistryCommandBuffer *explicitUse = [RegistryCommandBuffer alloc];
            explicitUse->testDevice = device; [explicitUse configure];
            prepare(explicitUse, [NSSet setWithObject:stale]);
            require(!fillDeclared(explicitUse, &staleState, "compute", YES, 1u << 0) &&
                [explicitUse rdna4Error] && updates == beforeDecl && explicitUse->captured == nil,
                "explicitly used aliasable buffer escaped fail-closed rejection");
        }

        prepare(command, [NSSet setWithObject:overlap]);
        RDNA4R.lim.maxStorageBufferRange = 823;
        unsigned before = updates;
        require(!fill(command, &empty, "compute") && [command rdna4Error] && updates == before,
            "backend admission overflow reached descriptor update");
        RegistryCommandBuffer *bad = [RegistryCommandBuffer alloc];
        bad->testDevice = device; [bad configure];
        RegistryBuffer *overflow = makeBuffer(device, UINT64_MAX - 7, 8, NO);
        prepare(bad, [NSSet setWithObject:overflow]);
        RDNA4R.lim.maxStorageBufferRange = UINT32_MAX;
        require(!fill(bad, &empty, "compute") && [bad rdna4Error] && updates == before,
            "overflowing BDA range reached descriptor update");
        printf("BUFFER_REGISTRY_NATIVE_PASS checks=%u stages=3 rows=259 exact_bytes=1 readonly=1 overlap=1 unknown=1 heap=1 segment_snapshot=1 admission_failure=1 gpu_execution=0\n", checks);
    }
    return 0;
}
