/*
 *  GarnetMetalOps.h - the ONE interface between Garnet.kext (GPU hardware owner, Auxiliary Kernel Collection) and
 *  GarnetAccel.kext (the IOAccelerator object graph, Auxiliary Kernel Collection; rebuilds require user security
 *  approval). BYTE-IDENTICAL copies live in src/garnet/src/ and src/garnet-accel/src/ (both host tests compare them).
 *  Plain C.
 *
 *  RULE: every hardware/policy decision lives behind this table in Garnet.kext; the aux kext is a fixed class graph,
 *  safety gates and vtable-shaped trampolines that forward into these hooks. The table is VERSIONED and APPEND-ONLY:
 *  a consumer accepts abi >= GARNET_METAL_ABI_MIN and size >= GARNET_METAL_OPS_MIN; members are appended, never moved.
 *  A NULL optional hook means "not provided": the aux kext takes its documented fail-closed default (garnetaccel_pure.h).
 *  `accel` / `obj` arguments are identity-only opaque pointers.
 *
 *  Reached via the sibling GarnetDriver on the same IOPCIDevice (copyClientWithCategory(GARNET_METAL_DRIVER_CATEGORY)):
 *  driver->callPlatformFunction(GARNET_METAL_FN_SYMBOL, false, &ops, 0, 0, 0) returns kIOReturnSuccess and stores a
 *  pointer to a STATIC const table (valid while Garnet.kext is loaded).
 *
 *  ABI 3: appends native_open with GARNET_CAP_NATIVE_OPEN so sandboxed apps reach 'GRNT' through IOAccelerator.
 *  ABI 4: direct IOPCIDevice attachment with pre_register (GARNET_CAP_PRE_REGISTER), invoked before registerService().
 *  ABI 5: appends get_telemetry (GARNET_CAP_TELEMETRY) for lockless rate-limited THM temperature/fan stats.
 *  ABI 6: appends get_telemetry_v2, get_client_gpu_time, and IOAccelSubmitter2 forwarding hooks (GARNET_CAP_TELEMETRY_V2).
 */
#ifndef GARNET_METAL_OPS_H
#define GARNET_METAL_OPS_H

#include <stdint.h>

#define GARNET_METAL_FN_SYMBOL        "garnet.metal.ops"
#define GARNET_METAL_DRIVER_CATEGORY  "GarnetDriver"     /* IOMatchCategory of the sibling on the same IOPCIDevice that answers callPlatformFunction(GARNET_METAL_FN_SYMBOL) */
#define GARNET_METAL_LINK_PROPERTY    "Garnet,AccelLink" /* boolean true on the IOPCIDevice only while GarnetDriver accepts the accelerator; the aux personality's IOPropertyMatch */
#define GARNET_METAL_ABI              6u                 /* 6: telemetry v2 + submitter at 168; 5: get_telemetry at 160; 4: pre_register at 152; 3: native_open at 144; 2: display pipe at 120 */
#define GARNET_METAL_UC_GARNETN       0x47524E54u        /* the user-client type 'GRNT' (= GARNETN_UC_TYPE of GarnetNativeABI.h; Garnet.kext static_asserts the equality) */
#define GARNET_METAL_ABI_MIN          1u                 /* the oldest table a consumer accepts: an ABI-1 table (120 bytes) is valid and means "display off" */
#define GARNET_METAL_OPS_MAGIC        0x4F4E5247u        /* 'GRNO' little-endian */

#define GARNET_METAL_F_SOFTWARE_ONLY (1u << 0)        /* no direct IOAccelerator command-buffer submission (Metal submits via 'GRNT') */

/* caps (capability bitmask, set by Garnet.kext): the aux kext uses a hook only when its bit is set */
#define GARNET_CAP_VHOOK         (1ull << 0)          /* vhook (below) may be called */
#define GARNET_CAP_NATIVE_OPEN   (1ull << 1)          /* ABI 3: native_open (below) may be called */
#define GARNET_CAP_PRE_REGISTER  (1ull << 2)          /* ABI 4: pre_register (below) may be called */
#define GARNET_CAP_TELEMETRY     (1ull << 3)          /* ABI 5: get_telemetry (below) may be called */
#define GARNET_CAP_TELEMETRY_V2  (1ull << 4)          /* ABI 6: get_telemetry_v2, get_client_gpu_time, submitter_* may be called */

