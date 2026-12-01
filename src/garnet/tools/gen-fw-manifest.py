#!/usr/bin/env python3
"""gen-fw-manifest.py — emit compile-time SHA-256 firmware manifest for Garnet.kext.

Reads src/garnet/firmware/*.bin for the requested CHIPS (navi48, navi44, or both)
and deterministically emits $(BUILD)/firmware/fw_manifest.c placing exact byte sizes
and 32-byte SHA-256 digests into read-only __TEXT,__const (zero pointers, zero
Mach-O relocations, < 3 KiB total).

Usage:
    gen-fw-manifest.py --firmware-dir firmware --chips "navi48 navi44" \
                       --out-c build/firmware/fw_manifest.c \
                       [--sha256-out build/firmware/manifest.sha256]

Verify:
    gen-fw-manifest.py --verify --firmware-dir firmware --chips "navi48 navi44" \
                       --out-c build/firmware/fw_manifest.c

Stdlib only (argparse, hashlib, pathlib, re, sys).
"""

import argparse
import hashlib
import sys
from pathlib import Path

MAX_FW_BLOB_BYTES = 2 * 1024 * 1024
NAME_BUF_LEN = 24
FILENAME_BUF_LEN = 28

# Exact FwId ordering from src/garnet/src/fw/fw_table.h (0..14)
FW_IDS = [
    "PSP_SOS",
    "PSP_TA",
    "GC_IMU",
    "GC_PFP",
    "GC_ME",
    "GC_MEC",
    "GC_MES",
    "GC_MES1",
    "GC_UNI_MES",
    "GC_RLC",
    "GC_TOC",
    "SMU",
    "SDMA",
    "DCN_DMUB",
    "VCN",
]

# Chip slot ordering matches src/garnet/src/amd/fw_table.cpp: 0 = Navi 48, 1 = Navi 44.
# Each entry is (base_name, required_flag). None base_name means unused slot.
CHIP_TABLES = {
    "navi48": [
        ("psp_14_0_3_sos", True),
        ("psp_14_0_3_ta", True),
        ("gc_12_0_1_imu", True),
        ("gc_12_0_1_pfp", True),
        ("gc_12_0_1_me", True),
        ("gc_12_0_1_mec", True),
        ("gc_12_0_1_mes", False),
        ("gc_12_0_1_mes1", False),
        ("gc_12_0_1_uni_mes", True),
        ("gc_12_0_1_rlc", True),
        ("gc_12_0_1_toc", False),
        ("smu_14_0_3", True),
        ("sdma_7_0_1", True),
        ("dcn_4_0_1_dmcub", False),
        ("vcn_5_0_0", False),
    ],
    "navi44": [
        ("psp_14_0_2_sos", True),
        ("psp_14_0_2_ta", True),
        ("gc_12_0_0_imu", True),
        ("gc_12_0_0_pfp", True),
        ("gc_12_0_0_me", True),
        ("gc_12_0_0_mec", True),
        ("gc_12_0_0_mes", False),
        ("gc_12_0_0_mes1", False),
        ("gc_12_0_0_uni_mes", True),
        ("gc_12_0_0_rlc", True),
        ("gc_12_0_0_toc", False),
        ("smu_14_0_2", True),
        ("sdma_7_0_0", True),
        ("dcn_4_0_1_dmcub", False),
        ("vcn_5_0_0", False),
    ],
}

UNUSED_FW_IDS = {6, 7, 10}  # GC_MES, GC_MES1, GC_TOC
SHARED_REQUIRED_BUILD_BLOBS = {"dcn_4_0_1_dmcub"}
CHIP_ORDER = ("navi48", "navi44")


