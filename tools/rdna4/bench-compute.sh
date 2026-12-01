#!/usr/bin/env bash
# Serialized RDNA 4 compute benchmark orchestrator. Runs from the dev host over
# SSH into an isolated ~/rdna4-build/compute-<label>/ directory on the macOS
# target, records read-only telemetry alongside each suite, never loads kexts,
# never modifies /Users/Shared/RDNA4HardwareTest, and always stops telemetry and
# restores compute-profile auto on exit.
#
# Usage:
#   bash tools/rdna4/bench-compute.sh <label> --host <user@ip> \
#        [--suite peak,gemm,metal4,lat,llama] [--key path] [--artifacts dir]
set -euo pipefail
export LC_ALL=C

usage() {
    cat <<'EOF'
Usage: bench-compute.sh <label> --host <user@ip> [--suite peak,gemm,metal4,lat,llama] [--key path] [--artifacts dir]
  <label>           Run label (alphanumeric, '.', '_', '-')
  --host            SSH target (required, or set GARNET_TEST_HOST)
  --suite           Comma-separated suites to run strictly sequentially
                    (valid: peak,gemm,metal4,lat,llama; default: all five)
  --key             SSH key path (default: $HOME/.ssh/id_ed25519)
  --artifacts       Optional local directory of prebuilt shaders/binaries to stage
EOF
}

if [ "$#" -lt 1 ]; then
    usage >&2
    exit 2
fi
if [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
    usage
    exit 0
fi

LABEL=$1
shift

case "$LABEL" in
    ''|*[!A-Za-z0-9._-]*|*..*)
        echo "bench-compute.sh: invalid label: $LABEL" >&2
        exit 2
        ;;
esac

HOST="${GARNET_TEST_HOST:-}"
SUITES_CSV="peak,gemm,metal4,lat,llama"
SSH_KEY="${HOME}/.ssh/id_ed25519"
ARTIFACTS_DIR=""

while [ "$#" -gt 0 ]; do
    case "$1" in
        -h|--help)
            usage
            exit 0
            ;;
        --host)
            [ "$#" -ge 2 ] || { echo "bench-compute.sh: --host requires a value" >&2; exit 2; }
            HOST=$2
            shift 2
            ;;
        --host=*)
            HOST=${1#--host=}
            shift
            ;;
        --suite)
            [ "$#" -ge 2 ] || { echo "bench-compute.sh: --suite requires a value" >&2; exit 2; }
            SUITES_CSV=$2
            shift 2
            ;;
        --suite=*)
            SUITES_CSV=${1#--suite=}
            shift
            ;;
        --key)
            [ "$#" -ge 2 ] || { echo "bench-compute.sh: --key requires a value" >&2; exit 2; }
            SSH_KEY=$2
            shift 2
            ;;
        --key=*)
            SSH_KEY=${1#--key=}
            shift
            ;;
        --artifacts)
            [ "$#" -ge 2 ] || { echo "bench-compute.sh: --artifacts requires a value" >&2; exit 2; }
            ARTIFACTS_DIR=$2
            shift 2
            ;;
        --artifacts=*)
            ARTIFACTS_DIR=${1#--artifacts=}
            shift
            ;;
        *)
            echo "bench-compute.sh: unknown arg: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

[ -n "$HOST" ] || {
    echo "bench-compute.sh: missing SSH target (pass --host user@ip or set GARNET_TEST_HOST)" >&2
    usage >&2
    exit 2
}

if [ -n "$ARTIFACTS_DIR" ] && [ ! -d "$ARTIFACTS_DIR" ]; then
    echo "bench-compute.sh: artifacts directory does not exist: $ARTIFACTS_DIR" >&2
    exit 2
fi

SUITES=()
IFS=',' read -r -a raw_suites <<< "$SUITES_CSV"
for s in "${raw_suites[@]}"; do
    case "$s" in
        peak|gemm|metal4|lat|llama) SUITES+=("$s") ;;
        *)
            echo "bench-compute.sh: invalid suite '$s' (valid: peak,gemm,metal4,lat,llama)" >&2
            exit 2
            ;;
    esac
done
[ "${#SUITES[@]}" -gt 0 ] || { echo "bench-compute.sh: empty --suite list" >&2; exit 2; }

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd -P)
REPO_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd -P)

DATE_UTC=$(date -u +%Y%m%d)
OUT_DIR="$REPO_ROOT/logs/rdna4-compute-perf/${DATE_UTC}-${LABEL}"
mkdir -p "$OUT_DIR"

SSH_OPTS=(-i "$SSH_KEY" -o BatchMode=yes -o ConnectTimeout=10)
RSYNC_RSH="ssh -i $SSH_KEY -o BatchMode=yes -o ConnectTimeout=10"
REMOTE_REL="rdna4-build/compute-${LABEL}"
REMOTE_STARTED=0

