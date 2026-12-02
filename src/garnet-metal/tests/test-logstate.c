// Host unit and fuzz regressions for GarnetMetal MTLLogState ABI,
// ring-buffer framing, format dictionary JSON parsing, and push-field packing.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include "garnet_logstate_pure.h"
#include "garnet_xlate_v4_bind.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(name, cond) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL: %s (%s:%d)\n", (name), __FILE__, __LINE__); } \
} while (0)

typedef struct {
    char subsystem[64];
    char category[64];
    uint32_t level;
    char message[RDNA4_LOGSTATE_MAX_MESSAGE_BYTES];
} captured_log_t;

typedef struct {
    captured_log_t items[128];
    size_t count;
} capture_ctx_t;

static void capture_emit(const char *sub, const char *cat, uint32_t level, const char *msg, void *ctx) {
    capture_ctx_t *c = (capture_ctx_t *)ctx;
    if (!c || c->count >= 128u) return;
    captured_log_t *it = &c->items[c->count++];
    memset(it, 0, sizeof *it);
    if (sub) snprintf(it->subsystem, sizeof it->subsystem, "%s", sub);
    if (cat) snprintf(it->category, sizeof it->category, "%s", cat);
    it->level = level;
    if (msg) snprintf(it->message, sizeof it->message, "%s", msg);
}

static uint64_t f32_bits(float v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof u);
    return (uint64_t)u;
}

static uint64_t f64_bits(double v) {
    uint64_t u = 0;
    memcpy(&u, &v, sizeof u);
    return u;
}

static void test_abi_and_level_map(void) {
    CHECK("ring header size == 32", sizeof(rdna4_logstate_ring_header_t) == 32u);
    CHECK("record header size == 32", sizeof(rdna4_logstate_record_header_t) == 32u);
    CHECK("os_log debug -> MTLLogLevelDebug",
          rdna4_logstate_level_from_os_log_type(RDNA4_OS_LOG_TYPE_DEBUG) == RDNA4_LOG_LEVEL_DEBUG);
    CHECK("os_log info -> MTLLogLevelInfo",
          rdna4_logstate_level_from_os_log_type(RDNA4_OS_LOG_TYPE_INFO) == RDNA4_LOG_LEVEL_INFO);
    CHECK("os_log default -> MTLLogLevelNotice",
          rdna4_logstate_level_from_os_log_type(RDNA4_OS_LOG_TYPE_DEFAULT) == RDNA4_LOG_LEVEL_NOTICE);
    CHECK("os_log error -> MTLLogLevelError",
          rdna4_logstate_level_from_os_log_type(RDNA4_OS_LOG_TYPE_ERROR) == RDNA4_LOG_LEVEL_ERROR);
    CHECK("os_log fault -> MTLLogLevelFault",
          rdna4_logstate_level_from_os_log_type(RDNA4_OS_LOG_TYPE_FAULT) == RDNA4_LOG_LEVEL_FAULT);
    CHECK("os_log unknown -> MTLLogLevelUndefined",
          rdna4_logstate_level_from_os_log_type(99u) == RDNA4_LOG_LEVEL_UNDEFINED);
}

