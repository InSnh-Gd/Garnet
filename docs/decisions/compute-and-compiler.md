# Compute Shaders, Compiler Heuristics, Submission, and Ray Tracing

## 1. Keep GFX12 VGPR-Resident VMEM Loops on Wave64

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `mesa` (`src/amd/common/ac_nir.c`, `src/amd/vulkan/radv_shader.c`)

### Context
Software BVH2 compute shaders (such as divergent path-tracing traversal kernels `trace_bvh` and `trace_bvh_shadow`) execute variable-depth loops with a dynamically indexed `stack[1][32]` private array and 72 VGPRs at `LDS = 0`.

### Decision
Keep GFX12 compute shaders whose dynamically indexed private stack remains in VGPRs (`LDS = 0`, no scratch) on **Wave64**. Restrict `GARNET_GFX12_CS_DIVERGENT_WAVE32` strictly to shaders whose stack is promoted to LDS or lowered to scratch (`ac_nir_cs_should_use_divergent_wave32()`, Mesa `c1591f39be7`).

### Alternatives Considered
- **Force Wave32 on all divergent stack loops (Mesa `d38f592a5a5`)**:
  - Rejected on hardware/ISA evidence: at 72 VGPRs and `LDS = 0`, GFX12 Wave64 sustains `10` waves/SIMD (`640` threads/SIMD), whereas Wave32 hits the 16-wave/SIMD hardware slot cap (`512` threads/SIMD, `-20%` thread occupancy) and doubles scalar, EXEC, and branch issue across the VGPR `v_cndmask_b32` mux tree.

### Consequences
- Preserves peak SIMD occupancy on VGPR-resident VMEM loops while keeping `GARNET_GFX12_CS_DIVERGENT_WAVE32=0/1` available for targeted testing.

---

## 2. Reject Speculative BVH Stack Spill / Split Passes Without Measured End-to-End Gain

- **Status**: Accepted (Full-stack VMEM scratch spill kept opt-in only; 60-VGPR hot-VGPR + SoA-LDS split rejected from default)
- **Date**: 2026-12-10
- **Repos**: `mesa` (`src/amd/common/ac_nir.c`, `src/amd/vulkan/radv_shader_compute.c`)

### Context
`trace_bvh` (`67` pre-sched / `72` final VGPRs) sits above the GFX12 Wave64 60-VGPR occupancy cliff (`640 -> 768` threads/SIMD, `+20%`).

### Decision
Do not ship stack-spill or stack-split lowering as a default optimization unless unconfounded multi-run live RX 9060 XT measurements demonstrate clear positive gain on both the target path-tracing workload and overall compute throughput.

### Alternatives Considered
- **Full private stack spill to VMEM scratch (`GARNET_GFX12_CS_VMEM_STACK_SCRATCH=1/2`)**:
  - Rejected as default: live RX 9060 XT software path-tracing throughput dropped ~27% (`~69k -> ~50k`) due to `s_waitcnt vmcnt(0)` stalls and L1/GL2 thrashing.
- **Full transposed SoA LDS stack (`GARNET_GFX12_CS_SOA_LDS_STACK=1`)**:
  - Rejected as default: live composite compute throughput regressed ~19% (`-23k`).
- **Hot-VGPR (24 slots) + cold SoA LDS overflow (8 slots) split (`GARNET_GFX12_CS_VMEM_STACK_SPLIT`)**:
  - Offline `gfx1200` ISA achieved `60` VGPRs (`768` rays/SIMD) and `-80` instructions with zero scratch on the two traversal kernels. However, clean multi-run live A/B on RX 9060 XT showed path-tracing wall time flat (`8.706s` vs `8.695s`) and path-tracing score unchanged (`~70k+`). Dropped under stop-loss discipline.

### Consequences
- Prevents adding compiler complexity with zero end-to-end throughput benefit. Future compute optimization efforts focus on untested levers (`GARNET_NATIVE_PM4` compute fast path, `metal2vulkan` 64-bit BDA/`s_load` scalarization, and finer compute buffer hazard tracking).

---

