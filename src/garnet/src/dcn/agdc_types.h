// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure AppleGraphicsDeviceControl (AGDC) vendor wire constants and reply builders
// for GarnetAGDC (commands 0x1 vendor info, 0x980 GPU capability, 0x921 link config,
// 0x941 port capabilities, and 0x711 pipeline capabilities).

#ifndef GARNET_DCN_AGDC_TYPES_H
#define GARNET_DCN_AGDC_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4_AGDC_CMD_VENDOR_INFO    0x1u
#define RDNA4_AGDC_CMD_GPU_CAPABILITY 0x980u
#define RDNA4_AGDC_CMD_LINK_CONFIG    0x921u
#define RDNA4_AGDC_CMD_PORT_CAPS      0x941u
#define RDNA4_AGDC_CMD_PIPELINE_CAPS  0x711u

#define RDNA4_AGDC_VENDOR_INFO_LEN    0x2cu
#define RDNA4_AGDC_GPU_CAP_LEN        0xdcu
#define RDNA4_AGDC_LINK_CONFIG_LEN    0xb0u
#define RDNA4_AGDC_PORT_CAPS_LEN      0x30u
#define RDNA4_AGDC_PIPELINE_CAPS_LEN  0x196cu
#define RDNA4_AGDC_MAX_FB             7u

// AGDCLinkConfig_t.flags bits (verified against AGDCDiagnose).
#define RDNA4_AGDC_LINK_FLAG_ONLINE    0x01ull
#define RDNA4_AGDC_LINK_FLAG_MAY_GROUP 0x02ull
#define RDNA4_AGDC_LINK_FLAG_FIXED     0x04ull
#define RDNA4_AGDC_LINK_FLAG_ASSOC     0x08ull
#define RDNA4_AGDC_LINK_FLAG_GROUPED   0x10ull

// AGDCLinkConfig_t.streamState values (verified against AGDCDiagnose).
#define RDNA4_AGDC_STREAM_RELEASED     0u
#define RDNA4_AGDC_STREAM_ENABLED      1u
#define RDNA4_AGDC_STREAM_DISABLED     0x80000000u

// AGDCPortCapability_t feature & pixel-encoding flags (verified against AGDCDiagnose).
#define RDNA4_AGDC_PORT_FEAT_DP_BASE   0x00000003u
#define RDNA4_AGDC_PORT_FEAT_MST       0x00000008u
#define RDNA4_AGDC_PORT_FEAT_HBR3      0x00000010u
#define RDNA4_AGDC_PORT_FEAT_DSC       0x00001400u
#define RDNA4_AGDC_PORT_FEAT_HBR2      0x00020004u
#define RDNA4_AGDC_PORT_FEAT_HDR       0x01000000u
#define RDNA4_AGDC_PORT_ENC_RGB444     0x00000001u

// Per-endpoint live display state shared from primary/secondary framebuffers to GarnetAGDC.
typedef struct {
    uint8_t  valid;
    uint8_t  connected;
    uint8_t  is_dp;
    uint8_t  has_aux;
    uint8_t  has_ddc;
    uint8_t  mst_supported;
    uint8_t  dsc_supported;
    uint8_t  dsc_active;
    uint8_t  hdr_capable;
    uint8_t  hdr_active;
    uint8_t  sink_max_bpc;
    uint8_t  active_bpc;
    uint8_t  trained_link_rate; // DPCD rate code (0x06/0x0a/0x14/0x1e) or 0 for HDMI
    uint8_t  trained_lanes;     // DP lane count (1/2/4) or 0 for HDMI
    uint8_t  h_positive;
    uint8_t  v_positive;
    uint16_t pixel_encoding;     // IOGraphicsTypes: 0x0001 = RGB444
    uint16_t bits_per_component; // IOGraphicsTypes: 0x0002=8, 0x0004=10, 0x0008=12
    uint16_t colorimetry;        // IOGraphicsTypes: 0x0002=sRGB, 0x0100=BT2020
    uint16_t dynamic_range;      // IOGraphicsTypes: 0x0001=SDR, 0x0002=HDR10
    uint16_t dsc_bpp_x16;
    uint16_t dsc_slice_h;
    uint16_t dsc_slice_w;
    uint8_t  desktop_metal_backed; // 1 when full Metal scanout is active (0 in Safe-Metal/unbound)
    uint8_t  reserved0;
    uint32_t max_pipes;          // Controller pipe count (0 -> default to nfb)
} rdna4_agdc_port_state;

