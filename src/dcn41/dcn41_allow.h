#ifndef DCN41_ALLOW_API_H
#define DCN41_ALLOW_API_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum dcn41_allow_reason {
    DCN41_ALLOW_OK = 0,
    DCN41_ALLOW_UNARMED,
    DCN41_ALLOW_WINDOW,
    DCN41_ALLOW_INDIRECT,
    DCN41_ALLOW_BLOCK,
    DCN41_ALLOW_RANGE,
    DCN41_ALLOW_REASON_COUNT
};

#define DCN41_ALLOW_SAMPLES     16u
#define DCN41_ALLOW_TAG_LEN     20u
#define DCN41_ALLOW_STATE_MAGIC 0x314c4144u

struct dcn41_allow_sample {
    uint32_t abs_dword;
    uint32_t value;
    uint32_t seq;
    uint8_t  reason;
    char     tag[DCN41_ALLOW_TAG_LEN];
};

struct dcn41_allow_state {
    uint32_t                  magic;
    uint32_t                  armed;
    uint32_t                  mmio_dwords;
    uint64_t                  writes_seen;
    uint64_t                  allowed;
    uint64_t                  refused;
    uint64_t                  reads_seen;
    uint64_t                  by_reason[DCN41_ALLOW_REASON_COUNT];
    uint32_t                  n_refuse_samples;
    uint32_t                  n_allow_samples;
    uint32_t                  refuse_dropped;
    uint32_t                  last_refused_abs;
    uint8_t                   last_refused_reason;
    struct dcn41_allow_sample refuse[DCN41_ALLOW_SAMPLES];
    struct dcn41_allow_sample allow[DCN41_ALLOW_SAMPLES];
};

const char *dcn41_allow_reason_name(int code);
uint32_t    dcn41_allow_range_count(void);
uint32_t    dcn41_allow_total_dwords(void);
int         dcn41_allow_range_at(uint32_t idx, uint32_t *lo_out, uint32_t *hi_out,
                                 uint32_t *seg_out, const char **label_out);

int  dcn41_allow_init(struct dcn41_allow_state *state,
                      const uint32_t segs[5], uint32_t bar_dwords);
int  dcn41_allow_classify(uint32_t reg_abs, uint32_t bar_dwords,
                          const char **block_out, const char **reason_out);
bool dcn41_is_read_hazard(uint32_t reg_abs);
void dcn41_allow_note_read(struct dcn41_allow_state *state);
bool dcn41_allow_write(struct dcn41_allow_state *state, uint32_t reg_abs,
                       uint32_t val, const char *caller);

#ifdef __cplusplus
}
#endif

#endif /* DCN41_ALLOW_API_H */