## 3. Default Full-BAR Eager Creation-Time Managed VRAM Promotion

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet-metal/core/gm_managed_lifecycle.{h,c}`)

### Context
`MTLResourceStorageModeManaged` buffers larger than 64 KiB (`GM_MANAGED_MIN_BYTES`) can either be eagerly dual-allocated in `DEVICE_LOCAL` VRAM at `newBufferWithLength:` time or lazily promoted on first command encoding (`GARNET_MANAGED_ADAPTIVE=1`).

### Decision
Default `adaptive_enabled = false` (eager creation-time VRAM promotion within headroom) on Full-BAR non-WindowServer GPUs with sufficient VRAM headroom. Retain 85%/70% hysteresis idle shadow-demotion, retain lazy adaptive default on Small-BAR or low-headroom GPUs, and preserve `GARNET_MANAGED_ADAPTIVE=1/0` overrides.

### Alternatives Considered
- **Lazy adaptive promotion by default (`GARNET_MANAGED_ADAPTIVE=1`)**:
  - Rejected as Full-BAR default: live RX 9060 XT multi-workload compute A/B proved eager creation outperformed lazy adaptive by `+1,000–2,000` points across every subtest because lazy promotion moved `vkCreateBuffer`/`vkAllocateMemory`/`gem_va`/copy into timed loops and left render/blit read-only Managed buffers in GTT. `garnet_perf_bench` showed zero regression (`509.48 GB/s` compute, `339.01 GB/s` blit).

### Consequences
- Slightly higher initial VRAM footprint for unused large Managed allocations on Full-BAR GPUs, bounded by VRAM headroom checks and 85%/70% hysteresis idle demotion.

---

## 4. Keep Direct `'GRNT'` MES 12.1 UMQ Submission Over Kernel `IOAccelCommandQueue`

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/amd/mes_umq.cpp`, `src/garnet-metal/core/gm_timeline_sync.{h,c}`), `mesa` (`src/amd/darwin/`)

### Context
Apple's `AMDRadeonX6000` routes all Metal submissions through `IOAccelCommandQueue::submit_command_buffers`, taking `IOGraphicsAccelerator2::lock_busy()`, iterating `IOAccelShared2::lookupResource`, and dispatching through `IOAccelEventMachineFast2`.

### Decision
Retain Garnet's direct `'GRNT'` MES 12.1 UMQ (`RDNA4N_SEL_UMQ_CREATE` + BAR2 Page >= 1 doorbell), per-session read-only seqno page (`0x80000001`), timeline syncobjs (`RDNA4N_SEL_SUBMIT_TIMELINE`), and RADV GFX12 L2 writeback/idle optimizations.

### Consequences
- Sustains `~3.9 µs` submit P50 and outperforms KCQ in live GPU compute suites (`-21` EOPs per run), while reserving `IOAcceleratorFamily2` integration strictly for subsystems where native macOS integration wins (surfaces, display pipes, `IOReport` statistics, OpenGL).

---

## 5. Hardware Ray Tracing (GFX12 BVH8 + RT-MLAS + `GARNET_RT_PIPELINE`) Scope

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet-metal/core/gm_vk_device.c`, `garnet_compute_pipelines.m`, `garnet_rt_*.m`)

### Context
GFX12 provides hardware `image_bvh8_intersect_ray` / `image_bvh_dual_intersect_ray` and `VK_AMDX_multi_level_acceleration_structure` (RT-MLAS), alongside optional `GARNET_RT_PIPELINE` (`VK_KHR_ray_tracing_pipeline`).

### Decision
- Keep GFX12 hardware BVH8 and `VK_AMDX_multi_level_acceleration_structure` enabled by default for non-WindowServer Metal ray tracing (`MTLAccelerationStructure` / `raytracing::intersector`).
- Keep `GARNET_RT_PIPELINE` opt-in until benchmarked on heavy multi-IFT workloads (e.g., Blender Cycles MetalRT); simple triangle-only `ray_query` shaders stay faster without SBT indirection.
- Document explicitly that software compute BVH2 workloads do not invoke Metal acceleration structures and therefore gain zero direct benefit from RT-MLAS or `GARNET_RT_PIPELINE`.

---

## Change Log
- `2026-12-10`: Initial functional-domain consolidation from live RX 9060 XT measurements and Mesa/Garnet commits (`d38f592a5a5`, `c1591f39be7`, `1f78b9703f3`, `af0cdaa246a`, `baf78041`).