static inline void rdna4_le16(uint8_t *p, uint32_t off, uint16_t v)
{
    p[off]      = (uint8_t)v;
    p[off + 1u] = (uint8_t)(v >> 8);
}

static inline void rdna4_le32(uint8_t *p, uint32_t off, uint32_t v)
{
    p[off]      = (uint8_t)v;
    p[off + 1u] = (uint8_t)(v >> 8);
    p[off + 2u] = (uint8_t)(v >> 16);
    p[off + 3u] = (uint8_t)(v >> 24);
}

static inline void rdna4_le64(uint8_t *p, uint32_t off, uint64_t v)
{
    rdna4_le32(p, off, (uint32_t)v);
    rdna4_le32(p, off + 4u, (uint32_t)(v >> 32));
}

static inline uint16_t rdna4_agdc_rd16(const uint8_t *p, uint32_t off)
{
    return (uint16_t)((uint32_t)p[off] | ((uint32_t)p[off + 1u] << 8));
}

static inline uint32_t rdna4_agdc_rd32(const uint8_t *p, uint32_t off)
{
    return (uint32_t)p[off] | ((uint32_t)p[off + 1u] << 8) |
           ((uint32_t)p[off + 2u] << 16) | ((uint32_t)p[off + 3u] << 24);
}

static inline uint64_t rdna4_agdc_rd64(const uint8_t *p, uint32_t off)
{
    return (uint64_t)rdna4_agdc_rd32(p, off) |
           ((uint64_t)rdna4_agdc_rd32(p, off + 4u) << 32);
}

static inline int rdna4_agdc_fill_vendor_info(uint8_t *out, size_t len)
{
    if (!out || len != RDNA4_AGDC_VENDOR_INFO_LEN) return 1;
    for (size_t i = 0; i < len; i++) out[i] = 0;
    rdna4_le32(out, 0x00u, 0x30000u);
    rdna4_le64(out, 0x04u, 0x444d41u); /* "AMD" */
    rdna4_le32(out, 0x24u, 0x1002u);
    rdna4_le32(out, 0x28u, 2u);
    return 0;
}

/* Only root (uid 0) and WindowServer (uid 88) may receive raw kernel object
 * pointers in AGDC 0x980 replies; unprivileged callers receive zeroed pointers. */
static inline int rdna4_agdc_caller_sees_kptrs(uint32_t uid)
{
    return (uid == 0u || uid == 88u) ? 1 : 0;
}

static inline int rdna4_agdc_fill_gpu_capability_ex(uint8_t *out, size_t len, uint64_t pci,
                                                    const uint64_t *fbs,
                                                    const rdna4_agdc_port_state *ports,
                                                    uint32_t nfb, uint32_t max_pipes)
{
    if (!out || len != RDNA4_AGDC_GPU_CAP_LEN || nfb == 0u || nfb > RDNA4_AGDC_MAX_FB || !fbs) {
        return 1;
    }
    for (size_t i = 0; i < len; i++) out[i] = 0;
    uint64_t port_mask = 0ull;
    uint64_t mst_mask  = 0ull;
    uint64_t ddc_mask  = 0ull;
    uint64_t aux_mask  = 0ull;
    uint32_t dvi_streams = 0u;
    uint32_t dp_streams  = 0u;
    uint32_t mst_streams = 0u;
    for (uint32_t i = 0; i < nfb; i++) {
        const uint64_t pbit = (uint64_t)2u << i; /* 1-based port bit: FB i -> port (i+1) */
        port_mask |= pbit;
        rdna4_le64(out, 0x3cu + 8u * i, fbs[i]);
        if (ports && ports[i].valid) {
            if (ports[i].has_ddc) ddc_mask |= pbit;
            if (ports[i].is_dp) {
                dp_streams++;
                if (ports[i].has_aux) aux_mask |= pbit;
                if (ports[i].mst_supported) {
                    mst_mask |= pbit;
                    mst_streams++;
                }
            } else {
                dvi_streams++;
            }
        } else {
            ddc_mask |= pbit;
            dvi_streams++;
        }
    }
    const uint32_t max_streams = (max_pipes >= nfb) ? max_pipes : nfb;
    rdna4_le64(out, 0x00u, port_mask);
    rdna4_le64(out, 0x08u, mst_mask);
    rdna4_le64(out, 0x10u, ddc_mask);
    rdna4_le64(out, 0x18u, aux_mask);
    rdna4_le32(out, 0x20u, dvi_streams);
    rdna4_le32(out, 0x24u, dp_streams);
    rdna4_le32(out, 0x28u, mst_streams);
    rdna4_le32(out, 0x2cu, max_streams);
    rdna4_le32(out, 0x30u, nfb);
    rdna4_le64(out, 0x34u, pci);
    return 0;
}

