#include "garnet_workgroup_spec.h"
#include "garnet_indirect_compute.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t *w;
    size_t len;
    size_t cap;
} SpvBuf;

static void spv_push(SpvBuf *b, uint32_t v) {
    if (b->len == b->cap) {
        size_t ncap = b->cap ? b->cap * 2u : 256u;
        uint32_t *nw = (uint32_t *)realloc(b->w, ncap * sizeof(*nw));
        assert(nw != NULL);
        b->w = nw;
        b->cap = ncap;
    }
    b->w[b->len++] = v;
}

static void spv_op(SpvBuf *b, uint32_t opcode, const uint32_t *ops, uint32_t n) {
    spv_push(b, ((n + 1u) << 16) | opcode);
    for (uint32_t i = 0; i < n; ++i) spv_push(b, ops[i]);
}

#define OP(b, code, ...) do { \
    const uint32_t _ops[] = { __VA_ARGS__ }; \
    spv_op((b), (code), _ops, (uint32_t)(sizeof(_ops) / sizeof(_ops[0]))); \
} while (0)

#define OP0(b, code) spv_op((b), (code), NULL, 0)

static void spv_begin(SpvBuf *b, uint32_t bound) {
    memset(b, 0, sizeof(*b));
    spv_push(b, 0x07230203u); /* magic */
    spv_push(b, 0x00010400u); /* SPIR-V 1.4 */
    spv_push(b, 0u);
    spv_push(b, bound);
    spv_push(b, 0u);
}

static void dump_spv(const char *dump_dir, const char *name, const uint32_t *words, size_t count) {
    if (!dump_dir) return;
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%s.spv", dump_dir, name);
    assert(n > 0 && (size_t)n < sizeof(path));
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(words, sizeof(*words), count, f) == count);
    fclose(f);
}

static unsigned count_opcode(const uint32_t *w, size_t n, uint32_t op) {
    unsigned hits = 0;
    for (size_t p = 5; p < n; p += w[p] >> 16) {
        if ((w[p] & 0xffffu) == op) hits++;
    }
    return hits;
}