static void test_descriptor_validation(void) {
    rdna4_logstate_plan_t plan;

    CHECK("reject size 0", !rdna4_logstate_validate_descriptor(0, RDNA4_LOG_LEVEL_DEBUG, 0, &plan) &&
          plan.err_code == RDNA4_LOGSTATE_ERR_INVALID_SIZE);
    CHECK("reject negative size", !rdna4_logstate_validate_descriptor(-4096, RDNA4_LOG_LEVEL_DEBUG, 0, &plan) &&
          plan.err_code == RDNA4_LOGSTATE_ERR_INVALID_SIZE);
    CHECK("reject size 1023", !rdna4_logstate_validate_descriptor(1023, RDNA4_LOG_LEVEL_DEBUG, 0, &plan) &&
          plan.err_code == RDNA4_LOGSTATE_ERR_INVALID_SIZE);
    CHECK("reject size > 1 GiB", !rdna4_logstate_validate_descriptor((int64_t)RDNA4_LOGSTATE_MAX_BUFFER_SIZE + 1,
          RDNA4_LOG_LEVEL_DEBUG, 0, &plan) && plan.err_code == RDNA4_LOGSTATE_ERR_INVALID_SIZE);
    CHECK("reject size > device cap", !rdna4_logstate_validate_descriptor(65536, RDNA4_LOG_LEVEL_DEBUG, 32768, &plan) &&
          plan.err_code == RDNA4_LOGSTATE_ERR_INVALID_SIZE);
    CHECK("reject invalid level -1", !rdna4_logstate_validate_descriptor(4096, -1, 0, &plan) &&
          plan.err_code == RDNA4_LOGSTATE_ERR_INVALID);
    CHECK("reject invalid level 6", !rdna4_logstate_validate_descriptor(4096, 6, 0, &plan) &&
          plan.err_code == RDNA4_LOGSTATE_ERR_INVALID);

    CHECK("accept min size 1024", rdna4_logstate_validate_descriptor(1024, RDNA4_LOG_LEVEL_DEBUG, 0, &plan) &&
          plan.capacity == 1024u && plan.alloc_bytes == 1056u && (plan.alloc_bytes % 32u) == 0u);
    CHECK("accept unaligned size 2003", rdna4_logstate_validate_descriptor(2003, RDNA4_LOG_LEVEL_INFO, 0, &plan) &&
          plan.capacity == 2000u && (plan.capacity % 8u) == 0u && (plan.alloc_bytes % 32u) == 0u);
    CHECK("accept default 1 MiB", rdna4_logstate_validate_descriptor(1048576, RDNA4_LOG_LEVEL_NOTICE, 0, &plan) &&
          plan.capacity == 1048576u && plan.alloc_bytes == 1048608u);
    CHECK("accept exact 1 GiB", rdna4_logstate_validate_descriptor(1073741824, RDNA4_LOG_LEVEL_FAULT, 0, &plan) &&
          plan.alloc_bytes == 1073741824u && plan.capacity == 1073741792u && (plan.capacity % 8u) == 0u);
    CHECK("accept Undefined level", rdna4_logstate_validate_descriptor(4096, RDNA4_LOG_LEVEL_UNDEFINED, 0, &plan) &&
          plan.min_level == RDNA4_LOG_LEVEL_UNDEFINED);
}