static inline int rdna4_agdc_fill_gpu_capability(uint8_t *out, size_t len, uint64_t pci,
                                                 const uint64_t *fbs, uint32_t nfb)
{
    return rdna4_agdc_fill_gpu_capability_ex(out, len, pci, fbs, 0, nfb, nfb);
}

static inline uint32_t rdna4_agdc_port_features_for(const rdna4_agdc_port_state *ps)
{
    if (!ps || !ps->valid) return 0u;
    uint32_t feats = 0u;
    if (ps->is_dp) {
        feats |= RDNA4_AGDC_PORT_FEAT_DP_BASE;
        if (ps->mst_supported) feats |= RDNA4_AGDC_PORT_FEAT_MST;
        if (ps->trained_link_rate >= 0x1eu) feats |= RDNA4_AGDC_PORT_FEAT_HBR3;
        if (ps->trained_link_rate >= 0x14u) feats |= RDNA4_AGDC_PORT_FEAT_HBR2;
        if (ps->dsc_supported) feats |= RDNA4_AGDC_PORT_FEAT_DSC;
    }
    if (ps->hdr_capable) feats |= RDNA4_AGDC_PORT_FEAT_HDR;
    return feats;
}

/* Returns 0 on success, 1 on bad buffer/args, 2 when requested port is out of range. */
static inline int rdna4_agdc_fill_port_caps(uint8_t *out, size_t len, uint32_t port,
                                            const rdna4_agdc_port_state *ports, uint32_t nports)
{
    if (!out || len != RDNA4_AGDC_PORT_CAPS_LEN || nports == 0u || nports > RDNA4_AGDC_MAX_FB) {
        return 1;
    }
    if (port > nports) return 2;
    for (size_t i = 0; i < len; i++) out[i] = 0;

    uint32_t feats = 0u;
    uint32_t penc  = RDNA4_AGDC_PORT_ENC_RGB444;
    if (port == 0u) {
        for (uint32_t i = 0u; i < nports; ++i) {
            if (ports) feats |= rdna4_agdc_port_features_for(&ports[i]);
        }
    } else if (ports) {
        feats = rdna4_agdc_port_features_for(&ports[port - 1u]);
    }
    rdna4_le32(out, 0x00u, port);
    rdna4_le32(out, 0x08u, feats);
    rdna4_le32(out, 0x0cu, penc);
    return 0;
}

#define RDNA4_AGDC_HBLANK     280u
#define RDNA4_AGDC_HSYNC_OFF  88u
#define RDNA4_AGDC_HSYNC_W    44u
#define RDNA4_AGDC_VBLANK     45u
#define RDNA4_AGDC_VSYNC_OFF  4u
#define RDNA4_AGDC_VSYNC_W    5u
#define RDNA4_AGDC_REFRESH_HZ 60u

static inline uint32_t rdna4_agdc_endpoint_dim(uint32_t ra, uint32_t live, uint32_t fallback)
{
    return ra ? ra : ((live && live <= 16384u) ? live : fallback);
}

typedef struct {
    uint32_t h_active, v_active, h_total, v_total;
    uint32_t h_front, h_sync, v_front, v_sync;
    uint64_t pixel_clock_hz;
} rdna4_agdc_raster;

typedef struct {
    uint32_t w, h, h_blank, h_sync_off, h_sync_w, v_blank, v_sync_off, v_sync_w;
    uint64_t pixel_clock;
    uint32_t live;
} rdna4_agdc_timing;