def parse_chips(raw: str) -> list[str]:
    tokens = [t.strip() for t in raw.replace(",", " ").split() if t.strip()]
    if not tokens:
        raise ValueError("CHIPS must specify at least one chip (navi48, navi44)")
    unknown = [t for t in tokens if t not in CHIP_TABLES]
    if unknown:
        raise ValueError(f"CHIPS may only contain navi48 and navi44, got: {' '.join(unknown)}")
    # Preserve canonical deterministic order while deduplicating
    return [c for c in CHIP_ORDER if c in tokens]


def format_sha256_c(digest: bytes) -> str:
    hex_bytes = [f"0x{b:02x}u" for b in digest]
    row1 = ", ".join(hex_bytes[:16])
    row2 = ", ".join(hex_bytes[16:])
    return f"{{ {row1},\n              {row2} }}"


def build_manifest_rows(firmware_dir: Path, selected_chips: list[str]):
    """Collect deterministic manifest rows and sha256 map for selected chips."""
    rows_by_chip = []
    sha256_files = {}  # filename -> (size, hex_digest)
    missing_required = []

    for chip in CHIP_ORDER:
        chip_selected = chip in selected_chips
        chip_rows = []
        for idx, (base_name, required) in enumerate(CHIP_TABLES[chip]):
            is_unused = idx in UNUSED_FW_IDS
            filename = "" if is_unused else f"{base_name}.bin"
            if len(base_name) >= NAME_BUF_LEN:
                raise ValueError(f"firmware name too long ({len(base_name)}): {base_name}")
            if len(filename) >= FILENAME_BUF_LEN:
                raise ValueError(f"firmware filename too long ({len(filename)}): {filename}")

            expected_size = 0
            digest = bytes(32)
            req_flag = 1 if (required and chip_selected) else 0

            if chip_selected and not is_unused:
                blob_path = firmware_dir / filename
                if blob_path.is_file():
                    data = blob_path.read_bytes()
                    if len(data) == 0 or len(data) > MAX_FW_BLOB_BYTES:
                        raise ValueError(
                            f"firmware blob {filename} has invalid size {len(data)} "
                            f"(must be 1..{MAX_FW_BLOB_BYTES})"
                        )
                    expected_size = len(data)
                    digest = hashlib.sha256(data).digest()
                    sha256_files[filename] = (expected_size, digest.hex())
                elif required or base_name in SHARED_REQUIRED_BUILD_BLOBS:
                    missing_required.append(filename)

            chip_rows.append(
                {
                    "id": idx,
                    "fw_id_name": FW_IDS[idx],
                    "name": base_name,
                    "filename": filename if expected_size > 0 else "",
                    "expected_size": expected_size,
                    "sha256": digest,
                    "required": req_flag,
                }
            )
        rows_by_chip.append((chip, chip_rows))

    if missing_required:
        dedup = sorted(set(missing_required))
        raise FileNotFoundError(
            f"missing required firmware in {firmware_dir}: {' '.join(dedup)}"
        )

    return rows_by_chip, sha256_files


def render_manifest_c(rows_by_chip, selected_chips: list[str]) -> str:
    chips_label = " ".join(selected_chips)
    lines = [
        "// Auto-generated by tools/gen-fw-manifest.py — do not edit.",
        f"// Selected CHIPS: {chips_label}",
        "// Read-only compile-time firmware manifest (zero pointers -> __TEXT,__const).",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        "typedef struct GarnetFwManifestEntry {",
        "    uint32_t id;",
        "    uint32_t expectedSize;",
        "    uint8_t  sha256[32];",
        "    uint8_t  required;",
        f"    char     name[{NAME_BUF_LEN}];",
        f"    char     filename[{FILENAME_BUF_LEN}];",
        "    uint8_t  reserved[3];",
        "} GarnetFwManifestEntry;",
        "",
        "_Static_assert(sizeof(GarnetFwManifestEntry) == 96u,",
        '               "GarnetFwManifestEntry ABI layout mismatch");',
        "",
        f"const uint32_t g_garnet_fw_manifest_chips = {len(CHIP_ORDER)}u;",
        f"const uint32_t g_garnet_fw_manifest_count = {len(FW_IDS)}u;",
        "",
        f"const GarnetFwManifestEntry g_garnet_fw_manifest[{len(CHIP_ORDER)}][{len(FW_IDS)}] = {{",
    ]

    for chip_idx, (chip, chip_rows) in enumerate(rows_by_chip):
        lines.append(f"    /* [{chip_idx}] {chip} */")
        lines.append("    {")
        for row in chip_rows:
            sha_c = format_sha256_c(row["sha256"])
            lines.append(
                f"        /* {row['id']:2d}: {row['fw_id_name']} */ {{"
            )
            lines.append(
                f"            {row['id']}u, {row['expected_size']}u,"
            )
            lines.append(f"            {sha_c},")
            lines.append(
                f"            {row['required']}u, \"{row['name']}\", \"{row['filename']}\", {{ 0u, 0u, 0u }}"
            )
            lines.append("        },")
        lines.append("    },")

    lines.append("};")
    return "\n".join(lines) + "\n"


