#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Assemble an AMD GFX12 (RDNA 4) compute shader from shaders/<name>.s,
# extract its .text payload, verify s_endpgm + s_code_end padding, inspect
# .rodata kernel descriptor fields, and optionally verify an embedded C source.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GARNET_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
SHADER_DIR="${GARNET_DIR}/shaders"

resolve_llvm_tool() {
    local tool="$1"
    if [[ -n "${LLVM_BIN:-}" && -x "${LLVM_BIN}/${tool}" ]]; then
        printf '%s\n' "${LLVM_BIN}/${tool}"
        return 0
    fi
    if command -v "${tool}" >/dev/null 2>&1; then
        command -v "${tool}"
        return 0
    fi
    if command -v xcrun >/dev/null 2>&1; then
        local found
        found="$(xcrun -f "${tool}" 2>/dev/null || true)"
        if [[ -n "${found}" && -x "${found}" ]]; then
            printf '%s\n' "${found}"
            return 0
        fi
    fi
    echo "build-shader: required LLVM tool '${tool}' not found (set LLVM_BIN or add to PATH)" >&2
    return 1
}

if [[ $# -lt 1 || $# -gt 2 ]]; then
    echo "usage: $0 <shader-name> [out-c-path]" >&2
    exit 2
fi

NAME="$1"
OUT_C="${2:-}"
SRC_ASM="${SHADER_DIR}/${NAME}.s"
OUT_BIN="${SHADER_DIR}/${NAME}.bin"

if [[ ! -f "${SRC_ASM}" ]]; then
    echo "build-shader: missing shader assembly: ${SRC_ASM}" >&2
    exit 1
fi

LLVM_MC="$(resolve_llvm_tool llvm-mc)"
LLVM_OBJCOPY="$(resolve_llvm_tool llvm-objcopy)"
LLVM_OBJDUMP="$(resolve_llvm_tool llvm-objdump)"

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/garnet-shader.XXXXXX")"
trap 'rm -rf "${TMP_DIR}"' EXIT

OBJ_ELF="${TMP_DIR}/${NAME}.o"
RODATA_BIN="${TMP_DIR}/${NAME}.rodata"

"${LLVM_MC}" -arch=amdgcn -mcpu=gfx1201 -triple=amdgcn-amd-amdhsa -filetype=obj \
    "${SRC_ASM}" -o "${OBJ_ELF}"

"${LLVM_OBJCOPY}" -O binary --only-section=.text "${OBJ_ELF}" "${OUT_BIN}"
"${LLVM_OBJCOPY}" -O binary --only-section=.rodata "${OBJ_ELF}" "${RODATA_BIN}" 2>/dev/null || true

python3 - "${OUT_BIN}" "${RODATA_BIN}" "${NAME}" <<'PY'
import struct
import sys
from pathlib import Path

text = Path(sys.argv[1]).read_bytes()
rodata_path = Path(sys.argv[2])
name = sys.argv[3]

if len(text) == 0 or (len(text) % 4) != 0:
    raise SystemExit(f"build-shader: {name}: invalid .text length {len(text)}")

words = [struct.unpack_from("<I", text, off)[0] for off in range(0, len(text), 4)]
ENDPGM = 0xBFB00000
CODE_END = 0xBF9F0000

end_idx = None
for i, w in enumerate(words):
    if w == ENDPGM:
        end_idx = i
        break
if end_idx is None:
    raise SystemExit(f"build-shader: {name}: missing s_endpgm (0xBFB00000) in .text")

for j in range(end_idx + 1, len(words)):
    if words[j] != CODE_END:
        raise SystemExit(
            f"build-shader: {name}: unexpected word 0x{words[j]:08x} after s_endpgm at dword {j}"
        )

print(f"build-shader: {name}: .text={len(text)} B (s_endpgm @ dw {end_idx}, trailing s_code_end={len(words) - end_idx - 1})")

if rodata_path.is_file():
    ro = rodata_path.read_bytes()
    if len(ro) >= 64:
        rsrc3, rsrc1, rsrc2 = struct.unpack_from("<III", ro, 44)
        print(
            f"build-shader: {name}: KD COMPUTE_PGM_RSRC1=0x{rsrc1:08x} "
            f"RSRC2=0x{rsrc2:08x} RSRC3=0x{rsrc3:08x}"
        )
PY

"${LLVM_OBJDUMP}" -d --mcpu=gfx1201 "${OBJ_ELF}" >/dev/null

if [[ -n "${OUT_C}" ]]; then
    SYM="kShader_${NAME}"
    python3 "${SCRIPT_DIR}/embed-firmware.py" "${OUT_BIN}" "${OUT_C}" "${SYM}"
    python3 "${SCRIPT_DIR}/embed-firmware.py" --verify "${OUT_BIN}" "${OUT_C}"
fi