static void test_multi_record_and_specifiers(void) {
    const rdna4_logstate_format_entry_t fmtsA[] = {
        { 0u, NULL, NULL, "tid=%u iv=%d fv=%.2f bv=%d" },
        { 1u, "com.garnet.test", "compute", "i64=%ld u64=%lu hex=%#x pct=%%" },
        { 2u, "com.garnet.test", "vec", "val=%.1f vec=%v4hlf" },
        { 3u, "com.garnet.test", "extra", "s=%{public}s nil=%{private}s b=%{bool}d c=%c p=%p h=%.2f" },
        { 4u, "com.garnet.test", "noargs", "hello_no_args" },
        { 5u, "com.garnet.test", "maxargs", "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u" },
    };
    const char *strsA[] = { "alpha" };
    const rdna4_logstate_format_entry_t fmtsB[] = {
        { 0u, "com.garnet.other", "frag", "frag_zero x=%d" },
    };
    const rdna4_logstate_dict_t dicts[] = {
        { 0x1111u, fmtsA, sizeof(fmtsA) / sizeof(fmtsA[0]), strsA, 1u },
        { 0x2222u, fmtsB, sizeof(fmtsB) / sizeof(fmtsB[0]), NULL, 0u },
    };

    const uint32_t cap = 4096u;
    const size_t total = RDNA4_LOGSTATE_HEADER_BYTES + cap;
    uint8_t *ring = (uint8_t *)calloc(1u, total);
    assert(ring != NULL);
    CHECK("ring init ok", rdna4_logstate_ring_init(ring, total, cap, RDNA4_LOG_LEVEL_DEBUG, 0u));

    {
        const uint8_t t[] = { RDNA4_LOG_ARG_U32, RDNA4_LOG_ARG_I32, RDNA4_LOG_ARG_F64, RDNA4_LOG_ARG_BOOL };
        const uint64_t v[] = { 7ull, (uint64_t)(uint32_t)(-42), f64_bits(3.25), 1ull };
        CHECK("append rec 0", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_NOTICE, 0x1111u, 0u, 4u, t, v) == 1);
    }
    {
        const uint8_t t[] = { RDNA4_LOG_ARG_I64, RDNA4_LOG_ARG_U64, RDNA4_LOG_ARG_U32 };
        const uint64_t v[] = { (uint64_t)(-10000000000LL), UINT64_C(0x100000005), 0x2Au };
        CHECK("append rec 1", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_INFO, 0x1111u, 1u, 3u, t, v) == 1);
    }
    {
        const uint8_t t[] = { RDNA4_LOG_ARG_F64, RDNA4_LOG_ARG_F32, RDNA4_LOG_ARG_F32, RDNA4_LOG_ARG_F32, RDNA4_LOG_ARG_F32 };
        const uint64_t v[] = { f64_bits(1.5), f32_bits(1.0f), f32_bits(2.0f), f32_bits(3.0f), f32_bits(4.0f) };
        CHECK("append vec4 rec", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_INFO, 0x1111u, 2u, 5u, t, v) == 1);
    }
    {
        /* IEEE-754 half 1.5 = 0x3E00 */
        const uint8_t t[] = { RDNA4_LOG_ARG_STRING_ID, RDNA4_LOG_ARG_STRING_ID, RDNA4_LOG_ARG_BOOL,
                              RDNA4_LOG_ARG_CHAR, RDNA4_LOG_ARG_POINTER, RDNA4_LOG_ARG_F16 };
        const uint64_t v[] = { 0ull, RDNA4_LOGSTATE_STRING_NULL, 0ull, 'Z', UINT64_C(0x1234abcd), 0x3E00ull };
        CHECK("append extra rec", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_ERROR, 0x1111u, 3u, 6u, t, v) == 1);
    }
    {
        CHECK("append 0-arg rec", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_DEBUG, 0x1111u, 4u, 0u, NULL, NULL) == 1);
    }
    {
        uint8_t t[16];
        uint64_t v[16];
        for (uint32_t i = 0; i < 16u; i++) { t[i] = RDNA4_LOG_ARG_U32; v[i] = i + 1u; }
        CHECK("append 16-arg rec", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_FAULT, 0x1111u, 5u, 16u, t, v) == 1);
    }
    {
        const uint8_t t[] = { RDNA4_LOG_ARG_I32 };
        const uint64_t v[] = { 99ull };
        CHECK("append dictB rec", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_NOTICE, 0x2222u, 0u, 1u, t, v) == 1);
    }

    capture_ctx_t cap_ctx;
    memset(&cap_ctx, 0, sizeof cap_ctx);
    const rdna4_logstate_decode_stats_t st = rdna4_logstate_decode_ring(
        ring, total, RDNA4_LOG_LEVEL_DEBUG, dicts, 2u, capture_emit, &cap_ctx);

    CHECK("decoded 7 records cleanly", st.records_decoded == 7u && st.corrupt_stopped == 0u && st.dropped_count == 0u);
    CHECK("rec 0 msg", strcmp(cap_ctx.items[0].message, "tid=7 iv=-42 fv=3.25 bv=1") == 0 &&
          cap_ctx.items[0].subsystem[0] == '\0' && cap_ctx.items[0].level == RDNA4_LOG_LEVEL_NOTICE);
    CHECK("rec 1 msg", strcmp(cap_ctx.items[1].message, "i64=-10000000000 u64=4294967301 hex=0x2a pct=%") == 0 &&
          strcmp(cap_ctx.items[1].subsystem, "com.garnet.test") == 0 &&
          strcmp(cap_ctx.items[1].category, "compute") == 0);
    CHECK("rec 2 vec4 msg", strcmp(cap_ctx.items[2].message, "val=1.5 vec=1.000000,2.000000,3.000000,4.000000") == 0);
    CHECK("rec 3 extra msg", strcmp(cap_ctx.items[3].message, "s=alpha nil=(null) b=false c=Z p=0x1234abcd h=1.50") == 0);
    CHECK("rec 4 no-arg msg", strcmp(cap_ctx.items[4].message, "hello_no_args") == 0);
    CHECK("rec 5 16-arg msg", strcmp(cap_ctx.items[5].message, "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16") == 0 &&
          cap_ctx.items[5].level == RDNA4_LOG_LEVEL_FAULT);
    CHECK("rec 6 dictB disambiguation", strcmp(cap_ctx.items[6].message, "frag_zero x=99") == 0 &&
          strcmp(cap_ctx.items[6].subsystem, "com.garnet.other") == 0);

    free(ring);
}