cleanup() {
    local rc=$?
    trap - EXIT INT TERM
    if [ "$REMOTE_STARTED" -eq 1 ]; then
        ssh "${SSH_OPTS[@]}" "$HOST" "REMOTE_REL='$REMOTE_REL' bash -s" <<'CLEAN_EOF' >/dev/null 2>&1 || true
set -u
RDIR="$HOME/$REMOTE_REL"
if [ -f "$RDIR/telemetry.pid" ]; then
    pid=$(cat "$RDIR/telemetry.pid" 2>/dev/null || true)
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || true
        sleep 1
        kill -9 "$pid" 2>/dev/null || true
    fi
    rm -f "$RDIR/telemetry.pid"
fi
GT="/Library/Application Support/Garnet/native/garnettest"
if [ -x "$GT" ]; then
    sudo "$GT" compute-profile auto >/dev/null 2>&1 || true
fi
CLEAN_EOF
    fi
    exit "$rc"
}
trap cleanup EXIT INT TERM

echo "bench-compute: staging isolated workspace ~/$REMOTE_REL on $HOST..."
REMOTE_STARTED=1
ssh "${SSH_OPTS[@]}" "$HOST" "mkdir -p \"\$HOME/$REMOTE_REL/tmp\" \"\$HOME/$REMOTE_REL/results\" \"\$HOME/$REMOTE_REL/bin\" \"\$HOME/$REMOTE_REL/spv\""

STAGE_FILES=(
    "$REPO_ROOT/tools/rdna4/radv-app.sh"
    "$REPO_ROOT/src/garnet-fx/tests/test-wmma-perf.c"
)
if [ -f "$REPO_ROOT/src/garnet-metal/tests/test-metal4-gemm.m" ]; then
    STAGE_FILES+=("$REPO_ROOT/src/garnet-metal/tests/test-metal4-gemm.m")
fi
rsync -az -e "$RSYNC_RSH" "${STAGE_FILES[@]}" "$HOST:~/$REMOTE_REL/"

if [ -n "$ARTIFACTS_DIR" ]; then
    rsync -az -e "$RSYNC_RSH" "${ARTIFACTS_DIR%/}/" "$HOST:~/$REMOTE_REL/artifacts/"
fi

# Start read-only telemetry observer alongside benchmarks.
echo "bench-compute: starting read-only telemetry observer..."
ssh "${SSH_OPTS[@]}" "$HOST" "REMOTE_REL='$REMOTE_REL' bash -s" <<'TELEM_EOF'
set -euo pipefail
RDIR="$HOME/$REMOTE_REL"
export TMPDIR="$RDIR/tmp"
GT="/Library/Application Support/Garnet/native/garnettest"
if [ -x "$GT" ]; then
    nohup sudo "$GT" telemetry --hz 50 --pmfw-hz 4 --out "$RDIR/results/telemetry.csv" \
        >"$RDIR/results/telemetry.log" 2>&1 </dev/null &
    echo "$!" > "$RDIR/telemetry.pid"
fi
: > "$RDIR/results/suite-order.txt"
TELEM_EOF

