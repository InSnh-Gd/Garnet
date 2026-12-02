#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Generate src/dcn41/dcn41_allow_ranges.h with a 4-part safety audit."""

import re
import sys

sys.dont_write_bytecode = True

import dcn41lib as L

DMU_SEGS = (0x00000012, 0x000000c0, 0x000034c0, 0x00009000, 0x02403c00)
BAR5_DWORDS = 0x40000
MERGE_GAP = 0x40

HARD_DENY = (
    (
        0x00000000,
        0x000000ff,
        "the low BAR5 page: MM_INDEX/MM_DATA/MM_INDEX_HI (0x0/0x1/0x6) and NBIO's "
        "BIF_BX1_PCIE_INDEX2/DATA2 (0xe/0xf), RSMU_INDEX/DATA (0x14/0x15) and "
        "BIF_BX0_PCIE_INDEX/DATA (0x20/0x21) - indirect windows into all of SMN",
    ),
    (
        0x000052ef,
        0x000052ef,
        "ODM_MEM_PWR_CTRL2 (DMU seg2 + 0x1e2f): Navi 44 (RX 9060 XT) hardware freeze / device lost from bus hazard",
    ),
)

DENY_BLOCKS = (
    (
        0x00016000,
        0x000163ff,
        "MP1/SMU (hwId 1 v14.0.3 segs 0x16000, 0x16200): the SMU message mailbox "
        "regMP1_SMN_C2PMSG_66/82/90 lives at 0x16282/0x16292/0x1629a - power, voltage, "
        "clock limits and DPM tables are all behind it",
    ),
    (
        0x0001ce00,
        0x0001cfff,
        "MP0/PSP (hwId 255 v14.0.3 segment 2): firmware load and the ROM path",
    ),
    (
        0x00dc0000,
        0x00e7ffff,
        "MP0/MP1 upper segments 0xdc0000/0xe00000/0xe40000",
    ),
    (
        0x02458000,
        0x024587ff,
        "hwId 293/273 v1.0.x (0x2458000/0x2458400): SMUIO-class blocks",
    ),
)

NON_DMU_BASES = (
    0x00000000,
    0x00002000,
    0x00016000,
    0x00016200,
    0x0001ce00,
    0x00dc0000,
    0x00e00000,
    0x00e40000,
    0x02458000,
)

_OFF_RE = re.compile(r"^#define\s+reg([A-Za-z0-9_]+)\s+(0x[0-9a-fA-F]+|\d+)\b")
_BASE_RE = re.compile(r"^#define\s+reg([A-Za-z0-9_]+)_BASE_IDX\s+(\d+)\b")
_REGS_H_HEX_RE = re.compile(r"0x([0-9a-fA-F]{4})u")


def _in_ranges(addr, ranges):
    return any(lo <= addr <= hi for lo, hi, *_ in ranges)


def _overlaps(a_lo, a_hi, b_lo, b_hi):
    return a_lo <= b_hi and b_lo <= a_hi


def _block_prefix(reg_name):
    return reg_name.split("_", 1)[0]


def collect_ranges(offset_h):
    offsets = {}
    bases = {}
    with open(offset_h, "r", encoding="utf-8") as fh:
        for line in fh:
            m = _BASE_RE.match(line)
            if m:
                bases[m.group(1)] = int(m.group(2), 10)
                continue
            m = _OFF_RE.match(line)
            if m:
                offsets[m.group(1)] = int(m.group(2), 0)

    admitted = []
    for name, off in offsets.items():
        bidx = bases.get(name)
        if bidx not in (1, 2, 3):
            continue
        if name.startswith("AZ"):
            continue
        abs_addr = DMU_SEGS[bidx] + off
        if abs_addr >= BAR5_DWORDS or _in_ranges(abs_addr, HARD_DENY):
            continue
        admitted.append((abs_addr, bidx, off, name))

    admitted.sort(key=lambda item: (item[0], item[1], item[3]))
    if not admitted:
        raise SystemExit("gen_allow: no admitted registers parsed")

    merged = []
    for abs_addr, bidx, off, name in admitted:
        blk = _block_prefix(name)
        if not merged:
            merged.append([abs_addr, abs_addr, bidx, off, off, [name], [blk]])
            continue
        cur = merged[-1]
        can_merge = (
            cur[2] == bidx
            and (abs_addr - cur[1]) <= MERGE_GAP
            and not any(_overlaps(cur[1], abs_addr, hd_lo, hd_hi) for hd_lo, hd_hi, _ in HARD_DENY)
        )
        if can_merge:
            cur[1] = abs_addr
            cur[4] = off
            cur[5].append(name)
            cur[6].append(blk)
        else:
            merged.append([abs_addr, abs_addr, bidx, off, off, [name], [blk]])

    return merged