static void test_level_filtering_and_overflow(void) {
    const rdna4_logstate_format_entry_t fmts[] = {
        { 0u, "sub", "cat", "n=%u" },
    };
    const rdna4_logstate_dict_t dict = { 0u, fmts, 1u, NULL, 0u };

    const uint32_t cap = 1024u;
    const size_t total = RDNA4_LOGSTATE_HEADER_BYTES + cap;
    uint8_t *ring = (uint8_t *)calloc(1u, total);
    assert(ring != NULL);

    /* Min level Notice: Debug & Info filtered on append. */
    CHECK("init Notice ring", rdna4_logstate_ring_init(ring, total, cap, RDNA4_LOG_LEVEL_NOTICE, 0u));
    const uint8_t t1[] = { RDNA4_LOG_ARG_U32 };
    uint64_t v1[] = { 1ull };
    CHECK("debug filtered on append", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_DEBUG, 0u, 0u, 1u, t1, v1) == 0);
    CHECK("info filtered on append", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_INFO, 0u, 0u, 1u, t1, v1) == 0);
    CHECK("notice admitted", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_NOTICE, 0u, 0u, 1u, t1, v1) == 1);
    v1[0] = 2ull;
    CHECK("error admitted", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_ERROR, 0u, 0u, 1u, t1, v1) == 1);

    capture_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    rdna4_logstate_decode_stats_t st = rdna4_logstate_decode_ring(
        ring, total, RDNA4_LOG_LEVEL_ERROR, &dict, 1u, capture_emit, &ctx);
    CHECK("host-side filter leaves 1 error, filters 1 notice",
          st.records_decoded == 1u && st.records_filtered == 1u && ctx.count == 1u &&
          strcmp(ctx.items[0].message, "n=2") == 0);

    /* Undefined disables everything cleanly. */
    memset(&ctx, 0, sizeof ctx);
    st = rdna4_logstate_decode_ring(ring, total, RDNA4_LOG_LEVEL_UNDEFINED, &dict, 1u, capture_emit, &ctx);
    CHECK("Undefined host min_level suppresses all output",
          st.records_decoded == 0u && st.records_filtered == 2u && ctx.count == 0u);

    /* Exact capacity fill + overflow warning. 32 * 32B (0-arg) = 1024B exact fit. */
    rdna4_logstate_ring_reset(ring, total);
    for (uint32_t i = 0; i < 32u; i++) {
        CHECK("exact fit append", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_NOTICE, 0u, 0u, 0u, NULL, NULL) == 1);
    }
    for (uint32_t i = 0; i < 5u; i++) {
        CHECK("overflow append drops", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_NOTICE, 0u, 0u, 0u, NULL, NULL) == -1);
    }
    memset(&ctx, 0, sizeof ctx);
    st = rdna4_logstate_decode_ring(ring, total, RDNA4_LOG_LEVEL_NOTICE, &dict, 1u, capture_emit, &ctx);
    CHECK("32 decoded + 5 dropped + overflow warning emitted",
          st.records_decoded == 32u && st.dropped_count == 5u && st.corrupt_stopped == 0u &&
          ctx.count == 33u && strstr(ctx.items[32].message, "5 message(s) dropped") != NULL);

    /* Reset and reuse cleanly. */
    rdna4_logstate_ring_reset(ring, total);
    v1[0] = 77ull;
    CHECK("post-reset append", rdna4_logstate_ring_append(ring, total, RDNA4_LOG_LEVEL_ERROR, 0u, 0u, 1u, t1, v1) == 1);
    memset(&ctx, 0, sizeof ctx);
    st = rdna4_logstate_decode_ring(ring, total, RDNA4_LOG_LEVEL_NOTICE, &dict, 1u, capture_emit, &ctx);
    CHECK("post-reset decode clean", st.records_decoded == 1u && st.dropped_count == 0u &&
          ctx.count == 1u && strcmp(ctx.items[0].message, "n=77") == 0);

    free(ring);
}

