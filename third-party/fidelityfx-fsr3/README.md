# FidelityFX FSR 3.1.6 shaders

Use a local checkout or extracted archive of the FidelityFX SDK revision in
`NOTICE` (`v2.4.0`, MIT FSR 3.1.6 upscaler and Frame Generation 3.1.6).
SDK 2.x ships HLSL sources only (GLSL sources were removed upstream). The
builder copies and verifies every file in `HLSL-SOURCE-SHA256SUMS` before
compiling, and never touches `signedbin/` or ships SDK sources or generated
SPIR-V in this repository.

```sh
bash third-party/fidelityfx-fsr3/build-shaders.sh --hlsl "$SDK_SOURCE" "$HLSL_OUT_DIR"
```

Have `shasum`, `dxc` (with SPIR-V support), and `spirv-val` on `PATH`. The
reference builds used DXC 1.10 and SPIRV-Tools v2026.4. Each output directory
must be new, outside the SDK tree, and have an existing parent. Treat output as
complete only when the builder succeeds and writes `SHA256SUMS`. On failure,
discard the partial output before retrying.

The build emits and validates Vulkan 1.3 SPIR-V grouped by effect as
`<pass>.half<0-or-1>.<option-bits>.spv` (plus `garnet/frame-ui.spv` for Vulkan
1.4). The bits match the fixed permutation order in `build-shaders.sh` and
`src/garnet-fx/garnet_fsr3_shaders.h` (leftmost is the first option). The build
covers 1,280 upscaler, 28 optical-flow, and 176 frame-interpolation modules
(1,485 total including `garnet/frame-ui.spv`). Every pass compiles from the
SDK's HLSL sources with entry point `CS` and profile `cs_6_2`; half variants
enable native 16-bit types. Set 0 bindings use the register index plus 0 for
SRVs, 64 for UAVs, 128 for constant buffers, or 192 for samplers. No subgroup
size is fixed at compile time; Vulkan selects it at pipeline creation.

After verifying the pinned HLSL sources, the builder adds Vulkan image format
attributes to selected storage textures in its temporary source tree. The
attributes match SDK internal textures and `RGBA16Float` application output;
they do not change the algorithm or the integer format used by depth atomics.
Use `make -C src/garnet-fx/tests hlsl-check HLSL_SHADERS="$HLSL_OUT_DIR"` with
`spirv-dis` on `PATH` to check output hashes, validate the modules for Vulkan
1.4, and inspect representative compiled bindings and formats.

## SDK host library and bridge fixture

Build the SDK host algorithms from the same pinned `Kits/FidelityFX` tree. The
script copies and verifies the files in `HOST-SOURCE-SHA256SUMS`, applies
`host-frame-pair.patch` so the caller can supply the previous color directly,
enlarges the two opaque context buffers that exceed Windows-sized allocations
with 32-bit `wchar_t`, and compiles `host-shims.cpp` so pipeline creation passes
`(effect, pass, permutation)` to Garnet's Vulkan backend instead of linking
prebuilt DXIL/SPIR-V blobs. Garnet reflects compiled SPIR-V compute modules
directly in `src/garnet-fx/garnet_fsr3_reflect.c` with no external
`SPIRV-Reflect` dependency. Link the library and include headers from the same
output directory.

```sh
bash third-party/fidelityfx-fsr3/build-host.sh "$SDK_SOURCE/Kits/FidelityFX" "$FFX_HOST_DIR"
make -C src/garnet-fx/tests BUILD="$BUILD" FFX_SDK="$SDK_SOURCE/Kits/FidelityFX" \
  FFX_HOST_DIR="$FFX_HOST_DIR" HLSL_SHADERS="$HLSL_OUT_DIR" \
  hlsl-check hlsl-reflect hlsl-sdk-bindings hlsl-effects
```

The `hlsl-effects` target uses a Vulkan 1.4 ICD and defaults to the upscaler
oracle. Run with `FSR3_EFFECT_MODE=framegen` on a device that supports full
32- or 64-lane compute subgroups to check the moving-frame midpoint. The target
prints the hashes of the modules it dispatches.

To build the macOS bundle with the FSR runtime, set `GARNET_FFX_SDK` to
`$SDK_SOURCE/Kits/FidelityFX` and `GARNET_FSR3_SHADERS` to `$HLSL_OUT_DIR` when
running `src/garnet-metal/build.sh`. The build validates and stages the packaged
modules and compiles their hashes into the runtime. Set
`GARNET_METALFX_BACKEND=fsr3` in the application to select the FSR factories.

For the macOS bridge fixture, use x86_64 objects and pass the Vulkan headers
directory as `VK_INCLUDE`. Build from a fresh `BUILD` directory when switching
architecture or compiler flags.

```sh
make -C src/garnet-fx/tests BUILD="$BUILD" FFX_SDK="$SDK_SOURCE/Kits/FidelityFX" \
  CPPFLAGS="-I$VK_INCLUDE" CFLAGS='-std=c11 -O2 -Wall -Wextra -Werror -arch x86_64' hlsl-runtime
bash src/garnet-metal/tests/run-metal-test.sh --vk-inc "$VK_INCLUDE" --iokit --quartz \
  --link-archive "$BUILD/libgarnet-fsr3-dispatch.a" --build-only metalfx-bridge "$BUILD"
```