/* valid_mask bits returned by get_telemetry (ABI 5) */
#define GARNET_TELEM_TEMP        (1u << 0)            /* *temp_c holds valid GPU temperature in degrees Celsius */
#define GARNET_TELEM_FAN         (1u << 1)            /* *fan_rpm holds valid fan speed in RPM */

/* valid_mask bits in GarnetTelemetryV2 (ABI 6) */
#define GARNET_TELEM2_DEVICE_UTIL  (1u << 0)          /* device_util_pct (0..100) */
#define GARNET_TELEM2_GPU_ACTIVITY (1u << 1)          /* gpu_activity_pct (0..100) */
#define GARNET_TELEM2_CORE_CLOCK   (1u << 2)          /* core_clock_mhz */
#define GARNET_TELEM2_MEM_CLOCK    (1u << 3)          /* mem_clock_mhz */
#define GARNET_TELEM2_TEMP         (1u << 4)          /* temp_c (degrees Celsius) */
#define GARNET_TELEM2_TOTAL_POWER  (1u << 5)          /* total_power_w (Watts) */
#define GARNET_TELEM2_FAN_RPM      (1u << 6)          /* fan_rpm */
#define GARNET_TELEM2_FAN_PCT      (1u << 7)          /* fan_pct (0..100) */
#define GARNET_TELEM2_VRAM_USED    (1u << 8)          /* vram_used_bytes */
#define GARNET_TELEM2_VRAM_FREE    (1u << 9)          /* vram_free_bytes */
#define GARNET_TELEM2_SYS_USED     (1u << 10)         /* sys_used_bytes */

/* flags for submitter_close (ABI 6) */
#define GARNET_SUBMITTER_CLOSE_SESSION  0u            /* close session idempotently, keep token alive until free() */
#define GARNET_SUBMITTER_CLOSE_RELEASE  1u            /* close session if still open and release token storage */

struct GarnetTelemetryV2 {
    uint32_t valid_mask;
    uint32_t device_util_pct;
    uint32_t gpu_activity_pct;
    uint32_t core_clock_mhz;
    uint32_t mem_clock_mhz;
    int32_t  temp_c;
    uint32_t total_power_w;
    uint32_t fan_rpm;
    uint32_t fan_pct;
    uint32_t reserved0;
    uint64_t vram_used_bytes;
    uint64_t vram_free_bytes;
    uint64_t sys_used_bytes;
};

/* factory_mask bits: which optional object factories of the accelerator may create objects (default 0 = every one returns NULL) */
#define GARNET_FACT_SYSMEMORY    (1u << 0)
#define GARNET_FACT_MEMORYMAP    (1u << 1)
#define GARNET_FACT_VIDMEMORY    (1u << 2)
#define GARNET_FACT_RESOURCE     (1u << 3)
#define GARNET_FACT_CTX2D        (1u << 4)
#define GARNET_FACT_SHAREDUC     (1u << 5)   /* newSharedUserClient makes the aux subclass (else the family's own object) */
#define GARNET_FACT_CMDQUEUE     (1u << 6)   /* newCommandQueue makes the aux subclass (else the family's own object) */
#define GARNET_FACT_ALL          0x7fu
/* vhook classes (cls argument): the aux trampoline classes */
#define GARNET_VC_EVENTMACHINE   1u
#define GARNET_VC_SHAREDUC       2u
#define GARNET_VC_CMDQUEUE       3u
#define GARNET_VC_VIDMEMORY      4u
#define GARNET_VC_RESOURCE       5u
#define GARNET_VC_CTX2D          6u
#define GARNET_VC_DISPLAYPIPE    7u   /* ABI 2: GarnetDisplayPipe slots 267 / 277 / 278 / 279, through disp_hook (never vhook) */
/* mm_hook ops */
#define GARNET_MM_COMMIT   0u
#define GARNET_MM_RELEASE  1u
#define GARNET_MM_UPDATE   2u
/* trace events (aux -> Garnet; Garnet.kext decides what to log) */
#define GARNET_TR_PROBE_OK       1u
#define GARNET_TR_DEVICE_OPEN    2u
#define GARNET_TR_DEVICE_CLOSE   3u
#define GARNET_TR_POPULATE       4u
#define GARNET_TR_STAMP          5u
#define GARNET_TR_EM_INIT        6u
#define GARNET_TR_TASK           7u
#define GARNET_TR_FACTORY        8u
#define GARNET_TR_DISPLAY        9u
#define GARNET_TR_STARTED       10u
#define GARNET_TR_MM             11u
#define GARNET_TR_STUB           12u
#define GARNET_TR_DISPPIPE      13u   /* ABI 2: newDisplayPipe; a = the pipe returned, b = 1 a GarnetDisplayPipe / 0 the family's own (display off or allocation failed) */
#define GARNET_TR_DM_START      14u   /* retired in ABI 4 (no longer emitted) */
#define GARNET_TR_NATIVE_OPEN   15u   /* ABI 3: GarnetAccelerator::newUserClient intercepted a 'GRNT' open; a = the IOReturn handed back (0 = a client was returned), b = the client pointer (0 on a refusal) */
#define GARNET_TR_PRE_REGISTER  16u   /* ABI 4: a = pre_register's IOReturn (0 = registering), b = the accelerator */
/* disp_flags (ABI 2) */
#define GARNET_DISP_F_ON         (1u << 0)   /* Garnet.kext display pipe enabled (garnet-metal-disp default ON, =0 disables) */