static inline void rdna4_agdc_timing_for(uint32_t w, uint32_t h,
                                         const rdna4_agdc_raster *r,
                                         rdna4_agdc_timing *t)
{
    if (!t) return;
    if (!w) w = 1920u;
    if (!h) h = 1080u;
    t->w = w;
    t->h = h;
    if (r && r->h_active == w && r->v_active == h && r->h_total > w && r->v_total > h &&
        r->pixel_clock_hz && r->h_sync && r->v_sync &&
        (uint64_t)r->h_front + r->h_sync <= (uint64_t)(r->h_total - w) &&
        (uint64_t)r->v_front + r->v_sync <= (uint64_t)(r->v_total - h)) {
        t->h_blank     = r->h_total - w;
        t->h_sync_off  = r->h_front;
        t->h_sync_w    = r->h_sync;
        t->v_blank     = r->v_total - h;
        t->v_sync_off  = r->v_front;
        t->v_sync_w    = r->v_sync;
        t->pixel_clock = r->pixel_clock_hz;
        t->live        = 1u;
        return;
    }
    t->h_blank     = RDNA4_AGDC_HBLANK;
    t->h_sync_off  = RDNA4_AGDC_HSYNC_OFF;
    t->h_sync_w    = RDNA4_AGDC_HSYNC_W;
    t->v_blank     = RDNA4_AGDC_VBLANK;
    t->v_sync_off  = RDNA4_AGDC_VSYNC_OFF;
    t->v_sync_w    = RDNA4_AGDC_VSYNC_W;
    t->pixel_clock = ((uint64_t)w + (uint64_t)RDNA4_AGDC_HBLANK) *
                     ((uint64_t)h + (uint64_t)RDNA4_AGDC_VBLANK) *
                     (uint64_t)RDNA4_AGDC_REFRESH_HZ;
    t->live        = 0u;
}

typedef uint32_t (*rdna4_agdc_raster_fn)(void *ctx, rdna4_agdc_raster *r);

static inline void rdna4_agdc_link_timing(uint32_t lw, uint32_t lh,
                                          rdna4_agdc_raster_fn fn, void *ctx,
                                          rdna4_agdc_timing *lt)
{
    rdna4_agdc_raster lr = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0ull };
    const uint32_t ok = (fn && fn(ctx, &lr)) ? 1u : 0u;
    rdna4_agdc_timing_for(lw, lh, ok ? &lr : 0, lt);
}

typedef struct {
    uint32_t w;
    uint32_t h;
    uint64_t pixel_clock;
    uint32_t h_total;
    uint32_t v_total;
    uint8_t  has_geom;
} rdna4_agdc_sec_geom;

/* Resolve secondary endpoint geometry strictly from that slot's active plane or
 * online nub snapshot; never fall back to the primary display's raster. */
static inline rdna4_agdc_sec_geom rdna4_agdc_resolve_secondary_geom(
    int active_plane_ok, uint32_t plane_w, uint32_t plane_h,
    int online_snap_ok, uint32_t snap_w, uint32_t snap_h,
    uint64_t pix_hz, uint32_t h_total, uint32_t v_total)
{
    rdna4_agdc_sec_geom out = { 0u, 0u, 0ull, 0u, 0u, 0u };
    if (active_plane_ok && plane_w > 0u && plane_h > 0u) {
        out.w = plane_w;
        out.h = plane_h;
        out.pixel_clock = pix_hz;
        out.h_total = h_total;
        out.v_total = v_total;
        out.has_geom = 1u;
        return out;
    }
    if (online_snap_ok && snap_w > 0u && snap_h > 0u) {
        out.w = snap_w;
        out.h = snap_h;
        out.pixel_clock = pix_hz;
        out.h_total = h_total;
        out.v_total = v_total;
        out.has_geom = 1u;
        return out;
    }
    return out;
}

static inline void rdna4_agdc_secondary_link_timing(const rdna4_agdc_sec_geom *sg,
                                                    rdna4_agdc_timing *t)
{
    if (!t) return;
    t->w = 0u;
    t->h = 0u;
    t->h_blank = 0u;
    t->h_sync_off = 0u;
    t->h_sync_w = 0u;
    t->v_blank = 0u;
    t->v_sync_off = 0u;
    t->v_sync_w = 0u;
    t->pixel_clock = 0ull;
    t->live = 0u;
    if (!sg || !sg->has_geom || sg->w == 0u || sg->h == 0u) return;
    rdna4_agdc_timing_for(sg->w, sg->h, 0, t);
    if (sg->pixel_clock > 0ull) t->pixel_clock = sg->pixel_clock;
    if (sg->h_total > sg->w) {
        t->h_blank = sg->h_total - sg->w;
        if (t->h_sync_off + t->h_sync_w > t->h_blank) {
            t->h_sync_w = t->h_blank / 3u;
            if (t->h_sync_w == 0u) t->h_sync_w = 1u;
            t->h_sync_off = (t->h_blank > t->h_sync_w) ? ((t->h_blank - t->h_sync_w) / 2u) : 0u;
        }
    }
    if (sg->v_total > sg->h) {
        t->v_blank = sg->v_total - sg->h;
        if (t->v_sync_off + t->v_sync_w > t->v_blank) {
            t->v_sync_w = t->v_blank / 3u;
            if (t->v_sync_w == 0u) t->v_sync_w = 1u;
            t->v_sync_off = (t->v_blank > t->v_sync_w) ? ((t->v_blank - t->v_sync_w) / 2u) : 0u;
        }
    }
}

