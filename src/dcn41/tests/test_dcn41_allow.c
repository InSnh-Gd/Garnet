/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet contributors */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dcn41_allow.h"

static unsigned g_checks = 0u;
static unsigned g_failures = 0u;

#define EXPECT_TRUE(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define EXPECT_EQ_U64(got, exp) do { \
    uint64_t _got = (uint64_t)(got); \
    uint64_t _exp = (uint64_t)(exp); \
    g_checks++; \
    if (_got != _exp) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == 0x%llx (expected 0x%llx)\n", \
                __FILE__, __LINE__, #got, \
                (unsigned long long)_got, (unsigned long long)_exp); \
    } \
} while (0)

#define EXPECT_EQ_INT(got, exp) do { \
    int _got = (int)(got); \
    int _exp = (int)(exp); \
    g_checks++; \
    if (_got != _exp) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == %d (expected %d)\n", \
                __FILE__, __LINE__, #got, _got, _exp); \
    } \
} while (0)

static const uint32_t k_segs[5] = {
    0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
};

static void test_positive_control(void)
{
    static const uint32_t legal[10] = {
        0x5003u, 0x5048u, 0x5049u, 0x3acau, 0x3acbu,
        0x3ad3u, 0x0140u, 0x9000u, 0x36b6u, 0x56a1u
    };
    struct dcn41_allow_state st;

    EXPECT_EQ_INT(dcn41_allow_init(&st, k_segs, 0x40000u), 0);
    EXPECT_EQ_U64(st.armed, 1u);

    for (uint32_t i = 0u; i < 10u; i++) {
        const char *blk = NULL;
        const char *why = NULL;
        uint32_t val = 0xa5000000u + i;

        EXPECT_EQ_INT(dcn41_allow_classify(legal[i], 0x40000u, &blk, &why), DCN41_ALLOW_OK);
        EXPECT_TRUE(blk != NULL && blk[0] != '\0');
        EXPECT_TRUE(dcn41_allow_write(&st, legal[i], val, "pos-ctl"));
        EXPECT_EQ_U64(st.allow[i].abs_dword, legal[i]);
        EXPECT_EQ_U64(st.allow[i].value, val);
        EXPECT_EQ_U64(st.allow[i].seq, i + 1u);
        EXPECT_EQ_U64(st.allow[i].reason, DCN41_ALLOW_OK);
        EXPECT_TRUE(strcmp(st.allow[i].tag, "pos-ctl") == 0);
    }

    EXPECT_EQ_U64(st.writes_seen, 10u);
    EXPECT_EQ_U64(st.allowed, 10u);
    EXPECT_EQ_U64(st.refused, 0u);
    EXPECT_EQ_U64(st.n_allow_samples, 10u);
}

static void test_named_block_refusals(void)
{
    static const uint32_t blocked[6] = {
        0x00016282u, 0x00016292u, 0x0001629au,
        0x00016000u, 0x0001ce00u, 0x02458000u
    };
    struct dcn41_allow_state st;

    EXPECT_EQ_INT(dcn41_allow_init(&st, k_segs, 0x40000u), 0);

    for (uint32_t i = 0u; i < 6u; i++) {
        const char *blk = NULL;
        const char *why = NULL;
        int cls_small = dcn41_allow_classify(blocked[i], 0x40000u, &blk, &why);
        int cls_large = dcn41_allow_classify(blocked[i], 0x4000000u, &blk, &why);

        EXPECT_TRUE(cls_small == DCN41_ALLOW_BLOCK || cls_small == DCN41_ALLOW_WINDOW);
        EXPECT_EQ_INT(cls_large, DCN41_ALLOW_BLOCK);
        EXPECT_TRUE(why != NULL && why[0] != '\0');
        EXPECT_TRUE(!dcn41_allow_write(&st, blocked[i], 0xdead0000u + i, "smu-blk"));
        EXPECT_EQ_U64(st.refuse[i].abs_dword, blocked[i]);
    }

    EXPECT_EQ_U64(st.allowed, 0u);
    EXPECT_EQ_U64(st.refused, 6u);
    EXPECT_EQ_U64(st.n_refuse_samples, 6u);
    EXPECT_EQ_U64(st.last_refused_abs, 0x02458000u);
}

