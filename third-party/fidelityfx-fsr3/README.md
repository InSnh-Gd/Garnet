# FidelityFX FSR 3.1 shaders

Use a local checkout or safely extracted archive of the FidelityFX SDK commit
in `NOTICE`. The builder copies and verifies the files in `SOURCE-SHA256SUMS`
for GLSL or `HLSL-SOURCE-SHA256SUMS` for HLSL before compiling. It does not
download or ship SDK sources or generated SPIR-V.

```sh
bash third-party/fidelityfx-fsr3/build-shaders.sh "$SDK_SOURCE" "$OUT_DIR"
bash third-party/fidelityfx-fsr3/build-shaders.sh --hlsl "$SDK_SOURCE" "$HLSL_OUT_DIR"
```

Have `shasum`, `spirv-val`, and the selected compiler on `PATH`: `glslangValidator`
for GLSL or `dxc` with SPIR-V support for HLSL. The reference builds used glslang
16.6.0, DXC 1.10, and SPIRV-Tools v2026.4. Each output directory must be new,
outside the SDK tree, and have an existing parent. Treat output as complete
only when the builder succeeds and writes `SHA256SUMS`. On failure, discard
the partial output before retrying.

Each mode emits and validates Vulkan 1.3 SPIR-V. Outputs are grouped by effect, named
`<pass>.half<0-or-1>.<option-bits>.spv`. The bits use the order in the pinned
effect's `*_PERMUTATION_ARGS` (leftmost is the first option). The build covers
1,280 upscaler, 28 optical-flow, and 176 frame-interpolation configurations.
GLSL uses the SDK's Vulkan sources with entry point `main`. HLSL uses the
SDK's DX12 sources with entry point `CS` and profile `cs_6_2`; half variants
enable native 16-bit types. In HLSL output, set 0 bindings use the register
index plus 0 for SRVs, 64 for UAVs, 128 for constant buffers, or 192 for
samplers. These modules are not interchangeable with the GLSL output. Neither
mode fixes a subgroup size at compile time; Vulkan selects it at pipeline creation.

After verifying the pinned HLSL sources, the builder adds Vulkan image format
attributes to selected storage textures in its temporary source tree. The
attributes match SDK internal textures and `RGBA16Float` application output;
they do not change the algorithm or the integer format used by depth atomics.
Use `make -C src/garnet-fx/tests hlsl-check HLSL_SHADERS="$HLSL_OUT_DIR"` with
`spirv-dis` on `PATH` to check output hashes, validate the modules for Vulkan 1.4,
and inspect representative compiled bindings and formats.

## SDK host library and bridge fixture

Build the SDK host algorithms from the same pinned source tree. The script
copies the files listed in `HOST-SOURCE-SHA256SUMS`, verifies the copies, and
compiles the upscaling, optical-flow, and interpolation host algorithms.
It uses the platform's native `wchar_t` and enlarges the two opaque context
buffers that exceed the SDK's Windows-sized allocation. The frame-pair patch
lets the caller supply the previous color directly. Link the library and
include the headers from the same output directory.

```sh
bash third-party/fidelityfx-fsr3/build-host.sh "$SDK_SOURCE/sdk" "$FFX_HOST_DIR"
make -C src/garnet-fx/tests BUILD="$BUILD" FFX_SDK="$SDK_SOURCE/sdk" \
  FFX_HOST_DIR="$FFX_HOST_DIR" HLSL_SHADERS="$HLSL_OUT_DIR" \
  hlsl-check hlsl-reflect hlsl-sdk-bindings hlsl-effects
```

The `hlsl-effects` target uses a Vulkan 1.4 ICD and defaults to the upscaler
oracle. Run with `FSR3_EFFECT_MODE=framegen` on a device that supports full
32- or 64-lane compute subgroups to check the moving-frame midpoint. The
target prints the hashes of the modules it dispatches.

To build the macOS bundle with the FSR runtime, set `GARNET_FFX_SDK` to
`$SDK_SOURCE/sdk` and `GARNET_FSR3_SHADERS` to `$HLSL_OUT_DIR` when running
`src/garnet-metal/build.sh`. The build validates and stages the packaged
modules and compiles their hashes into the runtime. Set
`GARNET_METALFX_BACKEND=fsr3` in the application to select the FSR factories.

For the macOS bridge fixture, use x86_64 objects and pass the Vulkan headers
directory as `VK_INCLUDE`. Build from a fresh `BUILD` directory when switching
architecture or compiler flags.

```sh
make -C src/garnet-fx/tests BUILD="$BUILD" FFX_SDK="$SDK_SOURCE/sdk" \
  CPPFLAGS="-I$VK_INCLUDE" CFLAGS='-std=c11 -O2 -Wall -Wextra -Werror -arch x86_64' hlsl-runtime
bash src/garnet-metal/tests/run-metal-test.sh --vk-inc "$VK_INCLUDE" --iokit --quartz \
  --link-archive "$BUILD/libgarnet-fsr3-dispatch.a" --build-only metalfx-bridge "$BUILD"
```
