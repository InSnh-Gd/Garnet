#include <stddef.h>

#include "dcn41_allow.h"
#include "dcn41_allow_ranges.h"

#pragma GCC poison float double

/* Explicit volatile zeroing prevents freestanding compilers from emitting libc memset calls. */
static void allow_zero_bytes(void *dst, size_t nbytes)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < nbytes; ++i) {
        p[i] = 0u;
    }
}

static void allow_copy_tag(char dst[DCN41_ALLOW_TAG_LEN], const char *src)
{
    size_t idx = 0u;
    if (src != NULL) {
        while (idx + 1u < DCN41_ALLOW_TAG_LEN && src[idx] != '\0') {
            dst[idx] = src[idx];
            ++idx;
        }
    }
    while (idx < DCN41_ALLOW_TAG_LEN) {
        dst[idx] = '\0';
        ++idx;
    }
}

static void allow_record_sample(struct dcn41_allow_sample *slot,
                                uint32_t reg_abs, uint32_t val,
                                uint32_t seq_no, uint8_t cls, const char *caller)
{
    slot->abs_dword = reg_abs;
    slot->value = val;
    slot->seq = seq_no;
    slot->reason = cls;
    allow_copy_tag(slot->tag, caller);
}

const char *dcn41_allow_reason_name(int code)
{
    switch (code) {
    case DCN41_ALLOW_OK:       return "OK";
    case DCN41_ALLOW_UNARMED:  return "UNARMED";
    case DCN41_ALLOW_WINDOW:   return "WINDOW";
    case DCN41_ALLOW_INDIRECT: return "INDIRECT";
    case DCN41_ALLOW_BLOCK:    return "BLOCK";
    case DCN41_ALLOW_RANGE:    return "RANGE";
    default:                   return "?";
    }
}

uint32_t dcn41_allow_range_count(void)
{
    return DCN41_ALLOW_RANGE_COUNT;
}

uint32_t dcn41_allow_total_dwords(void)
{
    return DCN41_ALLOW_TOTAL_DWORDS;
}

int dcn41_allow_range_at(uint32_t idx, uint32_t *lo_out, uint32_t *hi_out,
                         uint32_t *seg_out, const char **label_out)
{
    if (idx >= DCN41_ALLOW_RANGE_COUNT) {
        return -1;
    }
    const struct dcn41_allow_range *entry = &dcn41_allow_ranges[idx];
    if (lo_out != NULL) {
        *lo_out = entry->abs_lo;
    }
    if (hi_out != NULL) {
        *hi_out = entry->abs_hi;
    }
    if (seg_out != NULL) {
        *seg_out = entry->base_idx;
    }
    if (label_out != NULL) {
        *label_out = entry->name;
    }
    return 0;
}

int dcn41_allow_init(struct dcn41_allow_state *state,
                     const uint32_t segs[5], uint32_t bar_dwords)
{
    if (state == NULL) {
        return DCN41_ALLOW_UNARMED;
    }
    allow_zero_bytes(state, sizeof(*state));

    if (segs == NULL) {
        return DCN41_ALLOW_UNARMED;
    }
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (segs[i] != dcn41_allow_expected_segs[i]) {
            return DCN41_ALLOW_UNARMED;
        }
    }

    uint32_t highest_dword = 0u;
    for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
        if (dcn41_allow_ranges[i].abs_hi > highest_dword) {
            highest_dword = dcn41_allow_ranges[i].abs_hi;
        }
    }
    if (bar_dwords == 0u || bar_dwords <= highest_dword) {
        return DCN41_ALLOW_UNARMED;
    }

    state->magic = DCN41_ALLOW_STATE_MAGIC;
    state->armed = 1u;
    state->mmio_dwords = bar_dwords;
    return DCN41_ALLOW_OK;
}

int dcn41_allow_classify(uint32_t reg_abs, uint32_t bar_dwords,
                         const char **block_out, const char **reason_out)
{
    if (block_out != NULL) {
        *block_out = NULL;
    }
    if (reason_out != NULL) {
        *reason_out = NULL;
    }

    if (bar_dwords == 0u || reg_abs >= bar_dwords) {
        if (reason_out != NULL) {
            *reason_out = "register dword exceeds BAR5 MMIO aperture";
        }
        return DCN41_ALLOW_WINDOW;
    }

    for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
        const struct dcn41_deny_range *deny = &dcn41_hard_deny[i];
        if (reg_abs >= deny->abs_lo && reg_abs <= deny->abs_hi) {
            if (reason_out != NULL) {
                *reason_out = deny->why;
            }
            return DCN41_ALLOW_INDIRECT;
        }
    }

    for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
        const struct dcn41_deny_range *blk = &dcn41_deny_blocks[i];
        if (reg_abs >= blk->abs_lo && reg_abs <= blk->abs_hi) {
            if (reason_out != NULL) {
                *reason_out = blk->why;
            }
            return DCN41_ALLOW_BLOCK;
        }
    }

    for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
        const struct dcn41_allow_range *span = &dcn41_allow_ranges[i];
        if (reg_abs >= span->abs_lo && reg_abs <= span->abs_hi) {
            if (block_out != NULL) {
                *block_out = span->name;
            }
            return DCN41_ALLOW_OK;
        }
    }

    if (reason_out != NULL) {
        *reason_out = "register dword is outside all permitted display ranges";
    }
    return DCN41_ALLOW_RANGE;
}

bool dcn41_is_read_hazard(uint32_t reg_abs)
{
    return reg_abs == 0x000052efu;
}

void dcn41_allow_note_read(struct dcn41_allow_state *state)
{
    if (state != NULL && state->magic == DCN41_ALLOW_STATE_MAGIC) {
        state->reads_seen += 1u;
    }
}

bool dcn41_allow_write(struct dcn41_allow_state *state, uint32_t reg_abs,
                       uint32_t val, const char *caller)
{
    if (state == NULL || state->magic != DCN41_ALLOW_STATE_MAGIC || state->armed == 0u) {
        if (state != NULL) {
            state->writes_seen += 1u;
            state->refused += 1u;
            state->by_reason[DCN41_ALLOW_UNARMED] += 1u;
            state->last_refused_abs = reg_abs;
            state->last_refused_reason = (uint8_t)DCN41_ALLOW_UNARMED;
        }
        return false;
    }

    state->writes_seen += 1u;
    uint32_t seq_no = (uint32_t)state->writes_seen;
    int verdict = dcn41_allow_classify(reg_abs, state->mmio_dwords, NULL, NULL);

    if (verdict >= 0 && verdict < (int)DCN41_ALLOW_REASON_COUNT) {
        state->by_reason[verdict] += 1u;
    }

    if (verdict == DCN41_ALLOW_OK) {
        state->allowed += 1u;
        if (state->n_allow_samples < DCN41_ALLOW_SAMPLES) {
            allow_record_sample(&state->allow[state->n_allow_samples],
                                reg_abs, val, seq_no, (uint8_t)verdict, caller);
            state->n_allow_samples += 1u;
        }
        return true;
    }

    state->refused += 1u;
    state->last_refused_abs = reg_abs;
    state->last_refused_reason = (uint8_t)verdict;
    if (state->n_refuse_samples < DCN41_ALLOW_SAMPLES) {
        allow_record_sample(&state->refuse[state->n_refuse_samples],
                            reg_abs, val, seq_no, (uint8_t)verdict, caller);
        state->n_refuse_samples += 1u;
    } else {
        state->refuse_dropped += 1u;
    }
    return false;
}