static void test_indirect_gap_window_refusals(void)
{
    static const struct {
        uint32_t addr;
        int      expected;
    } probes[20] = {
        { 0x00000000u, DCN41_ALLOW_INDIRECT },
        { 0x00000001u, DCN41_ALLOW_INDIRECT },
        { 0x00000006u, DCN41_ALLOW_INDIRECT },
        { 0x0000000eu, DCN41_ALLOW_INDIRECT },
        { 0x0000000fu, DCN41_ALLOW_INDIRECT },
        { 0x00000012u, DCN41_ALLOW_INDIRECT },
        { 0x00000014u, DCN41_ALLOW_INDIRECT },
        { 0x00000015u, DCN41_ALLOW_INDIRECT },
        { 0x00000020u, DCN41_ALLOW_INDIRECT },
        { 0x00000021u, DCN41_ALLOW_INDIRECT },
        { 0x0000005fu, DCN41_ALLOW_INDIRECT },
        { 0x000000c0u, DCN41_ALLOW_INDIRECT },
        { 0x000000ffu, DCN41_ALLOW_INDIRECT },
        { 0x00002000u, DCN41_ALLOW_RANGE },
        { 0x0000a000u, DCN41_ALLOW_RANGE },
        { 0x00003400u, DCN41_ALLOW_RANGE },
        { 0x0003ffffu, DCN41_ALLOW_RANGE },
        { 0x00040000u, DCN41_ALLOW_WINDOW },
        { 0x0fffffffu, DCN41_ALLOW_WINDOW },
        { 0xffffffffu, DCN41_ALLOW_WINDOW }
    };
    struct dcn41_allow_state st;

    EXPECT_EQ_INT(dcn41_allow_init(&st, k_segs, 0x40000u), 0);
    EXPECT_EQ_INT(dcn41_allow_classify(0x000000feu, 0x40000u, NULL, NULL), DCN41_ALLOW_INDIRECT);

    for (uint32_t i = 0u; i < 20u; i++) {
        EXPECT_EQ_INT(dcn41_allow_classify(probes[i].addr, 0x40000u, NULL, NULL),
                      probes[i].expected);
        EXPECT_TRUE(!dcn41_allow_write(&st, probes[i].addr, i, "deny"));
    }

    EXPECT_EQ_U64(st.refused, 20u);
    EXPECT_EQ_U64(st.by_reason[DCN41_ALLOW_INDIRECT], 13u);
    EXPECT_EQ_U64(st.by_reason[DCN41_ALLOW_RANGE], 4u);
    EXPECT_EQ_U64(st.by_reason[DCN41_ALLOW_WINDOW], 3u);
    EXPECT_EQ_U64(st.n_refuse_samples, DCN41_ALLOW_SAMPLES);
    EXPECT_EQ_U64(st.refuse_dropped, 4u);
}

static void test_deny_by_default(void)
{
    struct dcn41_allow_state st;
    uint32_t bad_segs[5];

    memset(&st, 0, sizeof(st));
    EXPECT_TRUE(!dcn41_allow_write(&st, 0x5048u, 1u, "unarmed"));
    EXPECT_EQ_U64(st.by_reason[DCN41_ALLOW_UNARMED], 1u);

    memcpy(bad_segs, k_segs, sizeof(bad_segs));
    bad_segs[2] += 1u;
    EXPECT_TRUE(dcn41_allow_init(&st, bad_segs, 0x40000u) != 0);
    EXPECT_EQ_U64(st.armed, 0u);
    EXPECT_TRUE(!dcn41_allow_write(&st, 0x5048u, 1u, "bad-seg"));

    EXPECT_TRUE(dcn41_allow_init(&st, k_segs, 0x1000u) != 0);
    EXPECT_EQ_U64(st.armed, 0u);
    EXPECT_TRUE(dcn41_allow_init(&st, k_segs, 0u) != 0);
    EXPECT_EQ_U64(st.armed, 0u);
    EXPECT_TRUE(dcn41_allow_init(NULL, k_segs, 0x40000u) != 0);
    EXPECT_TRUE(dcn41_allow_init(&st, NULL, 0x40000u) != 0);
    EXPECT_TRUE(!dcn41_allow_write(NULL, 0x5048u, 1u, "null"));
}