struct GarnetMetalOps {
    uint32_t magic;        /*   0  GARNET_METAL_OPS_MAGIC */
    uint32_t abi;          /*   4  GARNET_METAL_ABI */
    uint32_t size;         /*   8  sizeof(struct GarnetMetalOps) as built into Garnet.kext */
    uint32_t kext_build;   /*  12  Garnet.kext build */
    uint32_t flags;        /*  16  GARNET_METAL_F_* */
    uint32_t reserved0;    /*  20  0 */
    /* REQUIRED (an ops table with any of these NULL is refused by the aux kext, which then never starts the accelerator): */
    void *(*device_open)(void *accel, void *provider);                    /*  24  per-device state (stamp page ...); NULL = refuse */
    void  (*device_close)(void *ctx);                                     /*  32  idempotent */
    int   (*populate_config)(uint8_t *cfg, uint32_t bytes);               /*  40  fill the IOAccelConfig (bytes = 0x90) on top of the family defaults + static check; 0 = ok. Non-zero at probe = the match is refused; non-zero later = the aux kext leaves the config as the family defaults with its own static non-NULL name, tears the device down (stamp VA cleared) so the event machine init fails and start aborts */
    void *(*stamp_memory)(void *ctx, uint32_t *n);                        /*  48  the IOMemoryDescriptor* of the stamp page (NOT retained), *n = 0 */
    volatile uint32_t *(*stamp_va)(void *ctx);                            /*  56  its kernel VA (for setStampBaseAddress) */
    int   (*task_window)(void *ctx, uint32_t kind, uint64_t *size, uint64_t *reserve); /* 64  kind 0 user / 1 kernel task: VA window size and the bytes reserved at 0; 0 = ok */
    /* OPTIONAL (NULL = the documented default): */
    uint32_t (*factory_mask)(void *ctx);                                  /*  72  GARNET_FACT_*; NULL = 0 */
    int   (*mm_hook)(void *ctx, uint32_t op, void *obj);                  /*  80  GARNET_MM_*: 0 = did it (true); NULL or nonzero = the aux memory map returns false */
    void  (*trace)(uint32_t event, uint64_t a, uint64_t b);               /*  88  GARNET_TR_*; NULL = silent */
    /* GENERIC VIRTUAL HOOK (the thin-shell mechanism): every trampoline slot of the aux classes (event machine 68 / 72 / 73 / 84-87, shared user client externalMethod,
     * command queue, vid memory, resource, 2D context) first asks this hook. cls = GARNET_VC_*, slot = the family vtable slot, self = the aux object (identity only),
     * args = the slot's arguments widened to 64 bits in declaration order (pointers as addresses; a reference argument is passed as its address), nargs <= 6.
     * Return 1 = handled and *ret is the slot's return value (widened); anything else = NOT handled: the aux kext then does its default (the family's own base
     * implementation for non-pure slots, 0 / false / NULL for pure ones). */
    int   (*vhook)(void *ctx, uint32_t cls, uint32_t slot, void *self, const uint64_t *args, uint32_t nargs, uint64_t *ret);   /*  96 */
    uint64_t caps;                                                        /* 104  GARNET_CAP_*; a hook is used only if its cap bit is set */
    uint64_t reserved1;                                                   /* 112 */
    /* ---- ABI 2: display pipe hooks. Read ONLY when abi >= 2 AND size >= GARNET_METAL_OPS_V2; an ABI-1 table (120 bytes) means "display off". */
    uint32_t disp_flags;                                                  /* 120  GARNET_DISP_F_*; 0 = display off */
    uint32_t reserved2;                                                   /* 124  0 */
    /* The display-pipe hook: same contract as vhook (cls = GARNET_VC_DISPLAYPIPE, slot = the IOAccelDisplayPipe vtable slot, self = the pipe; 1 = handled and *ret is
     * the slot's return value; anything else = the aux kext calls the FAMILY's own implementation of the slot). Used only while disp_flags has GARNET_DISP_F_ON. */
    int   (*disp_hook)(void *ctx, uint32_t cls, uint32_t slot, void *self, const uint64_t *args, uint32_t nargs, uint64_t *ret);   /* 128 */
    /* Retired in ABI 4: stays in the append-only layout; Garnet.kext sets it NULL from ABI 4. */
    void *(*pci_device)(void *ctx);                                       /* 136 */
    /* ---- ABI 3: read ONLY when abi >= 3 AND size >= GARNET_METAL_OPS_V3 AND caps has GARNET_CAP_NATIVE_OPEN AND the pointer is non-NULL.
     * The aux accelerator's newUserClient(task, securityID, type 'GRNT', handler) calls it with accel = the accelerator (identity: the pointer device_open received), task and
     * securityID as the kernel passed them, type = 'GRNT', handler = where the new IOUserClient* goes. RETURNS AN IOReturn (0 = kIOReturnSuccess with *handler set; any other value
     * = refused, *handler untouched): it is NEVER a bool, "1 = handled" does not exist here. The aux kext returns that value unchanged; it never falls through to the family for 'GRNT'. */
    int32_t (*native_open)(void *ctx, void *accel, void *task, void *security_id, uint32_t type, void **handler);   /* 144 */
    /* ---- ABI 4: direct IOPCIDevice attachment. Called by GarnetAccelerator::start after IOGraphicsAccelerator2::start
     * succeeded and BEFORE registerService(). 0 = register now (display pipe adopted and armed, or headless by choice);
     * any other IOReturn = the aux kext unwinds the family start and returns false: the service is never published. */
    int32_t (*pre_register)(void *ctx, void *accel);                      /* 152 */
    /* ---- ABI 5: read ONLY when abi >= 5 AND size >= GARNET_METAL_OPS_V5 AND caps has GARNET_CAP_TELEMETRY AND non-NULL.
     * Rate-limited (>= 2 s cached), lockless-safe hardware telemetry (no SMU mailbox). Returns 0 on success with valid_mask
     * carrying GARNET_TELEM_TEMP / GARNET_TELEM_FAN bits; non-zero or valid_mask == 0 means unavailable (fail closed). */
    int32_t (*get_telemetry)(void *ctx, int32_t *temp_c, uint32_t *fan_rpm, uint32_t *valid_mask); /* 160 */
    /* ---- ABI 6: read ONLY when abi >= 6 AND size >= GARNET_METAL_OPS_V6 AND caps has GARNET_CAP_TELEMETRY_V2 AND non-NULL.
     * Lockless (<100 ns) cached SMU + atomic memory telemetry snapshot and per-process IOAccelSubmitter2 forwarding. */
    int32_t (*get_telemetry_v2)(void *ctx, struct GarnetTelemetryV2 *out); /* 168 */
    int32_t (*get_client_gpu_time)(void *ctx, void *token, uint64_t *last_submitted_abs_time, uint64_t *accumulated_gpu_time_ns); /* 176 */
    int32_t (*submitter_open)(void *ctx, void *accel, void *task, void *security_id, uint32_t type, void *user_client, void **token_out); /* 184 */
    void    (*submitter_close)(void *ctx, void *token, uint32_t flags);    /* 192 */
    int32_t (*submitter_external_method)(void *ctx, void *token, uint32_t selector, void *args, void *dispatch, void *target, void *reference); /* 200 */
    int32_t (*submitter_client_memory)(void *ctx, void *token, uint32_t type, uint32_t *options, void **memory_out); /* 208 */
};                                                                        /* 216 */

