#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Generate src/dcn41/dcn41_regs.h from AMD DCN 4.1.0 offset and sh_mask headers."""

import re
import sys

sys.dont_write_bytecode = True

import dcn41lib as L

_OFFSET_RE = re.compile(r"^#define\s+reg([A-Za-z0-9_]+)\s+(0x[0-9a-fA-F]+|\d+)\b")
_BASE_RE = re.compile(r"^#define\s+reg([A-Za-z0-9_]+)_BASE_IDX\s+(\d+)\b")
_MASK_RE = re.compile(r"^#define\s+([A-Za-z0-9_]+)__([A-Za-z0-9_]+)_MASK\s+(0x[0-9a-fA-F]+L?)\b")
_SHIFT_RE = re.compile(r"^#define\s+([A-Za-z0-9_]+)__([A-Za-z0-9_]+)__SHIFT\s+(0x[0-9a-fA-F]+|\d+)\b")

# (macro_stem, prefix, suffix, inst_count, fields)
# inst_count == 4 expands reg<prefix><i=0..3>_<suffix>; inst_count == 1 uses reg<prefix> (suffix ignored).
REG_SPECS = [
    ("OTG_OTG_GLOBAL_SYNC_STATUS", "OTG", "OTG_GLOBAL_SYNC_STATUS", 4, [
        "VSTARTUP_INT_EN", "VSTARTUP_EVENT_OCCURRED", "VSTARTUP_INT_STATUS", "VSTARTUP_EVENT_CLEAR",
        "VUPDATE_NO_LOCK_INT_EN", "VUPDATE_NO_LOCK_EVENT_OCCURRED",
        "VUPDATE_NO_LOCK_INT_STATUS", "VUPDATE_NO_LOCK_EVENT_CLEAR",
    ]),
    ("OTG_OTG_MASTER_UPDATE_LOCK", "OTG", "OTG_MASTER_UPDATE_LOCK", 4, [
        "OTG_MASTER_UPDATE_LOCK", "UPDATE_LOCK_STATUS",
    ]),
    ("OTG_OTG_GLOBAL_CONTROL2", "OTG", "OTG_GLOBAL_CONTROL2", 4, ["OTG_MASTER_UPDATE_LOCK_SEL"]),
    ("OTG_OTG_STATUS_POSITION", "OTG", "OTG_STATUS_POSITION", 4, ["OTG_VERT_COUNT", "OTG_HORZ_COUNT"]),
    ("OTG_OTG_NOM_VERT_POSITION", "OTG", "OTG_NOM_VERT_POSITION", 4, ["OTG_VERT_COUNT_NOM"]),
    ("OTG_OTG_STATUS_FRAME_COUNT", "OTG", "OTG_STATUS_FRAME_COUNT", 4, ["OTG_FRAME_COUNT"]),
    ("OTG_OTG_V_BLANK_START_END", "OTG", "OTG_V_BLANK_START_END", 4, ["OTG_V_BLANK_START", "OTG_V_BLANK_END"]),
    ("OTG_OTG_H_BLANK_START_END", "OTG", "OTG_H_BLANK_START_END", 4, ["OTG_H_BLANK_START", "OTG_H_BLANK_END"]),
    ("OTG_OTG_CONTROL", "OTG", "OTG_CONTROL", 4, ["OTG_MASTER_EN"]),
    ("OTG_OTG_H_TOTAL", "OTG", "OTG_H_TOTAL", 4, ["OTG_H_TOTAL"]),
    ("OTG_OTG_V_TOTAL", "OTG", "OTG_V_TOTAL", 4, ["OTG_V_TOTAL"]),
    ("HUBPREQ_DCSURF_FLIP_CONTROL", "HUBPREQ", "DCSURF_FLIP_CONTROL", 4, [
        "SURFACE_UPDATE_LOCK", "SURFACE_FLIP_TYPE", "SURFACE_FLIP_PENDING",
        "SURFACE_FLIP_MODE_FOR_STEREOSYNC", "SURFACE_FLIP_IN_STEREOSYNC",
    ]),
    ("HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT", "HUBPREQ", "DCSURF_SURFACE_FLIP_INTERRUPT", 4, [
        "SURFACE_FLIP_INT_MASK", "SURFACE_FLIP_INT_TYPE", "SURFACE_FLIP_CLEAR",
        "SURFACE_FLIP_OCCURRED", "SURFACE_FLIP_INT_STATUS",
    ]),
    ("HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS", "HUBPREQ", "DCSURF_PRIMARY_SURFACE_ADDRESS", 4, [
        "PRIMARY_SURFACE_ADDRESS",
    ]),
    ("HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", "HUBPREQ", "DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 4, [
        "PRIMARY_SURFACE_ADDRESS_HIGH",
    ]),
    ("HUBPREQ_DCSURF_SURFACE_CONTROL", "HUBPREQ", "DCSURF_SURFACE_CONTROL", 4, [
        "PRIMARY_SURFACE_TMZ", "PRIMARY_SURFACE_DCC_EN", "SECONDARY_SURFACE_DCC_EN",
    ]),
    ("HUBP_DCSURF_TILING_CONFIG", "HUBP", "DCSURF_TILING_CONFIG", 4, ["SW_MODE"]),
    ("HUBP_DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE", "HUBP", "DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE", 4, [
        "VIEWPORT_MCACHE_SPLIT_COORDINATE", "VIEWPORT_MCACHE_SPLIT_COORDINATE_C",
    ]),
    ("HUBP_DCHUBP_MCACHEID_CONFIG", "HUBP", "DCHUBP_MCACHEID_CONFIG", 4, [
        "MCACHEID_REG_READ_1H_P0", "MCACHEID_REG_READ_2H_P0",
        "MCACHEID_REG_READ_1H_P1", "MCACHEID_REG_READ_2H_P1",
        "MCACHEID_MALL_PREF_1H_P0", "MCACHEID_MALL_PREF_2H_P0",
        "MCACHEID_MALL_PREF_1H_P1", "MCACHEID_MALL_PREF_2H_P1",
    ]),
    ("HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE", "HUBPREQ", "DCSURF_SURFACE_EARLIEST_INUSE", 4, [
        "SURFACE_EARLIEST_INUSE_ADDRESS",
    ]),
    ("HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE_HIGH", "HUBPREQ", "DCSURF_SURFACE_EARLIEST_INUSE_HIGH", 4, [
        "SURFACE_EARLIEST_INUSE_ADDRESS_HIGH",
    ]),
    ("HUBPREQ_VMID_SETTINGS_0", "HUBPREQ", "VMID_SETTINGS_0", 4, ["VMID"]),
    ("HUBP_DCHUBP_CNTL", "HUBP", "DCHUBP_CNTL", 4, ["HUBP_IN_BLANK", "HUBP_VTG_SEL", "HUBP_BLANK_EN"]),
    ("HPD_DC_HPD_INT_CONTROL", "HPD", "DC_HPD_INT_CONTROL", 4, [
        "DC_HPD_INT_ACK", "DC_HPD_INT_POLARITY", "DC_HPD_INT_EN",
        "DC_HPD_RX_INT_ACK", "DC_HPD_RX_INT_EN",
    ]),
    ("HPD_DC_HPD_INT_STATUS", "HPD", "DC_HPD_INT_STATUS", 4, [
        "DC_HPD_INT_STATUS", "DC_HPD_SENSE", "DC_HPD_SENSE_DELAYED", "DC_HPD_RX_INT_STATUS",
    ]),
    ("DMCUB_INTERRUPT_ENABLE", "DMCUB_INTERRUPT_ENABLE", "", 1, ["DMCUB_OUTBOX1_READY_INT_EN"]),
    ("DMCUB_INTERRUPT_ACK", "DMCUB_INTERRUPT_ACK", "", 1, ["DMCUB_OUTBOX1_READY_INT_ACK"]),
    ("DMCUB_CNTL", "DMCUB_CNTL", "", 1, [
        "DMCUB_ENABLE", "DMCUB_TRACEPORT_EN", "DMCUB_PWAIT_MODE_STATUS",
    ]),
    ("DMCUB_CNTL2", "DMCUB_CNTL2", "", 1, ["DMCUB_SOFT_RESET"]),
    ("DMCUB_SEC_CNTL", "DMCUB_SEC_CNTL", "", 1, [
        "DMCUB_SEC_RESET", "DMCUB_MEM_UNIT_ID", "DMCUB_SEC_RESET_STATUS",
    ]),
    ("DMCUB_INBOX1_BASE_ADDRESS", "DMCUB_INBOX1_BASE_ADDRESS", "", 1, ["DMCUB_INBOX1_BASE_ADDRESS"]),
    ("DMCUB_INBOX1_SIZE", "DMCUB_INBOX1_SIZE", "", 1, ["DMCUB_INBOX1_SIZE"]),
    ("DMCUB_INBOX1_RPTR", "DMCUB_INBOX1_RPTR", "", 1, ["DMCUB_INBOX1_RPTR"]),
    ("DMCUB_INBOX1_WPTR", "DMCUB_INBOX1_WPTR", "", 1, ["DMCUB_INBOX1_WPTR"]),
    ("DMCUB_OUTBOX1_BASE_ADDRESS", "DMCUB_OUTBOX1_BASE_ADDRESS", "", 1, ["DMCUB_OUTBOX1_BASE_ADDRESS"]),
    ("DMCUB_OUTBOX1_SIZE", "DMCUB_OUTBOX1_SIZE", "", 1, ["DMCUB_OUTBOX1_SIZE"]),
    ("DMCUB_OUTBOX1_RPTR", "DMCUB_OUTBOX1_RPTR", "", 1, ["DMCUB_OUTBOX1_RPTR"]),
    ("DMCUB_OUTBOX1_WPTR", "DMCUB_OUTBOX1_WPTR", "", 1, ["DMCUB_OUTBOX1_WPTR"]),
    ("DMCUB_SCRATCH0", "DMCUB_SCRATCH0", "", 1, ["DMCUB_SCRATCH0"]),
    ("DMCUB_SCRATCH7", "DMCUB_SCRATCH7", "", 1, ["DMCUB_SCRATCH7"]),
    ("DMCUB_SCRATCH8", "DMCUB_SCRATCH8", "", 1, ["DMCUB_SCRATCH8"]),
    ("DMCUB_GPINT_DATAIN1", "DMCUB_GPINT_DATAIN1", "", 1, ["DMCUB_GPINT_DATAIN1"]),
    ("DMCUB_GPINT_DATAOUT", "DMCUB_GPINT_DATAOUT", "", 1, ["DMCUB_GPINT_DATAOUT"]),
    ("DMCUB_TIMER_CURRENT", "DMCUB_TIMER_CURRENT", "", 1, ["DMCUB_TIMER_CURRENT"]),
    ("DMCUB_REGION3_CW0_OFFSET", "DMCUB_REGION3_CW0_OFFSET", "", 1, ["DMCUB_REGION3_CW0_OFFSET"]),
    ("DMCUB_REGION3_CW0_OFFSET_HIGH", "DMCUB_REGION3_CW0_OFFSET_HIGH", "", 1, ["DMCUB_REGION3_CW0_OFFSET_HIGH"]),
    ("DMCUB_REGION3_CW0_BASE_ADDRESS", "DMCUB_REGION3_CW0_BASE_ADDRESS", "", 1, ["DMCUB_REGION3_CW0_BASE_ADDRESS"]),
    ("DMCUB_REGION3_CW0_TOP_ADDRESS", "DMCUB_REGION3_CW0_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW0_TOP_ADDRESS", "DMCUB_REGION3_CW0_ENABLE",
    ]),
    ("DMCUB_REGION3_CW1_OFFSET", "DMCUB_REGION3_CW1_OFFSET", "", 1, ["DMCUB_REGION3_CW1_OFFSET"]),
    ("DMCUB_REGION3_CW1_OFFSET_HIGH", "DMCUB_REGION3_CW1_OFFSET_HIGH", "", 1, ["DMCUB_REGION3_CW1_OFFSET_HIGH"]),
    ("DMCUB_REGION3_CW1_BASE_ADDRESS", "DMCUB_REGION3_CW1_BASE_ADDRESS", "", 1, ["DMCUB_REGION3_CW1_BASE_ADDRESS"]),
    ("DMCUB_REGION3_CW1_TOP_ADDRESS", "DMCUB_REGION3_CW1_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW1_TOP_ADDRESS", "DMCUB_REGION3_CW1_ENABLE",
    ]),
    ("DMCUB_REGION3_CW2_OFFSET", "DMCUB_REGION3_CW2_OFFSET", "", 1, ["DMCUB_REGION3_CW2_OFFSET"]),
    ("DMCUB_REGION3_CW2_OFFSET_HIGH", "DMCUB_REGION3_CW2_OFFSET_HIGH", "", 1, ["DMCUB_REGION3_CW2_OFFSET_HIGH"]),
    ("DMCUB_REGION3_CW2_BASE_ADDRESS", "DMCUB_REGION3_CW2_BASE_ADDRESS", "", 1, ["DMCUB_REGION3_CW2_BASE_ADDRESS"]),
    ("DMCUB_REGION3_CW2_TOP_ADDRESS", "DMCUB_REGION3_CW2_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW2_TOP_ADDRESS", "DMCUB_REGION3_CW2_ENABLE",
    ]),
    ("DMCUB_REGION3_CW3_OFFSET", "DMCUB_REGION3_CW3_OFFSET", "", 1, ["DMCUB_REGION3_CW3_OFFSET"]),
    ("DMCUB_REGION3_CW3_OFFSET_HIGH", "DMCUB_REGION3_CW3_OFFSET_HIGH", "", 1, ["DMCUB_REGION3_CW3_OFFSET_HIGH"]),
    ("DMCUB_REGION3_CW3_BASE_ADDRESS", "DMCUB_REGION3_CW3_BASE_ADDRESS", "", 1, ["DMCUB_REGION3_CW3_BASE_ADDRESS"]),
    ("DMCUB_REGION3_CW3_TOP_ADDRESS", "DMCUB_REGION3_CW3_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW3_TOP_ADDRESS", "DMCUB_REGION3_CW3_ENABLE",
    ]),
    ("DMCUB_REGION4_OFFSET", "DMCUB_REGION4_OFFSET", "", 1, ["DMCUB_REGION4_OFFSET"]),
    ("DMCUB_REGION4_OFFSET_HIGH", "DMCUB_REGION4_OFFSET_HIGH", "", 1, ["DMCUB_REGION4_OFFSET_HIGH"]),
    ("DMCUB_REGION4_TOP_ADDRESS", "DMCUB_REGION4_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION4_TOP_ADDRESS", "DMCUB_REGION4_ENABLE",
    ]),
    ("DMCUB_REGION3_CW4_OFFSET", "DMCUB_REGION3_CW4_OFFSET", "", 1, ["DMCUB_REGION3_CW4_OFFSET"]),
    ("DMCUB_REGION3_CW4_OFFSET_HIGH", "DMCUB_REGION3_CW4_OFFSET_HIGH", "", 1, ["DMCUB_REGION3_CW4_OFFSET_HIGH"]),
    ("DMCUB_REGION3_CW4_BASE_ADDRESS", "DMCUB_REGION3_CW4_BASE_ADDRESS", "", 1, ["DMCUB_REGION3_CW4_BASE_ADDRESS"]),
    ("DMCUB_REGION3_CW4_TOP_ADDRESS", "DMCUB_REGION3_CW4_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW4_TOP_ADDRESS", "DMCUB_REGION3_CW4_ENABLE",
    ]),
    ("DMCUB_REGION3_CW5_OFFSET", "DMCUB_REGION3_CW5_OFFSET", "", 1, ["DMCUB_REGION3_CW5_OFFSET"]),
    ("DMCUB_REGION3_CW5_OFFSET_HIGH", "DMCUB_REGION3_CW5_OFFSET_HIGH", "", 1, ["DMCUB_REGION3_CW5_OFFSET_HIGH"]),
    ("DMCUB_REGION3_CW5_BASE_ADDRESS", "DMCUB_REGION3_CW5_BASE_ADDRESS", "", 1, ["DMCUB_REGION3_CW5_BASE_ADDRESS"]),
    ("DMCUB_REGION3_CW5_TOP_ADDRESS", "DMCUB_REGION3_CW5_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW5_TOP_ADDRESS", "DMCUB_REGION3_CW5_ENABLE",
    ]),
    ("DMCUB_REGION3_CW6_OFFSET", "DMCUB_REGION3_CW6_OFFSET", "", 1, ["DMCUB_REGION3_CW6_OFFSET"]),
    ("DMCUB_REGION3_CW6_OFFSET_HIGH", "DMCUB_REGION3_CW6_OFFSET_HIGH", "", 1, ["DMCUB_REGION3_CW6_OFFSET_HIGH"]),
    ("DMCUB_REGION3_CW6_BASE_ADDRESS", "DMCUB_REGION3_CW6_BASE_ADDRESS", "", 1, ["DMCUB_REGION3_CW6_BASE_ADDRESS"]),
    ("DMCUB_REGION3_CW6_TOP_ADDRESS", "DMCUB_REGION3_CW6_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW6_TOP_ADDRESS", "DMCUB_REGION3_CW6_ENABLE",
    ]),
    ("DMCUB_REGION3_CW7_TOP_ADDRESS", "DMCUB_REGION3_CW7_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION3_CW7_TOP_ADDRESS", "DMCUB_REGION3_CW7_ENABLE",
    ]),
    ("DMCUB_REGION5_OFFSET", "DMCUB_REGION5_OFFSET", "", 1, ["DMCUB_REGION5_OFFSET"]),
    ("DMCUB_REGION5_OFFSET_HIGH", "DMCUB_REGION5_OFFSET_HIGH", "", 1, ["DMCUB_REGION5_OFFSET_HIGH"]),
    ("DMCUB_REGION5_TOP_ADDRESS", "DMCUB_REGION5_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION5_TOP_ADDRESS", "DMCUB_REGION5_ENABLE",
    ]),
    ("DMCUB_REGION6_OFFSET", "DMCUB_REGION6_OFFSET", "", 1, ["DMCUB_REGION6_OFFSET"]),
    ("DMCUB_REGION6_OFFSET_HIGH", "DMCUB_REGION6_OFFSET_HIGH", "", 1, ["DMCUB_REGION6_OFFSET_HIGH"]),
    ("DMCUB_REGION6_TOP_ADDRESS", "DMCUB_REGION6_TOP_ADDRESS", "", 1, [
        "DMCUB_REGION6_TOP_ADDRESS", "DMCUB_REGION6_ENABLE",
    ]),
    ("DMCUB_OUTBOX0_BASE_ADDRESS", "DMCUB_OUTBOX0_BASE_ADDRESS", "", 1, ["DMCUB_OUTBOX0_BASE_ADDRESS"]),
    ("DMCUB_OUTBOX0_SIZE", "DMCUB_OUTBOX0_SIZE", "", 1, ["DMCUB_OUTBOX0_SIZE"]),
    ("DMCUB_OUTBOX0_RPTR", "DMCUB_OUTBOX0_RPTR", "", 1, ["DMCUB_OUTBOX0_RPTR"]),
    ("DMCUB_OUTBOX0_WPTR", "DMCUB_OUTBOX0_WPTR", "", 1, ["DMCUB_OUTBOX0_WPTR"]),
    ("DMCUB_SCRATCH14", "DMCUB_SCRATCH14", "", 1, ["DMCUB_SCRATCH14"]),
    ("DMCUB_SCRATCH15", "DMCUB_SCRATCH15", "", 1, ["DMCUB_SCRATCH15"]),
    ("DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR", "DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR", "", 1, [
        "DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR",
    ]),
    ("MMHUBBUB_SOFT_RESET", "MMHUBBUB_SOFT_RESET", "", 1, ["DMUIF_SOFT_RESET", "WBIF0_SOFT_RESET"]),
    ("CC_DC_PIPE_DIS", "CC_DC_PIPE_DIS", "", 1, ["DC_DMCUB_ENABLE"]),
    ("DCN_VM_FB_LOCATION_BASE", "DCN_VM_FB_LOCATION_BASE", "", 1, ["FB_BASE"]),
    ("DCN_VM_FB_LOCATION_TOP", "DCN_VM_FB_LOCATION_TOP", "", 1, ["FB_TOP"]),
    ("DCN_VM_FB_OFFSET", "DCN_VM_FB_OFFSET", "", 1, ["FB_OFFSET"]),
    ("DCHUBBUB_COMPBUF_CTRL", "DCHUBBUB_COMPBUF_CTRL", "", 1, [
        "COMPBUF_SIZE", "COMPBUF_SIZE_CURRENT", "CONFIG_ERROR",
    ]),
    ("COMPBUF_RESERVED_SPACE", "COMPBUF_RESERVED_SPACE", "", 1, []),
    ("DCHUBBUB_DET0_CTRL", "DCHUBBUB_DET0_CTRL", "", 1, ["DET0_SIZE", "DET0_SIZE_CURRENT"]),
    ("DCHUBBUB_DET1_CTRL", "DCHUBBUB_DET1_CTRL", "", 1, ["DET1_SIZE", "DET1_SIZE_CURRENT"]),
    ("DCHUBBUB_DET2_CTRL", "DCHUBBUB_DET2_CTRL", "", 1, ["DET2_SIZE", "DET2_SIZE_CURRENT"]),
    ("DCHUBBUB_DET3_CTRL", "DCHUBBUB_DET3_CTRL", "", 1, ["DET3_SIZE", "DET3_SIZE_CURRENT"]),
    ("DCHUBBUB_ARB_SAT_LEVEL", "DCHUBBUB_ARB_SAT_LEVEL", "", 1, ["DCHUBBUB_ARB_SAT_LEVEL"]),
    ("DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A", "DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A", "", 1, [
        "DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A",
    ]),
    ("DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_B", "DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_B", "", 1, [
        "DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_B",
    ]),
    ("DCHUBBUB_ARB_FRAC_URG_BW_NOM_A", "DCHUBBUB_ARB_FRAC_URG_BW_NOM_A", "", 1, ["DCHUBBUB_ARB_FRAC_URG_BW_NOM_A"]),
    ("DCHUBBUB_ARB_FRAC_URG_BW_NOM_B", "DCHUBBUB_ARB_FRAC_URG_BW_NOM_B", "", 1, ["DCHUBBUB_ARB_FRAC_URG_BW_NOM_B"]),
    ("DCHUBBUB_ARB_FRAC_URG_BW_FLIP_A", "DCHUBBUB_ARB_FRAC_URG_BW_FLIP_A", "", 1, ["DCHUBBUB_ARB_FRAC_URG_BW_FLIP_A"]),
    ("DCHUBBUB_ARB_FRAC_URG_BW_FLIP_B", "DCHUBBUB_ARB_FRAC_URG_BW_FLIP_B", "", 1, ["DCHUBBUB_ARB_FRAC_URG_BW_FLIP_B"]),
    ("DCHUBBUB_ARB_FRAC_URG_BW_MALL_A", "DCHUBBUB_ARB_FRAC_URG_BW_MALL_A", "", 1, ["DCHUBBUB_ARB_FRAC_URG_BW_MALL_A"]),
    ("DCHUBBUB_ARB_FRAC_URG_BW_MALL_B", "DCHUBBUB_ARB_FRAC_URG_BW_MALL_B", "", 1, ["DCHUBBUB_ARB_FRAC_URG_BW_MALL_B"]),
    ("DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_A", "DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_A", "", 1, [
        "DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_A",
    ]),
    ("DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_B", "DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_B", "", 1, [
        "DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_B",
    ]),
    ("DCHUBBUB_ARB_REFCYC_PER_META_TRIP_A", "DCHUBBUB_ARB_REFCYC_PER_META_TRIP_A", "", 1, [
        "DCHUBBUB_ARB_REFCYC_PER_META_TRIP_A",
    ]),
    ("DCHUBBUB_ARB_REFCYC_PER_META_TRIP_B", "DCHUBBUB_ARB_REFCYC_PER_META_TRIP_B", "", 1, [
        "DCHUBBUB_ARB_REFCYC_PER_META_TRIP_B",
    ]),
    ("DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_A", "DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_A", "", 1, [
        "DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_A",
    ]),
    ("DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_B", "DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_B", "", 1, [
        "DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_B",
    ]),
    ("DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_A", "DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_A", "", 1, [
        "DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_A",
    ]),
    ("DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_B", "DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_B", "", 1, [
        "DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_B",
    ]),
    ("DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_A", "DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_A", "", 1, [
        "DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_A",
    ]),
    ("DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_B", "DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_B", "", 1, [
        "DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_B",
    ]),
    ("DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_A", "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_A", "", 1, [
        "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_A",
    ]),
    ("DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_B", "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_B", "", 1, [
        "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_B",
    ]),
    ("DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK1_A", "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK1_A", "", 1, [
        "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK1_A",
    ]),
    ("DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK1_B", "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK1_B", "", 1, [
        "DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK1_B",
    ]),
    ("DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_A", "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_A", "", 1, [
        "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_A",
    ]),
    ("DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_B", "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_B", "", 1, [
        "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_B",
    ]),
    ("DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK1_A", "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK1_A", "", 1, [
        "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK1_A",
    ]),
    ("DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK1_B", "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK1_B", "", 1, [
        "DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK1_B",
    ]),
    ("DCHUBBUB_ARB_WATERMARK_CHANGE_CNTL", "DCHUBBUB_ARB_WATERMARK_CHANGE_CNTL", "", 1, [
        "DCHUBBUB_ARB_WATERMARK_CHANGE_SELECT",
        "DCHUBBUB_ARB_WATERMARK_CHANGE_DONE_INTERRUPT_DISABLE",
        "DCHUBBUB_ARB_WATERMARK_CHANGE_DONE_INTERRUPT_STATUS",
        "DCHUBBUB_ARB_WATERMARK_CHANGE_REQUEST",
        "Z_STUTTER_WATERMARK_SELECT",
        "PSTATE_CHANGE_TYPE",
        "UCLK_PSTATE_CHANGE_WATERMARK_SELECT",
        "FCLK_PSTATE_CHANGE_WATERMARK_SELECT",
    ]),
    ("DCHUBBUB_ARB_MALL_CNTL", "DCHUBBUB_ARB_MALL_CNTL", "", 1, [
        "GLOBAL_USE_MALL_FOR_SS", "MALL_IN_USE", "MALL_PREFETCH_COMPLETE",
    ]),
    ("HUBP_DCHUBP_MALL_CONFIG", "HUBP", "DCHUBP_MALL_CONFIG", 4, [
        "USE_MALL_SEL", "USE_MALL_FOR_CURSOR", "MALL_PREF_CMD_TYPE", "MALL_PREF_MODE",
    ]),
    ("HUBP_DCHUBP_MALL_SUB_VP0", "HUBP", "DCHUBP_MALL_SUB_VP0", 4, [
        "USE_MALL_AT_START_LINE", "PSTATE_ALLOW_POSITION",
        "SUB_VP_HEIGHT_CURR_S0", "SUB_VP_HEIGHT_NEXT_S0",
    ]),
    ("HUBP_DCHUBP_MALL_SUB_VP1", "HUBP", "DCHUBP_MALL_SUB_VP1", 4, [
        "SUB_VP_START_LINE_S0", "SUB_VP_START_LINE_S1",
    ]),
    ("HUBP_DCHUBP_MALL_SUB_VP2", "HUBP", "DCHUBP_MALL_SUB_VP2", 4, [
        "SUB_VP_HEIGHT_CURR_S1", "SUB_VP_HEIGHT_NEXT_S1",
    ]),
    ("HUBPREQ_DCN_TTU_QOS_WM", "HUBPREQ", "DCN_TTU_QOS_WM", 4, [
        "QoS_LEVEL_LOW_WM", "QoS_LEVEL_HIGH_WM",
    ]),
    ("HUBPREQ_DCN_SURF0_TTU_CNTL0", "HUBPREQ", "DCN_SURF0_TTU_CNTL0", 4, [
        "REFCYC_PER_REQ_DELIVERY", "QoS_LEVEL_FIXED", "QoS_RAMP_DISABLE",
    ]),
    ("HUBPREQ_DCN_SURF0_TTU_CNTL1", "HUBPREQ", "DCN_SURF0_TTU_CNTL1", 4, [
        "REFCYC_PER_REQ_DELIVERY_PRE",
    ]),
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
            m = _OFFSET_RE.match(line)
            if m:
                offsets[m.group(1)] = int(m.group(2), 0)
    return offsets, bases


