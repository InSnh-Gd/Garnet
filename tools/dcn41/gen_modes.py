#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Decode EDID DTDs and pure-integer CVT-RB timings to emit dcn41_modes.{h,tsv}."""

import re
import sys

sys.dont_write_bytecode = True

import dcn41lib as L

DP_RATES = (
    ("RBR", 0x06, 1620000),
    ("HBR", 0x0A, 2700000),
    ("HBR2", 0x14, 5400000),
    ("HBR3", 0x1E, 8100000),
)

HDMI_FRL_TIERS = (
    ("3G_3LANE", 9000000),
    ("6G_3LANE", 18000000),
    ("6G_4LANE", 24000000),
    ("8G_4LANE", 32000000),
    ("10G_4LANE", 40000000),
    ("12G_4LANE", 48000000),
)


def ceil_div(num, den):
    return (num + den - 1) // den


def cvt_rb_v1(h_active, v_active, v_rate):
    """VESA CVT Reduced Blanking v1 in pure integer arithmetic."""
    h_front, h_sync, h_back = 48, 32, 80
    h_total = h_active + h_front + h_sync + h_back
    v_blank = ceil_div(460 * v_active * v_rate, 1_000_000 - 460 * v_rate)
    v_front = 3
    v_sync = 5 if (h_active * 9 == v_active * 16) else 6
    v_blank = max(v_blank, v_front + v_sync + 6)
    v_back = v_blank - v_front - v_sync
    v_total = v_active + v_blank
    pclk_khz = ((h_total * v_total * v_rate) // 250_000) * 250
    return {
        "h_active": h_active, "h_front": h_front, "h_sync": h_sync, "h_back": h_back, "h_total": h_total,
        "v_active": v_active, "v_front": v_front, "v_sync": v_sync, "v_back": v_back, "v_total": v_total,
        "h_pos": 1, "v_pos": 0, "pix_clk_100hz": pclk_khz * 10,
    }


def cvt_rb_v2(h_active, v_active, v_rate):
    """VESA CVT Reduced Blanking v2 in pure integer arithmetic."""
    h_front, h_sync, h_back = 8, 32, 40
    h_total = h_active + h_front + h_sync + h_back
    v_front, v_sync = 1, 8
    v_blank = ceil_div(460 * v_active * v_rate, 1_000_000 - 460 * v_rate)
    v_blank = max(v_blank, v_front + v_sync + 6)
    v_back = v_blank - v_front - v_sync
    v_total = v_active + v_blank
    pclk_khz = (h_total * v_total * v_rate + 500) // 1000
    return {
        "h_active": h_active, "h_front": h_front, "h_sync": h_sync, "h_back": h_back, "h_total": h_total,
        "v_active": v_active, "v_front": v_front, "v_sync": v_sync, "v_back": v_back, "v_total": v_total,
        "h_pos": 1, "v_pos": 0, "pix_clk_100hz": pclk_khz * 10,
    }


def verify_cvt_self_check():
    ref = cvt_rb_v1(2560, 1440, 60)
    if (ref["h_total"], ref["v_total"], ref["pix_clk_100hz"]) != (2720, 1481, 2415000):
        raise SystemExit(f"gen_modes: CVT-RB v1 self-check failed: {ref}")


def decode_dtd(block18):
    """Decode one 18-byte VESA E-EDID Detailed Timing Descriptor."""
    pclk_10khz = block18[0] | (block18[1] << 8)
    if pclk_10khz == 0:
        return None
    h_active = block18[2] | ((block18[4] & 0xF0) << 4)
    h_blank = block18[3] | ((block18[4] & 0x0F) << 8)
    v_active = block18[5] | ((block18[7] & 0xF0) << 4)
    v_blank = block18[6] | ((block18[7] & 0x0F) << 8)
    h_front = block18[8] | ((block18[11] & 0xC0) << 2)
    h_sync = block18[9] | ((block18[11] & 0x30) << 4)
    v_front = (block18[10] >> 4) | ((block18[11] & 0x0C) << 2)
    v_sync = (block18[10] & 0x0F) | ((block18[11] & 0x03) << 4)
    h_back = h_blank - h_front - h_sync
    v_back = v_blank - v_front - v_sync
    flags = block18[17]
    h_pos = 1 if (flags & 0x02) else 0
    v_pos = 1 if (flags & 0x04) else 0
    return {
        "h_active": h_active, "h_front": h_front, "h_sync": h_sync, "h_back": h_back,
        "h_total": h_active + h_blank,
        "v_active": v_active, "v_front": v_front, "v_sync": v_sync, "v_back": v_back,
        "v_total": v_active + v_blank,
        "h_pos": h_pos, "v_pos": v_pos,
        "pix_clk_100hz": pclk_10khz * 100,
    }


def extract_edid_dtds(edid_bytes):
    """Extract base-block DTDs (EDID_DTD) and CTA-861 DTDs (EDID_CTA_DTD)."""
    found = []
    if len(edid_bytes) < 128:
        return found
    for off in (54, 72, 90, 108):
        t = decode_dtd(edid_bytes[off:off + 18])
        if t:
            found.append(("EDID_DTD", t))
    ext_count = edid_bytes[126]
    for idx in range(ext_count):
        base = 128 * (idx + 1)
        if base + 128 > len(edid_bytes):
            break
        ext = edid_bytes[base:base + 128]
        if ext[0] != 0x02:
            continue
        dtd_start = ext[2]
        pos = dtd_start
        while 4 <= pos <= 109:
            t = decode_dtd(ext[pos:pos + 18])
            if not t:
                break
            found.append(("EDID_CTA_DTD", t))
            pos += 18
    return found


def derive_mode_row(meta, source, timing, note=""):
    pclk_100hz = timing["pix_clk_100hz"]
    pclk_khz = pclk_100hz // 10
    ht = timing["h_total"]
    vt = timing["v_total"]
    refresh_mhz = (pclk_100hz * 100_000) // (ht * vt)
    v_front_eff = max(timing["v_front"], 1)
    vblank = vt - timing["v_active"]

    row = dict(meta)
    row.update(timing)
    row["source"] = source
    row["refresh_mhz"] = refresh_mhz
    row["mode"] = f"{timing['h_active']}x{timing['v_active']}@{(refresh_mhz + 500) // 1000}"
    row["note"] = note

    row["otg_h_total"] = ht - 1
    row["otg_h_sync_a_end"] = timing["h_sync"]
    row["otg_h_blank_end"] = timing["h_sync"] + timing["h_back"]
    row["otg_h_blank_start"] = ht - timing["h_front"]
    row["otg_h_sync_a_pol"] = 0 if timing["h_pos"] else 1

    row["otg_v_total"] = vt - 1
    row["otg_v_sync_a_end"] = timing["v_sync"]
    row["otg_v_blank_end"] = timing["v_sync"] + timing["v_back"]
    row["otg_v_blank_start"] = vt - v_front_eff
    row["otg_v_sync_a_pol"] = 0 if timing["v_pos"] else 1
    row["max_vstartup"] = min(vblank - 1, 1023)

    if meta["signal"] == "DP":
        row["otg_start_point"] = 1
        row["tmds_pixel_rate_div"] = 1
        req8 = pclk_khz * 24
        req10 = pclk_khz * 30
        row["req_kbps_8"] = req8
        row["req_kbps_10"] = req10
        for bpc, req in ((8, req8), (10, req10)):
            picked = None
            for rate_name, rate_code, lane_kbps in DP_RATES:
                bw = (lane_kbps * 4 * 8) // 10
                if bw >= req:
                    picked = (4, rate_name, rate_code, bw)
                    break
            if picked is None:
                raise SystemExit(f"gen_modes: DP mode {row['mode']} {bpc}bpc exceeds HBR3x4")
            row[f"dp_lanes_{bpc}"] = picked[0]
            row[f"dp_rate_name_{bpc}"] = picked[1]
            row[f"dp_rate_code_{bpc}"] = picked[2]
            row[f"link_kbps_{bpc}"] = picked[3]
        for k in ("hdmi_tmds_khz_8", "hdmi_tmds_khz_10", "hdmi_scramble_8",
                  "hdmi_scramble_10", "hdmi_within_dio_8", "hdmi_within_dio_10"):
            row[k] = 0
        row["hdmi_frl_8"] = ""
        row["hdmi_frl_10"] = ""
    else:
        row["otg_start_point"] = 0
        row["tmds_pixel_rate_div"] = 4
        tmds8 = pclk_khz
        tmds10 = (pclk_khz * 5) // 4
        row["req_kbps_8"] = pclk_khz * 3
        row["req_kbps_10"] = (tmds10 * 24) // 10
        for k in ("link_kbps_8", "link_kbps_10", "dp_lanes_8", "dp_rate_code_8",
                  "dp_lanes_10", "dp_rate_code_10"):
            row[k] = 0
        row["dp_rate_name_8"] = ""
        row["dp_rate_name_10"] = ""
        row["hdmi_tmds_khz_8"] = tmds8
        row["hdmi_tmds_khz_10"] = tmds10
        row["hdmi_scramble_8"] = 1 if tmds8 > 340000 else 0
        row["hdmi_scramble_10"] = 1 if tmds10 > 340000 else 0
        row["hdmi_within_dio_8"] = 1 if tmds8 <= 600000 else 0
        row["hdmi_within_dio_10"] = 1 if tmds10 <= 600000 else 0
        for bpc, bpp in ((8, 24), (10, 30)):
            if row[f"hdmi_within_dio_{bpc}"]:
                row[f"hdmi_frl_{bpc}"] = ""
            else:
                need = pclk_khz * bpp
                frl = ""
                for tier_name, tier_kbps in HDMI_FRL_TIERS:
                    if (tier_kbps * 16) // 18 >= need:
                        frl = tier_name
                        break
                row[f"hdmi_frl_{bpc}"] = frl
    return row


def parse_edid_capture(path):
    """Parse hex EDID blocks labeled by sink section headers."""
    sections = []
    cur_label = None
    cur_bytes = bytearray()
    hex_byte_re = re.compile(r"\b[0-9a-fA-F]{2}\b")
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("[") and line.endswith("]"):
            if cur_label and cur_bytes:
                sections.append((cur_label, bytes(cur_bytes)))
            cur_label = line[1:-1].strip()
            cur_bytes = bytearray()
            continue
        for tok in hex_byte_re.findall(line):
            cur_bytes.append(int(tok, 16))
    if cur_label and cur_bytes:
        sections.append((cur_label, bytes(cur_bytes)))
    return sections


def render_header(rows):
    src_enum = {
        "EDID_DTD": "DCN41_MODE_EDID_DTD",
        "EDID_CTA_DTD": "DCN41_MODE_EDID_CTA_DTD",
        "CVT_RB2": "DCN41_MODE_CVT_RB2",
    }
    sig_enum = {"DP": "DCN41_MODE_SIGNAL_DP", "HDMI": "DCN41_MODE_SIGNAL_HDMI"}
    lines = [
        "/* dcn41_modes.h - GENERATED by tools/dcn41/gen_modes.py; do not edit (regenerate, then --check). */",
        "#ifndef RDNA4_DCN41_MODES_H",
        "#define RDNA4_DCN41_MODES_H",
        "",
        "#include <stdint.h>",
        "",
        "enum dcn41_mode_source { DCN41_MODE_EDID_DTD = 0, DCN41_MODE_EDID_CTA_DTD, DCN41_MODE_CVT_RB2 };",
        "enum dcn41_mode_signal { DCN41_MODE_SIGNAL_DP = 0, DCN41_MODE_SIGNAL_HDMI };",
        "",
        "struct dcn41_mode {",
        "    const char *monitor;",
        "    const char *mode;",
        "    uint8_t source;",
        "    uint8_t signal;",
        "    uint8_t link, phyid, dig, hpd, ddc;",
        "    uint32_t pix_clk_100hz;",
        "    uint32_t refresh_mhz;",
        "    uint16_t h_active, h_front, h_sync, h_back, h_total;",
        "    uint16_t v_active, v_front, v_sync, v_back, v_total;",
        "    uint8_t h_pos, v_pos;",
        "    uint16_t otg_h_total, otg_h_sync_a_end, otg_h_blank_start, otg_h_blank_end;",
        "    uint16_t otg_v_total, otg_v_sync_a_end, otg_v_blank_start, otg_v_blank_end;",
        "    uint8_t otg_h_sync_a_pol, otg_v_sync_a_pol, otg_start_point, tmds_pixel_rate_div;",
        "    uint16_t max_vstartup;",
        "    uint32_t req_kbps_8, req_kbps_10;",
        "    uint32_t link_kbps_8, link_kbps_10;",
        "    uint8_t dp_lanes_8, dp_rate_code_8, dp_lanes_10, dp_rate_code_10;",
        "    uint32_t hdmi_tmds_khz_8, hdmi_tmds_khz_10;",
        "    uint8_t hdmi_scramble_8, hdmi_scramble_10, hdmi_within_dio_8, hdmi_within_dio_10;",
        "};",
        "",
        "static const struct dcn41_mode dcn41_modes[] = {",
    ]
    for r in rows:
        lines += [
            f'    {{ /* {r["monitor"]} {r["mode"]} ({r["source"]}) */',
            f'        "{r["monitor"]}", "{r["mode"]}", {src_enum[r["source"]]}, {sig_enum[r["signal"]]},',
            f'        {r["link"]}, {r["phyid"]}, {r["dig"]}, {r["hpd"]}, {r["ddc"]},',
            f'        {r["pix_clk_100hz"]}u, {r["refresh_mhz"]}u,',
            f'        {r["h_active"]}, {r["h_front"]}, {r["h_sync"]}, {r["h_back"]}, {r["h_total"]},',
            f'        {r["v_active"]}, {r["v_front"]}, {r["v_sync"]}, {r["v_back"]}, {r["v_total"]},',
            f'        {r["h_pos"]}, {r["v_pos"]},',
            f'        {r["otg_h_total"]}, {r["otg_h_sync_a_end"]}, {r["otg_h_blank_start"]}, {r["otg_h_blank_end"]},',
            f'        {r["otg_v_total"]}, {r["otg_v_sync_a_end"]}, {r["otg_v_blank_start"]}, {r["otg_v_blank_end"]},',
            f'        {r["otg_h_sync_a_pol"]}, {r["otg_v_sync_a_pol"]}, {r["otg_start_point"]}, {r["tmds_pixel_rate_div"]},',
            f'        {r["max_vstartup"]},',
            f'        {r["req_kbps_8"]}u, {r["req_kbps_10"]}u, {r["link_kbps_8"]}u, {r["link_kbps_10"]}u,',
            f'        {r["dp_lanes_8"]}, 0x{r["dp_rate_code_8"]:02x}, {r["dp_lanes_10"]}, 0x{r["dp_rate_code_10"]:02x},',
            f'        {r["hdmi_tmds_khz_8"]}u, {r["hdmi_tmds_khz_10"]}u, '
            f'{r["hdmi_scramble_8"]}, {r["hdmi_scramble_10"]}, {r["hdmi_within_dio_8"]}, {r["hdmi_within_dio_10"]},',
            "    },",
        ]
    lines += [
        "};",
        "",
        "#define DCN41_MODE_COUNT (sizeof(dcn41_modes) / sizeof(dcn41_modes[0]))",
        "",
        "#endif /* RDNA4_DCN41_MODES_H */",
    ]
    return "\n".join(lines) + "\n"


def render_tsv(rows):
    cols = [
        "monitor", "sink", "link", "signal", "phy", "phyid", "dig_name", "hpd", "ddc",
        "mode", "source", "pix_clk_100hz", "refresh_mhz",
        "h_active", "h_front", "h_sync", "h_back", "h_total",
        "v_active", "v_front", "v_sync", "v_back", "v_total",
        "h_pol", "v_pol", "max_vstartup", "note",
        "otg_h_total", "otg_h_sync_a_start", "otg_h_sync_a_end",
        "otg_h_blank_start", "otg_h_blank_end", "otg_h_sync_a_pol",
        "otg_v_total", "otg_v_sync_a_start", "otg_v_sync_a_end",
        "otg_v_blank_start", "otg_v_blank_end", "otg_v_sync_a_pol",
        "otg_start_point", "tmds_pixel_rate_div",
    ]
    header = "\t".join(cols)
    out = ["# GENERATED by tools/dcn41/gen_modes.py", header]
    for r in rows:
        vals = [
            r["monitor"], r["sink"], r["link"], r["signal"], r["phy"], r["phyid"],
            r["dig_name"], r["hpd"], r["ddc"], r["mode"], r["source"],
            r["pix_clk_100hz"], r["refresh_mhz"],
            r["h_active"], r["h_front"], r["h_sync"], r["h_back"], r["h_total"],
            r["v_active"], r["v_front"], r["v_sync"], r["v_back"], r["v_total"],
            "+" if r["h_pos"] else "-", "+" if r["v_pos"] else "-",
            r["max_vstartup"], r["note"],
            r["otg_h_total"], 0, r["otg_h_sync_a_end"],
            r["otg_h_blank_start"], r["otg_h_blank_end"], r["otg_h_sync_a_pol"],
            r["otg_v_total"], 0, r["otg_v_sync_a_end"],
            r["otg_v_blank_start"], r["otg_v_blank_end"], r["otg_v_sync_a_pol"],
            r["otg_start_point"], r["tmds_pixel_rate_div"],
        ]
        out.append("\t".join(str(v) for v in vals))
    return "\n".join(out) + "\n"


def run_self_test():
    verify_cvt_self_check()
    rb2_1080 = cvt_rb_v2(1920, 1080, 120)
    assert (rb2_1080["h_total"], rb2_1080["v_total"], rb2_1080["pix_clk_100hz"]) == (2000, 1144, 2745600), rb2_1080
    rb2_4k = cvt_rb_v2(3840, 2160, 120)
    assert (rb2_4k["h_total"], rb2_4k["v_total"], rb2_4k["pix_clk_100hz"]) == (3920, 2287, 10758050), rb2_4k
    # Synthetic CEA 1080p60 18-byte DTD check (148.50 MHz -> 14850 = 0x3a02)
    dtd = bytes([
        0x02, 0x3A, 0x80, 0x18, 0x71, 0x38, 0x2D, 0x40,
        0x58, 0x2C, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x1E,
    ])
    t = decode_dtd(dtd)
    assert (t["h_active"], t["h_total"], t["v_active"], t["v_total"], t["pix_clk_100hz"]) == (
        1920, 2200, 1080, 1125, 1485000
    ), t
    print("gen_modes: self-test passed (CVT-RB v1/v2 + EDID DTD)")


def main(argv):
    verify_cvt_self_check()
    if "--self-test" in argv[1:]:
        run_self_test()
        return 0

    check_mode = "--check" in argv[1:]
    edid_path = None
    for cand in (L.ROOT / "edid-capture.txt", L.SRC / "edid-capture.txt"):
        if cand.is_file():
            edid_path = cand
            break
    if edid_path is None:
        raise SystemExit("gen_modes: missing edid-capture.txt")

    sections = parse_edid_capture(edid_path)
    if not sections:
        raise SystemExit(f"gen_modes: no EDID sections found in {edid_path}")

    rows = []
    for idx, (label, raw_edid) in enumerate(sections, start=1):
        signal = "DP" if "DP" in label.upper() or "AUX" in label.upper() else "HDMI"
        meta = {
            "monitor": label,
            "sink": f"AUX{idx}" if signal == "DP" else f"DDC{idx}",
            "link": idx,
            "signal": signal,
            "phy": f"UNIPHY_{chr(ord('A') + idx)}",
            "phyid": idx,
            "dig": idx,
            "dig_name": f"DIG{chr(ord('A') + idx)}",
            "hpd": idx + 1,
            "ddc": idx,
        }
        for source, timing in extract_edid_dtds(raw_edid):
            rows.append(derive_mode_row(meta, source, timing))

    hdr_text = render_header(rows)
    tsv_text = render_tsv(rows)
    hdr_path = L.SRC / "dcn41_modes.h"
    tsv_path = L.SRC / "dcn41_modes.tsv"

    if check_mode:
        ok = (
            hdr_path.is_file()
            and tsv_path.is_file()
            and hdr_path.read_text(encoding="utf-8") == hdr_text
            and tsv_path.read_text(encoding="utf-8") == tsv_text
        )
        if not ok:
            sys.stderr.write("gen_modes: checked-in dcn41_modes.{h,tsv} out of date\n")
            return 1
        return 0

    hdr_path.write_text(hdr_text, encoding="utf-8")
    tsv_path.write_text(tsv_text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