def render_sha256_manifest(sha256_files: dict[str, tuple[int, str]]) -> str:
    lines = []
    for filename in sorted(sha256_files.keys()):
        _, hex_digest = sha256_files[filename]
        lines.append(f"{hex_digest}  {filename}")
    return "\n".join(lines) + ("\n" if lines else "")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        prog="gen-fw-manifest.py",
        description="Generate compile-time SHA-256 firmware manifest C source for Garnet.kext.",
    )
    parser.add_argument(
        "--firmware-dir", type=Path, required=True,
        help="directory containing AMD RDNA 4 firmware .bin blobs",
    )
    parser.add_argument(
        "--chips", type=str, default="navi48 navi44",
        help='space- or comma-separated chip list ("navi48 navi44", "navi44", "navi48")',
    )
    parser.add_argument(
        "--out-c", type=Path, required=True,
        help="output path for generated fw_manifest.c",
    )
    parser.add_argument(
        "--sha256-out", type=Path, default=None,
        help="optional output path for deterministic manifest.sha256",
    )
    parser.add_argument(
        "--verify", action="store_true",
        help="verify existing --out-c (and --sha256-out if given) matches current firmware blobs",
    )
    args = parser.parse_args(argv)

    try:
        selected_chips = parse_chips(args.chips)
        rows_by_chip, sha256_files = build_manifest_rows(args.firmware_dir, selected_chips)
    except (ValueError, FileNotFoundError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1

    c_text = render_manifest_c(rows_by_chip, selected_chips)
    sha_text = render_sha256_manifest(sha256_files)

    if args.verify:
        if not args.out_c.is_file():
            print(f"FAIL: manifest C file not found: {args.out_c}", file=sys.stderr)
            return 1
        if args.out_c.read_text() != c_text:
            print(f"FAIL: {args.out_c} does not match deterministic manifest output", file=sys.stderr)
            return 1
        if args.sha256_out is not None:
            if not args.sha256_out.is_file():
                print(f"FAIL: sha256 file not found: {args.sha256_out}", file=sys.stderr)
                return 1
            if args.sha256_out.read_text() != sha_text:
                print(f"FAIL: {args.sha256_out} does not match deterministic sha256 output", file=sys.stderr)
                return 1
        print(
            f"OK: {args.out_c} verified ({len(sha256_files)} blobs pinned for CHIPS={' '.join(selected_chips)})"
        )
        return 0

    args.out_c.parent.mkdir(parents=True, exist_ok=True)
    args.out_c.write_text(c_text)
    if args.sha256_out is not None:
        args.sha256_out.parent.mkdir(parents=True, exist_ok=True)
        args.sha256_out.write_text(sha_text)

    total_bytes = sum(sz for sz, _ in sha256_files.values())
    print(
        f"wrote {args.out_c} ({len(sha256_files)} blobs pinned, "
        f"{total_bytes} raw firmware bytes externalized for CHIPS={' '.join(selected_chips)})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