/* Case 1: Raw uint[2048] threadgroup param with leading Function alloca + zero-init prologue. */
static void test_raw_uint_winograd_shape(const char *dump_dir) {
    SpvBuf b;
    spv_begin(&b, 40);
    OP(&b, 17, 1); /* OpCapability Shader */
    OP(&b, 14, 0, 1); /* OpMemoryModel Logical GLSL450 */
    /* OpEntryPoint GLCompute %30 "main" %18 %24 */
    OP(&b, 15, 5, 30, 0x6e69616du, 0u, 18, 24);
    /* Decorations */
    OP(&b, 71, 16, 2); /* Block %16 (PushConstant) */
    for (uint32_t m = 0; m < 12u; ++m) OP(&b, 72, 16, m, 35, m * 4u);
    OP(&b, 71, 25, 1, 0); /* SpecId 0 */
    OP(&b, 71, 26, 1, 1); /* SpecId 1 */
    OP(&b, 71, 27, 1, 2); /* SpecId 2 */
    OP(&b, 71, 28, 11, 25); /* BuiltIn WorkgroupSize */
    /* Types / constants / globals */
    OP(&b, 19, 1); /* %1 = void */
    OP(&b, 21, 2, 32, 0); /* %2 = uint */
    OP(&b, 23, 3, 2, 3); /* %3 = v3uint */
    OP(&b, 32, 4, 4, 2); /* %4 = ptr Workgroup uint */
    OP(&b, 32, 5, 7, 2); /* %5 = ptr Function uint */
    OP(&b, 43, 2, 6, 0); /* %6 = uint 0 */
    OP(&b, 43, 2, 7, 2); /* %7 = uint 2 (Scope Workgroup) */
    OP(&b, 43, 2, 8, 264); /* %8 = uint 264 (AcquireRelease|WorkgroupMemory) */
    OP(&b, 43, 2, 9, 2048); /* %9 = uint 2048 (raw default) */
    OP(&b, 30, 16, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2); /* %16 = push constant struct */
    OP(&b, 32, 17, 9, 16); /* %17 = ptr PushConstant %16 */
    OP(&b, 59, 17, 18, 9); /* %18 = PushConstant var */
    OP(&b, 28, 20, 2, 9); /* %20 = [2048 x uint] */
    OP(&b, 32, 21, 4, 20); /* %21 = ptr Workgroup %20 */
    OP(&b, 59, 21, 24, 4); /* %24 = Workgroup var */
    OP(&b, 50, 2, 25, 64); /* %25 = SpecConst 64 */
    OP(&b, 50, 2, 26, 1); /* %26 = SpecConst 1 */
    OP(&b, 50, 2, 27, 1); /* %27 = SpecConst 1 */
    OP(&b, 51, 3, 28, 25, 26, 27); /* %28 = WorkgroupSize */
    OP(&b, 46, 20, 29); /* %29 = ConstantNull %20 */
    OP(&b, 33, 31, 1); /* %31 = fn void() */
    /* Entry function */
    OP(&b, 54, 1, 30, 0, 31);
    OP(&b, 248, 32);
    OP(&b, 59, 5, 33, 7); /* Leading Function OpVariable */
    OP(&b, 62, 24, 29); /* OpStore %24 %29 (zero-init) */
    OP(&b, 224, 7, 7, 8); /* OpControlBarrier */
    OP(&b, 66, 4, 34, 24, 6); /* OpInBoundsAccessChain %24[0] */
    OP(&b, 62, 34, 6); /* OpStore %34 0 */
    OP(&b, 62, 33, 6); /* OpStore %33 0 */
    OP0(&b, 253); /* OpReturn */
    OP0(&b, 56); /* OpFunctionEnd */

    RDNA4sMod before = {0}, after = {0};
    char why[256] = "";
    assert(rdna4s_parse(b.w, b.len, &before, why, sizeof(why)) == 0);
    const uint32_t metal_indices[1] = {0};
    uint32_t *out = NULL;
    size_t out_count = 0;
    RDNA4WorkgroupSpec spec = {0};
    assert(rdna4_wg_specialize(&before, b.w, b.len, metal_indices, 1, &out, &out_count, &spec) == 1);
    assert(spec.count == 1);
    assert(spec.slots[0].metal_index == 0);
    assert(spec.slots[0].spec_id == 3);
    assert(spec.slots[0].elem_bytes == 4);
    assert(spec.slots[0].default_elems == 2048);

    assert(rdna4s_parse(out, out_count, &after, why, sizeof(why)) == 0);
    /* Zero-init store + barrier must be removed; body stores remain (2 stores left, 0 barriers). */
    assert(count_opcode(out, out_count, 62u) == 2u);
    assert(count_opcode(out, out_count, 224u) == 0u);
    /* Descriptor and push-constant reflection must be unchanged. */
    RDNA4sRefl r_before = {0}, r_after = {0};
    assert(rdna4s_reflect(&before, 2, &r_before) == 0);
    assert(rdna4s_reflect(&after, 2, &r_after) == 0);
    assert(memcmp(&r_before, &r_after, sizeof(r_before)) == 0);

    /* Indirect compute transform must still succeed on the specialized module. */
    uint32_t *ind = NULL;
    size_t ind_count = 0;
    const uint32_t local[3] = {128, 1, 1};
    assert(rdna4s_indirect_compute(out, out_count, 0, local, &ind, &ind_count, why, sizeof(why)) == 0);
    dump_spv(dump_dir, "raw_uint_winograd", out, out_count);
    dump_spv(dump_dir, "raw_uint_winograd_indirect", ind, ind_count);

    /* Verify exact 12848-byte Winograd request produces 3212 uint elements. */
    uint64_t lengths[4] = {12848u, 0, 0, 0};
    uint32_t elems[RDNA4_WG_MAX_SLOTS] = {0};
    uint32_t active = 0, uncovered = 0;
    const char *plan_why = NULL;
    assert(rdna4_wg_plan_dispatch(&spec, lengths, 4, 65536u, 0, local,
                                  elems, &active, &uncovered, &plan_why) == 1);
    assert(active == 1 && uncovered == 0 && elems[0] == 3212u);

    /* Reject smaller than one element and exceeding shared_memory limit. */
    lengths[0] = 3u;
    assert(rdna4_wg_plan_dispatch(&spec, lengths, 4, 65536u, 0, local,
                                  elems, &active, &uncovered, &plan_why) == 0);
    lengths[0] = 65552u;
    assert(rdna4_wg_plan_dispatch(&spec, lengths, 4, 65536u, 0, local,
                                  elems, &active, &uncovered, &plan_why) == 0);

    free(ind);
    free(out);
    rdna4s_free(&before);
    rdna4s_free(&after);
    free(b.w);
}

