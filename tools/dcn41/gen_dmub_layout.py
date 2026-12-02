#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Measure Linux DMUB/ATOM wire structs and emit src/dcn41/dcn41_dmub_layout.h."""

import json
import sys

sys.dont_write_bytecode = True

import dcn41lib as L

SIZE_ITEMS = [
    ("struct dcn41_dmub_cmd", "union dmub_rb_cmd"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "struct dig_encoder_stream_setup_parameters_v1_5"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "union dig_encoder_control_parameters_v1_5"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "struct dmub_dig_transmitter_control_data_v1_7"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "union dmub_cmd_dig1_transmitter_control_data"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "struct set_pixel_clock_parameter_v1_7"),
    ("struct dcn41_dmub_disp_power_gating_v2_1", "struct enable_disp_power_gating_parameters_v2_1"),
    ("struct dcn41_dmub_feature_caps", "struct dmub_feature_caps"),
    ("struct dcn41_dmub_feature_caps", "struct dmub_cmd_query_feature_caps_data"),
    ("struct dcn41_dmub_fw_meta_info", "struct dmub_fw_meta_info"),
]

OFFSET_ITEMS = [
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "digid", "struct dig_encoder_stream_setup_parameters_v1_5", "digid"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "action", "struct dig_encoder_stream_setup_parameters_v1_5", "action"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "digmode", "struct dig_encoder_stream_setup_parameters_v1_5", "digmode"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "lanenum", "struct dig_encoder_stream_setup_parameters_v1_5", "lanenum"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "pclk_10khz", "struct dig_encoder_stream_setup_parameters_v1_5", "pclk_10khz"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "bitpercolor", "struct dig_encoder_stream_setup_parameters_v1_5", "bitpercolor"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "dplinkrate_270mhz", "struct dig_encoder_stream_setup_parameters_v1_5", "dplinkrate_270mhz"),
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "reserved", "struct dig_encoder_stream_setup_parameters_v1_5", "reserved"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "phyid", "struct dmub_dig_transmitter_control_data_v1_7", "phyid"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "action", "struct dmub_dig_transmitter_control_data_v1_7", "action"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "mode_laneset", "struct dmub_dig_transmitter_control_data_v1_7", "mode_laneset"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "lanenum", "struct dmub_dig_transmitter_control_data_v1_7", "lanenum"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "symclk", "struct dmub_dig_transmitter_control_data_v1_7", "symclk_units"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "hpdsel", "struct dmub_dig_transmitter_control_data_v1_7", "hpdsel"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "digfe_sel", "struct dmub_dig_transmitter_control_data_v1_7", "digfe_sel"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "connobj_id", "struct dmub_dig_transmitter_control_data_v1_7", "connobj_id"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "hpo_instance", "struct dmub_dig_transmitter_control_data_v1_7", "HPO_instance"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "txffe_lane_sel", "struct dmub_dig_transmitter_control_data_v1_7", "TxFFELaneSel"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "skip_phy_ssc_reduction", "struct dmub_dig_transmitter_control_data_v1_7", "skip_phy_ssc_reduction"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "reserved2", "struct dmub_dig_transmitter_control_data_v1_7", "reserved2"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "reserved3", "struct dmub_dig_transmitter_control_data_v1_7", "reserved3"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "pixclk_100hz", "struct set_pixel_clock_parameter_v1_7", "pixclk_100hz"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "pll_id", "struct set_pixel_clock_parameter_v1_7", "pll_id"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "encoderobjid", "struct set_pixel_clock_parameter_v1_7", "encoderobjid"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "encoder_mode", "struct set_pixel_clock_parameter_v1_7", "encoder_mode"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "miscinfo", "struct set_pixel_clock_parameter_v1_7", "miscinfo"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "crtc_id", "struct set_pixel_clock_parameter_v1_7", "crtc_id"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "deep_color_ratio", "struct set_pixel_clock_parameter_v1_7", "deep_color_ratio"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "reserved1", "struct set_pixel_clock_parameter_v1_7", "reserved1"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "reserved2", "struct set_pixel_clock_parameter_v1_7", "reserved2"),
    ("struct dcn41_dmub_disp_power_gating_v2_1", "disp_pipe_id", "struct enable_disp_power_gating_parameters_v2_1", "disp_pipe_id"),
    ("struct dcn41_dmub_disp_power_gating_v2_1", "enable", "struct enable_disp_power_gating_parameters_v2_1", "enable"),
    ("struct dcn41_dmub_disp_power_gating_v2_1", "padding", "struct enable_disp_power_gating_parameters_v2_1", "padding"),
    ("struct dcn41_dmub_feature_caps", "psr", "struct dmub_feature_caps", "psr"),
    ("struct dcn41_dmub_feature_caps", "fw_assisted_mclk_switch_ver", "struct dmub_feature_caps", "fw_assisted_mclk_switch_ver"),
    ("struct dcn41_dmub_feature_caps", "reserved", "struct dmub_feature_caps", "reserved"),
    ("struct dcn41_dmub_feature_caps", "subvp_psr_support", "struct dmub_feature_caps", "subvp_psr_support"),
    ("struct dcn41_dmub_feature_caps", "gecc_enable", "struct dmub_feature_caps", "gecc_enable"),
    ("struct dcn41_dmub_feature_caps", "replay_supported", "struct dmub_feature_caps", "replay_supported"),
    ("struct dcn41_dmub_feature_caps", "replay_reserved", "struct dmub_feature_caps", "replay_reserved"),
    ("struct dcn41_dmub_feature_caps", "abm_aux_backlight_support", "struct dmub_feature_caps", "abm_aux_backlight_support"),
    ("struct dcn41_dmub_feature_caps", "lsdma_support_in_dmu", "struct dmub_feature_caps", "lsdma_support_in_dmu"),
    ("struct dcn41_dmub_fw_meta_info", "magic_value", "struct dmub_fw_meta_info", "magic_value"),
    ("struct dcn41_dmub_fw_meta_info", "fw_region_size", "struct dmub_fw_meta_info", "fw_region_size"),
    ("struct dcn41_dmub_fw_meta_info", "trace_buffer_size", "struct dmub_fw_meta_info", "trace_buffer_size"),
    ("struct dcn41_dmub_fw_meta_info", "fw_version", "struct dmub_fw_meta_info", "fw_version"),
    ("struct dcn41_dmub_fw_meta_info", "dal_fw", "struct dmub_fw_meta_info", "dal_fw"),
    ("struct dcn41_dmub_fw_meta_info", "reserved", "struct dmub_fw_meta_info", "reserved"),
    ("struct dcn41_dmub_fw_meta_info", "shared_state_size", "struct dmub_fw_meta_info", "shared_state_size"),
    ("struct dcn41_dmub_fw_meta_info", "shared_state_features", "struct dmub_fw_meta_info", "shared_state_features"),
    ("struct dcn41_dmub_fw_meta_info", "reserved2", "struct dmub_fw_meta_info", "reserved2"),
    ("struct dcn41_dmub_fw_meta_info", "feature_bits", "struct dmub_fw_meta_info", "feature_bits"),
]