def collect_regs_h_addresses(regs_h):
    """Extract all seg2 addresses that src/dcn41/dcn41_regs.h can generate."""
    addrs = set()
    for line in regs_h.read_text(encoding="utf-8").splitlines():
        if not line.startswith("#define DCN41_"):
            continue
        if "_MASK" in line or "__SHIFT" in line or "MAX_OFFSET" in line or "USED_MASK" in line:
            continue
        for match in _REGS_H_HEX_RE.finditer(line):
            addrs.add(DMU_SEGS[2] + int(match.group(1), 16))
    return sorted(addrs)


def audit_ranges(merged, regs_addrs):
    prev_hi = -1
    for lo, hi, bidx, *_ in merged:
        if not (0x100 <= lo <= hi < BAR5_DWORDS) or lo <= prev_hi:
            raise SystemExit(f"gen_allow: range order/bounds audit failed at 0x{lo:x}..0x{hi:x}")
        if bidx not in (1, 2, 3):
            raise SystemExit(f"gen_allow: disallowed BASE_IDX {bidx}")
        prev_hi = hi

        for hd_lo, hd_hi, _ in HARD_DENY + DENY_BLOCKS:
            if _overlaps(lo, hi, hd_lo, hd_hi):
                raise SystemExit(
                    f"gen_allow: range 0x{lo:x}..0x{hi:x} intersects denied 0x{hd_lo:x}..0x{hd_hi:x}"
                )
        for bad_base in NON_DMU_BASES:
            if lo <= bad_base <= hi:
                raise SystemExit(
                    f"gen_allow: range 0x{lo:x}..0x{hi:x} contains non-DMU base 0x{bad_base:x}"
                )

    for addr in regs_addrs:
        if not any(lo <= addr <= hi for lo, hi, *_ in merged):
            raise SystemExit(f"gen_allow: dcn41_regs.h address 0x{addr:08x} not covered by allowlist")