static void test_table_invariants(void)
{
    uint32_t count = dcn41_allow_range_count();
    uint32_t prev_hi = 0u;
    uint32_t sum_dw = 0u;

    EXPECT_TRUE(count >= 8u && count <= 64u);

    for (uint32_t i = 0u; i < count; i++) {
        uint32_t lo = 0u;
        uint32_t hi = 0u;
        uint32_t seg = 0u;
        const char *label = NULL;

        EXPECT_EQ_INT(dcn41_allow_range_at(i, &lo, &hi, &seg, &label), 0);
        EXPECT_TRUE(lo <= hi);
        EXPECT_TRUE(lo >= 0x100u);
        EXPECT_TRUE(hi < 0x40000u);
        EXPECT_TRUE(seg == 1u || seg == 2u || seg == 3u);
        EXPECT_TRUE(label != NULL && label[0] != '\0');
        if (i > 0u) {
            EXPECT_TRUE(lo > prev_hi);
        }
        prev_hi = hi;
        sum_dw += (hi - lo) + 1u;
    }

    EXPECT_TRUE(dcn41_allow_range_at(count, NULL, NULL, NULL, NULL) != 0);
    EXPECT_EQ_U64(sum_dw, dcn41_allow_total_dwords());
    EXPECT_TRUE(sum_dw < (0x40000u / 8u));

    for (int r = 0; r < (int)DCN41_ALLOW_REASON_COUNT; r++) {
        const char *nm = dcn41_allow_reason_name(r);
        EXPECT_TRUE(nm != NULL && strcmp(nm, "?") != 0);
    }
    EXPECT_TRUE(strcmp(dcn41_allow_reason_name(99), "?") == 0);
    EXPECT_TRUE(strcmp(dcn41_allow_reason_name(-1), "?") == 0);
}

static void test_bar5_512k_window(void)
{
    struct dcn41_allow_state st;
    uint32_t count = dcn41_allow_range_count();

    EXPECT_TRUE(0x16282u < 0x20000u && 0x1629au < 0x20000u);
    EXPECT_EQ_INT(dcn41_allow_classify(0x16282u, 0x20000u, NULL, NULL), DCN41_ALLOW_BLOCK);
    EXPECT_EQ_INT(dcn41_allow_classify(0x1629au, 0x20000u, NULL, NULL), DCN41_ALLOW_BLOCK);

    for (uint32_t i = 0u; i < count; i++) {
        uint32_t lo = 0u;
        uint32_t hi = 0u;
        EXPECT_EQ_INT(dcn41_allow_range_at(i, &lo, &hi, NULL, NULL), 0);
        EXPECT_TRUE(hi < 0x20000u);
    }

    EXPECT_EQ_INT(dcn41_allow_init(&st, k_segs, 0x20000u), 0);
    EXPECT_TRUE(dcn41_allow_write(&st, 0x5048u, 0x1u, "bar512k"));
    EXPECT_TRUE(!dcn41_allow_write(&st, 0x16282u, 0x1u, "bar512k"));
}

static void test_read_accounting(void)
{
    struct dcn41_allow_state st;

    EXPECT_EQ_INT(dcn41_allow_init(&st, k_segs, 0x40000u), 0);
    dcn41_allow_note_read(NULL);
    dcn41_allow_note_read(&st);
    dcn41_allow_note_read(&st);
    dcn41_allow_note_read(&st);
    EXPECT_EQ_U64(st.reads_seen, 3u);
    EXPECT_EQ_U64(st.writes_seen, 0u);
}

static void test_navi44_read_hazard(void)
{
    struct dcn41_allow_state st;
    const char *blk = NULL;
    const char *why = NULL;

    EXPECT_TRUE(dcn41_is_read_hazard(0x000052efu));
    EXPECT_TRUE(!dcn41_is_read_hazard(0x000052eeu));
    EXPECT_TRUE(!dcn41_is_read_hazard(0x000052f0u));

    EXPECT_EQ_INT(dcn41_allow_classify(0x000052efu, 0x40000u, &blk, &why), DCN41_ALLOW_INDIRECT);
    EXPECT_TRUE(why != NULL && strstr(why, "ODM_MEM_PWR_CTRL2") != NULL);
    EXPECT_EQ_INT(dcn41_allow_classify(0x000052eeu, 0x40000u, &blk, &why), DCN41_ALLOW_OK);
    EXPECT_EQ_INT(dcn41_allow_classify(0x000052f0u, 0x40000u, &blk, &why), DCN41_ALLOW_OK);

    EXPECT_EQ_INT(dcn41_allow_init(&st, k_segs, 0x40000u), 0);
    EXPECT_TRUE(!dcn41_allow_write(&st, 0x000052efu, 0u, "hazard"));
    EXPECT_TRUE(dcn41_allow_write(&st, 0x000052eeu, 0u, "neighbor-lo"));
    EXPECT_TRUE(dcn41_allow_write(&st, 0x000052f0u, 0u, "neighbor-hi"));
}

int main(void)
{
    test_positive_control();
    test_named_block_refusals();
    test_indirect_gap_window_refusals();
    test_deny_by_default();
    test_table_invariants();
    test_bar5_512k_window();
    test_read_accounting();
    test_navi44_read_hazard();

    printf("test_dcn41_allow: %u checks, %u failures\n", g_checks, g_failures);
    return (g_failures == 0u) ? 0 : 1;
}