/* Case 2: Static threadgroup global + post-interface half4[512] threadgroup(0) parameter. */
static void test_static_plus_param_half4(const char *dump_dir) {
    SpvBuf b;
    spv_begin(&b, 40);
    OP(&b, 17, 1); /* Shader */
    OP(&b, 17, 9); /* Float16 */
    OP(&b, 14, 0, 1);
    OP(&b, 15, 5, 30, 0x6e69616du, 0u, 12, 18, 24);
    OP(&b, 16, 30, 17, 64, 1, 1); /* LocalSize 64 1 1 (Workgroups mode!) */
    OP(&b, 71, 16, 2);
    OP(&b, 72, 16, 0, 35, 0);
    OP(&b, 71, 18, 34, 0); /* DescriptorSet 0 */
    OP(&b, 71, 18, 33, 0); /* Binding 0 */
    OP(&b, 19, 1); /* void */
    OP(&b, 21, 2, 32, 0); /* uint */
    OP(&b, 22, 3, 32); /* float */
    OP(&b, 22, 4, 16); /* half */
    OP(&b, 23, 5, 4, 4); /* v4half (8 bytes) */
    OP(&b, 43, 2, 6, 0); /* uint 0 */
    OP(&b, 43, 2, 7, 2); /* uint 2 */
    OP(&b, 43, 2, 8, 264); /* uint 264 */
    OP(&b, 43, 2, 9, 64); /* uint 64 (static array len) */
    OP(&b, 43, 2, 10, 512); /* uint 512 (param default len) */
    /* Static Workgroup global emitted BEFORE interface variables */
    OP(&b, 28, 11, 3, 9); /* [64 x float] */
    OP(&b, 32, 13, 4, 11);
    OP(&b, 59, 13, 12, 4); /* %12 = static Workgroup var */
    /* Interface StorageBuffer var */
    OP(&b, 30, 16, 2);
    OP(&b, 32, 17, 12, 16);
    OP(&b, 59, 17, 18, 12); /* %18 = StorageBuffer var (marks first_iface_var) */
    /* Synthesized [[threadgroup(0)]] Workgroup param emitted AFTER interface */
    OP(&b, 28, 20, 5, 10); /* [512 x v4half] */
    OP(&b, 32, 21, 4, 20);
    OP(&b, 59, 21, 24, 4); /* %24 = param Workgroup var */
    OP(&b, 32, 22, 4, 5); /* ptr Workgroup v4half */
    OP(&b, 46, 11, 25); /* ConstantNull [64 x float] */
    OP(&b, 46, 20, 26); /* ConstantNull [512 x v4half] */
    OP(&b, 33, 31, 1);
    OP(&b, 54, 1, 30, 0, 31);
    OP(&b, 248, 32);
    OP(&b, 62, 12, 25); /* static zero-init: MUST STAY */
    OP(&b, 62, 24, 26); /* param zero-init: MUST BE REMOVED */
    OP(&b, 224, 7, 7, 8); /* barrier: MUST STAY because static zero-init stayed */
    OP(&b, 66, 22, 33, 24, 6);
    OP(&b, 61, 5, 34, 33);
    OP0(&b, 253);
    OP0(&b, 56);

    RDNA4sMod before = {0}, after = {0};
    char why[256] = "";
    assert(rdna4s_parse(b.w, b.len, &before, why, sizeof(why)) == 0);
    const uint32_t metal_indices[1] = {0};
    uint32_t *out = NULL;
    size_t out_count = 0;
    RDNA4WorkgroupSpec spec = {0};
    assert(rdna4_wg_specialize(&before, b.w, b.len, metal_indices, 1, &out, &out_count, &spec) == 1);
    assert(spec.count == 1);
    assert(spec.slots[0].elem_bytes == 8u);
    assert(spec.slots[0].default_elems == 512u);
    assert(rdna4s_parse(out, out_count, &after, why, sizeof(why)) == 0);
    /* Static var %12 must still point to original [64 x float] (%13 -> %11). */
    assert(after.id[12].elem == 13u);
    /* Param var %24 must point to a fresh cloned pointer/array with SpecConstant length. */
    assert(after.id[24].elem != 21u);
    /* Static zero-init store + barrier must remain; param zero-init store removed. */
    assert(count_opcode(out, out_count, 62u) == 1u);
    assert(count_opcode(out, out_count, 224u) == 1u);
    dump_spv(dump_dir, "static_plus_param_half4", out, out_count);

    uint64_t lengths[1] = {12848u};
    uint32_t elems[RDNA4_WG_MAX_SLOTS] = {0};
    uint32_t active = 0, uncovered = 0;
    const uint32_t local[3] = {64, 1, 1};
    assert(rdna4_wg_plan_dispatch(&spec, lengths, 1, 32768u, 0, local,
                                  elems, &active, &uncovered, NULL) == 1);
    assert(active == 1 && elems[0] == 1606u);

    free(out);
    rdna4s_free(&before);
    rdna4s_free(&after);
    free(b.w);
}