static inline int rdna4_agdc_fill_link_config_ex(uint8_t *out, size_t len, uint32_t fb_index,
                                                 const rdna4_agdc_timing *t,
                                                 const rdna4_agdc_port_state *ps)
{
    if (!out || !t || len != RDNA4_AGDC_LINK_CONFIG_LEN) return 1;
    for (size_t i = 0; i < len; i++) out[i] = 0;

    const uint8_t connected = (!ps || !ps->valid || ps->connected) ? 1u : 0u;
    const uint64_t flags = connected
                               ? (RDNA4_AGDC_LINK_FLAG_ONLINE | RDNA4_AGDC_LINK_FLAG_MAY_GROUP |
                                  RDNA4_AGDC_LINK_FLAG_ASSOC)
                               : RDNA4_AGDC_LINK_FLAG_MAY_GROUP;
    const uint16_t enc = (ps && ps->valid && ps->pixel_encoding) ? ps->pixel_encoding : 0x0001u;
    const uint16_t bpc = (ps && ps->valid && ps->bits_per_component) ? ps->bits_per_component : 0x0002u;
    const uint16_t col = (ps && ps->valid && ps->colorimetry) ? ps->colorimetry : 0x0002u;
    const uint16_t dyn = (ps && ps->valid && ps->dynamic_range) ? ps->dynamic_range : 0x0001u;
    const uint32_t hpos = (!ps || !ps->valid || ps->h_positive) ? 1u : 0u;
    const uint32_t vpos = (!ps || !ps->valid || ps->v_positive) ? 1u : 0u;

    rdna4_le32(out, 0x00u, fb_index);
    rdna4_le32(out, 0x04u, 0xffffffffu); /* ungrouped (-1) */
    rdna4_le64(out, 0x08u, flags);
    rdna4_le32(out, 0x24u, 1u); /* kIODigitalSignal */
    rdna4_le64(out, 0x2cu, t->pixel_clock);
    rdna4_le64(out, 0x34u, t->pixel_clock);
    rdna4_le64(out, 0x3cu, t->pixel_clock);
    rdna4_le32(out, 0x44u, t->w);
    rdna4_le32(out, 0x48u, t->h_blank);
    rdna4_le32(out, 0x4cu, t->h_sync_off);
    rdna4_le32(out, 0x50u, t->h_sync_w);
    rdna4_le32(out, 0x54u, t->h);
    rdna4_le32(out, 0x58u, t->v_blank);
    rdna4_le32(out, 0x5cu, t->v_sync_off);
    rdna4_le32(out, 0x60u, t->v_sync_w);
    rdna4_le32(out, 0x74u, hpos);
    rdna4_le32(out, 0x7cu, vpos);
    rdna4_le32(out, 0x84u, 1u); /* numLinks */
    rdna4_le16(out, 0x8cu, enc);
    rdna4_le16(out, 0x8eu, bpc);
    rdna4_le16(out, 0x90u, col);
    rdna4_le16(out, 0x92u, dyn);
    if (ps && ps->valid && ps->dsc_active) {
        rdna4_le16(out, 0x94u, ps->dsc_bpp_x16);
        rdna4_le16(out, 0x96u, ps->dsc_slice_h);
        rdna4_le16(out, 0x98u, ps->dsc_slice_w);
    }
    rdna4_le32(out, 0xa4u, connected ? (fb_index + 1u) : 0u);
    rdna4_le32(out, 0xa8u, 0u);
    rdna4_le32(out, 0xacu, connected ? RDNA4_AGDC_STREAM_ENABLED : RDNA4_AGDC_STREAM_RELEASED);
    return 0;
}

