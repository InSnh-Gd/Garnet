#!/usr/bin/env python3
"""Extract the production MES startup and queue ownership configuration."""
from pathlib import Path
import sys

source = Path(sys.argv[2]).read_text()
reg_begin = source.index("inline uint32_t mes_reg(")
reg_end = source.index("\n}\n", reg_begin) + 3
en_begin = source.index("kern_return_t mes_enable(")
en_end = source.index("\nkern_return_t mes_kiq_setting(", en_begin)
begin = source.index("    MESSetHwResourcesInput in{};", source.index("mes_init_full(DeviceContext"))
end = source.index("    for (uint32_t i = 0; i < kMES_PriorityLevels;", begin)
Path(sys.argv[1]).write_text(
    source[reg_begin:reg_end] + "\n" +
    source[en_begin:en_end] + "\n" +
    "MESSetHwResourcesInput queue_resources() {\n" + source[begin:end] +
    "    return in;\n}\n")