def parse_shmask(path):
    masks = {}
    shifts = {}
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            m = _MASK_RE.match(line)
            if m:
                masks[(m.group(1), m.group(2))] = int(m.group(3).rstrip("Ll"), 16)
                continue
            m = _SHIFT_RE.match(line)
            if m:
                shifts[(m.group(1), m.group(2))] = int(m.group(3), 0)
    return masks, shifts


def render_header(offsets, bases, masks, shifts):
    lines = [
        "/* dcn41_regs.h - GENERATED by tools/dcn41/gen_regs.py; do not edit (regenerate, then --check).",
        " *",
        f" * Source: Linux {L.LINUX_COMMIT}, drivers/gpu/drm/amd/include/asic_reg/dcn/dcn_4_1_0_offset.h and",
        " * dcn_4_1_0_sh_mask.h (MIT). Each register offset is the header's regNAME value for that instance, relative to",
        " * the DCN segment named by its _BASE_IDX; the absolute BAR5 dword is seg[BASE_IDX] + offset, with seg[] the DMU",
        " * (discovery hw id 271, v4.1.0) segment bases. Field masks and shifts are the instance-0 names, as Linux's own",
        " * DCN401 mask lists use; the generator refused if any instance disagreed.",
        " */",
        "#ifndef RDNA4_DCN41_REGS_H",
        "#define RDNA4_DCN41_REGS_H",
        "",
        "#define DCN41_BAD_OFFSET 0xFFFFFFFFu",
        "",
    ]

    max_by_base = {}
    used_mask = 0

    for stem, prefix, suffix, count, fields in REG_SPECS:
        inst_names = [f"{prefix}{i}_{suffix}" for i in range(count)] if count > 1 else [prefix]
        inst_offs = []
        base_idx = None

        for name in inst_names:
            if name not in offsets or name not in bases:
                raise SystemExit(f"gen_regs: missing offset/BASE_IDX for reg{name}")
            off = offsets[name]
            bidx = bases[name]
            if base_idx is None:
                base_idx = bidx
            elif base_idx != bidx:
                raise SystemExit(f"gen_regs: BASE_IDX mismatch on reg{name}: {bidx} != {base_idx}")
            inst_offs.append(off)
            used_mask |= 1 << bidx
            max_by_base[bidx] = max(max_by_base.get(bidx, 0), off)

        desc = ", ".join(f"reg{n} 0x{o:04x}" for n, o in zip(inst_names, inst_offs))
        lines.append(f"/* {desc}; BASE_IDX {base_idx} */")

        if count > 1:
            chain = " : ".join(f"(i) == {i} ? 0x{o:04x}u" for i, o in enumerate(inst_offs))
            lines.append(f"#define DCN41_{stem}(i) ((unsigned)({chain} : DCN41_BAD_OFFSET))")
        else:
            lines.append(f"#define DCN41_{stem} 0x{inst_offs[0]:04x}u")
        lines.append(f"#define DCN41_{stem}_BASE_IDX {base_idx}u")

        ref_name = inst_names[0]
        for fld in fields:
            key0 = (ref_name, fld)
            if key0 not in masks or key0 not in shifts:
                raise SystemExit(f"gen_regs: missing mask/shift for {ref_name}__{fld}")
            m0 = masks[key0]
            s0 = shifts[key0]
            for other in inst_names[1:]:
                ko = (other, fld)
                if ko in masks and masks[ko] != m0:
                    raise SystemExit(f"gen_regs: mask mismatch on {other}__{fld}")
                if ko in shifts and shifts[ko] != s0:
                    raise SystemExit(f"gen_regs: shift mismatch on {other}__{fld}")
            lines.append(
                f"#define DCN41_{stem}__{fld}_MASK 0x{m0:08x}u  /* {ref_name}__{fld}_MASK */"
            )
            lines.append(f"#define DCN41_{stem}__{fld}__SHIFT {s0}u")
        lines.append("")

    lines.append(
        "/* largest offset used per BASE_IDX: dcn41_dev_init() checks seg[b] + this is inside the BAR5 window */"
    )
    for bidx in sorted(max_by_base):
        lines.append(f"#define DCN41_MAX_OFFSET_BASE{bidx} 0x{max_by_base[bidx]:04x}u")
    lines.append(f"#define DCN41_BASE_IDX_USED_MASK 0x{used_mask:x}u")
    lines.append("")
    lines.append("#endif /* RDNA4_DCN41_REGS_H */")
    return "\n".join(lines) + "\n"


def main(argv):
    check_mode = "--check" in argv[1:]
    L.need_linux()
    if not L.SHMASK_H.is_file():
        raise SystemExit(f"gen_regs: missing {L.SHMASK_H}")

    offsets, bases = parse_offsets(L.OFFSET_H)
    masks, shifts = parse_shmask(L.SHMASK_H)
    rendered = render_header(offsets, bases, masks, shifts)
    out_path = L.SRC / "dcn41_regs.h"

    if check_mode:
        if not out_path.is_file() or out_path.read_text(encoding="utf-8") != rendered:
            sys.stderr.write(f"gen_regs: {out_path} is out of date\n")
            return 1
        return 0

    out_path.write_text(rendered, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
