#!/usr/bin/env python3
"""Extract GMC allocation and default-address programming for host execution."""
from pathlib import Path
import sys

source = Path(sys.argv[2]).read_text()
begin = source.index("constexpr uint64_t kGMCGartPTVRAMOffset")
end = source.index("// PDE/PTE bit layout", begin)
parts = [source[begin:end]]
for marker in ("static __attribute__((noinline)) bool tlb83_request_and_wait(",
               "kern_return_t\ngmc_alloc_resources(",
               "void\ngmc_release_resources(",
               "static kern_return_t\ngmc_pdb0_compute_geometry(",
               "static void\nhub_init_system_aperture_regs(",
               "static kern_return_t flush_mmhub(",
               "kern_return_t\ngmc_flush_gpu_tlb_mask_awake(",
               "kern_return_t\ngmc_flush_gpu_tlb_awake("):
    begin = source.index(marker)
    end = source.index("\n}\n", begin) + 3
    parts.append(source[begin:end])
Path(sys.argv[1]).write_text("\n".join(parts))