PAYLOAD_ITEMS = [
    ("struct dcn41_dmub_encoder_stream_setup_v1_5", "sizeof(c.digx_encoder_control) - sizeof(c.digx_encoder_control.header)"),
    ("struct dcn41_dmub_transmitter_control_v1_7", "sizeof(c.dig1_transmitter_control) - sizeof(c.dig1_transmitter_control.header)"),
    ("struct dcn41_dmub_set_pixel_clock_v1_7", "sizeof(c.set_pixel_clock) - sizeof(c.set_pixel_clock.header)"),
    ("struct dcn41_dmub_disp_power_gating_v2_1", "sizeof(c.enable_disp_power_gating) - sizeof(c.enable_disp_power_gating.header)"),
    ("struct dcn41_dmub_feature_caps", "sizeof(struct dmub_cmd_query_feature_caps_data)"),
]

BITFIELD_ITEMS = [
    ("DCN41_DMUB_HDR_TYPE_MASK", "union dmub_rb_cmd", "c", "c.cmd_common.header.type = ~0u", "c.cmd_raw.data[0]"),
    ("DCN41_DMUB_HDR_SUB_TYPE_MASK", "union dmub_rb_cmd", "c", "c.cmd_common.header.sub_type = ~0u", "c.cmd_raw.data[0]"),
    ("DCN41_DMUB_HDR_RET_STATUS_MASK", "union dmub_rb_cmd", "c", "c.cmd_common.header.ret_status = ~0u", "c.cmd_raw.data[0]"),
    ("DCN41_DMUB_HDR_MULTI_CMD_PENDING_MASK", "union dmub_rb_cmd", "c", "c.cmd_common.header.multi_cmd_pending = ~0u", "c.cmd_raw.data[0]"),
    ("DCN41_DMUB_HDR_IS_REG_BASED_MASK", "union dmub_rb_cmd", "c", "c.cmd_common.header.is_reg_based = ~0u", "c.cmd_raw.data[0]"),
    ("DCN41_DMUB_HDR_PAYLOAD_BYTES_MASK", "union dmub_rb_cmd", "c", "c.cmd_common.header.payload_bytes = ~0u", "c.cmd_raw.data[0]"),
    ("DCN41_DMUB_BOOT_DAL_FW", "union dmub_fw_boot_status", "b", "b.bits.dal_fw = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_MAILBOX_RDY", "union dmub_fw_boot_status", "b", "b.bits.mailbox_rdy = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_OPTIMIZED_INIT_DONE", "union dmub_fw_boot_status", "b", "b.bits.optimized_init_done = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_RESTORE_REQUIRED", "union dmub_fw_boot_status", "b", "b.bits.restore_required = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_DEFER_LOAD", "union dmub_fw_boot_status", "b", "b.bits.defer_load = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_FAMS_ENABLED", "union dmub_fw_boot_status", "b", "b.bits.fams_enabled = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_DETECTION_REQUIRED", "union dmub_fw_boot_status", "b", "b.bits.detection_required = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_HW_POWER_INIT_DONE", "union dmub_fw_boot_status", "b", "b.bits.hw_power_init_done = ~0u", "b.all"),
    ("DCN41_DMUB_BOOT_ONO_REGIONS_ENABLED", "union dmub_fw_boot_status", "b", "b.bits.ono_regions_enabled = ~0u", "b.all"),
    ("DCN41_DMUB_GPINT_PARAM_MASK", "union dmub_gpint_data_register", "g", "g.bits.param = ~0u", "g.all"),
    ("DCN41_DMUB_GPINT_COMMAND_MASK", "union dmub_gpint_data_register", "g", "g.bits.command_code = ~0u", "g.all"),
    ("DCN41_DMUB_GPINT_STATUS_MASK", "union dmub_gpint_data_register", "g", "g.bits.status = ~0u", "g.all"),
]

