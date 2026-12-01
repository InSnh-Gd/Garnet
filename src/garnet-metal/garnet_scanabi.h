/* garnet_scanabi.h: scanout structs and flags mirrored verbatim from
 * src/garnet/src/GarnetNativeABI.h (kext ABI 1.1+, selectors 9..14 and 22..26)
 * so the Metal bundle build needs no Mesa or kernel include path. */
#ifndef RDNA4_SCANABI_H
#define RDNA4_SCANABI_H
#ifndef GARNET_NATIVE_ABI_H
#include <stdint.h>
#define RDNA4N_SCAN_MAX_SLOTS   3u
#define RDNA4N_SCAN_NO_SLOT     0xFFFFFFFFu
#define RDNA4N_SCAN_FMT_ARGB8888    8u       /* HUBP SURFACE_PIXEL_FORMAT 8: dword 0xAARRGGBB = VK_FORMAT_B8G8R8A8_UNORM memory order */
#define RDNA4N_SCAN_FMT_ARGB2101010 10u      /* HUBP SURFACE_PIXEL_FORMAT 10: 10-bit RGB + 2-bit A (HDR10 PQ / WCG) */
/* rdna4n_scan_query.flags */
#define RDNA4N_SCANQ_LIT        (1u << 0)    /* OTG0 is master-enabled */
#define RDNA4N_SCANQ_NATIVE     (1u << 1)    /* native boot (S1b gate accepted) */
#define RDNA4N_SCANQ_ACQUIRED   (1u << 2)    /* the plane is taken (by this or an earlier call of this client) */
#define RDNA4N_SCANQ_GEOM_OK    (1u << 3)    /* linear ARGB8888, no DCC, plausible viewport/pitch: Acquire would proceed */
#define RDNA4N_SCANQ_DTO_VALID  (1u << 4)    /* refresh derived from the DP DTO; else from the EDID row matching the raster, else 0 */
#define RDNA4N_SCANQ_M6FLIP     (1u << 6)    /* bundle 13 / kext 0.0.661 (M6 Stage 1b): garnet-m6flip=1 is latched ON as well: ABI 1.11's selectors 22..26 (instance 2, the monitor B) are live */
#define RDNA4N_SCANQ_M6FLIP1    (1u << 7)    /* bundle 15 / kext 0.0.662 (M6 Stage 2): garnet-m6flip1=1 is latched ON as well (all three latches): ABI 1.12's instance 1 (the monitor A) is live */
#define RDNA4N_SCANQ_HDR10      (1u << 8)    /* DP primary plane is in HDR10 PQ mode (ARGB2101010) */
#define RDNA4N_SEL_SCANX_ACQUIRE  22u        /* ABI 1.11: in [0] instance (1 monitor A, 2 monitor B) [1] flags (0); out [0] A [1] frame count [2] M6 table generation [3] free visible VRAM [4] (ABI 1.12) geometry w | h << 16 | pitch_px << 32 */
#define RDNA4N_SEL_SCANX_REGISTER 23u        /* in [0] instance; struct in rdna4n_scan_reg; out [0] tagged slot id (0x20|k) [1] MC */
#define RDNA4N_SEL_SCANX_PRESENT  24u        /* in [0] instance [1] tagged slot id [2] flags (0); out [0] present id [1] target frame [2] 0 */
#define RDNA4N_SEL_SCANX_STATUS   25u        /* in [0] instance; struct out rdna4n_scan_status; out [0] M6 table generation [1] reuse_inuse_refused [2] restores|failures<<32 [3] write refusals|failures<<32 */
#define RDNA4N_SEL_SCANX_RELEASE  26u        /* in [0] instance; out [0] restore of A verified [1] plane MC */
#define RDNA4N_SCANX_SLOT_TAG   0x20u
#define RDNA4N_SCANX_SLOT_TAG_MONA 0x10u     /* ABI 1.12: slot ids of instance 1 (the monitor A) are 0x10 | k */
#define RDNA4N_SCANQ_M6         (1u << 5)    /* bundle 11 / kext 0.0.659 (M6 Stage 1a): boot-arg garnet-m6=1 is latched ON; the shipped Mesa copies the flags word untouched, this bit is the kext header's (src/garnet/src/GarnetNativeABI.h) */
/* rdna4n_scan_slot.flags */
#define RDNA4N_SCANSLOT_PENDING  (1u << 0)   /* this slot's Present is programmed and has not latched */
#define RDNA4N_SCANSLOT_INUSE    (1u << 1)   /* HUBP0 EARLIEST_INUSE equals this slot's MC: the hardware is still fetching it */
#define RDNA4N_SCANSLOT_REUSABLE (1u << 2)   /* neither pending nor in use: safe to overwrite */
/* rdna4n_scan_status.flags */
#define RDNA4N_SCANST_RESTORING  (1u << 0)
#define RDNA4N_SCANST_STORM      (1u << 1)   /* the rate guard tripped this session (the plane is being / was restored) */
#define RDNA4N_SCANST_WANT_RESTORE (1u << 2)
#define RDNA4N_SCANST_MODE_CHANGE  (1u << 3)

