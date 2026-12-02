#ifndef GARNET_MLFG_WEIGHTS_H
#define GARNET_MLFG_WEIGHTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_MLFG_WEIGHTS_MAGIC      0x464C4D47u /* 'G','M','L','F' little-endian */
#define GARNET_MLFG_WEIGHTS_VERSION    1u
#define GARNET_MLFG_WEIGHTS_HDR_BYTES  64u
#define GARNET_MLFG_LAYER_ENTRY_BYTES  40u
#define GARNET_MLFG_MAX_FILE_BYTES     (16u * 1024u * 1024u)
#define GARNET_MLFG_LAYER_DIM          16u
#define GARNET_MLFG_LAYER_COUNT        2u
#define GARNET_MLFG_MAX_LAYERS         16u
#define GARNET_MLFG_LAYER_ELEMENTS     (GARNET_MLFG_LAYER_DIM * GARNET_MLFG_LAYER_DIM)

typedef enum {
    GARNET_MLFG_ARCH_GENERIC_F16 = 1u,
    GARNET_MLFG_ARCH_RDNA4_FP8   = 2u,
} garnet_mlfg_arch_profile_t;

typedef enum {
    GARNET_MLFG_DTYPE_FP16     = 1u,
    GARNET_MLFG_DTYPE_FP8_E4M3 = 2u,
    GARNET_MLFG_DTYPE_FP32     = 3u,
} garnet_mlfg_dtype_t;

enum {
    GARNET_MLFG_WEIGHT_FLAG_TRAINED = 1u << 0,
};

typedef enum {
    GARNET_MLFG_WEIGHT_SOURCE_BASELINE = 0u,
    GARNET_MLFG_WEIGHT_SOURCE_TRAINED  = 1u,
} garnet_mlfg_weight_source_t;

typedef struct {
    uint32_t arch_profile;
    uint32_t flags;
    garnet_mlfg_weight_source_t source;
    uint8_t sha256[32];
    uint16_t fp16_weights[GARNET_MLFG_LAYER_COUNT][GARNET_MLFG_LAYER_ELEMENTS];
    uint8_t fp8_weights[GARNET_MLFG_LAYER_COUNT][GARNET_MLFG_LAYER_ELEMENTS];
    float biases[GARNET_MLFG_LAYER_COUNT][GARNET_MLFG_LAYER_DIM];
    float weight_scale[GARNET_MLFG_LAYER_COUNT];
    float act_scale[GARNET_MLFG_LAYER_COUNT];
} garnet_mlfg_weights_t;

typedef struct {
    uint32_t sum_abs_diff;
    uint32_t sum_flow_mag;
    uint32_t disocc_count;
    uint32_t sample_count;
} garnet_mlfg_gpu_stats_t;

typedef struct {
    float confidence;      /* [0.0f, 1.0f]: higher = cleaner interpolation */
    float mean_motion_px;  /* estimated mean optical-flow magnitude in pixels */
    float scene_cut_score; /* [0.0f, 1.0f]: >= 0.5f indicates scene cut */
    uint32_t scene_cut;    /* 1 if scene cut detected, else 0 */
} garnet_afmf_ml_confidence_t;

/* Self-contained SHA-256 over two contiguous spans (len_b may be 0). */
void garnet_mlfg_sha256_2(const void *a, size_t len_a, const void *b, size_t len_b, uint8_t digest[32]);

/* Scalar IEEE-754 binary16 and OCP FP8 E4M3FN conversion helpers. */
uint16_t garnet_mlfg_f32_to_f16(float value);
float garnet_mlfg_f16_to_f32(uint16_t bits);
uint8_t garnet_mlfg_f32_to_e4m3(float value);
float garnet_mlfg_e4m3_to_f32(uint8_t bits);

/* Populate deterministic clean-room analytical/identity baseline weights. */
void garnet_mlfg_weights_init_baseline(garnet_mlfg_weights_t *out);

/* Serialize validated weights into endian-safe SHA-256-sealed 'GMLF' container bytes.
 * Returns written byte count, or 0 if dst is too small or inputs are invalid. */
size_t garnet_mlfg_weights_serialize(const garnet_mlfg_weights_t *weights,
                                     garnet_mlfg_dtype_t storage_dtype,
                                     uint8_t *dst, size_t dst_cap);

/* Fail-closed parser for 'GMLF' container bytes (magic, version, bounds, SHA-256, finiteness). */
bool garnet_mlfg_weights_parse(const uint8_t *data, size_t size, garnet_mlfg_weights_t *out);

/* Fail-closed loader from an absolute regular file path (O_NOFOLLOW, refuses symlinks/relative paths). */
bool garnet_mlfg_weights_load_file(const char *path, garnet_mlfg_weights_t *out);

/* Load trained weights from GARNET_MLFG_WEIGHTS_PATH (non-root/non-setuid); returns false if unset or invalid. */
bool garnet_mlfg_weights_load_env(garnet_mlfg_weights_t *out);

/* Check whether a given path or GARNET_MLFG_WEIGHTS_PATH supplies valid trained weights. */
bool garnet_mlfg_path_has_trained_weights(const char *path);
bool garnet_mlfg_has_trained_weights(void);

/* Convert GPU stats counters into normalized AFMF motion/scene-cut confidence metrics. */
void garnet_mlfg_eval_confidence(const garnet_mlfg_gpu_stats_t *stats,
                                 bool force_reset,
                                 garnet_afmf_ml_confidence_t *out);

/* Host CPU reference evaluation of the 2-layer 16x16 WMMA MLP block (use_fp8=false -> FP16, true -> E4M3). */
bool garnet_mlfg_reference_mlp(const garnet_mlfg_weights_t *weights,
                               bool use_fp8,
                               const float in_feat[GARNET_MLFG_LAYER_DIM],
                               float out_pred[GARNET_MLFG_LAYER_DIM]);

/* Fill MFG phase schedule for multiplier in {2, 3, 4}:
 *   2x -> { 1/2 }
 *   3x -> { 1/3, 2/3 }
 *   4x -> { 1/4, 1/2, 3/4 }
 * Returns generated frame count (multiplier - 1), or 0 on invalid multiplier. */
static inline uint32_t garnet_mlfg_phase_schedule(uint32_t multiplier, float phases_out[3]) {
    if (!phases_out || multiplier < 2u || multiplier > 4u) return 0u;
    const uint32_t count = multiplier - 1u;
    for (uint32_t i = 0u; i < count; ++i)
        phases_out[i] = (float)(i + 1u) / (float)multiplier;
    return count;
}

#ifdef __cplusplus
}
#endif
#endif /* GARNET_MLFG_WEIGHTS_H */
