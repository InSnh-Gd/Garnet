/*
 * garnet_gate.h - Clean-room compatibility shim delegating to core/gm_gate_policy.h.
 */
#ifndef GARNET_GATE_H
#define GARNET_GATE_H

#include "core/gm_gate_policy.h"

typedef gm_metalfx_mode_t rdna4g_metalfx_mode;
typedef gm_fg_backend_t   rdna4g_fg_backend;

#define RDNA4G_METALFX_OFF       GM_METALFX_OFF
#define RDNA4G_METALFX_AUTO      GM_METALFX_AUTO
#define RDNA4G_METALFX_FSR3      GM_METALFX_FSR3
#define RDNA4G_METALFX_FSR4      GM_METALFX_FSR4
#define RDNA4G_METALFX_MLFG      GM_METALFX_MLFG

#define RDNA4G_FG_BACKEND_NONE     GM_FG_BACKEND_NONE
#define RDNA4G_FG_BACKEND_FSR3     GM_FG_BACKEND_FSR3
#define RDNA4G_FG_BACKEND_MLFG     GM_FG_BACKEND_MLFG
#define RDNA4G_FG_BACKEND_EXTERNAL GM_FG_BACKEND_EXTERNAL

#define RDNA4G_VK14_METAL4       GM_VK14_REQ_METAL4
#define RDNA4G_VK14_FSR          GM_VK14_REQ_FSR
#define RDNA4G_VK14_FSR3         GM_VK14_REQ_FSR
#define RDNA4G_FAMILY_METAL4     5001u
#define RDNA4G_SYNC_WAIT_APP_MS  15000u

static inline rdna4g_metalfx_mode rdna4g_metalfx_route(int is_ws, const char *backend, const char *fg) {
    return gm_gate_metalfx_route(is_ws != 0, backend, fg);
}

static inline rdna4g_fg_backend rdna4g_fg_select(rdna4g_metalfx_mode mode, int has_ext,
                                                 int has_mlfg, int has_weights,
                                                 const char *mlfg_env, int has_fsr3) {
    return gm_gate_fg_select(mode, has_ext, has_mlfg, has_weights, mlfg_env, has_fsr3);
}

static inline unsigned rdna4g_vulkan14_requests(int is_ws, const char *backend,
                                                const char *fg, const char *metal4) {
    return gm_gate_vulkan14_requests(is_ws != 0, backend, fg, metal4);
}

#endif /* GARNET_GATE_H */
