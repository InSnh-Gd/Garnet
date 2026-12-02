/*
 * garnet_spvrefl.h - Clean-room compatibility shim delegating to core/gm_shader_xlate.h.
 */
#ifndef GARNET_SPVREFL_H
#define GARNET_SPVREFL_H
#define RDNA4_SPVREFL_H

#include "core/gm_shader_xlate.h"

#define RDNA4S_MAX_ID_BOUND (8u * 1024u * 1024u)
#define RDNA4S_MAXSET                  GM_SPV_MAXSET
#define RDNA4S_MAXBIND                 GM_SPV_MAXBIND
#define RDNA4S_NONUNIFORM_SAMPLED      GM_SPV_NONUNIFORM_SAMPLED
#define RDNA4S_NONUNIFORM_STORAGE      GM_SPV_NONUNIFORM_STORAGE
#define RDNA4S_NONUNIFORM_BUFFERS      GM_SPV_NONUNIFORM_BUFFERS
#define RDNA4S_NONUNIFORM_UNIFORM_TEXEL GM_SPV_NONUNIFORM_UNIFORM_TEXEL
#define RDNA4S_NONUNIFORM_STORAGE_TEXEL GM_SPV_NONUNIFORM_STORAGE_TEXEL
#define RDNA4S_NONUNIFORM_OTHER        GM_SPV_NONUNIFORM_OTHER
#define RDNA4S_RUNTIME_ARRAY           GM_SPV_RUNTIME_ARRAY
#define RDNA4S_IMAGE_GATHER_EXTENDED   GM_SPV_IMAGE_GATHER_EXTENDED

typedef gm_spv_id_t   RDNA4sId;
typedef gm_spv_mod_t  RDNA4sMod;
typedef gm_spv_bind_t RDNA4sBind;
typedef gm_spv_refl_t RDNA4sRefl;

static inline int rdna4s_parse(const uint32_t *words, size_t count, RDNA4sMod *m,
                               char *why, size_t why_cap) {
    int rc = gm_spv_parse(words, count, m, why, why_cap);
    if (rc != 0 || !m) return rc;
    if (m->bound > RDNA4S_MAX_ID_BOUND) {
        gm_spv_free(m);
        return -1;
    }
    return 0;
}

static inline void rdna4s_free(RDNA4sMod *mod) {
    gm_spv_free(mod);
}

static inline int rdna4s_reflect(const RDNA4sMod *mod, uint32_t stage_slot, RDNA4sRefl *out) {
    return gm_spv_reflect(mod, stage_slot, out);
}

#endif /* GARNET_SPVREFL_H */