/* Case 3: Two threadgroup params sharing the same OpTypeArray %half %uint_512. */
static void test_two_slots_shared_array(const char *dump_dir) {
    SpvBuf b;
    spv_begin(&b, 40);
    OP(&b, 17, 1); /* Shader */
    OP(&b, 17, 9); /* Float16 */
    OP(&b, 14, 0, 1);
    OP(&b, 15, 5, 30, 0x6e69616du, 0u, 22, 23);
    OP(&b, 16, 30, 17, 32, 1, 1);
    OP(&b, 19, 1); /* void */
    OP(&b, 21, 2, 32, 0); /* uint */
    OP(&b, 22, 3, 16); /* half */
    OP(&b, 43, 2, 6, 0);
    OP(&b, 43, 2, 7, 2);
    OP(&b, 43, 2, 8, 264);
    OP(&b, 43, 2, 10, 512);
    OP(&b, 28, 20, 3, 10); /* shared [512 x half] */
    OP(&b, 32, 21, 4, 20); /* shared ptr Workgroup [512 x half] */
    OP(&b, 59, 21, 22, 4); /* param 0 -> metal_index 2 */
    OP(&b, 59, 21, 23, 4); /* param 1 -> metal_index 0 */
    OP(&b, 32, 24, 4, 3); /* ptr Workgroup half */
    OP(&b, 46, 20, 25); /* shared ConstantNull */
    OP(&b, 33, 31, 1);
    OP(&b, 54, 1, 30, 0, 31);
    OP(&b, 248, 32);
    OP(&b, 62, 22, 25);
    OP(&b, 62, 23, 25);
    OP(&b, 224, 7, 7, 8);
    OP(&b, 66, 24, 33, 22, 6);
    OP(&b, 66, 24, 34, 23, 6);
    OP(&b, 61, 3, 35, 33);
    OP(&b, 62, 34, 35);
    OP0(&b, 253);
    OP0(&b, 56);

    RDNA4sMod before = {0}, after = {0};
    char why[256] = "";
    assert(rdna4s_parse(b.w, b.len, &before, why, sizeof(why)) == 0);
    const uint32_t metal_indices[2] = {2u, 0u};
    uint32_t *out = NULL;
    size_t out_count = 0;
    RDNA4WorkgroupSpec spec = {0};
    assert(rdna4_wg_specialize(&before, b.w, b.len, metal_indices, 2, &out, &out_count, &spec) == 1);
    assert(spec.count == 2u);
    assert(spec.slots[0].metal_index == 2u && spec.slots[0].spec_id == 3u && spec.slots[0].elem_bytes == 2u);
    assert(spec.slots[1].metal_index == 0u && spec.slots[1].spec_id == 4u && spec.slots[1].elem_bytes == 2u);
    assert(rdna4s_parse(out, out_count, &after, why, sizeof(why)) == 0);
    /* Each var must now have its own distinct pointer/array type. */
    assert(after.id[22].elem != after.id[23].elem);
    /* Both zero-init stores + barrier removed; only the body OpStore %34 %35 remains. */
    assert(count_opcode(out, out_count, 62u) == 1u);
    assert(count_opcode(out, out_count, 224u) == 0u);
    dump_spv(dump_dir, "two_slots_shared_array", out, out_count);

    uint64_t lengths[8] = {1024u, 0, 4096u, 0, 0, 64u, 0, 0};
    uint32_t elems[RDNA4_WG_MAX_SLOTS] = {0};
    uint32_t active = 0, uncovered = 0;
    const uint32_t local[3] = {32, 1, 1};
    assert(rdna4_wg_plan_dispatch(&spec, lengths, 8, 8192u, 0, local,
                                  elems, &active, &uncovered, NULL) == 1);
    assert(active == 2u && elems[0] == 2048u && elems[1] == 512u);
    assert(uncovered == (1u << 5));
    /* Combined total > limit must fail closed. */
    assert(rdna4_wg_plan_dispatch(&spec, lengths, 8, 4096u, 0, local,
                                  elems, &active, &uncovered, NULL) == 0);

    free(out);
    rdna4s_free(&before);
    rdna4s_free(&after);
    free(b.w);
}

