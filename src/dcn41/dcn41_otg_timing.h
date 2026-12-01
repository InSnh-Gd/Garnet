#ifndef DCN41_OTG_TIMING_API_H
#define DCN41_OTG_TIMING_API_H

#include <stdbool.h>
#include <stdint.h>

#include "dcn41.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DCN41_VTOTAL_MAX_DELTA 256

/* Writable OTG timing register indices (segment 2, 0x80 dword stride per pipe) */
enum dcn41_timing_w {
    DCN41_TW_H_TOTAL = 0,
    DCN41_TW_H_SYNC_A,
    DCN41_TW_H_BLANK_START_END,
    DCN41_TW_H_SYNC_A_CNTL,
    DCN41_TW_V_TOTAL,
    DCN41_TW_V_TOTAL_MIN,
    DCN41_TW_V_TOTAL_MAX,
    DCN41_TW_V_SYNC_A,
    DCN41_TW_V_BLANK_START_END,
    DCN41_TW_V_SYNC_A_CNTL,
    DCN41_TW_H_TIMING_CNTL,
    DCN41_TW_VSTARTUP_PARAM,
    DCN41_TW_VUPDATE_PARAM,
    DCN41_TW_VREADY_PARAM,
    DCN41_TIMING_W_COUNT
};

/* Read-only OTG context register indices (captured for inspection, never written back) */
enum dcn41_timing_r {
    DCN41_TR_OTG_CONTROL = 0,
    DCN41_TR_V_TOTAL_CONTROL,
    DCN41_TR_INTERLACE_CONTROL,
    DCN41_TR_STEREO_CONTROL,
    DCN41_TR_GLOBAL_CONTROL0,
    DCN41_TR_MASTER_UPDATE_LOCK,
    DCN41_TIMING_R_COUNT
};

struct dcn41_otg_timing {
    uint32_t otg;
    uint32_t w[DCN41_TIMING_W_COUNT];
    uint32_t r[DCN41_TIMING_R_COUNT];
    uint32_t frame_count;
    uint8_t  valid;
};

struct dcn41_timing_decoded {
    uint32_t h_total;
    uint32_t v_total;
    uint32_t h_blank_start;
    uint32_t h_blank_end;
    uint32_t v_blank_start;
    uint32_t v_blank_end;
    uint32_t h_active;
    uint32_t v_active;
    uint32_t h_sync_width;
    uint32_t v_sync_width;
    uint32_t vstartup;
    uint32_t vupdate_offset;
    uint32_t vupdate_width;
    uint32_t vready_offset;
    uint8_t  master_en;
    uint8_t  update_lock_held;
};

const char *dcn41_timing_w_name(uint32_t idx);
const char *dcn41_timing_r_name(uint32_t idx);
uint32_t    dcn41_timing_w_offset(uint32_t idx);
uint32_t    dcn41_timing_r_offset(uint32_t idx);

int      dcn41_otg_read_timing(struct dcn41_dev *dev, uint32_t pipe,
                               struct dcn41_otg_timing *snap);
int      dcn41_otg_write_timing(struct dcn41_dev *dev, uint32_t pipe,
                                const struct dcn41_otg_timing *snap);
uint32_t dcn41_otg_timing_diff(const struct dcn41_otg_timing *lhs,
                               const struct dcn41_otg_timing *rhs,
                               uint32_t *first_w, uint32_t *first_r);
int      dcn41_otg_timing_adjust_v_total(struct dcn41_otg_timing *snap, int32_t delta);
void     dcn41_otg_timing_decode(const struct dcn41_otg_timing *snap,
                                 struct dcn41_timing_decoded *out);

#ifdef __cplusplus
}
#endif

#endif /* DCN41_OTG_TIMING_API_H */
