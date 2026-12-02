#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Generate src/dcn41/dcn41_census.tsv from AMD DCN 4.1.0 register offsets."""

import re
import sys

sys.dont_write_bytecode = True

import dcn41lib as L

DMU_SEGS = (0x00000012, 0x000000c0, 0x000034c0, 0x00009000, 0x02403c00)

_OFF_RE = re.compile(r"^#define\s+reg([A-Za-z0-9_]+)\s+(0x[0-9a-fA-F]+|\d+)\b")
_BASE_RE = re.compile(r"^#define\s+reg([A-Za-z0-9_]+)_BASE_IDX\s+(\d+)\b")

FORBIDDEN_CLEAR_ON_READ = ("SW_DATA", "DC_I2C_DATA")

# 4-instance groups: (group, prefix, suffix, passes, note)
MULTI_ROWS = [
    ("otg", "OTG", "OTG_CONTROL", 1, "master enable, field OTG_MASTER_EN: which OTG is lit"),
    ("otg", "OTG", "OTG_H_TOTAL", 1, "h_total - 1; compare with dcn41_modes.h"),
    ("otg", "OTG", "OTG_H_BLANK_START_END", 1, "blank start/end"),
    ("otg", "OTG", "OTG_H_SYNC_A", 1, "sync start/end"),
    ("otg", "OTG", "OTG_H_SYNC_A_CNTL", 1, "sync polarity"),
    ("otg", "OTG", "OTG_V_TOTAL", 1, "v_total - 1"),
    ("otg", "OTG", "OTG_V_BLANK_START_END", 1, "blank start/end"),
    ("otg", "OTG", "OTG_V_SYNC_A", 1, "sync start/end"),
    ("otg", "OTG", "OTG_V_SYNC_A_CNTL", 1, "sync polarity"),
    ("otg", "OTG", "OTG_STATUS", 2, "V_ACTIVE_DISP / vblank now: moves if the OTG runs"),
    ("otg", "OTG", "OTG_STATUS_POSITION", 2, "vertical/horizontal count: must move between passes"),
    ("otg", "OTG", "OTG_STATUS_FRAME_COUNT", 2, "frame count: +600 in 10 s at 60 Hz"),
    ("otg", "OTG", "OTG_VSTARTUP_PARAM", 1, "VSTARTUP_START: the GOP's DML answer for the lit mode"),
    ("otg", "OTG", "OTG_VUPDATE_PARAM", 1, "VUPDATE offset and width; width 0 would break the flip latch"),
    ("otg", "OTG", "OTG_VREADY_PARAM", 1, "VREADY offset"),
    ("otg", "OTG", "OTG_GLOBAL_SYNC_STATUS", 1, "the interrupt enables/status our dcn41_irq writes"),
    ("otg", "OTG", "OTG_MASTER_UPDATE_LOCK", 1, "must read UPDATE_LOCK 0 before flips"),
    ("otg", "OTG", "OTG_VERTICAL_INTERRUPT0_CONTROL", 1, "VLINE0 arming left by the GOP"),
    ("otg", "OTG", "OTG_VERTICAL_INTERRUPT1_CONTROL", 1, "VLINE1"),
    ("otg", "OTG", "OTG_VERTICAL_INTERRUPT2_CONTROL", 1, "VLINE2"),
    ("otg", "OTG", "OTG_CRC_CNTL", 1, "is CRC already on"),
    ("hubp", "HUBP", "DCHUBP_CNTL", 1, "HUBP enable/blank: pairs a HUBP with the lit OTG"),
    ("hubp", "HUBPREQ", "DCSURF_PRIMARY_SURFACE_ADDRESS", 1, "the console's scanout address, low dword"),
    ("hubp", "HUBPREQ", "DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 1, "high dword"),
    ("hubp", "HUBPREQ", "DCSURF_SURFACE_EARLIEST_INUSE", 1, "what the hardware is actually fetching"),
    ("hubp", "HUBPREQ", "DCSURF_SURFACE_EARLIEST_INUSE_HIGH", 1, "high dword"),
    ("hubp", "HUBPREQ", "DCSURF_FLIP_CONTROL", 1, "SURFACE_UPDATE_PENDING and the flip mode bits"),
    ("hubp", "HUBP", "DCSURF_SURFACE_CONFIG", 1, "pixel format of the console surface"),
    ("dig", "DIG", "DIG_FE_CNTL", 1, "stream encoder mode; which DIG carries a stream"),
    ("dig", "DIG", "DIG_BE_CLK_CNTL", 1, "link encoder clock enable and source"),
    ("dig", "DIG", "DIG_BE_EN_CNTL", 1, "DIG_BE_ENABLE: 0 on dormant path"),
    ("dig", "DIG", "HDMI_CONTROL", 1, "HDMI vs DVI, deep colour"),
    ("dig", "DIG", "TMDS_CTL_BITS", 1, "TMDS control bits"),
    ("dig", "DIG", "TMDS_CNTL", 1, "TMDS pixel encoding"),
    ("dp", "DP", "DP_VID_STREAM_CNTL", 1, "DP_VID_STREAM_ENABLE and its status bit"),
    ("dp", "DP", "DP_LINK_CNTL", 1, "link training state left by the GOP"),
    ("dp", "DP", "DP_CONFIG", 1, "lane count / config"),
]

MISC_ROWS = [
    ("misc", "DC_GPIO_HPD_Y", 1, "which connectors have a sink attached (HPD level)"),
    ("misc", "DC_GPIO_HPD_EN", 1, "HPD enables"),
    ("misc", "DCCG_GATE_DISABLE_CNTL", 1, "which display clocks are ungated"),
    ("misc", "OTG0_PIXEL_RATE_CNTL", 1, "pixel rate source and divider, OTG0 (base 1)"),
    ("misc", "OTG1_PIXEL_RATE_CNTL", 1, "OTG1"),
    ("misc", "OTG2_PIXEL_RATE_CNTL", 1, "OTG2"),
    ("misc", "OTG3_PIXEL_RATE_CNTL", 1, "OTG3"),
]

# 27 read-only DMUB probe registers; verified against both dcn_4_1_0_offset.h and src/dcn41/dcn41_regs.h
DMUB_PROBE_ROWS = [
    ("DMCUB_CNTL", "DMCUB_ENABLE: expect 1"),
    ("DMCUB_CNTL2", "DMCUB_SOFT_RESET: expect 0"),
    ("DMCUB_SEC_CNTL", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_SCRATCH0", "boot status: bits 0 (dal_fw) and 1 (mailbox_rdy) expected set"),
    ("DMCUB_SCRATCH7", "GPINT return data"),
    ("DMCUB_SCRATCH14", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_SCRATCH15", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_GPINT_DATAIN1", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_INBOX1_BASE_ADDRESS", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_INBOX1_SIZE", "ring size; expect a multiple of 64"),
    ("DMCUB_INBOX1_WPTR", "expect == RPTR (idle) and a multiple of 64"),
    ("DMCUB_INBOX1_RPTR", "expect == WPTR"),
    ("DMCUB_OUTBOX1_BASE_ADDRESS", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_OUTBOX1_SIZE", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_OUTBOX1_WPTR", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_OUTBOX1_RPTR", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_REGION3_CW4_OFFSET", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_REGION3_CW4_OFFSET_HIGH", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_REGION3_CW4_BASE_ADDRESS", "0x64000000 if the ring maps through CW4"),
    ("DMCUB_REGION3_CW4_TOP_ADDRESS", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_REGION4_OFFSET", "REGION4 mapping, the alternative"),
    ("DMCUB_REGION4_OFFSET_HIGH", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DMCUB_REGION4_TOP_ADDRESS", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DCN_VM_FB_LOCATION_BASE", "scanout buffer must sit inside BASE..TOP"),
    ("DCN_VM_FB_LOCATION_TOP", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
    ("DCN_VM_FB_OFFSET", "DMUB probe input (src/dcn41/dcn41_dmub.c)"),
]


def parse_offsets(path):
    offsets = {}
    bases = {}
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            m = _BASE_RE.match(line)
            if m:
                bases[m.group(1)] = int(m.group(2), 10)
                continue
            m = _OFF_RE.match(line)
            if m:
                offsets[m.group(1)] = int(m.group(2), 0)
    return offsets, bases


def render_tsv(offsets, bases, regs_h_text):
    rows = []
    for group, prefix, suffix, passes, note in MULTI_ROWS:
        for inst in range(4):
            reg_name = f"{prefix}{inst}_{suffix}"
            row_note = note if inst == 0 else f"{note} (instance {inst})"
            rows.append((group, reg_name, passes, row_note))

    for group, reg_name, passes, note in MISC_ROWS:
        rows.append((group, reg_name, passes, note))

    for reg_name, note in DMUB_PROBE_ROWS:
        macro = f"#define DCN41_{reg_name} "
        if macro not in regs_h_text:
            raise SystemExit(f"gen_census: DMUB probe register {reg_name} missing from dcn41_regs.h")
        rows.append(("dmub", reg_name, 1, note))

    out = [
        "# Read-only register census, generated by tools/dcn41/gen_census.py from dcn_4_1_0_offset.h",
        "# absolute = seg[base_idx] + offset, seg = " + " ".join(f"0x{s:x}" for s in DMU_SEGS),
        "# passes = how many times to read it (2 = twice, 10 s apart)",
        "# READ ONLY. Nothing here clears on read: AUX SW_DATA and DC_I2C_DATA are excluded on purpose.",
        "group\tregister\toffset\tbase_idx\tabsolute\tpasses\tnote",
    ]
    for group, reg_name, passes, note in rows:
        if any(bad in reg_name for bad in FORBIDDEN_CLEAR_ON_READ):
            raise SystemExit(f"gen_census: forbidden clear-on-read register {reg_name}")
        if reg_name not in offsets or reg_name not in bases:
            raise SystemExit(f"gen_census: missing offset/BASE_IDX for reg{reg_name}")
        off = offsets[reg_name]
        bidx = bases[reg_name]
        abs_addr = DMU_SEGS[bidx] + off
        out.append(f"{group}\t{reg_name}\t0x{off:04x}\t{bidx}\t0x{abs_addr:08x}\t{passes}\t{note}")

    return "\n".join(out) + "\n"


def main(argv):
    check_mode = "--check" in argv[1:]
    L.need_linux()
    regs_h = L.SRC / "dcn41_regs.h"
    if not regs_h.is_file():
        raise SystemExit(f"gen_census: missing {regs_h}")

    offsets, bases = parse_offsets(L.OFFSET_H)
    rendered = render_tsv(offsets, bases, regs_h.read_text(encoding="utf-8"))
    out_path = L.SRC / "dcn41_census.tsv"

    if check_mode:
        if not out_path.is_file() or out_path.read_text(encoding="utf-8") != rendered:
            sys.stderr.write(f"gen_census: {out_path} is out of date\n")
            return 1
        return 0

    out_path.write_text(rendered, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