static inline int rdna4_agdc_fill_link_config_t(uint8_t *out, size_t len,
                                                const rdna4_agdc_timing *t)
{
    return rdna4_agdc_fill_link_config_ex(out, len, 0u, t, 0);
}

static inline int rdna4_agdc_fill_link_config(uint8_t *out, size_t len, uint32_t w, uint32_t h)
{
    if (!out || len != RDNA4_AGDC_LINK_CONFIG_LEN) return 1;
    rdna4_agdc_timing t;
    rdna4_agdc_timing_for(w, h, 0, &t);
    return rdna4_agdc_fill_link_config_t(out, len, &t);
}

#define RDNA4_AGDC_GAMMA_TYPE        0x2u
#define RDNA4_AGDC_SCALER_TYPE       0x10u
#define RDNA4_AGDC_IB_TYPE           0x40u
#define RDNA4_AGDC_CURSOR_TYPE       0x8000u
#define RDNA4_AGDC_IB_LATENCY        0x3f800000u
#define RDNA4_AGDC_GAMMA_PLANE_MASK    0xffull
#define RDNA4_AGDC_GAMMA_LUT_16BIT     0x2000u
#define RDNA4_AGDC_GAMMA_ENTRY_COUNT   256ull
/* Architectural invariant (see docs/decisions/display-and-scanout.md, Decision 3):
 * Bit 14 inside IOPresentment/CoreDisplay's 0x1f000 curve-monotonicity flag mask
 * (with atomic bit 2 clear) satisfies GammaChannelTableEntryCountAndType() (zero
 * "no gamma" spam) while making IsEOTFSupportedInHW() reject non-constant
 * DisplayPipe EOTF curves. WindowServer/CoreDisplay therefore owns GPU-shader
 * HDR10 PQ, Night Shift, True Tone, and EDR (emitting wire BT.2020 ST.2084 PQ in
 * both 'l10r' and 'RGhA' across scaled and 1:1 modes), while IOFramebuffer
 * setGammaTable/setCLUTWithEntries remains the single SDR owner of
 * DisplayGammaController (MPCC_OGAM/CM_POST_CSC, bypassed in HDR10). */
#define RDNA4_AGDC_GAMMA_FLAG_FLAT_ONLY 0x4000u
/* Plane/scaler fourcc bitmasks mapped by IOPresentment:
 * - 0x00010001u: 'ARGB', 0x00020002u: 'l10r', 0x00040004u: 'BGRA', 0x01000000u: 'RGhA'.
 * Gate 'RGhA' (8 Bpp FP16) strictly to primary 10-bpc/HDR-capable Metal-backed endpoints so
 * secondary displays, 8-bpc SDR displays, and Safe-Metal paths never solicit FP16 surfaces. */
#define RDNA4_AGDC_FMT_ARGB8                  0x00010001u
#define RDNA4_AGDC_FMT_L10R                   0x00020002u
#define RDNA4_AGDC_FMT_BGRA8                  0x00040004u
#define RDNA4_AGDC_FMT_RGHA                   0x01000000u
#define RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8  (RDNA4_AGDC_FMT_ARGB8 | RDNA4_AGDC_FMT_BGRA8)
#define RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC (RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8 | RDNA4_AGDC_FMT_L10R)
#define RDNA4_AGDC_PLANE0_PIXEL_FORMATS       (RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC | RDNA4_AGDC_FMT_RGHA)

static inline uint32_t rdna4_agdc_plane0_pixel_formats(int is_primary,
                                                       const rdna4_agdc_port_state *ps)
{
    if (!is_primary) {
        if (ps && ps->valid && (ps->active_bpc >= 10u || ps->bits_per_component >= 0x0004u)) {
            return RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC;
        }
        return RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8;
    }
    if (!ps || !ps->valid) {
        return RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8;
    }
    const int ten_bpc_capable =
        (ps->active_bpc >= 10u) || (ps->bits_per_component >= 0x0004u) ||
        (ps->hdr_capable != 0u) || (ps->hdr_active != 0u);
    if (!ten_bpc_capable) {
        return RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8;
    }
    if (!ps->desktop_metal_backed) {
        return RDNA4_AGDC_PLANE0_PIXEL_FORMATS_10BPC;
    }
    return RDNA4_AGDC_PLANE0_PIXEL_FORMATS;
}