#define GARNET_METAL_OPS_MIN 120u    /* ABI 1: every consumer requires at least this much */
#define GARNET_METAL_OPS_V2  144u    /* ABI 2: the display members are present */
#define GARNET_METAL_OPS_V3  152u    /* ABI 3: native_open is present */
#define GARNET_METAL_OPS_V4  160u    /* ABI 4: pre_register is present */
#define GARNET_METAL_OPS_V5  168u    /* ABI 5: get_telemetry is present */
#define GARNET_METAL_OPS_V6  216u    /* ABI 6: telemetry v2 and submitter hooks are present */
/* a consumer accepts abi >= GARNET_METAL_ABI_MIN (the table is append-only: no member ever moves or changes meaning) and size >= GARNET_METAL_OPS_MIN; members beyond
 * the table's own size (or its abi) are never read: they count as absent */

#ifdef __cplusplus
static_assert(sizeof(struct GarnetTelemetryV2) == 64u, "GarnetTelemetryV2 is 64 bytes");
static_assert(sizeof(struct GarnetMetalOps) == GARNET_METAL_OPS_V6, "GarnetMetalOps ABI 6 is 216 bytes");
static_assert(__builtin_offsetof(struct GarnetMetalOps, get_telemetry_v2) == GARNET_METAL_OPS_V5, "the ABI-6 members start right after the 168 ABI-5 bytes");
static_assert(__builtin_offsetof(struct GarnetMetalOps, get_client_gpu_time) == 176u, "get_client_gpu_time sits at offset 176");
static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_open) == 184u, "submitter_open sits at offset 184");
static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_close) == 192u, "submitter_close sits at offset 192");
static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_external_method) == 200u, "submitter_external_method sits at offset 200");
static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_client_memory) == 208u, "submitter_client_memory sits at offset 208");
static_assert(__builtin_offsetof(struct GarnetMetalOps, get_telemetry) == GARNET_METAL_OPS_V4, "the ABI-5 member starts right after the 160 ABI-4 bytes");
static_assert(__builtin_offsetof(struct GarnetMetalOps, pre_register) == GARNET_METAL_OPS_V3, "the ABI-4 member starts right after the 152 ABI-3 bytes");
static_assert(__builtin_offsetof(struct GarnetMetalOps, native_open) == GARNET_METAL_OPS_V2, "the ABI-3 member starts right after the 144 ABI-2 bytes");
static_assert(__builtin_offsetof(struct GarnetMetalOps, disp_flags) == GARNET_METAL_OPS_MIN, "the ABI-2 members start right after the 120 ABI-1 bytes");
#else
_Static_assert(sizeof(struct GarnetTelemetryV2) == 64u, "GarnetTelemetryV2 is 64 bytes");
_Static_assert(sizeof(struct GarnetMetalOps) == GARNET_METAL_OPS_V6, "GarnetMetalOps ABI 6 is 216 bytes");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, get_telemetry_v2) == GARNET_METAL_OPS_V5, "the ABI-6 members start right after the 168 ABI-5 bytes");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, get_client_gpu_time) == 176u, "get_client_gpu_time sits at offset 176");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_open) == 184u, "submitter_open sits at offset 184");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_close) == 192u, "submitter_close sits at offset 192");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_external_method) == 200u, "submitter_external_method sits at offset 200");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, submitter_client_memory) == 208u, "submitter_client_memory sits at offset 208");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, get_telemetry) == GARNET_METAL_OPS_V4, "the ABI-5 member starts right after the 160 ABI-4 bytes");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, pre_register) == GARNET_METAL_OPS_V3, "the ABI-4 member starts right after the 152 ABI-3 bytes");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, native_open) == GARNET_METAL_OPS_V2, "the ABI-3 member starts right after the 144 ABI-2 bytes");
_Static_assert(__builtin_offsetof(struct GarnetMetalOps, disp_flags) == GARNET_METAL_OPS_MIN, "the ABI-2 members start right after the 120 ABI-1 bytes");
#endif

#endif /* GARNET_METAL_OPS_H */