CONST_ITEMS = [
    ("DCN41_DMUB_CMD_SIZE", "DMUB_RB_CMD_SIZE"),
    ("DCN41_DMUB_RB_SIZE", "DMUB_RB_SIZE"),
    ("DCN41_DMUB_CMD_QUERY_FEATURE_CAPS", "DMUB_CMD__QUERY_FEATURE_CAPS"),
    ("DCN41_DMUB_CMD_VBIOS", "DMUB_CMD__VBIOS"),
    ("DCN41_DMUB_VBIOS_DIGX_ENCODER_CONTROL", "DMUB_CMD__VBIOS_DIGX_ENCODER_CONTROL"),
    ("DCN41_DMUB_VBIOS_DIG1_TRANSMITTER_CONTROL", "DMUB_CMD__VBIOS_DIG1_TRANSMITTER_CONTROL"),
    ("DCN41_DMUB_VBIOS_SET_PIXEL_CLOCK", "DMUB_CMD__VBIOS_SET_PIXEL_CLOCK"),
    ("DCN41_DMUB_VBIOS_ENABLE_DISP_POWER_GATING", "DMUB_CMD__VBIOS_ENABLE_DISP_POWER_GATING"),
    ("DCN41_DMUB_FW_META_MAGIC", "DMUB_FW_META_MAGIC"),
    ("DCN41_DMUB_GPINT_STOP_FW_RESPONSE", "DMUB_GPINT__STOP_FW_RESPONSE"),
    ("DCN41_DMUB_GPINT_GET_FW_VERSION", "DMUB_GPINT__GET_FW_VERSION"),
]