static inline int rdna4_agdc_fill_pipeline_caps_ex(uint8_t *out, size_t len, uint32_t w, uint32_t h,
                                                   uint32_t pixel_formats)
{
    if (!out || len != RDNA4_AGDC_PIPELINE_CAPS_LEN) return 1;
    const uint32_t type = rdna4_agdc_rd32(out, 0x04u);
    for (size_t i = 0; i < len; i++) out[i] = 0;
    if (type == RDNA4_AGDC_GAMMA_TYPE) {
        rdna4_le32(out, 0x08u, 1u);
        rdna4_le32(out, 0x0cu, RDNA4_AGDC_GAMMA_FLAG_FLAT_ONLY);
        rdna4_le64(out, 0x10u, RDNA4_AGDC_GAMMA_PLANE_MASK);
        rdna4_le32(out, 0x18u, RDNA4_AGDC_IB_LATENCY);
        rdna4_le32(out, 0x1cu, RDNA4_AGDC_GAMMA_LUT_16BIT);
        rdna4_le32(out, 0x20u, 1u);
        rdna4_le64(out, 0x24u, 0ull);                         /* ConfigurationID */
        rdna4_le32(out, 0x2cu, 0u);                           /* MinimumValue = 0.0f */
        rdna4_le32(out, 0x30u, RDNA4_AGDC_IB_LATENCY);        /* MaximumValue = 1.0f */
        rdna4_le64(out, 0x34u, RDNA4_AGDC_GAMMA_ENTRY_COUNT); /* MaximumSize = 256 */
        return 0;
    }
    if (type == RDNA4_AGDC_IB_TYPE) {
        if (w == 0u || h == 0u) return 0;
        rdna4_le32(out, 0x08u, 1u);
        rdna4_le32(out, 0x0cu, 1u);
        rdna4_le32(out, 0x10u, RDNA4_AGDC_IB_LATENCY);
        rdna4_le32(out, 0x14u, RDNA4_AGDC_IB_LATENCY);
        rdna4_le32(out, 0x18u, h);
        rdna4_le32(out, 0x1cu, w);
        rdna4_le64(out, 0x20u, 1u);
        return 0;
    }
    if (type == RDNA4_AGDC_SCALER_TYPE) {
        if (w == 0u || h == 0u) return 0;
        const uint32_t fmts = pixel_formats ? pixel_formats : RDNA4_AGDC_PLANE0_PIXEL_FORMATS_SDR8;
        rdna4_le32(out, 0x08u, 1u);
        rdna4_le32(out, 0x0cu, fmts);
        rdna4_le32(out, 0x28u, 1u);
        /* IOPresentment swaps [0]<->[1], [2]<->[3] before [minW,minH,maxW,maxH].
         * Keep both Up/Downscaler strictly 1:1 (h, w, h, w) while IOAccelDisplayPipe
         * (disp: perform) and rdna4_scanout enforce exact active-timing geometry;
         * advertising downscale > (h, w) makes WindowServer skip Metal HiDPI
         * downscaling and submit oversized IOSurfaces rejected with kPfGeom.
         */
        rdna4_le32(out, 0x30u, h);
        rdna4_le32(out, 0x34u, w);
        rdna4_le32(out, 0x38u, h);
        rdna4_le32(out, 0x3cu, w);
        rdna4_le32(out, 0x40u, fmts);
        rdna4_le32(out, 0x44u, 4u);
        rdna4_le32(out, 0x1b0u, 1u);
        rdna4_le32(out, 0x1b8u, h);
        rdna4_le32(out, 0x1bcu, w);
        rdna4_le32(out, 0x1c0u, h);
        rdna4_le32(out, 0x1c4u, w);
        rdna4_le32(out, 0x1c8u, fmts);
        rdna4_le32(out, 0x1ccu, 4u);
        return 0;
    }
    /* CursorArray (0x8000), CSC (0x1), and Degamma (0x4) remain zeroed until their
     * macOS 26 IOPresentment struct layouts and DisplayPipe handlers are verified.
     */
    return 0;
}

static inline int rdna4_agdc_fill_pipeline_caps(uint8_t *out, size_t len, uint32_t w, uint32_t h)
{
    return rdna4_agdc_fill_pipeline_caps_ex(out, len, w, h, RDNA4_AGDC_PLANE0_PIXEL_FORMATS);
}

#ifdef __cplusplus
}
#endif

#endif