/* Case 4: Helper call taking Workgroup pointer (Branch 2 in-place) + existing SpecId 3 collision. */
static void test_helper_inplace_and_spec_collision(const char *dump_dir) {
    SpvBuf b;
    spv_begin(&b, 45);
    OP(&b, 17, 1); /* Shader */
    OP(&b, 14, 0, 1);
    OP(&b, 15, 5, 30, 0x6e69616du, 0u, 22);
    OP(&b, 16, 30, 17, 16, 1, 1);
    OP(&b, 71, 11, 1, 3); /* Existing SpecId 3 on unrelated constant %11 */
    OP(&b, 19, 1); /* void */
    OP(&b, 21, 2, 32, 0); /* uint */
    OP(&b, 22, 3, 32); /* float */
    OP(&b, 23, 4, 3, 3); /* float3 -> Metal/AIR size/align = 16 bytes */
    OP(&b, 43, 2, 6, 0);
    OP(&b, 43, 2, 10, 512);
    OP(&b, 50, 2, 11, 7); /* Existing SpecConstant at SpecId 3 */
    OP(&b, 28, 20, 4, 10); /* [512 x float3] */
    OP(&b, 32, 21, 4, 20); /* ptr Workgroup [512 x float3] */
    OP(&b, 59, 21, 22, 4); /* %22 = Workgroup var */
    OP(&b, 32, 23, 4, 4); /* ptr Workgroup float3 */
    OP(&b, 33, 25, 1, 21); /* helper fn(ptr Workgroup [512 x float3]) */
    OP(&b, 33, 31, 1);
    /* Helper function */
    OP(&b, 54, 1, 26, 0, 25);
    OP(&b, 55, 21, 27);
    OP(&b, 248, 28);
    OP(&b, 66, 23, 29, 27, 6);
    OP(&b, 61, 4, 35, 29);
    OP0(&b, 253);
    OP0(&b, 56);
    /* Entry function calling helper with %22 */
    OP(&b, 54, 1, 30, 0, 31);
    OP(&b, 248, 32);
    OP(&b, 57, 1, 33, 26, 22); /* OpFunctionCall %26(%22) */
    OP0(&b, 253);
    OP0(&b, 56);

    RDNA4sMod before = {0}, after = {0};
    char why[256] = "";
    assert(rdna4s_parse(b.w, b.len, &before, why, sizeof(why)) == 0);
    const uint32_t metal_indices[1] = {0};
    uint32_t *out = NULL;
    size_t out_count = 0;
    RDNA4WorkgroupSpec spec = {0};
    assert(rdna4_wg_specialize(&before, b.w, b.len, metal_indices, 1, &out, &out_count, &spec) == 1);
    assert(spec.count == 1u);
    assert(spec.slots[0].spec_id == 4u); /* skipped existing SpecId 3 */
    assert(spec.slots[0].elem_bytes == 16u); /* float3 stride = 16 bytes */
    assert(rdna4s_parse(out, out_count, &after, why, sizeof(why)) == 0);
    /* In-place path preserves %22's pointer type %21 so helper call stays well-typed. */
    assert(after.id[22].elem == 21u);
    dump_spv(dump_dir, "helper_inplace_float3", out, out_count);

    free(out);
    rdna4s_free(&before);
    rdna4s_free(&after);
    free(b.w);
}