def render_header(merged, regs_count):
    total_dwords = sum((r[1] - r[0] + 1) for r in merged)
    lines = [
        "/* dcn41_allow_ranges.h - GENERATED by tools/dcn41/gen_allow.py; do not edit (regenerate, then --check).",
        " *",
        " * The DCN 4.1 DISPLAY write allowlist, as absolute BAR5 dword ranges. Absolute = seg[BASE_IDX] + offset",
        " * with the DMU segment bases this card's own IP discovery table reports:",
        " *   " + " ".join(f"0x{s:08x}" for s in DMU_SEGS),
        " * (IP discovery hwId 271 inst 0 v4.1.0). Offsets and BASE_IDX come",
        f" * from Linux {L.LINUX_COMMIT} dcn_4_1_0_offset.h; offsets inside one segment are merged into a range when",
        f" * they are at most 0x{MERGE_GAP:x} dwords apart, so a range is a stretch of the display block, not a segment.",
        " *",
        " * Segments 0 and 4 are DENIED and appear nowhere below: segment 0 (base 0x12) holds only Azalia audio",
        " * registers and its absolute span 0x12..0x5f overlaps NBIO's indirect SMN windows at 0x14/0x15 and",
        " * 0x20/0x21, which reach the SMU, SMUIO, THM and the SPI ROM; segment 4 (0x2403c00) addresses no DCN",
        " * register and lies outside BAR5 entirely.",
        " *",
        f" * {len(merged)} ranges, {total_dwords} dwords ({total_dwords * 4} bytes) writable in total, out of a {BAR5_DWORDS}-dword BAR5.",
        f" * Coverage check: all {regs_count} register addresses src/dcn41/dcn41_regs.h can form fall inside a range.",
        " */",
        "#ifndef RDNA4_DCN41_ALLOW_RANGES_H",
        "#define RDNA4_DCN41_ALLOW_RANGES_H",
        "",
        "#include <stdint.h>",
        "",
        "struct dcn41_allow_range {",
        "    uint32_t abs_lo;      /* first writable absolute BAR5 dword, inclusive */",
        "    uint32_t abs_hi;      /* last writable absolute BAR5 dword, inclusive  */",
        "    uint8_t base_idx;     /* DCN segment this range came from              */",
        "    const char *name;     /* the hardware block(s) it covers               */",
        "};",
        "",
        "struct dcn41_deny_range {",
        "    uint32_t abs_lo;",
        "    uint32_t abs_hi;",
        "    const char *why;",
        "};",
        "",
        f"#define DCN41_ALLOW_RANGE_COUNT {len(merged)}u",
        f"#define DCN41_ALLOW_TOTAL_DWORDS {total_dwords}u",
        f"#define DCN41_ALLOW_BAR5_DWORDS {BAR5_DWORDS}u",
        "",
        "/* Checked before the allow table. Indirect windows bypass address checks.",
        " * Accessing ODM_MEM_PWR_CTRL2 (DMU seg2 + 0x1e2f, abs 0x000052ef) freezes the bus on Navi 44. */",
        f"#define DCN41_HARD_DENY_COUNT {len(HARD_DENY)}u",
        "static const struct dcn41_deny_range dcn41_hard_deny[DCN41_HARD_DENY_COUNT] = {",
    ]
    for lo, hi, why in HARD_DENY:
        lines.append(f'    {{ 0x{lo:08x}u, 0x{hi:08x}u, "{why}" }},')
    lines += [
        "};",
        "",
        "/* Checked SECOND. None of these intersects an allowed range (gen_allow.py asserts it); they are named",
        " * so a refusal says WHICH block was aimed at, and so the host test has real addresses to fire at. */",
        f"#define DCN41_DENY_BLOCK_COUNT {len(DENY_BLOCKS)}u",
        "static const struct dcn41_deny_range dcn41_deny_blocks[DCN41_DENY_BLOCK_COUNT] = {",
    ]
    for lo, hi, why in DENY_BLOCKS:
        lines.append(f'    {{ 0x{lo:08x}u, 0x{hi:08x}u, "{why}" }},')
    lines += [
        "};",
        "",
        "/* Checked LAST, and only these make a write legal. Sorted by abs_lo, disjoint. */",
        "static const struct dcn41_allow_range dcn41_allow_ranges[DCN41_ALLOW_RANGE_COUNT] = {",
    ]
    for lo, hi, bidx, off_lo, off_hi, names, blks in merged:
        uniq_blks = list(dict.fromkeys(blks))
        label = uniq_blks[0] if len(uniq_blks) == 1 else f"{blks[0]}..{blks[-1]}"
        lines.append(
            f'    {{ 0x{lo:08x}u, 0x{hi:08x}u, {bidx}u, "{label}" }},  '
            f"/* seg{bidx} + 0x{off_lo:05x}..0x{off_hi:05x}, {len(names)} regs in {len(uniq_blks)} block(s) */"
        )
    lines += [
        "};",
        "",
        "/* The segment bases the table above was generated for. dcn41_allow_init refuses any other set:",
        " * an allowlist of absolute addresses means nothing if the bases moved. */",
        "static const uint32_t dcn41_allow_expected_segs[5] = {",
        "    " + ", ".join(f"0x{s:08x}u" for s in DMU_SEGS),
        "};",
        "",
        "#endif /* RDNA4_DCN41_ALLOW_RANGES_H */",
    ]
    return "\n".join(lines) + "\n"


def main(argv):
    check_mode = "--check" in argv[1:]
    L.need_linux()
    regs_h = L.SRC / "dcn41_regs.h"
    if not regs_h.is_file():
        raise SystemExit(f"gen_allow: missing {regs_h}")

    merged = collect_ranges(L.OFFSET_H)
    regs_addrs = collect_regs_h_addresses(regs_h)
    audit_ranges(merged, regs_addrs)
    rendered = render_header(merged, len(regs_addrs))
    out_path = L.SRC / "dcn41_allow_ranges.h"

    if check_mode:
        if not out_path.is_file() or out_path.read_text(encoding="utf-8") != rendered:
            sys.stderr.write(f"gen_allow: {out_path} is out of date\n")
            return 1
        return 0

    out_path.write_text(rendered, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
