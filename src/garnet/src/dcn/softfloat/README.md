# Pure-C IEEE-754 Soft-Float Runtime (LLVM `compiler-rt`)

Minimal pure-C single- and double-precision IEEE-754 soft-float builtins vendored from LLVM `compiler-rt/lib/builtins/` so DCN 4.01 DML2.1 runs in `Garnet.kext` with zero x87/MMX/SSE/AVX registers or XNU extended-state ownership dependencies.

## Provenance & License

- **Upstream repository**: `https://github.com/llvm/llvm-project`
- **Upstream tag / commit**: `llvmorg-21.1.8` (`2078da43e25a4623cab2d0d60decddf709aaea28`)
- **Subtree (`compiler-rt/lib/builtins`) tree ID**: `d40d30131dbdeadb912784e774bda23adf4d63d8`
- **License**: `Apache-2.0 WITH LLVM-exception` (see `third-party/THIRD-PARTY-LICENSES.txt`)

## Contents

29 C translation units (`sources.mk`) and 19 internal headers/templates covering IEEE-754 binary32 (`float`) and binary64 (`double`) add, subtract, multiply, divide, compare, extend/truncate, signed/unsigned 32- and 64-bit integer conversions, and `fp_mode.c` (default IEEE-754 round-to-nearest ties-to-even, `CRT_FE_TONEAREST`).

## Build Requirements

- Compile with `-msoft-float -mno-sse -mno-mmx -mno-80387 -mno-avx -mno-red-zone -fno-jump-tables -fvisibility=hidden -D__SOFTFP__ -DVISIBILITY_HIDDEN`.
- `-D__SOFTFP__` is mandatory on x86_64 so `fix*di.c` and `float*didf.c` select their pure-integer implementations instead of hardware-FP fallbacks.
- `-fvisibility=hidden` ensures no `___*df*`, `___*sf*`, or `___fe_*` symbols are exported from `Garnet.kext`.

## Modifications from Upstream

1. `int_lib.h`: under `defined(__APPLE__) && defined(KERNEL)`, include `<machine/limits.h>`, `<stdbool.h>`, and `<stdint.h>` instead of `<float.h>` and `<limits.h>` (which are absent from MacKernelSDK under `-nostdinc`); make `COMPILER_RT_ALIAS` empty on `__APPLE__`.
2. `fp_lib.h`: under `defined(__APPLE__) && defined(KERNEL)`, include `<machine/limits.h>` instead of `<limits.h>`.
3. `comparedf2.c` and `comparesf2.c`: emit pure-C `COMPILER_RT_ABI CMP_RESULT` Mach-O wrappers (`__eqdf2`/`__ltdf2`/`__nedf2`/`__gtdf2` and single-precision counterparts) under `defined(__APPLE__)` instead of inline assembly `.globl` aliases.