run_remote_suite() {
    local suite=$1
    echo "bench-compute: running suite '$suite' (serialized)..."
    ssh "${SSH_OPTS[@]}" "$HOST" "REMOTE_REL='$REMOTE_REL' SUITE='$suite' bash -s" <<'SUITE_EOF'
set -euo pipefail
RDIR="$HOME/$REMOTE_REL"
export TMPDIR="$RDIR/tmp"
RES="$RDIR/results"
RADV_APP="$RDIR/radv-app.sh"
chmod +x "$RADV_APP" 2>/dev/null || true

printf '%s\n' "$SUITE" >> "$RES/suite-order.txt"

resolve_icd_lib() {
    local icd_json
    icd_json=$(bash "$RADV_APP" --print-env 2>/dev/null | awk -F= '$1=="VK_ICD_FILENAMES"{print $2; exit}')
    if [ -n "$icd_json" ]; then
        local dir
        dir=$(dirname "$icd_json")
        if [ -f "$dir/libvulkan_radeon.dylib" ]; then
            printf '%s\n' "$dir/libvulkan_radeon.dylib"
            return 0
        fi
    fi
    return 1
}

ensure_perf_bin() {
    if [ -x "$RDIR/artifacts/bin/test-wmma-perf" ]; then
        printf '%s\n' "$RDIR/artifacts/bin/test-wmma-perf"
        return 0
    fi
    if [ ! -x "$RDIR/bin/test-wmma-perf" ]; then
        local vk_inc="${GARNET_VK_INC:-}"
        if [ -z "$vk_inc" ] && [ -d "$RDIR/artifacts/include/vulkan" ]; then
            vk_inc="$RDIR/artifacts/include"
        fi
        if [ -n "$vk_inc" ]; then
            clang -arch x86_64 -std=c11 -O2 -Wall -Wextra -Werror \
                -I"$vk_inc" "$RDIR/test-wmma-perf.c" -lm -o "$RDIR/bin/test-wmma-perf"
        else
            echo "bench-compute: missing prebuilt test-wmma-perf and Vulkan headers" >&2
            return 1
        fi
    fi
    printf '%s\n' "$RDIR/bin/test-wmma-perf"
}

case "$SUITE" in
    peak)
        {
            PERF_BIN=$(ensure_perf_bin)
            ICD_LIB=$(resolve_icd_lib)
            SPV_DIR="$RDIR/artifacts/spv"
            [ -d "$SPV_DIR" ] || SPV_DIR="$RDIR/spv"
            for rep in 1 2 3; do
                echo "--- peak universal cold-first rep=$rep ---"
                bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$SPV_DIR" peak all --queue universal --order cold-first
            done
            for rep in 1 2 3; do
                echo "--- peak universal warm rep=$rep ---"
                bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$SPV_DIR" peak all --queue universal --order warm --warmup-ms 2000
            done
            for rep in 1 2 3; do
                echo "--- peak compute cold-first rep=$rep ---"
                bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$SPV_DIR" peak all --queue compute --order cold-first
            done
            echo "--- peak subgroup 32 ---"
            bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$SPV_DIR" peak all --queue compute --subgroup 32 --order warm --warmup-ms 1000
            echo "--- peak subgroup 64 ---"
            bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$SPV_DIR" peak all --queue compute --subgroup 64 --order warm --warmup-ms 1000
        } > "$RES/peak.log" 2>&1
        ;;
    gemm)
        {
            PERF_BIN=$(ensure_perf_bin)
            ICD_LIB=$(resolve_icd_lib)
            GEMM_DIR="$RDIR/artifacts/gemm"
            if [ -f "$GEMM_DIR/manifest.json" ]; then
                bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$GEMM_DIR" gemm "$GEMM_DIR/manifest.json" \
                    --sizes 512x8,2048,4096 --dtype all --exact --autotune
            else
                echo "SKIP: $GEMM_DIR/manifest.json not staged"
            fi
        } > "$RES/gemm.log" 2>&1
        ;;
    metal4)
        {
            if [ -f "$RDIR/test-metal4-gemm.m" ]; then
                clang -arch x86_64 -fobjc-arc -O2 -Wall -Wextra -Werror \
                    -framework Foundation -framework Metal \
                    "$RDIR/test-metal4-gemm.m" -o "$RDIR/bin/test-metal4-gemm"
                cdir="$RDIR/tmp/metal4-cache"
                rm -rf "$cdir" && mkdir -p "$cdir"
                env GARNET_ALLOW=1 GARNET_TEST_INPROC=1 GARNET_TEST_USERCACHE="$cdir" \
                    "$RDIR/bin/test-metal4-gemm"
                rm -rf "$cdir"
            else
                echo "SKIP: test-metal4-gemm.m not present"
            fi
        } > "$RES/metal4.log" 2>&1
        ;;
    lat)
        {
            PERF_BIN=$(ensure_perf_bin)
            ICD_LIB=$(resolve_icd_lib)
            echo "--- submit universal ---"
            bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$RDIR" submit --queue universal --n 10000
            echo "--- submit compute ---"
            bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$RDIR" submit --queue compute --n 10000
            echo "--- fill exact-SE ---"
            bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$RDIR" fill --wgs 32,64,128 --threads 256 --n 1000
            echo "--- copy bandwidth ---"
            bash "$RADV_APP" -- "$PERF_BIN" "$ICD_LIB" "$RDIR" copy --queue compute --mib 256
        } > "$RES/lat.log" 2>&1
        ;;
    llama)
        {
            LLAMA_DIR="$RDIR/artifacts/llama"
            if [ -x "$LLAMA_DIR/bin/llama-bench" ]; then
                export DYLD_LIBRARY_PATH="$LLAMA_DIR/lib${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
                MODEL="${GARNET_LLAMA_MODEL:-$LLAMA_DIR/model.gguf}"
                if [ -f "$MODEL" ]; then
                    bash "$RADV_APP" -- "$LLAMA_DIR/bin/llama-bench" -m "$MODEL" -dev Vulkan0 -ngl 99 -fa 1 -p 512 -n 128 -r 5 -o json
                else
                    echo "SKIP: model GGUF not staged at $MODEL"
                fi
            else
                echo "SKIP: llama-bench not staged under $LLAMA_DIR/bin"
            fi
        } > "$RES/llama.log" 2>&1
        ;;
esac
SUITE_EOF
}

for s in "${SUITES[@]}"; do
    run_remote_suite "$s"
done

# Stop telemetry cleanly before pulling logs so telemetry.csv is flushed.
ssh "${SSH_OPTS[@]}" "$HOST" "REMOTE_REL='$REMOTE_REL' bash -s" <<'STOP_EOF' || true
set -u
RDIR="$HOME/$REMOTE_REL"
if [ -f "$RDIR/telemetry.pid" ]; then
    pid=$(cat "$RDIR/telemetry.pid" 2>/dev/null || true)
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || true
        sleep 1
    fi
    rm -f "$RDIR/telemetry.pid"
fi
STOP_EOF

echo "bench-compute: pulling results into $OUT_DIR..."
rsync -az -e "$RSYNC_RSH" "$HOST:~/$REMOTE_REL/results/" "$OUT_DIR/"
echo "bench-compute: DONE -> $OUT_DIR"
