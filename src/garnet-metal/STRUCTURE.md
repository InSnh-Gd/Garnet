# GarnetMetal Architecture & File Layout

`GarnetMetal.bundle` is split into two distinct architectural layers:

1. **Pure C11 Core (`core/gm_*.{h,c}`)** — Platform-independent runtime logic compiled with `-std=c11 -Wall -Wextra -Werror -fvisibility=hidden` and zero Objective-C or Cocoa/Foundation dependencies. Every C11 core module compiles and runs offline on Linux under AddressSanitizer and UndefinedBehaviorSanitizer against the deterministic mock Vulkan driver (`tests/mock_vk_device.{h,c}`).
2. **Thin Objective-C ABI Shell (`garnet_*.m`) + Native Metal 3/4/RT/MetalFX Units** — Slim Cocoa/Metal selector dispatchers translating Apple's Objective-C Metal protocol calls directly into flat C11 core structs and preserving the `RDNA4R` runtime facade consumed by the native Metal 3/4, Ray Tracing, MetalFX/FSR3, ICB, IOQueue, Dynamic Library/VFT, and Argument Buffer modules.

## Pure C11 Core Modules (`core/`)

| Module | Responsibilities |
| --- | --- |
| `core/gm_common.h` | Acyclic lock-rank validator (Ranks 1–5), injectable `gm_vk_dispatch_t` Vulkan vtable, `gm_platform_ops_t` OS hooks, SHA-256, and FNV-1a 64. |
| `core/gm_gate_policy.{h,c}` | Process classification, Seatbelt probe latch, primary + legacy denylist/kill-file checks, WindowServer feature isolation, MetalFX/FG routing, Vulkan 1.4 request mask, `'GRNT'` probe, CoreImage env helper, and dump directory ACL guard. |
| `core/gm_vk_device.{h,c}` | Vulkan 1.3/1.4 device lifecycle and feature negotiation, Dual-BAR Small-BAR/Full-BAR policy, Seatbelt-safe non-fatal `fsync` `VkPipelineCache` framing and async coalesced persistence, T1 + pipeline feedback telemetry, and `VK_ERROR_DEVICE_LOST` quarantine latch. |
| `core/gm_memory_pool.{h,c}` | Slab sub-allocator, dedicated `_Atomic uint64_t` `vram_alloc_total` accounting isolated from host GTT allocations, fence-ordered deferred retirement, logical first-fit heap allocator, `MTLHeapTypeAutomatic` Private VRAM vs tiered Full-BAR Shared BAR0 VRAM (>= 1.5 MiB non-WS with 90% VRAM budget and OOM GTT fallback; `GARNET_SHARED_VRAM=0` hard kill-switch), `MTLHeapTypePlacement` validation, and `NoCopy` alignment checks. |
| `core/gm_managed_lifecycle.{h,c}` | Dedicated VRAM headroom calculation, internal vs external 6-site BDA pinning split, monotonic `backing_gen`, immutable `contents` + full-usage cached-GTT shadow, hybrid adaptive lazy promotion triggers, and 85%/70% hysteresis idle VRAM shadow-demotion with anti-thrash cooldown. |
| `core/gm_texture_format.{h,c}` | Metal-to-Vulkan pixel format table, depth/stencil/MSAA validation, integer render-target clear saturation and write-mask mapping, descriptor/view/swizzle checks, layout transition barriers (including unified image layouts), and Host Image Copy bounds guards. |
| `core/gm_surface_display.{h,c}` | CRC32 and row-sampled diff signatures, IOSurface import and linear `VkImage` reuse cache, WindowServer `OPTIMAL` VRAM surface cache (GFX12 DCC format lists, capture exclusion, Class 2 write-observed admission, 50 ms idle flush), byte-range alias detector, resource ledger, multi-slot scanout flip, and adaptive condvar Present Hold. |
| `core/gm_shader_xlate.{h,c}` | ABI v4 `libgarnetxlate` coordinator, persistent 64 MiB-stack worker pool and 64-slot coalescer, Tier-2 memcache, `O_NOFOLLOW` atomic disk cache and LRU trim, SPIR-V binary reflection, and WindowServer hot-swap state machine. |
| `core/gm_pipeline_core.{h,c}` | Flat C11 PSO state structs, 256-entry Render PSO LRU, C11 open-addressing compute specialization hash table, GPL cache + `"GRBA"` archive merge, graphics-only opt-in async PSO, WindowServer pre-warm planner, and CoreML/MPS/MPSGraph WMMA dispatch hook (`gm_wmma_dispatch_hook`). |
| `core/gm_binding_encode.{h,c}` | ABI v4 Set-0 packing using non-pinning internal VAs, fence-gated Set-1 bindless heap slot recycling, draw-state dirty-mask and `backing_gen` deduplication cache, push-constant deduplication, continuation `LOAD_OP_LOAD` suppression, and read-only `NoCopy` stage checks. |
| `core/gm_command_sched.{h,c}` | 4-deep bounded multi-CB pipelining (plus serial-queue kill-switch), superseded display-copy elision, strict FIFO completion, timeline semaphores, CB-scoped `Managed` dirty upload filtering with fail-closed indirect-addressing fallback, narrowed GFX12 barrier `dstStage`, read-only `NoCopy` writeback refusal, deferred IOSurface publication, and per-CB telemetry ring. |
| `core/gm_render_compute_encode.{h,c}` | Occlusion query pool state machine, Metal 4 `Suspending`/`Resuming` pass-chain lowering, render/compute/blit recording with read-only `NoCopy` command-buffer failure, integrated WMMA compute hook, `copyFromTensor:`, and `Private` indirect dispatch support. |
| `core/gm_states_residency.{h,c}` | Hardware sampler deduplication and budget tracking, depth-stencil Vulkan state builder, and generation-stamped residency snapshots with O(1) buffer-only per-dispatch skip and dedicated non-async texture/heap side arrays. |

## Portable Metal Shader Headers

- `garnet_wmma_ext.h` — Portable MSL dense FP8 WMMA helper targeting GFX12 cooperative matrix lowering.
- `garnet_sparse_wmma.h` — Portable MSL 2:4 structured-sparse WMMA helper targeting GFX12 `v_swmmac` lowering.

## Building & Offline Testing

- **Linux host ASan+UBSan regression suite**: `make -C src/garnet-metal/tests CC=clang all`
- **macOS modular bundle build**: `src/garnet-metal/build.sh`
