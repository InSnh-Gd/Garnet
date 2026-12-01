#include "dcn41_io.h"

#pragma GCC poison float double

#define DCN41_MC_ADDR_LIMIT (1ull << 48)

static void core_zero_mem(void *dst, size_t nbytes)
{
    volatile uint8_t *cursor = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < nbytes; ++i) {
        cursor[i] = 0u;
    }
}

static uint32_t core_max_offset_for_seg(uint32_t seg_idx)
{
    switch (seg_idx) {
    case 0u:
#ifdef DCN41_MAX_OFFSET_BASE0
        return DCN41_MAX_OFFSET_BASE0;
#else
        return 0u;
#endif
    case 1u:
#ifdef DCN41_MAX_OFFSET_BASE1
        return DCN41_MAX_OFFSET_BASE1;
#else
        return 0u;
#endif
    case 2u:
#ifdef DCN41_MAX_OFFSET_BASE2
        return DCN41_MAX_OFFSET_BASE2;
#else
        return 0u;
#endif
    case 3u:
#ifdef DCN41_MAX_OFFSET_BASE3
        return DCN41_MAX_OFFSET_BASE3;
#else
        return 0u;
#endif
    case 4u:
#ifdef DCN41_MAX_OFFSET_BASE4
        return DCN41_MAX_OFFSET_BASE4;
#else
        return 0u;
#endif
    default:
        return 0u;
    }
}

int dcn41_dev_init(struct dcn41_dev *d, void *ctx,
                   dcn41_rreg_fn rfn, dcn41_wreg_fn wfn, dcn41_udelay_fn ufn,
                   const uint32_t segs[DCN41_NUM_SEGS],
                   uint32_t bar_dwords, uint32_t init_flags)
{
    static const uint32_t expected_bases[DCN41_NUM_SEGS] = {
        DCN41_SEG0_EXPECTED,
        DCN41_SEG1_EXPECTED,
        DCN41_SEG2_EXPECTED,
        DCN41_SEG3_EXPECTED,
        DCN41_SEG4_EXPECTED
    };

    if (d == NULL) {
        return DCN41_E_ARG;
    }
    core_zero_mem(d, sizeof(*d));

    if (rfn == NULL || wfn == NULL || ufn == NULL || segs == NULL || bar_dwords == 0u) {
        return DCN41_E_ARG;
    }

    if ((init_flags & DCN41_F_ALLOW_OTHER_BASES) == 0u) {
        for (uint32_t i = 0u; i < DCN41_NUM_SEGS; ++i) {
            if (segs[i] != expected_bases[i]) {
                return DCN41_E_BASES;
            }
        }
    }

    for (uint32_t s = 0u; s < DCN41_NUM_SEGS; ++s) {
        if ((DCN41_BASE_IDX_USED_MASK & (1u << s)) == 0u) {
            continue;
        }
        uint32_t span_max = core_max_offset_for_seg(s);
        if (segs[s] == 0u || (uint64_t)segs[s] + (uint64_t)span_max >= (uint64_t)bar_dwords) {
            return DCN41_E_WINDOW;
        }
    }

    d->cookie = ctx;
    d->rreg = rfn;
    d->wreg = wfn;
    d->udelay = ufn;
    for (uint32_t s = 0u; s < DCN41_NUM_SEGS; ++s) {
        d->seg[s] = segs[s];
    }
    d->mmio_dwords = bar_dwords;
    d->flags = init_flags;
    d->magic = DCN41_DEV_MAGIC;
    return DCN41_OK;
}

int dcn41_dev_set_scanout_window(struct dcn41_dev *d, uint64_t low, uint64_t high)
{
    if (!dcn41_ready(d)) {
        return DCN41_E_UNINIT;
    }
    if (high != 0u) {
        if (low >= high || high > DCN41_MC_ADDR_LIMIT) {
            return DCN41_E_ARG;
        }
    }
    d->scanout_lo = low;
    d->scanout_hi = high;
    return DCN41_OK;
}

int dcn41_dev_set_flip_exact(struct dcn41_dev *d, const uint64_t *list, uint32_t count)
{
    if (!dcn41_ready(d)) {
        return DCN41_E_UNINIT;
    }
    if (count > 2u || (count != 0u && list == NULL)) {
        return DCN41_E_ARG;
    }

    for (uint32_t k = 0u; k < count; ++k) {
        uint64_t candidate = list[k];
        if (candidate == 0u || candidate >= DCN41_MC_ADDR_LIMIT) {
            return DCN41_E_ARG;
        }
        if (d->scanout_hi != 0u) {
            if (candidate < d->scanout_lo || candidate >= d->scanout_hi) {
                return DCN41_E_ARG;
            }
        }
    }

    d->flip_exact[0] = (count > 0u) ? list[0] : 0u;
    d->flip_exact[1] = (count > 1u) ? list[1] : 0u;
    d->flip_exact_n = count;
    return DCN41_OK;
}

uint32_t dcn41_abs(const struct dcn41_dev *dev, uint32_t offset, uint32_t base_idx)
{
    if (!dcn41_ready(dev)) {
        return DCN41_BAD_OFFSET;
    }
    if (offset == DCN41_BAD_OFFSET || base_idx >= DCN41_NUM_SEGS) {
        return DCN41_BAD_OFFSET;
    }
    if ((DCN41_BASE_IDX_USED_MASK & (1u << base_idx)) == 0u) {
        return DCN41_BAD_OFFSET;
    }
    uint64_t resolved = (uint64_t)dev->seg[base_idx] + (uint64_t)offset;
    if (resolved >= (uint64_t)dev->mmio_dwords) {
        return DCN41_BAD_OFFSET;
    }
    return (uint32_t)resolved;
}

uint32_t dcn41_abs_rd(const struct dcn41_dev *dev, uint32_t offset, uint32_t base_idx)
{
    if (!dcn41_ready(dev)) {
        return DCN41_BAD_OFFSET;
    }
    if (offset == DCN41_BAD_OFFSET || base_idx >= DCN41_NUM_SEGS) {
        return DCN41_BAD_OFFSET;
    }
    if ((DCN41_BASE_IDX_READ_MASK & (1u << base_idx)) == 0u) {
        return DCN41_BAD_OFFSET;
    }
    if (dev->seg[base_idx] == 0u) {
        return DCN41_BAD_OFFSET;
    }
    uint64_t resolved = (uint64_t)dev->seg[base_idx] + (uint64_t)offset;
    if (resolved >= (uint64_t)dev->mmio_dwords) {
        return DCN41_BAD_OFFSET;
    }
    return (uint32_t)resolved;
}

uint32_t dcn41_frame_delta(uint32_t start_cnt, uint32_t end_cnt)
{
    return (end_cnt - start_cnt) & DCN41_FRAME_COUNT_MASK;
}

uint64_t dcn41_refresh_mhz(uint32_t start_cnt, uint32_t end_cnt, uint64_t dt_ns)
{
    if (dt_ns == 0u) {
        return 0u;
    }
    uint64_t frames = (uint64_t)dcn41_frame_delta(start_cnt, end_cnt);
    return (frames * 1000000000000ull + (dt_ns / 2u)) / dt_ns;
}

uint64_t dcn41_nominal_refresh_mhz(uint32_t pclk_100hz, uint32_t htot, uint32_t vtot)
{
    uint64_t pixels_per_frame = (uint64_t)htot * (uint64_t)vtot;
    if (pixels_per_frame == 0u) {
        return 0u;
    }
    return ((uint64_t)pclk_100hz * 100000ull + (pixels_per_frame / 2u)) / pixels_per_frame;
}
