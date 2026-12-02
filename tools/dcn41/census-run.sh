#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
#
# Run the read-only DCN 4.1 register census across pass A and pass B on a remote macOS host.

set -euo pipefail

if [ -z "${GARNET_TEST_HOST:-}" ]; then
    echo "error: GARNET_TEST_HOST is unset (set GARNET_TEST_HOST=user@host before running)" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
CENSUS_TSV="${1:-$REPO_ROOT/src/dcn41/dcn41_census.tsv}"
WAIT_S="${CENSUS_WAIT_S:-10}"
GARNETTEST="${GARNETTEST_BIN:-garnettest}"

if [ ! -f "$CENSUS_TSV" ]; then
    echo "error: census TSV not found: $CENSUS_TSV" >&2
    exit 2
fi

PASS_A_ARGS=()
PASS_B_ARGS=()
FIRST_ARG=""

while IFS=$'\t' read -r grp reg off bidx abs passes note; do
    case "$grp" in
        ""|\#*|group) continue ;;
    esac
    entry="${abs}:${grp}/${reg}"
    if [ -z "$FIRST_ARG" ]; then
        FIRST_ARG="$entry"
    fi
    PASS_A_ARGS+=("$entry")
    if [ "$passes" = "2" ]; then
        PASS_B_ARGS+=("$entry")
    fi
done < "$CENSUS_TSV"

if [ -z "$FIRST_ARG" ]; then
    echo "error: no register entries parsed from $CENSUS_TSV" >&2
    exit 1
fi

# Append 3 read-only controls: reread first row, out-of-window probe, DCN_VM_FB_LOCATION_BASE.
PASS_A_ARGS+=(
    "$FIRST_ARG"
    "0x0fffffff:ctl/out_of_window"
    "0x00003935:ctl/DCN_VM_FB_LOCATION_BASE"
)

echo "# pass A (${#PASS_A_ARGS[@]} reads) on $GARNET_TEST_HOST"
ssh "$GARNET_TEST_HOST" "$GARNETTEST" regs "${PASS_A_ARGS[@]}"

if [ "${#PASS_B_ARGS[@]}" -gt 0 ]; then
    sleep "$WAIT_S"
    echo "# pass B (${#PASS_B_ARGS[@]} reads after ${WAIT_S}s) on $GARNET_TEST_HOST"
    ssh "$GARNET_TEST_HOST" "$GARNETTEST" regs "${PASS_B_ARGS[@]}"
fi
