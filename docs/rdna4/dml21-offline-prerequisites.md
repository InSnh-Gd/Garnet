# DCN 4.01 DML2.1: integer soft-float kernel solver and verification

`Garnet.kext` links the 15 DCN 4.01 DML2.1 C translation units from Linux `9437ee8b6cf607e883b36e44bd755968daaebd48`, the integer/pointer adapter (`dcn41_dml21_adapter.cpp`), the bridge and SoC helpers (`dcn41_dml21_bridge.cpp`, `dcn41_dml21_soc.cpp`), and a minimal pure-C IEEE-754 soft-float runtime vendored from LLVM `compiler-rt/lib/builtins/` (`llvmorg-21.1.8`, `Apache-2.0 WITH LLVM-exception`). See the [DML2.1 import notes](../../src/garnet/src/dcn/dml21/README.md) and [soft-float notes](../../src/garnet/src/dcn/softfloat/README.md) for provenance and build details.

## Why integer soft-float instead of kernel hardware FPU

On Darwin x86_64, XNU manages extended processor state (`CR0.TS`, `#NM`, `xrstor64`/`xsetbv`) during context switches and exports no KPI API for kexts to acquire hardware FPU ownership. Using a driver lock or `fxsave64` cannot establish XNU xstate ownership.

Compiling the DML2.1 units, adapter, and vendored `compiler-rt` soft-float builtins with `-msoft-float -mno-sse -mno-mmx -mno-80387 -mno-avx -mno-red-zone -fno-jump-tables -ffp-contract=off -fvisibility=hidden -Wframe-larger-than=3072 -Werror=frame-larger-than` passes all `float`/`double` values in integer GPRs and emits **zero** x87/MMX/SSE/AVX instructions and **zero** negative-RSP red-zone accesses. All internal soft-float and DML2.1 symbols remain hidden (`-fvisibility=hidden`) with zero exported `___*df*`/`___*sf*` symbols in `Garnet.kext`.

## Kernel runtime contract (`rdna4dml::solve`)

- Refuses interrupt context (`ml_at_interrupt_context()` returns fail-closed `false`).
- Serializes solver calls under a dedicated non-IRQ `IOLock` so at most one heap workspace/instance pair (~1.84 MiB total: `dml21WorkspaceBytes()` + `dml21InstanceBytes()`) is live at once.
- Allocates and zeroes both contexts on the heap via `IOMalloc`/`IOFree` (never on the 16 KiB XNU kernel stack) and fails closed with a zeroed `Result` on allocation or validation failure.

## Verification

- **Host reference & soft-float oracle check**: `make -C src/garnet/tests all` builds and runs `dcn41_dml21_test` (hard-float), `dcn41_dml21_softfloat_test` (the 15 DML2.1 C units + adapter + vendored `src/garnet/src/dcn/softfloat/` compiled with integer soft-float ABI on x86_64), and `dcn41_dml21_soc_test` under ASan and UBSan. Both hard-float and soft-float builds match all 6 pinned Linux oracle vectors (4K60, 4K160 DSC, and simultaneous DP + HDMI across 32 MiB and 64 MiB MALL profiles) bit-for-bit. See the [reference recipe](../../src/garnet/tests/dml21-oracle/README.md).
- **Kernel FP, red-zone, and symbol audit**: `make -C src/garnet SIGN=0 all check-kernel-fp` verifies **0 FP/SIMD instructions** across every linked kernel object (including `DML21_OBJS` and `SOFTFLOAT_OBJS`) and the final linked `Garnet` Mach-O, **0 negative-RSP red-zone accesses**, and **0 exported soft-float symbols**. `make -C src/garnet check-dml21-kernel` additionally audits DML2.1 + soft-float object self-containment (only libkern `___bzero`/`_memcmp`/`_memcpy`/`_memset` externals).

The reference profiles model unscaled linear ARGB8888 surfaces and fixed clocks and latencies; live modeset callers must still supply a validated VFCT board snapshot, 7-clock PMFW table, and active display topology.