/* Case 5: Undecorated Workgroup struct { half, float, uchar } natural alignment (12 B) + luma strict checks. */
static void test_struct_layout_and_luma_strict(const char *dump_dir) {
    SpvBuf b;
    spv_begin(&b, 40);
    OP(&b, 17, 1); /* Shader */
    OP(&b, 17, 9); /* Float16 */
    OP(&b, 17, 39); /* Int8 */
    OP(&b, 14, 0, 1);
    OP(&b, 15, 5, 30, 0x6e69616du, 0u, 22);
    OP(&b, 16, 30, 17, 8, 1, 1);
    OP(&b, 19, 1);
    OP(&b, 21, 2, 32, 0); /* uint */
    OP(&b, 22, 3, 16); /* half (2,2) */
    OP(&b, 22, 4, 32); /* float (4,4) */
    OP(&b, 21, 5, 8, 0); /* uchar (1,1) */
    OP(&b, 30, 12, 3, 4, 5); /* struct: off 0 (2), off 4 (4), off 8 (1) -> round_up(9,4)=12 */
    OP(&b, 43, 2, 6, 0);
    OP(&b, 43, 2, 10, 512);
    OP(&b, 28, 20, 12, 10);
    OP(&b, 32, 21, 4, 20);
    OP(&b, 59, 21, 22, 4);
    OP(&b, 32, 23, 4, 12);
    OP(&b, 33, 31, 1);
    OP(&b, 54, 1, 30, 0, 31);
    OP(&b, 248, 32);
    OP(&b, 66, 23, 33, 22, 6);
    OP(&b, 61, 12, 34, 33);
    OP0(&b, 253);
    OP0(&b, 56);

    RDNA4sMod mod = {0};
    char why[256] = "";
    assert(rdna4s_parse(b.w, b.len, &mod, why, sizeof(why)) == 0);
    const uint32_t metal_indices[1] = {0};
    uint32_t *out = NULL;
    size_t out_count = 0;
    RDNA4WorkgroupSpec spec = {0};
    assert(rdna4_wg_specialize(&mod, b.w, b.len, metal_indices, 1, &out, &out_count, &spec) == 1);
    assert(spec.count == 1u && spec.slots[0].elem_bytes == 12u);
    dump_spv(dump_dir, "struct_natural_align", out, out_count);

    /* Luma strict check: requires exact multiple of 16 and >= local invocations. */
    RDNA4WorkgroupSpec luma = { .count = 1u, .slots = {{ .metal_index = 0, .spec_id = 3, .elem_bytes = 16, .default_elems = 512 }} };
    const uint32_t local[3] = {64, 1, 1};
    uint64_t lengths[1] = {1024u};
    uint32_t elems[RDNA4_WG_MAX_SLOTS] = {0};
    uint32_t active = 0, uncovered = 0;
    assert(rdna4_wg_plan_dispatch(&luma, lengths, 1, 32768u, 1, local, elems, &active, &uncovered, NULL) == 1);
    assert(elems[0] == 64u);
    lengths[0] = 1008u; /* 63 < 64 invocations */
    assert(rdna4_wg_plan_dispatch(&luma, lengths, 1, 32768u, 1, local, elems, &active, &uncovered, NULL) == 0);
    lengths[0] = 1032u; /* not a multiple of 16 */
    assert(rdna4_wg_plan_dispatch(&luma, lengths, 1, 32768u, 1, local, elems, &active, &uncovered, NULL) == 0);

    /* Non-luma ceiling rounding: Metal 16 B aligned lengths >= elem_bytes that are not
     * multiples of elem_bytes must round up (never under-allocate), lengths < elem_bytes
     * remain rejected, and rounded allocations exceeding shared_memory_limit fail closed. */
    RDNA4WorkgroupSpec struct32 = { .count = 1u, .slots = {{ .metal_index = 0, .spec_id = 5, .elem_bytes = 32, .default_elems = 64 }} };
    lengths[0] = 48u; /* 48 / 32 -> ceil = 2 elems (64 B) */
    assert(rdna4_wg_plan_dispatch(&struct32, lengths, 1, 32768u, 0, local, elems, &active, &uncovered, NULL) == 1);
    assert(elems[0] == 2u && active == 1u && uncovered == 0u);
    lengths[0] = 16u; /* 16 < 32 -> smaller than one element, rejected */
    assert(rdna4_wg_plan_dispatch(&struct32, lengths, 1, 32768u, 0, local, elems, &active, &uncovered, NULL) == 0);

    /* Rounded size exceeding shared_memory_limit fails closed (single-slot and multi-slot sum). */
    RDNA4WorkgroupSpec struct24 = { .count = 1u, .slots = {{ .metal_index = 0, .spec_id = 6, .elem_bytes = 24, .default_elems = 64 }} };
    lengths[0] = 32768u; /* ceil(32768 / 24) = 1366 -> 32784 B > 32768 B */
    assert(rdna4_wg_plan_dispatch(&struct24, lengths, 1, 32768u, 0, local, elems, &active, &uncovered, NULL) == 0);
    RDNA4WorkgroupSpec two32 = { .count = 2u, .slots = {
        { .metal_index = 0, .spec_id = 7, .elem_bytes = 32, .default_elems = 8 },
        { .metal_index = 1, .spec_id = 8, .elem_bytes = 32, .default_elems = 8 },
    } };
    uint64_t two_lengths[2] = { 48u, 48u }; /* 64 B + 64 B = 128 B > 96 B limit */
    assert(rdna4_wg_plan_dispatch(&two32, two_lengths, 2, 96u, 0, local, elems, &active, &uncovered, NULL) == 0);
    assert(rdna4_wg_plan_dispatch(&two32, two_lengths, 2, 128u, 0, local, elems, &active, &uncovered, NULL) == 1);
    assert(elems[0] == 2u && elems[1] == 2u && active == 2u);

    free(out);
    rdna4s_free(&mod);
    free(b.w);
}

int main(int argc, char **argv) {
    const char *dump_dir = (argc == 3 && strcmp(argv[1], "--dump-dir") == 0) ? argv[2] : NULL;
    test_raw_uint_winograd_shape(dump_dir);
    test_static_plus_param_half4(dump_dir);
    test_two_slots_shared_array(dump_dir);
    test_helper_inplace_and_spec_collision(dump_dir);
    test_struct_layout_and_luma_strict(dump_dir);
    puts("WORKGROUP_SPEC_PASS");
    return 0;
}