static void test_corrupt_and_fuzz_bounds(void) {
    const rdna4_logstate_format_entry_t fmts[] = {
        { 0u, "sub", "cat", "ok=%u" },
        { 1u, "sub", "cat", "evil=%n wide=%999999999d miss=%s tail=%{unclosed" },
        { 2u, "sub", "cat", "shortvec=%v4hlf lone=%" },
    };
    const rdna4_logstate_dict_t dict = { 0u, fmts, 3u, NULL, 0u };
    capture_ctx_t ctx;
    rdna4_logstate_decode_stats_t st;

    /* NULL / undersized buffers */
    memset(&ctx, 0, sizeof ctx);
    st = rdna4_logstate_decode_ring(NULL, 128u, RDNA4_LOG_LEVEL_DEBUG, &dict, 1u, capture_emit, &ctx);
    CHECK("NULL ring rejected", st.corrupt_stopped == 1u && st.records_decoded == 0u);

    uint8_t tiny[31];
    memset(tiny, 0, sizeof tiny);
    st = rdna4_logstate_decode_ring(tiny, sizeof tiny, RDNA4_LOG_LEVEL_DEBUG, &dict, 1u, capture_emit, &ctx);
    CHECK("31-byte ring rejected", st.corrupt_stopped == 1u && st.records_decoded == 0u);

    /* Adversarial format string safety (no %n write, width capped, missing args safe) */
    {
        const size_t sz = RDNA4_LOGSTATE_HEADER_BYTES + 256u;
        uint8_t *ring = (uint8_t *)calloc(1u, sz);
        assert(ring != NULL);
        rdna4_logstate_ring_init(ring, sz, 256u, RDNA4_LOG_LEVEL_DEBUG, 0u);
        const uint8_t t[] = { RDNA4_LOG_ARG_I32 };
        const uint64_t v[] = { 12ull };
        rdna4_logstate_ring_append(ring, sz, RDNA4_LOG_LEVEL_NOTICE, 0u, 1u, 1u, t, v);
        const uint8_t t2[] = { RDNA4_LOG_ARG_F32, RDNA4_LOG_ARG_F32 };
        const uint64_t v2[] = { f32_bits(1.0f), f32_bits(2.0f) };
        rdna4_logstate_ring_append(ring, sz, RDNA4_LOG_LEVEL_NOTICE, 0u, 2u, 2u, t2, v2);
        memset(&ctx, 0, sizeof ctx);
        st = rdna4_logstate_decode_ring(ring, sz, RDNA4_LOG_LEVEL_DEBUG, &dict, 1u, capture_emit, &ctx);
        CHECK("malicious formats handled safely", st.records_decoded == 2u && st.corrupt_stopped == 0u &&
              strstr(ctx.items[0].message, "%n") != NULL &&
              strstr(ctx.items[0].message, "<missing-arg>") != NULL &&
              strstr(ctx.items[1].message, "<missing-arg>") != NULL);
        free(ring);
    }

    /* Targeted corruption cases on exact-sized heap allocations under ASan */
    for (int mode = 0; mode < 11; mode++) {
        const uint32_t cap = 128u;
        const size_t sz = RDNA4_LOGSTATE_HEADER_BYTES + cap;
        uint8_t *ring = (uint8_t *)calloc(1u, sz);
        assert(ring != NULL);
        rdna4_logstate_ring_init(ring, sz, cap, RDNA4_LOG_LEVEL_DEBUG, 0u);
        const uint8_t t[] = { RDNA4_LOG_ARG_U32 };
        const uint64_t v[] = { 5ull };
        /* Write 1 valid record (40 bytes) then a 2nd record (40 bytes) to corrupt */
        rdna4_logstate_ring_append(ring, sz, RDNA4_LOG_LEVEL_NOTICE, 0u, 0u, 1u, t, v);
        rdna4_logstate_ring_append(ring, sz, RDNA4_LOG_LEVEL_NOTICE, 0u, 0u, 1u, t, v);

        rdna4_logstate_ring_header_t hdr;
        rdna4_logstate_record_header_t rec2;
        memcpy(&hdr, ring, sizeof hdr);
        memcpy(&rec2, ring + RDNA4_LOGSTATE_HEADER_BYTES + 40u, sizeof rec2);

        uint32_t expect_decoded = 1u;
        switch (mode) {
        case 0: hdr.version = 99u; expect_decoded = 0u; break;
        case 1: rec2.magic = 0xDEADBEEFu; break;
        case 2: rec2.total_bytes = 0u; break;
        case 3: rec2.total_bytes = 16u; break;
        case 4: rec2.total_bytes = 44u; break; /* unaligned */
        case 5: rec2.total_bytes = 1000u; break; /* > remaining */
        case 6: rec2.total_bytes = UINT32_MAX; break;
        case 7: rec2.arg_count = 17u; break;
        case 8: rec2.arg_count = 2u; rec2.total_bytes = 40u; break; /* 32 + 16 > 40 */
        case 9: rec2.level = 0u; break;
        case 10: hdr.write_offset = 52u; break; /* truncated 12B tail after rec1 */
        }
        memcpy(ring, &hdr, sizeof hdr);
        memcpy(ring + RDNA4_LOGSTATE_HEADER_BYTES + 40u, &rec2, sizeof rec2);

        memset(&ctx, 0, sizeof ctx);
        st = rdna4_logstate_decode_ring(ring, sz, RDNA4_LOG_LEVEL_DEBUG, &dict, 1u, capture_emit, &ctx);
        CHECK("targeted corruption stops cleanly",
              st.corrupt_stopped == 1u && st.records_decoded == expect_decoded);
        free(ring);
    }

    /* Oversized hdr.capacity & hdr.write_offset clamped safely to ring_bytes */
    {
        const size_t sz = RDNA4_LOGSTATE_HEADER_BYTES + 64u;
        uint8_t *ring = (uint8_t *)calloc(1u, sz);
        assert(ring != NULL);
        rdna4_logstate_ring_init(ring, sz, 64u, RDNA4_LOG_LEVEL_DEBUG, 0u);
        const uint8_t t[] = { RDNA4_LOG_ARG_U32 };
        const uint64_t v[] = { 33ull };
        rdna4_logstate_ring_append(ring, sz, RDNA4_LOG_LEVEL_NOTICE, 0u, 0u, 1u, t, v);
        rdna4_logstate_ring_header_t hdr;
        memcpy(&hdr, ring, sizeof hdr);
        hdr.capacity = UINT32_MAX;
        hdr.write_offset = UINT32_MAX;
        memcpy(ring, &hdr, sizeof hdr);
        memset(&ctx, 0, sizeof ctx);
        st = rdna4_logstate_decode_ring(ring, sz, RDNA4_LOG_LEVEL_DEBUG, &dict, 1u, capture_emit, &ctx);
        /* First 40B is valid, trailing 24B is zeroed -> stops at corrupt tail without OOB! */
        CHECK("oversized header fields clamped without OOB", st.records_decoded == 1u && st.corrupt_stopped == 1u);
        free(ring);
    }

    /* Deterministic PRNG fuzz loop under ASan/UBSan */
    uint32_t seed = 0x5EED1234u;
    for (int iter = 0; iter < 200; iter++) {
        seed = seed * 1664525u + 1013904223u;
        const size_t sz = 32u + (size_t)(seed % 512u);
        uint8_t *buf = (uint8_t *)malloc(sz);
        assert(buf != NULL);
        for (size_t i = 0; i < sz; i++) {
            seed = seed * 1664525u + 1013904223u;
            buf[i] = (uint8_t)(seed >> 24);
        }
        /* Half the iterations force valid header version to exercise deeper record parser paths. */
        if ((iter & 1) == 0) {
            rdna4_logstate_ring_header_t hdr;
            memcpy(&hdr, buf, sizeof hdr);
            hdr.version = RDNA4_LOGSTATE_ABI_VERSION;
            memcpy(buf, &hdr, sizeof hdr);
        }
        memset(&ctx, 0, sizeof ctx);
        (void)rdna4_logstate_decode_ring(buf, sz, RDNA4_LOG_LEVEL_DEBUG, &dict, 1u, capture_emit, &ctx);
        free(buf);
    }
    CHECK("200-iter fuzz completed with 0 ASan/UBSan faults", 1);
}