struct rdna4n_scan_query {           /* 96 B, ScanoutQuery out */
    uint32_t h_active, v_active, h_total, v_total;        /*  0: live OTG timing */
    uint32_t pitch_px, hubp_format, sw_mode, otg;         /* 16: live HUBP; pitch in pixels */
    uint32_t refresh_mhz, pix_clk_khz, dcc_en, flags;     /* 32: millihertz; RDNA4N_SCANQ_* */
    uint64_t frame_count;                                 /* 48: OTG_STATUS_FRAME_COUNT (24 bits), extended to 64 while acquired */
    uint64_t console_mc;                                  /* 56: the console plane address (recorded at Acquire; the live one before) */
    uint64_t plane_mc;                                    /* 64: HUBP0's programmed primary surface address now */
    uint64_t earliest_mc;                                 /* 72: HUBP0's EARLIEST_INUSE address now */
    uint32_t acquired, plane_w, plane_h, hdr_ref_white_nits; /* 80: HUBP0's viewport; HDR10 reference white in nits (0 = default) */
};
struct rdna4n_scan_reg {             /* 32 B, ScanoutRegister in. width/height/format must equal the live plane; reserved0 must be 0 */
    uint32_t handle, reserved0;                           /*  0: BO handle from BoCreate (visible-pool VRAM only) */
    uint64_t offset;                                      /*  8: byte offset in the BO; offset + pitch_bytes*height <= BO size; MC 64 KiB aligned */
    uint32_t pitch_bytes, height;                         /* 16: pitch_bytes == live pitch * 4 */
    uint32_t width, format;                               /* 24: RDNA4N_SCAN_FMT_ARGB8888 */
};
struct rdna4n_scan_slot {            /* 32 B */
    uint64_t mc;                                          /*  0 */
    uint64_t latched_frame;                               /*  8: extended OTG frame count when this slot's flip was SEEN to latch (0 = never) */
    uint32_t used, flags;                                 /* 16: RDNA4N_SCANSLOT_* */
    uint32_t presents, latches;                           /* 24 */
};
struct rdna4n_scan_status {          /* 256 B, ScanoutStatus out */
    uint32_t acquired, flags, front_slot, pending_slot;   /*  0: slot ids or RDNA4N_SCAN_NO_SLOT */
    uint64_t frame_count;                                 /* 16: extended OTG frame count now */
    uint64_t console_mc, plane_mc, earliest_mc;           /* 24 */
    uint64_t presents, latched, replaced, repeats;        /* 48: latched = DISTINCT presents seen latched; replaced = overwritten before shown; repeats = VUPDATEs that showed the same front */
    uint64_t vupdates, latch_irq, latch_poll, refused;    /* 80: VUPDATE IRQs while acquired; latches seen by the IRQ / by a poll; refused Presents */
    uint64_t first_latch_ns, last_latch_ns;               /* 112: kernel uptime ns of the first / last latch observation */
    uint64_t idle_ms, watchdog_restores, storm_trips, geom_refused;   /* 128 */
    struct rdna4n_scan_slot slot[RDNA4N_SCAN_MAX_SLOTS];      /* 160 */
};
_Static_assert(sizeof(struct rdna4n_scan_query) == 96, "rdna4n_scan_query is 96 B");
_Static_assert(sizeof(struct rdna4n_scan_status) == 256, "rdna4n_scan_status is 256 B");
_Static_assert(sizeof(struct rdna4n_scan_reg) == 32, "rdna4n_scan_reg is 32 B");
#endif
#endif