PROBE_PROLOGUE = """\
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
#ifndef __packed
#define __packed __attribute__((packed))
#endif
#include "atomfirmware.h"
#include "dmub_cmd.h"
"""


def build_probe_c():
    lines = [PROBE_PROLOGUE, "int main(void) {", "  union dmub_rb_cmd c; memset(&c, 0, sizeof(c));"]
    lines.append('  printf("{\\n  \\"sizes\\": [");')
    for i, (_, ltype) in enumerate(SIZE_ITEMS):
        sep = "," if i else ""
        lines.append(f'  printf("{sep}%zu", sizeof({ltype}));')
    lines.append('  printf("],\\n  \\"offsets\\": [");')
    for i, (_, _, ltype, lfld) in enumerate(OFFSET_ITEMS):
        sep = "," if i else ""
        lines.append(f'  printf("{sep}%zu", offsetof({ltype}, {lfld}));')
    lines.append('  printf("],\\n  \\"payloads\\": [");')
    for i, (_, lexpr) in enumerate(PAYLOAD_ITEMS):
        sep = "," if i else ""
        lines.append(f'  printf("{sep}%zu", (size_t)({lexpr}));')
    lines.append('  printf("],\\n  \\"masks\\": [");')
    for i, (_, ltype, var, assign, read_expr) in enumerate(BITFIELD_ITEMS):
        sep = "," if i else ""
        lines.append(f"  {{ {ltype} {var}; memset(&{var}, 0, sizeof({var})); {assign}; printf(\"{sep}%u\", (unsigned)({read_expr})); }}")
    lines.append('  printf("],\\n  \\"consts\\": [");')
    for i, (_, lname) in enumerate(CONST_ITEMS):
        sep = "," if i else ""
        lines.append(f'  printf("{sep}%llu", (unsigned long long)({lname}));')
    lines.append('  printf("]\\n}\\n");')
    lines.append("  return 0;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def build_x86_crosscheck_c(data):
    lines = [PROBE_PROLOGUE]
    for (_, ltype), val in zip(SIZE_ITEMS, data["sizes"]):
        lines.append(f'_Static_assert(sizeof({ltype}) == {val}u, "size {ltype}");')
    for (_, _, ltype, lfld), val in zip(OFFSET_ITEMS, data["offsets"]):
        lines.append(f'_Static_assert(offsetof({ltype}, {lfld}) == {val}u, "offset {ltype}.{lfld}");')
    for (_, lname), val in zip(CONST_ITEMS, data["consts"]):
        lines.append(f'_Static_assert((unsigned long long)({lname}) == {val}ULL, "const {lname}");')
    return "\n".join(lines) + "\n"


def render_header(data):
    lines = [
        "/* dcn41_dmub_layout.h - GENERATED by tools/dcn41/gen_dmub_layout.py; do not edit (regenerate, then --check).",
        " *",
        f" * Every number below was MEASURED by compiling Linux {L.LINUX_COMMIT} display/dmub/inc/dmub_cmd.h and",
        " * include/atomfirmware.h (unmodified) into a probe and printing sizeof/offsetof/bit masks/enum values, then",
        " * re-asserted against Linux's structs under -target x86_64. Here they are asserted against OUR structs, so a",
        " * layout drift in dcn41_dmub.h fails every build of the module. */",
        "#ifndef RDNA4_DCN41_DMUB_LAYOUT_H",
        "#define RDNA4_DCN41_DMUB_LAYOUT_H",
        "",
        "#ifdef __cplusplus",
        "#define DCN41_LAYOUT_ASSERT(c, m) static_assert(c, m)",
        "#else",
        "#define DCN41_LAYOUT_ASSERT(c, m) _Static_assert(c, m)",
        "#endif",
        "",
    ]
    for (ours, ltype), val in zip(SIZE_ITEMS, data["sizes"]):
        lines.append(f'DCN41_LAYOUT_ASSERT(sizeof({ours}) == {val}u, "sizeof({ltype}) == {val}");')
    lines.append("")
    for (ours, ofld, ltype, lfld), val in zip(OFFSET_ITEMS, data["offsets"]):
        lines.append(
            f'DCN41_LAYOUT_ASSERT(offsetof({ours}, {ofld}) == {val}u, "offsetof({ltype}, {lfld}) == {val}");'
        )
    lines.append("")
    for (ours, lexpr), val in zip(PAYLOAD_ITEMS, data["payloads"]):
        lines.append(f'DCN41_LAYOUT_ASSERT(sizeof({ours}) == {val}u, "Linux payload_bytes: {lexpr}");')
    lines.append("")
    for (macro, _, _, assign, _), val in zip(BITFIELD_ITEMS, data["masks"]):
        lines.append(f'DCN41_LAYOUT_ASSERT({macro} == 0x{val:08x}u, "{assign} sets 0x{val:08x}");')
    lines.append("")
    for (macro, lname), val in zip(CONST_ITEMS, data["consts"]):
        lines.append(f'DCN41_LAYOUT_ASSERT({macro} == {val}u, "{lname} == {val}");')
    lines += ["", "#undef DCN41_LAYOUT_ASSERT", "#endif /* RDNA4_DCN41_DMUB_LAYOUT_H */"]
    return "\n".join(lines) + "\n"


def main(argv):
    check_mode = "--check" in argv[1:]
    dmub_inc = L.DISPLAY / "dmub" / "inc"
    amd_inc = L.AMD / "include"
    if not (dmub_inc / "dmub_cmd.h").is_file() or not (amd_inc / "atomfirmware.h").is_file():
        raise SystemExit(f"gen_dmub_layout: missing Linux headers under {L.AMD}")

    work = L.BUILD / "dmub_layout"
    work.mkdir(parents=True, exist_ok=True)
    probe_c = work / "probe.c"
    probe_bin = work / "probe"
    probe_c.write_text(build_probe_c(), encoding="utf-8")

    inc_flags = [f"-I{dmub_inc}", f"-I{amd_inc}"]
    L.check(L.run([L.CLANG, "-std=c11", *inc_flags, str(probe_c), "-o", str(probe_bin)], "dmub_layout:compile"),
            "dmub_layout:compile")
    res = L.check(L.run([str(probe_bin)], "dmub_layout:run"), "dmub_layout:run")
    data = json.loads(res.stdout)

    xcheck_c = work / "x86_check.c"
    xcheck_c.write_text(build_x86_crosscheck_c(data), encoding="utf-8")
    L.check(
        L.run(
            [L.CLANG, "-target", "x86_64-apple-macos11.0", "-std=c11", "-fsyntax-only", *inc_flags, str(xcheck_c)],
            "dmub_layout:x86_check",
        ),
        "dmub_layout:x86_check",
    )

    rendered = render_header(data)
    out_path = L.SRC / "dcn41_dmub_layout.h"

    if check_mode:
        if not out_path.is_file() or out_path.read_text(encoding="utf-8") != rendered:
            sys.stderr.write(f"gen_dmub_layout: {out_path} is out of date\n")
            return 1
        return 0

    out_path.write_text(rendered, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