static void test_json_dict_and_bind_plan_push(void) {
    static const char metaJson[] =
        "{"
        "\"abi_version\":4,"
        "\"bind_plan\":{"
        "  \"push_window\":128,"
        "  \"push_range_offset\":0,"
        "  \"push_range_size\":16,"
        "  \"push_stage_mask\":32,"
        "  \"stages\":[{"
        "    \"stage\":2,"
        "    \"vk_stage\":32,"
        "    \"entry\":\"log_kernel\","
        "    \"push_offset\":0,"
        "    \"push_size\":16,"
        "    \"push\":["
        "      {\"kind\":33,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":0,\"offset\":0,\"size\":8}"
        "    ],"
        "    \"log_dict\":{"
        "      \"dict_id\":305419896,"
        "      \"formats\":["
        "        {\"format_id\":0,\"subsystem\":\"com.app\",\"category\":\"gpu\",\"format\":\"hello %u %s\"},"
        "        {\"format_id\":1,\"subsystem\":null,\"category\":null,\"format\":\"default_only\"}"
        "      ],"
        "      \"strings\":[\"world\"]"
        "    }"
        "  }]"
        "}"
        "}";

    rdna4x_v4_bind_plan_t plan;
    char perr[128] = "";
    CHECK("bind_plan parses PF_LOG_BUFFER_ADDR + log_dict",
          rdna4x_v4_bind_plan_parse(metaJson, sizeof(metaJson) - 1u, &plan, perr, sizeof perr) == 0 &&
          plan.uses_shader_log == 1u && plan.nstages == 1u && plan.stages[0].npush == 1u &&
          plan.stages[0].push[0].kind == RDNA4X_V4_PF_LOG_BUFFER_ADDR);

    rdna4x_v4_stage_inputs_t in;
    memset(&in, 0, sizeof in);
    uint8_t pushBuf[32];
    memset(pushBuf, 0xAA, sizeof pushBuf);

    /* log_buffer_addr == 0 is valid (no logState attached) */
    CHECK("pack log_buffer_addr == 0 succeeds",
          rdna4x_v4_pack_stage_push(&plan.stages[0], &in, pushBuf, sizeof pushBuf, NULL, 0u) == 0);
    uint64_t packed = 1ull;
    memcpy(&packed, pushBuf, 8u);
    CHECK("packed 0 BDA matches", packed == 0ull);

    /* Valid 32-byte aligned BDA */
    in.log_buffer_addr = UINT64_C(0x0000123456789020);
    CHECK("pack aligned log_buffer_addr succeeds",
          rdna4x_v4_pack_stage_push(&plan.stages[0], &in, pushBuf, sizeof pushBuf, NULL, 0u) == 0);
    memcpy(&packed, pushBuf, 8u);
    CHECK("packed BDA matches", packed == UINT64_C(0x0000123456789020));

    /* Misaligned BDA rejected fail-closed */
    in.log_buffer_addr = UINT64_C(0x0000123456789010);
    CHECK("pack misaligned log_buffer_addr rejected",
          rdna4x_v4_pack_stage_push(&plan.stages[0], &in, pushBuf, sizeof pushBuf, NULL, 0u) != 0);

    /* Parse JSON dictionary and end-to-end decode a record against it */
    rdna4_logstate_owned_dict_set_t dset;
    CHECK("log_dict JSON parses cleanly",
          rdna4_logstate_dict_set_parse_json(metaJson, sizeof(metaJson) - 1u, &dset) == 0 &&
          dset.count == 1u && dset.views[0].dict_id == 305419896u &&
          dset.views[0].format_count == 2u && dset.views[0].string_count == 1u);

    uint8_t ring[RDNA4_LOGSTATE_HEADER_BYTES + 256u];
    memset(ring, 0, sizeof ring);
    rdna4_logstate_ring_init(ring, sizeof ring, 256u, RDNA4_LOG_LEVEL_DEBUG, 0u);
    const uint8_t t[] = { RDNA4_LOG_ARG_U32, RDNA4_LOG_ARG_STRING_ID };
    const uint64_t v[] = { 42ull, 0ull };
    rdna4_logstate_ring_append(ring, sizeof ring, RDNA4_LOG_LEVEL_NOTICE, 305419896u, 0u, 2u, t, v);
    rdna4_logstate_ring_append(ring, sizeof ring, RDNA4_LOG_LEVEL_INFO, 305419896u, 1u, 0u, NULL, NULL);

    capture_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    const rdna4_logstate_decode_stats_t st = rdna4_logstate_decode_ring(
        ring, sizeof ring, RDNA4_LOG_LEVEL_DEBUG, dset.views, dset.count, capture_emit, &ctx);
    CHECK("end-to-end JSON dict decode ok",
          st.records_decoded == 2u &&
          strcmp(ctx.items[0].subsystem, "com.app") == 0 &&
          strcmp(ctx.items[0].category, "gpu") == 0 &&
          strcmp(ctx.items[0].message, "hello 42 world") == 0 &&
          ctx.items[1].subsystem[0] == '\0' &&
          strcmp(ctx.items[1].message, "default_only") == 0);

    rdna4_logstate_dict_set_free(&dset);

    /* Malformed JSON rejected cleanly without leaks */
    static const char badJson[] = "{\"bind_plan\":{\"log_dict\":{\"dict_id\":1,\"formats\":[{\"format\":\"unterminated";
    CHECK("malformed JSON rejected cleanly",
          rdna4_logstate_dict_set_parse_json(badJson, sizeof(badJson) - 1u, &dset) != 0 && dset.count == 0u);
}

int main(void) {
    test_abi_and_level_map();
    test_descriptor_validation();
    test_multi_record_and_specifiers();
    test_level_filtering_and_overflow();
    test_corrupt_and_fuzz_bounds();
    test_json_dict_and_bind_plan_push();

    printf("test-logstate: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
